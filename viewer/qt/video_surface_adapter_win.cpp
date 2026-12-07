#include "video_surface_adapter.h"
#include "../connection_overlay.h"

#include <QAbstractNativeEventFilter>
#include <QApplication>
#include <QMetaObject>
#include <QWidget>
#include <windowsx.h>

#include <algorithm>
#include <utility>

namespace {

class VideoContainer final : public QWidget, public QAbstractNativeEventFilter {
public:
    VideoContainer(std::function<void()> fullscreen, QWidget* parent)
        : QWidget(parent), fullscreen_(std::move(fullscreen)) {
        setObjectName(QStringLiteral("video"));
        setAttribute(Qt::WA_DontCreateNativeAncestors);
        setAttribute(Qt::WA_NativeWindow);
        setFocusPolicy(Qt::NoFocus);
        qApp->installNativeEventFilter(this);
    }

    bool nativeEventFilter(const QByteArray& type, void* message, qintptr* result) override {
        if (type != "windows_generic_MSG") return false;
        const auto& msg = *static_cast<const MSG*>(message);
        if (msg.message != WM_MOUSEWHEEL || !isVisible()
                || QApplication::activePopupWidget() || QApplication::activeModalWidget()) return false;
        const auto canvas = reinterpret_cast<HWND>(internalWinId());
        if (!canvas || GetAncestor(msg.hwnd, GA_ROOT) != GetAncestor(canvas, GA_ROOT)) return false;
        const POINT point{GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
        const auto target = WindowFromPoint(point);
        if (!target || target == msg.hwnd || GetParent(target) != canvas) return false;

        // Win32 can send the wheel to the focused HWND within this window.
        // The native video child maps the pointer into the rendered image.
        const auto forwarded = SendMessageW(target, msg.message, msg.wParam, msg.lParam);
        if (result) *result = forwarded;
        return true;
    }

    static void requestFullscreen(void* context) {
        auto* widget = static_cast<VideoContainer*>(context);
        QMetaObject::invokeMethod(widget, [widget] {
            if (widget->fullscreen_) widget->fullscreen_();
        }, Qt::QueuedConnection);
    }

protected:
    bool nativeEvent(const QByteArray& type, void* message, qintptr* result) override {
        if (type == "windows_generic_MSG") {
            const auto* msg = static_cast<const MSG*>(message);
            if (msg->message == WM_NCHITTEST) {
                const auto* top = window();
                if (top && !top->isMaximized() && !top->isFullScreen()) {
                    const auto root = reinterpret_cast<HWND>(top->winId());
                    RECT rect{};
                    if (root && GetWindowRect(root, &rect)) {
                        const int margin = std::max(4, static_cast<int>(6 * top->devicePixelRatioF()));
                        const int x = GET_X_LPARAM(msg->lParam);
                        const int y = GET_Y_LPARAM(msg->lParam);
                        if (x < rect.left + margin || x >= rect.right - margin
                            || y < rect.top + margin || y >= rect.bottom - margin) {
                            *result = HTTRANSPARENT;
                            return true;
                        }
                    }
                }
            }
        }
        return QWidget::nativeEvent(type, message, result);
    }

private:
    std::function<void()> fullscreen_;
};

class WinVideoSurface final : public VideoSurfaceAdapter {
public:
    WinVideoSurface(std::function<void()> fullscreen, QWidget* parent)
        : widget_(new VideoContainer(std::move(fullscreen), parent)) {}

    QWidget* widget() const override { return widget_; }
    p2p_render_target_v2 target() override {
        return {P2P_RENDER_TARGET_WIN32_WINDOW, static_cast<uintptr_t>(widget_->winId()),
            VideoContainer::requestFullscreen, widget_};
    }

    // Native presentation publishes its first frame through the stream snapshot.
    void setFirstFrameCallback(std::function<void()>) override {}
    void renderOverlays(unsigned width, unsigned height, std::vector<p2premote::PluginOverlayItem> items) override {
        overlays_.Render(reinterpret_cast<HWND>(widget_->winId()), width, height, items);
    }
    void hideOverlays() override { overlays_.Hide(); }

private:
    QWidget* widget_; // Owned by its Qt parent; the stream is destroyed before that parent.
    p2premote::viewer::OverlayManager overlays_;
};

} // namespace

std::unique_ptr<VideoSurfaceAdapter> createVideoSurfaceAdapter(std::function<void()> fullscreen, QWidget* parent) {
    return std::make_unique<WinVideoSurface>(std::move(fullscreen), parent);
}
