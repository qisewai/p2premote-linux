#ifndef _TASK_QUEUE_H_
#define _TASK_QUEUE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "any_invocable.h"
#include "log.h"

namespace minirtc {

class TaskQueue {
 public:
  enum class Timer { Default, HighResolution };

  TaskQueue(std::string task_name, bool log_enabled = false,
            size_t numThreads = 1, Timer timer = Timer::Default)
      : task_name_(std::move(task_name)),
        log_enabled_(log_enabled),
        stop_(false) {
#if defined(_WIN32)
    if (timer == Timer::HighResolution && numThreads == 1) {
      deadline_timer_ = CreateWaitableTimerExW(
          nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
          TIMER_MODIFY_STATE | SYNCHRONIZE);
      if (deadline_timer_) {
        deadline_changed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      }
    }
#endif
    for (size_t i = 0; i < numThreads; ++i) {
      workers_.emplace_back([this]() { this->WorkerThread(); });
    }
  }

  ~TaskQueue() {
    Stop();
#if defined(_WIN32)
    if (deadline_changed_) CloseHandle(deadline_changed_);
    if (deadline_timer_) CloseHandle(deadline_timer_);
#endif
  }

  bool PostTask(AnyInvocable<void()> task) {
    return PostDelayedTask(std::move(task), 0);
  }

  bool IsCurrent() const { return current_queue_ == this; }

  bool PostDelayedTask(AnyInvocable<void()> task, int delay_ms) {
    auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::milliseconds(delay_ms));
    return PostDelayedTaskAt(std::move(task),
                             std::chrono::steady_clock::now() + delay);
  }

  bool PostDelayedHighPrecisionTask(AnyInvocable<void()> task,
                                    std::chrono::microseconds delay) {
    auto precise_delay =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay);
    return PostDelayedTaskAt(std::move(task),
                             std::chrono::steady_clock::now() + precise_delay);
  }

  void ClearTasks() {
    decltype(taskQueue_) cleared_tasks;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      taskQueue_.swap(cleared_tasks);
    }
    cond_var_.notify_all();
    WakeDeadlineWait();
  }

  void Stop() {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      stop_ = true;
    }
    cond_var_.notify_all();
    WakeDeadlineWait();
    for (std::thread& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers_.clear();
  }

 private:
  void WakeDeadlineWait() {
#if defined(_WIN32)
    if (deadline_changed_) SetEvent(deadline_changed_);
#endif
  }

  void WaitForDeadline(std::unique_lock<std::mutex>& lock,
                       std::chrono::steady_clock::time_point deadline) {
#if defined(_WIN32)
    if (deadline_changed_ && !deadline_wait_failed_) {
      using WindowsTicks = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining <= std::chrono::steady_clock::duration::zero()) return;
      // Relative Windows waitable-timer deadlines use negative 100 ns units.
      LARGE_INTEGER due{};
      due.QuadPart = -std::chrono::ceil<WindowsTicks>(remaining).count();
      if (SetWaitableTimer(deadline_timer_, &due, 0, nullptr, nullptr, FALSE)) {
        const HANDLE handles[] = {deadline_timer_, deadline_changed_};
        lock.unlock();
        const auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        lock.lock();
        deadline_wait_failed_ = result == WAIT_FAILED;
        return;  // Recheck the queue even if the wait failed.
      }
      deadline_wait_failed_ = true;
    }
#endif
    cond_var_.wait_until(lock, deadline);
  }

  bool PostDelayedTaskAt(
      AnyInvocable<void()> task,
      std::chrono::steady_clock::time_point execute_time) {
    bool notify = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (stop_) {
        return false;
      }
      if (taskQueue_.empty() || execute_time < taskQueue_.top().execute_time) {
        notify = true;
      }
      taskQueue_.emplace(execute_time, next_sequence_id_++, std::move(task));
    }
    if (notify) {
      cond_var_.notify_one();
      WakeDeadlineWait();
    }
    return true;
  }

  struct TaskItem {
    std::chrono::steady_clock::time_point enqueue_time;
    std::chrono::steady_clock::time_point execute_time;
    uint64_t sequence_id;
    AnyInvocable<void()> task = nullptr;

    TaskItem(std::chrono::steady_clock::time_point execute_time_,
             uint64_t sequence_id_,
             AnyInvocable<void()> func)
        : enqueue_time(std::chrono::steady_clock::now()),
          execute_time(execute_time_),
          sequence_id(sequence_id_),
          task(std::move(func)) {}

    bool operator>(const TaskItem& other) const {
      if (execute_time != other.execute_time) {
        return execute_time > other.execute_time;
      }
      return sequence_id > other.sequence_id;
    }
  };

  void WorkerThread() {
    const TaskQueue* previous_queue = current_queue_;
    current_queue_ = this;
    auto reset_current_queue =
        std::unique_ptr<const TaskQueue,
                        std::function<void(const TaskQueue*)>>(
            this, [previous_queue](const TaskQueue*) {
              current_queue_ = previous_queue;
            });

    while (true) {
      TaskItem task_item(std::chrono::steady_clock::now(), 0, nullptr);

      {
        std::unique_lock<std::mutex> lock(mutex_);
        cond_var_.wait(lock, [this]() { return stop_ || !taskQueue_.empty(); });

        if (stop_ && taskQueue_.empty()) return;

        while (!taskQueue_.empty()) {
          if (log_enabled_) {
            LOG_INFO("[TaskQueue: {}] size {}", task_name_.c_str(),
                     taskQueue_.size());
          }
          auto now = std::chrono::steady_clock::now();
          const auto& top = taskQueue_.top();
          auto execute_time = top.execute_time;

          if (execute_time > now) {
            WaitForDeadline(lock, execute_time);
            if (stop_) return;
            continue;
          }

          task_item = std::move(const_cast<TaskItem&>(taskQueue_.top()));
          taskQueue_.pop();
          break;
        }
      }

      if (!task_item.task) {
        continue;
      }

      if (log_enabled_) {
        auto start_exec = std::chrono::steady_clock::now();
        auto queue_duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                start_exec - task_item.enqueue_time);

        LOG_INFO("[TaskQueue: {}] Task queued for {} ms", task_name_.c_str(),
                 queue_duration.count());

        auto exec_begin = std::chrono::steady_clock::now();
        task_item.task();
        auto exec_end = std::chrono::steady_clock::now();
        auto exec_duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(exec_end -
                                                                  exec_begin);

        LOG_INFO("[TaskQueue: {}] Task executed in {} ms", task_name_,
                 exec_duration.count());
      } else {
        task_item.task();
      }
    }
  }

  std::string task_name_;
  bool log_enabled_ = false;
  std::vector<std::thread> workers_;
  std::priority_queue<TaskItem, std::vector<TaskItem>, std::greater<>>
      taskQueue_;
  std::mutex mutex_;
  std::condition_variable cond_var_;
  bool stop_;
  uint64_t next_sequence_id_ = 0;
#if defined(_WIN32)
  HANDLE deadline_timer_ = nullptr;
  HANDLE deadline_changed_ = nullptr;
  bool deadline_wait_failed_ = false;
#endif

  inline static thread_local const TaskQueue* current_queue_ = nullptr;
};
}  // namespace minirtc

#endif  // _TASK_QUEUE_H_
