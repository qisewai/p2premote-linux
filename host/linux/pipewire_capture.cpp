#include "pipewire_capture.h"

#include <cstring>
#include <limits>
#include <mutex>
#include <spa/param/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <unistd.h>
#include <vector>

namespace p2premote::linux_host {
namespace {

constexpr int max_width = 8192;
constexpr int max_height = 4320;
constexpr int invalid_chunk_flags = SPA_CHUNK_FLAG_CORRUPTED
#ifdef SPA_CHUNK_FLAG_EMPTY
    | SPA_CHUNK_FLAG_EMPTY
#endif
    ;

struct PackedFrame {
    std::shared_ptr<std::vector<std::uint8_t>> bytes;
    int stride{};
};

PackedFrame CopyPacked(const spa_data& source, int width, int height) {
    if (!source.data || !source.chunk || !source.maxsize ||
        (source.type != SPA_DATA_MemPtr && source.type != SPA_DATA_MemFd)) return {};
    const auto& chunk = *source.chunk;
    const auto row_size = static_cast<std::size_t>(width) * 4;
    const auto stride = chunk.stride ? chunk.stride : static_cast<int>(row_size);
    const auto offset = static_cast<std::size_t>(chunk.offset % source.maxsize);
    const auto rows = static_cast<std::size_t>(height);
    if (stride < static_cast<int>(row_size) || (chunk.flags & invalid_chunk_flags)) return {};
    const auto needed = (rows - 1) * static_cast<std::size_t>(stride) + row_size;
    if (needed > chunk.size || needed > source.maxsize - offset) return {};
    auto bytes = std::make_shared<std::vector<std::uint8_t>>(row_size * rows);
    const auto* pixels = static_cast<const std::uint8_t*>(source.data) + offset;
    for (std::size_t row = 0; row < rows; ++row) {
        std::memcpy(bytes->data() + row * row_size, pixels + row * stride, row_size);
    }
    return {std::move(bytes), static_cast<int>(row_size)};
}

} // namespace

PipeWireCapture::~PipeWireCapture() { Stop(); }

bool PipeWireCapture::Start(int fd, std::uint32_t node, std::uint64_t epoch) {
    if (fd < 0) return false;
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    epoch_ = epoch;
    loop_ = pw_thread_loop_new("p2premote-screen", nullptr);
    if (loop_) context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_) {
        close(fd);
        return false;
    }
    core_ = pw_context_connect_fd(context_, fd, nullptr, 0);
    if (!core_) return false;
    stream_ = pw_stream_new(core_, "P2P Remote capture", pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr));
    if (!stream_) return false;

    static const pw_stream_events events = [] {
        pw_stream_events result{};
        result.version = PW_VERSION_STREAM_EVENTS;
        result.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char*) {
            static_cast<PipeWireCapture*>(data)->StateChanged(state);
        };
        result.param_changed = [](void* data, std::uint32_t id, const spa_pod* param) {
            static_cast<PipeWireCapture*>(data)->FormatChanged(id, param);
        };
        result.process = [](void* data) {
            auto* capture = static_cast<PipeWireCapture*>(data);
            try { capture->Process(); }
            catch (...) { capture->StateChanged(PW_STREAM_STATE_ERROR); }
        };
        return result;
    }();
    pw_stream_add_listener(stream_, &listener_, &events, this);

    alignas(8) std::uint8_t buffer[1024]{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const auto wanted = SPA_RECTANGLE(1920, 1080);
    const auto minimum = SPA_RECTANGLE(2, 2);
    const auto maximum = SPA_RECTANGLE(max_width, max_height);
    const auto preferred_rate = SPA_FRACTION(30, 1);
    const auto minimum_rate = SPA_FRACTION(0, 1);
    const auto maximum_rate = SPA_FRACTION(60, 1);
    const spa_pod* params[]{static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&wanted, &minimum, &maximum),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&preferred_rate, &minimum_rate, &maximum_rate)))};
    if (!params[0] || pw_stream_connect(stream_, PW_DIRECTION_INPUT, node,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
        params, 1) < 0) return false;
    running_ = pw_thread_loop_start(loop_) >= 0;
    return running_;
}

void PipeWireCapture::Stop() noexcept {
    if (running_) pw_thread_loop_stop(loop_);
    running_ = false;
    if (stream_) {
        spa_hook_remove(&listener_);
        pw_stream_destroy(stream_);
        stream_ = nullptr;
    }
    if (core_) { pw_core_disconnect(core_); core_ = nullptr; }
    if (context_) { pw_context_destroy(context_); context_ = nullptr; }
    if (loop_) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
    frames_.Clear();
}

void PipeWireCapture::StateChanged(pw_stream_state state) {
    if (state != PW_STREAM_STATE_ERROR && state != PW_STREAM_STATE_UNCONNECTED) return;
    failed_.store(true, std::memory_order_release);
    frames_.Clear();
}

void PipeWireCapture::FormatChanged(std::uint32_t id, const spa_pod* param) {
    if (id != SPA_PARAM_Format) return;
    format_ = {};
    frames_.Clear();
    if (!param) return;
    std::uint32_t media{}, subtype{};
    if (spa_format_parse(param, &media, &subtype) < 0 || media != SPA_MEDIA_TYPE_video ||
        subtype != SPA_MEDIA_SUBTYPE_raw || spa_format_video_raw_parse(param, &format_) < 0 ||
        format_.size.width < 2 || format_.size.width > max_width ||
        format_.size.height < 2 || format_.size.height > max_height ||
        (format_.format != SPA_VIDEO_FORMAT_BGRx && format_.format != SPA_VIDEO_FORMAT_BGRA)) {
        format_ = {};
        StateChanged(PW_STREAM_STATE_ERROR);
        return;
    }
    alignas(8) std::uint8_t buffer[512]{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const int row_bytes = static_cast<int>(format_.size.width) * 4;
    const int frame_bytes = row_bytes * static_cast<int>(format_.size.height);
    const spa_pod* params[2]{static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 2, 16),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_CHOICE_RANGE_Int(frame_bytes, frame_bytes, std::numeric_limits<int>::max()),
        SPA_PARAM_BUFFERS_stride, SPA_POD_CHOICE_RANGE_Int(row_bytes, row_bytes, std::numeric_limits<int>::max()),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))))};
    if (cursor_) {
        constexpr int meta_header_size = sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap);
        constexpr int meta_size = meta_header_size + cursor_bitmap_limit * cursor_bitmap_limit * 4;
        params[1] = static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder,
            SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
            SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(meta_size, meta_header_size, meta_size)));
    }
    if (!params[0] || (cursor_ && !params[1]) ||
        pw_stream_update_params(stream_, params, cursor_ ? 2 : 1) < 0) StateChanged(PW_STREAM_STATE_ERROR);
}

void PipeWireCapture::Process() {
    struct Requeue {
        pw_stream* stream;
        pw_buffer* buffer{};
        ~Requeue() { if (buffer) pw_stream_queue_buffer(stream, buffer); }
    } latest{stream_};
    while (auto* next = pw_stream_dequeue_buffer(stream_)) {
        Requeue requeue{stream_, next};
        if (!next->buffer || Failed() || !format_.size.width) continue;
        if (cursor_) {
            // A cursor-only buffer can carry the newest shape but no usable video.
            auto* header = static_cast<spa_meta_header*>(
                spa_buffer_find_meta_data(next->buffer, SPA_META_Header, sizeof(spa_meta_header)));
            if (header && (header->flags & SPA_META_HEADER_FLAG_CORRUPTED)) continue;
            if (const auto* meta = spa_buffer_find_meta(next->buffer, SPA_META_Cursor)) cursor_(*meta);
        }
        if (next->buffer->n_datas != 1) continue;
        const auto* chunk = next->buffer->datas[0].chunk;
        if (!chunk || !chunk->size || (chunk->flags & invalid_chunk_flags)) continue;
        std::swap(latest.buffer, requeue.buffer);
    }
    if (!latest.buffer) return;
    const auto width = static_cast<int>(format_.size.width);
    const auto height = static_cast<int>(format_.size.height);
    const auto packed = CopyPacked(latest.buffer->buffer->datas[0], width, height);
    if (!packed.bytes) return;
    const auto format = format_.format == SPA_VIDEO_FORMAT_BGRx ? VideoPixelFormat::bgrx32 : VideoPixelFormat::bgra32;
    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    frames_.Push({width, height, format, packed.bytes->data(), packed.stride, nullptr, 0,
        ++sequence_, timestamp, packed.bytes, epoch_});
}

} // namespace p2premote::linux_host
