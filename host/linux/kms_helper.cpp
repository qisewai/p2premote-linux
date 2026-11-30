#include "kms_ipc.h"
#include "desktop_target.h"
#include "uinput_injector.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace p2premote::linux_host {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

template<class T, auto Free>
using DrmPtr = std::unique_ptr<T, decltype(Free)>;

using Properties = std::map<std::string, std::uint64_t>;
Properties ReadProperties(int fd, std::uint32_t id, std::uint32_t kind) {
    DrmPtr<drmModeObjectProperties, drmModeFreeObjectProperties> properties(
        drmModeObjectGetProperties(fd, id, kind), drmModeFreeObjectProperties);
    Properties result;
    if (!properties) return result;
    for (std::uint32_t i = 0; i < properties->count_props; ++i) {
        DrmPtr<drmModePropertyRes, drmModeFreeProperty> property(
            drmModeGetProperty(fd, properties->props[i]), drmModeFreeProperty);
        if (property) result.emplace(property->name, properties->prop_values[i]);
    }
    return result;
}

template<class T>
T EglProc(const char* name) {
    const auto proc = reinterpret_cast<T>(eglGetProcAddress(name));
    if (!proc) throw std::runtime_error(name);
    return proc;
}

struct Plane {
    std::uint32_t id{}, framebuffer{};
    int x{}, y{}, width{}, height{}, source_x{}, source_y{};
};
struct Scanout {
    Plane primary{}, cursor{};
    std::uint32_t crtc{};
    bool supported{};
};

struct Display {
    std::string card;
    std::string render;
    std::uint32_t connector{};
};

std::optional<Display> FindDisplay() {
    drmDevicePtr devices[64]{};
    const int count = drmGetDevices2(0, devices, std::size(devices));
    if (count <= 0) return {};
    struct FreeDevices {
        drmDevicePtr* devices;
        int count;
        ~FreeDevices() { drmFreeDevices(devices, count); }
    } cleanup{devices, count};

    std::optional<Display> display;
    for (int i = 0; i < count; ++i) {
        const auto* device = devices[i];
        if (!(device->available_nodes & (1 << DRM_NODE_PRIMARY))) continue;
        const int fd = open(device->nodes[DRM_NODE_PRIMARY], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        DrmPtr<drmModeRes, drmModeFreeResources> resources(drmModeGetResources(fd), drmModeFreeResources);
        if (resources) {
            for (int j = 0; j < resources->count_connectors; ++j) {
                DrmPtr<drmModeConnector, drmModeFreeConnector> connector(
                    drmModeGetConnectorCurrent(fd, resources->connectors[j]), drmModeFreeConnector);
                if (!connector || connector->connection != DRM_MODE_CONNECTED || !connector->count_modes) continue;
                // The common uinput absolute coordinates cover the whole seat.
                // Only a single physical output can be mapped with this backend.
                if (display || !(device->available_nodes & (1 << DRM_NODE_RENDER))) {
                    close(fd);
                    return {};
                }
                display = Display{device->nodes[DRM_NODE_PRIMARY], device->nodes[DRM_NODE_RENDER], connector->connector_id};
            }
        }
        close(fd);
    }
    return display;
}

class KmsCapture {
public:
    bool Open(const Display& display) {
        fd_ = open(display.card.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0 || drmSetClientCap(fd_, DRM_CLIENT_CAP_ATOMIC, 1)) return false;
        connector_id_ = display.connector;
        render_fd_ = open(display.render.c_str(), O_RDWR | O_CLOEXEC);
        if (render_fd_ < 0) return false;
        gbm_ = gbm_create_device(render_fd_);
        if (!gbm_) return false;
        display_ = EglProc<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT")(EGL_PLATFORM_GBM_KHR, gbm_, nullptr);
        if (display_ == EGL_NO_DISPLAY || !eglInitialize(display_, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API)) {
            return false;
        }
        const EGLint requirements[]{EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_DONT_CARE,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig config{};
        EGLint configs{};
        if (!eglChooseConfig(display_, requirements, &config, 1, &configs) || !configs) return false;
        const EGLint attributes[]{EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, attributes);
        if (context_ == EGL_NO_CONTEXT || !eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_)) {
            return false;
        }
        create_image_ = EglProc<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
        destroy_image_ = EglProc<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR");
        bind_image_ = EglProc<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>("glEGLImageTargetTexture2DOES");
        glGenTextures(1, &texture_);
        glGenFramebuffers(1, &target_);
        return true;
    }

    ~KmsCapture() {
        if (context_ != EGL_NO_CONTEXT) {
            glDeleteFramebuffers(1, &target_);
            glDeleteTextures(1, &texture_);
            eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(display_, context_);
        }
        if (display_ != EGL_NO_DISPLAY) eglTerminate(display_);
        if (gbm_) gbm_device_destroy(gbm_);
        if (render_fd_ >= 0) close(render_fd_);
        if (fd_ >= 0) close(fd_);
    }

    Scanout Query() const {
        Scanout scanout;
        DrmPtr<drmModeConnector, drmModeFreeConnector> connector(
            drmModeGetConnectorCurrent(fd_, connector_id_), drmModeFreeConnector);
        if (!connector || connector->connection != DRM_MODE_CONNECTED) return {};
        const auto properties = ReadProperties(fd_, connector_id_, DRM_MODE_OBJECT_CONNECTOR);
        if (const auto content = properties.find("Content Protection"); content != properties.end() && content->second > 0) return {};
        scanout.crtc = static_cast<std::uint32_t>(properties.at("CRTC_ID"));
        if (!scanout.crtc || !ReadProperties(fd_, scanout.crtc, DRM_MODE_OBJECT_CRTC).at("ACTIVE")) return {};
        DrmPtr<drmModeCrtc, drmModeFreeCrtc> crtc(drmModeGetCrtc(fd_, scanout.crtc), drmModeFreeCrtc);
        if (!crtc || !crtc->mode_valid || crtc->width < 64 || crtc->height < 64 ||
            crtc->width > kms::max_width || crtc->height > kms::max_height) return {};

        DrmPtr<drmModePlaneRes, drmModeFreePlaneResources> planes(drmModeGetPlaneResources(fd_), drmModeFreePlaneResources);
        if (!planes) return {};
        for (std::uint32_t i = 0; i < planes->count_planes; ++i) {
            DrmPtr<drmModePlane, drmModeFreePlane> plane(drmModeGetPlane(fd_, planes->planes[i]), drmModeFreePlane);
            if (!plane || plane->crtc_id != scanout.crtc || !plane->fb_id) continue;
            const auto p = ReadProperties(fd_, plane->plane_id, DRM_MODE_OBJECT_PLANE);
            const auto type = p.at("type");
            const int width = p.at("CRTC_W"), height = p.at("CRTC_H");
            if (width <= 0 || height <= 0 ||
                p.at("SRC_W") != (static_cast<std::uint64_t>(width) << 16) ||
                p.at("SRC_H") != (static_cast<std::uint64_t>(height) << 16)) return {};
            if (const auto rotation = p.find("rotation"); rotation != p.end() && rotation->second != DRM_MODE_ROTATE_0) return {};
            Plane v{plane->plane_id, plane->fb_id, static_cast<std::int32_t>(p.at("CRTC_X")),
                static_cast<std::int32_t>(p.at("CRTC_Y")), width, height,
                static_cast<int>(p.at("SRC_X") >> 16), static_cast<int>(p.at("SRC_Y") >> 16)};
            if (type == DRM_PLANE_TYPE_PRIMARY && !scanout.primary.id && !v.x && !v.y &&
                !v.source_x && !v.source_y && v.width == static_cast<int>(crtc->width) && v.height == static_cast<int>(crtc->height)) {
                scanout.primary = v;
            } else if (type == DRM_PLANE_TYPE_CURSOR && !scanout.cursor.id && v.width <= 256 && v.height <= 256) {
                scanout.cursor = v;
            } else {
                return {};
            }
        }
        scanout.supported = scanout.primary.id != 0;
        return scanout;
    }

    bool Read(const Plane& plane, std::vector<std::uint8_t>& pixels, bool cursor) {
        DrmPtr<drmModeFB2, drmModeFreeFB2> fb(drmModeGetFB2(fd_, plane.framebuffer), drmModeFreeFB2);
        if (!fb) return false;
        struct CloseHandles {
            int fd;
            const drmModeFB2& fb;
            ~CloseHandles() {
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto handle = fb.handles[i];
                    if (handle && std::find(fb.handles, fb.handles + i, handle) == fb.handles + i) {
                        drmCloseBufferHandle(fd, handle);
                    }
                }
            }
        } close_handles{fd_, *fb};
        if (!fb->handles[0] || fb->width > kms::max_width || fb->height > kms::max_height || plane.source_x < 0 || plane.source_y < 0 ||
            static_cast<unsigned>(plane.source_x + plane.width) > fb->width ||
            static_cast<unsigned>(plane.source_y + plane.height) > fb->height ||
            (cursor ? fb->pixel_format != DRM_FORMAT_ARGB8888
                    : fb->pixel_format != DRM_FORMAT_XRGB8888 && fb->pixel_format != DRM_FORMAT_ARGB8888)) return false;
        EGLint attributes[48]{EGL_WIDTH, static_cast<EGLint>(fb->width), EGL_HEIGHT, static_cast<EGLint>(fb->height),
            EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(fb->pixel_format)};
        constexpr EGLint keys[][5] = {
            {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
                EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
                EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
                EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
        };
        unsigned used = 6;
        struct CloseFds {
            int fds[4]{-1, -1, -1, -1};
            ~CloseFds() { for (const int fd : fds) if (fd >= 0) close(fd); }
        } dma;
        for (unsigned i = 0; i < 4 && fb->pitches[i]; ++i) {
            if (!fb->handles[i] || drmPrimeHandleToFD(fd_, fb->handles[i], DRM_CLOEXEC, &dma.fds[i])) return false;
            const EGLint values[]{dma.fds[i], static_cast<EGLint>(fb->offsets[i]), static_cast<EGLint>(fb->pitches[i]),
                static_cast<EGLint>(fb->modifier), static_cast<EGLint>(fb->modifier >> 32)};
            const auto count = fb->flags & DRM_MODE_FB_MODIFIERS ? 5 : 3;
            for (int j = 0; j < count; ++j) {
                attributes[used++] = keys[i][j];
                attributes[used++] = values[j];
            }
        }
        attributes[used] = EGL_NONE;
        const auto image = create_image_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);
        if (image == EGL_NO_IMAGE_KHR) return false;
        glBindTexture(GL_TEXTURE_2D, texture_);
        bind_image_(GL_TEXTURE_2D, image);
        glBindFramebuffer(GL_FRAMEBUFFER, target_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture_, 0);
        bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (ok) {
            pixels.resize(std::size_t{static_cast<unsigned>(plane.width)} * plane.height * 4);
            glReadPixels(plane.source_x, plane.source_y, plane.width, plane.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            ok = glGetError() == GL_NO_ERROR;
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        destroy_image_(display_, image);
        return ok;
    }

    bool StillCurrent(const Scanout& scanout) const {
        DrmPtr<drmModePlane, drmModeFreePlane> plane(drmModeGetPlane(fd_, scanout.primary.id), drmModeFreePlane);
        return plane && plane->crtc_id == scanout.crtc && plane->fb_id == scanout.primary.framebuffer;
    }

private:
    int fd_{-1};
    int render_fd_{-1};
    gbm_device* gbm_{};
    EGLContext context_{EGL_NO_CONTEXT};
    std::uint32_t connector_id_{};
    EGLDisplay display_{EGL_NO_DISPLAY};
    PFNEGLCREATEIMAGEKHRPROC create_image_{};
    PFNEGLDESTROYIMAGEKHRPROC destroy_image_{};
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image_{};
    GLuint texture_{}, target_{};
};

void BlendCursor(std::vector<std::uint8_t>& frame, const std::vector<std::uint8_t>& cursor,
    const Plane& plane, int width, int height) {
    for (int y = 0; y < plane.height; ++y) {
        const int screen_y = plane.y + y;
        if (screen_y < 0 || screen_y >= height) continue;
        for (int x = 0; x < plane.width; ++x) {
            const int screen_x = plane.x + x;
            if (screen_x < 0 || screen_x >= width) continue;
            const auto* source = cursor.data() + (y * plane.width + x) * 4;
            const auto alpha = source[3];
            if (!alpha) continue;
            auto* destination = frame.data() + (screen_y * width + screen_x) * 4;
            for (unsigned channel = 0; channel < 3; ++channel) {
                destination[channel] = std::min(255, source[channel] + (destination[channel] * (255 - alpha) + 127) / 255);
            }
        }
    }
}

volatile std::sig_atomic_t stopping{};
void StopHelper(int) { stopping = 1; }

int Run(int frames, int keys, unsigned uid, unsigned fps) {
    const auto original = ActiveUserDesktop();
    if (!original || original->uid != uid || original->server != DisplayServer::wayland) return 3;
    const auto display = FindDisplay();
    KmsCapture capture;
    if (!display || !capture.Open(*display)) {
        std::fputs("[kms] Expected one connected DRM display with a usable EGL render node\n", stderr);
        return 4;
    }
    UinputInjector input;
    if (!input.IsAvailable()) {
        std::fputs("[kms] Could not create the console keyboard and pointer\n", stderr);
        return 4;
    }
    // Give the compositor time to register the new virtual input devices.
    std::this_thread::sleep_for(300ms);
    const timeval send_timeout{0, 500000};
    setsockopt(frames, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    const kms::FrameHeader greeting{kms::FrameKind::ready};
    if (!kms::Write(frames, &greeting, sizeof(greeting))) return 0;
    std::fprintf(stderr, "[kms] Ready on %s (connector %u)\n", display->card.c_str(), display->connector);

    const auto tick = std::chrono::microseconds(1'000'000 / fps);
    std::vector<std::uint8_t> video, previous, cursor_pixels;
    bool unlocked = original->unlocked;
    std::uint64_t epoch = 1;
    std::uint32_t wait_until_different{}, last_fb{}, last_crtc{};
    int last_width{}, last_height{};
    auto login_check = Clock::now();
    auto display_check = login_check + 1s;
    auto allow_wake = login_check;
    bool has_frame{};
    auto invalidate = [&] {
        if (!has_frame) return true;
        input.ReleaseAll();
        has_frame = false;
        previous.clear();
        ++epoch;
        const kms::FrameHeader empty{kms::FrameKind::unavailable};
        return kms::Write(frames, &empty, sizeof(empty));
    };

    while (!stopping) {
        const auto now = Clock::now();
        if (now >= display_check) {
            const auto connected = FindDisplay();
            if (!connected || connected->card != display->card || connected->connector != display->connector) {
                std::fputs("[kms] The single-output console configuration changed\n", stderr);
                break;
            }
            display_check = now + 1s;
        }
        if (now >= login_check) {
            const auto active = ActiveUserDesktop();
            if (!active || !active->SameLogin(*original)) break;
            if (active->unlocked != unlocked) {
                unlocked = active->unlocked;
                if (!invalidate()) break;
                // Wait for a scanout submitted after the lock transition.
                wait_until_different = last_fb;
                std::fprintf(stderr, "[kms] Desktop session is %s\n", unlocked ? "unlocked" : "locked");
            }
            login_check = now + 80ms;
        }

        for (unsigned i = 0; i < 96; ++i) {
            kms::Control control;
            const auto n = recv(keys, &control, sizeof(control), MSG_DONTWAIT | MSG_TRUNC);
            if (n == 0) return 0;
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) break;
                return 0;
            }
            if (n != static_cast<ssize_t>(sizeof(control))) continue;
            switch (control.kind) {
            case kms::ControlKind::reset:
                input.ReleaseAll();
                break;
            case kms::ControlKind::wake:
                if (!has_frame && now >= allow_wake) {
                    input.WakeDisplay();
                    allow_wake = now + 1s;
                }
                break;
            case kms::ControlKind::input:
                if (has_frame && control.epoch == epoch) {
                    if (const auto packet = DecodeInput(control.bytes);
                        packet && packet->kind >= InputKind::move && packet->kind <= InputKind::key_up) {
                        input.Apply(*packet);
                    }
                }
                break;
            }
        }

        Scanout scanout;
        try { scanout = capture.Query(); }
        catch (const std::out_of_range&) {}
        if (!scanout.supported) {
            if (!invalidate()) break;
        } else if (scanout.primary.framebuffer != wait_until_different) {
            const auto width = scanout.primary.width;
            const auto height = scanout.primary.height;
            if (!capture.Read(scanout.primary, video, false)) {
                if (capture.StillCurrent(scanout) && !invalidate()) break;
                std::this_thread::sleep_until(now + tick);
                continue;
            }
            if (!capture.StillCurrent(scanout)) {
                std::this_thread::sleep_until(now + tick);
                continue;
            }
            if ((scanout.crtc != last_crtc || width != last_width || height != last_height) && !invalidate()) break;
            wait_until_different = 0;
            last_crtc = scanout.crtc;
            last_width = width;
            last_height = height;
            if (scanout.cursor.id && capture.Read(scanout.cursor, cursor_pixels, true)) {
                BlendCursor(video, cursor_pixels, scanout.cursor, width, height);
            }
            for (std::size_t i = 0; i < video.size(); i += 4) {
                std::swap(video[i], video[i + 2]);
                video[i + 3] = 255;
            }
            if (video != previous) {
                const auto active = ActiveUserDesktop();
                if (!active || !active->SameLogin(*original)) break;
                if (active->unlocked != unlocked) {
                    // Let the next iteration invalidate the last published generation.
                    login_check = now;
                    continue;
                }
                const kms::FrameHeader frame{kms::FrameKind::image, static_cast<std::uint32_t>(width),
                    static_cast<std::uint32_t>(height), epoch};
                if (!kms::Write(frames, &frame, sizeof(frame)) ||
                    !kms::Write(frames, video.data(), video.size())) break;
                has_frame = true;
                video.swap(previous);
            }
            last_fb = scanout.primary.framebuffer;
        }
        std::this_thread::sleep_until(now + tick);
    }
    return 0;
}

int Parse(const char* argument) {
    const std::string_view text(argument);
    int number{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() ? number : -1;
}

} // namespace
} // namespace p2premote::linux_host

int main(int argc, char** argv) {
    using namespace p2premote::linux_host;
    if (geteuid() != 0) return 2;
    if (argc == 2 && std::string_view(argv[1]) == "--probe") return FindDisplay() ? 0 : 1;
    if (argc != 5) return 2;
    const int frames = Parse(argv[1]), keys = Parse(argv[2]), uid = Parse(argv[3]), fps = Parse(argv[4]);
    if (frames < 3 || keys < 3 || frames == keys || uid < 1 || fps < 5 || fps > 60) return 2;
    std::signal(SIGINT, StopHelper);
    std::signal(SIGTERM, StopHelper);
    try { return Run(frames, keys, static_cast<unsigned>(uid), static_cast<unsigned>(fps)); }
    catch (const std::exception& e) { std::fprintf(stderr, "[kms] %s\n", e.what()); return 1; }
}
