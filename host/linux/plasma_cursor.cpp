#include "plasma_cursor.h"

#include "cursor_packet.h"
#include "pipewire_capture.h"

#include <QPainter>

#include <algorithm>
#include <cstring>

namespace p2premote::linux_host {
namespace {

template<class T>
std::optional<T> ReadMeta(std::span<const std::uint8_t> bytes, std::size_t offset = 0) {
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) return {};
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

// KWin delivers premultiplied RGBA and omits the bitmap on position updates.
std::optional<QImage> ReadBitmap(std::span<const std::uint8_t> bytes) {
    const auto bitmap = ReadMeta<spa_meta_bitmap>(bytes);
    if (!bitmap) return {};
    if (!bitmap->offset || !bitmap->size.width || !bitmap->size.height) return QImage{};
    if (bitmap->format != SPA_VIDEO_FORMAT_RGBA || bitmap->offset < sizeof(*bitmap) ||
        bitmap->offset > bytes.size() || bitmap->size.width > PipeWireCapture::cursor_bitmap_limit ||
        bitmap->size.height > PipeWireCapture::cursor_bitmap_limit) return {};
    const auto width = static_cast<int>(bitmap->size.width);
    const auto height = static_cast<int>(bitmap->size.height);
    if (bitmap->stride < width * 4 ||
        static_cast<std::uint64_t>(bitmap->stride) * (height - 1) + width * 4 > bytes.size() - bitmap->offset) {
        return {};
    }
    QImage image(width, height, QImage::Format_RGBA8888_Premultiplied);
    if (image.isNull()) return {};
    for (int row = 0; row < height; ++row) {
        const auto offset = bitmap->offset + static_cast<std::size_t>(row) * bitmap->stride;
        std::memcpy(image.scanLine(row), bytes.data() + offset, width * 4);
    }
    return image;
}

std::string CursorPacket(const QImage& image, QPoint hotspot) {
    if (image.isNull()) return "C";
    const int limit = cursor_max_dimension;
    const int largest = std::max(image.width(), image.height());
    const auto pixels = (largest > limit ?
        image.scaled(std::max(1, image.width() * limit / largest), std::max(1, image.height() * limit / largest),
            Qt::IgnoreAspectRatio, Qt::SmoothTransformation) : image).convertToFormat(QImage::Format_RGBA8888);
    if (pixels.isNull()) return "CA";
    return EncodeRgbaCursorPacket(pixels.width(), pixels.height(),
        hotspot.x() * pixels.width() / image.width(), hotspot.y() * pixels.height() / image.height(),
        {pixels.constBits(), static_cast<std::size_t>(pixels.sizeInBytes())});
}

} // namespace

void PlasmaCursor::Update(const spa_meta& metadata) {
    if (!metadata.data) return;
    const std::span bytes(static_cast<const std::uint8_t*>(metadata.data), metadata.size);
    const auto cursor = ReadMeta<spa_meta_cursor>(bytes);
    if (!cursor) return;
    const std::lock_guard lock(mutex_);
    if (!cursor->id) {
        if (std::exchange(cursor_.visible, false)) ++cursor_.revision;
        return;
    }
    const QPoint position(cursor->position.x, cursor->position.y);
    bool changed = !cursor_.visible || cursor_.position != position;
    cursor_.visible = true;
    cursor_.position = position;
    if (cursor->bitmap_offset >= sizeof(*cursor) && cursor->bitmap_offset <= bytes.size()) {
        if (auto image = ReadBitmap(bytes.subspan(cursor->bitmap_offset))) {
            const QPoint hotspot(std::clamp(cursor->hotspot.x, 0, std::max(0, image->width() - 1)),
                std::clamp(cursor->hotspot.y, 0, std::max(0, image->height() - 1)));
            auto packet = CursorPacket(*image, hotspot);
            cursor_.shape = std::make_shared<Shape>(Shape{std::move(*image), hotspot, std::move(packet)});
            changed = true;
        }
    }
    if (changed) ++cursor_.revision;
}

PlasmaCursor::Snapshot PlasmaCursor::Read() const {
    const std::lock_guard lock(mutex_);
    return cursor_;
}

std::string_view PlasmaCursor::Snapshot::Packet() const noexcept {
    if (!visible) return "C";
    return shape && !shape->packet.empty() ? std::string_view(shape->packet) : "CA";
}

VideoFrameView PlasmaCursor::Snapshot::Composite(VideoFrameView frame) const {
    if (!visible || !shape || shape->pixels.isNull()) return frame;
    const auto x = static_cast<std::int64_t>(position.x()) - shape->hotspot.x();
    const auto y = static_cast<std::int64_t>(position.y()) - shape->hotspot.y();
    if (x >= frame.width || y >= frame.height || x + shape->pixels.width() <= 0 ||
        y + shape->pixels.height() <= 0) return frame;
    const QImage view(frame.plane0, frame.width, frame.height, frame.stride0, QImage::Format_RGB32);
    const auto image = std::make_shared<QImage>(view.copy());
    if (image->isNull()) return frame;
    {
        QPainter painter(image.get());
        painter.drawImage(QPoint(static_cast<int>(x), static_cast<int>(y)), shape->pixels);
    }
    frame.format = VideoPixelFormat::bgrx32;
    frame.plane0 = image->constBits();
    frame.stride0 = static_cast<int>(image->bytesPerLine());
    frame.storage = image;
    return frame;
}

} // namespace p2premote::linux_host
