#pragma once

#include "desktop_session.h"

#include <QImage>
#include <mutex>

struct spa_meta;

namespace p2premote::linux_host {

class PlasmaCursor {
public:
    struct Shape {
        QImage pixels;
        QPoint hotspot;
        std::string packet;
    };

    struct Snapshot {
        std::shared_ptr<const Shape> shape;
        QPoint position;
        std::uint64_t revision{};
        bool visible{};

        std::string_view Packet() const noexcept;
        VideoFrameView Composite(VideoFrameView frame) const;
    };

    void Update(const spa_meta& metadata);
    Snapshot Read() const;

private:
    mutable std::mutex mutex_;
    Snapshot cursor_;
};

} // namespace p2premote::linux_host
