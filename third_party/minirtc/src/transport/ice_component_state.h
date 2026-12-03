/*
 * @Author: DI JUNKUN
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_COMPONENT_STATE_H_
#define _ICE_COMPONENT_STATE_H_

#include <atomic>

#include <nice/agent.h>

namespace minirtc {

enum class IcePathAvailabilityChange {
  Unchanged,
  BecameAvailable,
  BecameUnavailable,
};

// The selected path becomes usable after authenticated DTLS in CONNECTED
// or when ICE reaches READY. Keep it available through rechecks until the
// component disconnects or fails.
class IceComponentStateTracker {
 public:
  IcePathAvailabilityChange MarkUsable() noexcept {
    return usable_.exchange(true)
               ? IcePathAvailabilityChange::Unchanged
               : IcePathAvailabilityChange::BecameAvailable;
  }

  IcePathAvailabilityChange Update(NiceComponentState state) noexcept {
    switch (state) {
      case NICE_COMPONENT_STATE_READY:
        return MarkUsable();

      case NICE_COMPONENT_STATE_DISCONNECTED:
      case NICE_COMPONENT_STATE_FAILED:
        return usable_.exchange(false)
                   ? IcePathAvailabilityChange::BecameUnavailable
                   : IcePathAvailabilityChange::Unchanged;

      case NICE_COMPONENT_STATE_GATHERING:
      case NICE_COMPONENT_STATE_CONNECTING:
      case NICE_COMPONENT_STATE_CONNECTED:
      case NICE_COMPONENT_STATE_LAST:
        return IcePathAvailabilityChange::Unchanged;
    }

    return IcePathAvailabilityChange::Unchanged;
  }

  bool IsUsable() const noexcept { return usable_.load(); }

 private:
  std::atomic<bool> usable_{false};
};

}  // namespace minirtc

#endif
