#include "remote_window.h"
#include "app_settings.h"
#include "app_theme.h"
#include "connection_stage_overlay.h"
#include "event_log.h"
#include "frameless_chrome.h"
#include "settings_dialog.h"
#include "video_surface_adapter.h"

#include <QAbstractButton>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QCursor>
#include <QElapsedTimer>
#include <QEvent>
#include <QFileDialog>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QShortcut>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QStyle>
#include <QTabBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <QWindow>

#include <map>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>

namespace {

bool isSessionClock(const p2premote::PluginOverlayItem& item) {
    return item.id == L"connection-status:clock";
}

QString overlayVisibilityId(const p2premote::PluginOverlayItem& item) {
    // Preserve the previous stopwatch visibility preference after merging it into the overlay plugin.
    return isSessionClock(item) ? QString::fromLatin1(p2premote::retired_stopwatch_plugin)
        : QString::fromStdWString(item.plugin_id);
}

constexpr int kTabStripHeight = 40;
constexpr int kBridgeHeight = 3;
constexpr int kTabTop = 6;
constexpr int kTabWidth = 196;
constexpr int kMinTabWidth = 108;
constexpr int kTabIconSize = 16;
constexpr int kTabIconInset = 16;
constexpr int kTabIconGap = 8;
constexpr int kTabCloseSize = 22;
constexpr int kTabCloseInset = 12;
constexpr int kTabTextGap = 4;
constexpr qreal kTopRadius = 10.0;
constexpr qreal kFootRadius = 8.0;

constexpr auto kRemoteWindowFlags = Qt::Window | Qt::FramelessWindowHint;

QColor tabActiveColor(const ThemePalette& theme) {
    return theme.is_dark ? QColor(theme.surface_alt) : QColor(theme.surface);
}

QColor tabOutlineColor(const ThemePalette& theme) {
    QColor color(theme.border_strong);
    color.setAlpha(165);
    return color;
}

QIcon makeControlCenterIcon(const QColor& color, const QColor& unread) {
    QPixmap pix(16, 16);
    pix.fill(Qt::transparent);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(color, 1.35, Qt::SolidLine, Qt::RoundCap);
    p.setPen(pen);
    p.setBrush(color);
    // Three sleek horizontal slider bars (control center icon)
    p.drawLine(QPointF(2.5, 4.0), QPointF(13.5, 4.0));
    p.drawEllipse(QPointF(6.0, 4.0), 1.8, 1.8);
    p.drawLine(QPointF(2.5, 8.0), QPointF(13.5, 8.0));
    p.drawEllipse(QPointF(10.5, 8.0), 1.8, 1.8);
    p.drawLine(QPointF(2.5, 12.0), QPointF(13.5, 12.0));
    p.drawEllipse(QPointF(5.5, 12.0), 1.8, 1.8);
    if (unread.isValid()) {
        p.setPen(Qt::NoPen);
        p.setBrush(unread);
        p.drawEllipse(QPointF(13.0, 2.5), 2.5, 2.5);
    }
    return QIcon(pix);
}

class RemoteTabStrip final : public QFrame {
public:
    using QFrame::QFrame;

protected:
    void paintEvent(QPaintEvent*) override {
        const auto& theme = AppTheme::current();
        QPainter painter(this);
        painter.fillRect(rect(), QColor(theme.titlebar_bg));
        const int bridge_top = height() - kBridgeHeight;
        if (bridge_top > 0) {
            painter.fillRect(QRect(0, bridge_top, width(), kBridgeHeight), tabActiveColor(theme));
            painter.setPen(QPen(tabOutlineColor(theme), 1.0));
            painter.drawLine(QPointF(0.0, bridge_top + 0.5), QPointF(static_cast<qreal>(width()), bridge_top + 0.5));
        }
    }
};

class TabCloseButton final : public QAbstractButton {
public:
    explicit TabCloseButton(QWidget* parent) : QAbstractButton(parent) {
        setAttribute(Qt::WA_Hover, true);
        setFixedSize(kTabCloseSize, kTabCloseSize);
        setFocusPolicy(Qt::NoFocus);
        setToolTip(QStringLiteral("关闭标签页"));
        setAccessibleName(toolTip());
    }

    void setTabActive(bool active) {
        if (tab_active_ == active) return;
        tab_active_ = active;
        update();
    }

protected:
    bool event(QEvent* event) override {
        switch (event->type()) {
        case QEvent::Enter:
        case QEvent::HoverEnter:
            hovered_ = true;
            update();
            break;
        case QEvent::Leave:
        case QEvent::HoverLeave:
            hovered_ = false;
            update();
            break;
        default:
            break;
        }
        return QAbstractButton::event(event);
    }

    void paintEvent(QPaintEvent*) override {
        const auto& theme = AppTheme::current();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const bool hot = hovered_ || underMouse();
        if (hot || isDown()) {
            painter.setPen(Qt::NoPen);
            if (isDown()) {
                painter.setBrush(theme.is_dark ? QColor(255, 255, 255, 38) : QColor(0, 0, 0, 28));
            } else {
                painter.setBrush(theme.is_dark ? QColor(255, 255, 255, 24) : QColor(0, 0, 0, 18));
            }
            painter.drawEllipse(QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5));
        }
        const QColor stroke(hot || tab_active_ ? theme.text : theme.text_secondary);
        painter.setPen(QPen(stroke, 1.5, Qt::SolidLine, Qt::RoundCap));
        const auto center = QRectF(rect()).center();
        painter.drawLine(center + QPointF(-3.5, -3.5), center + QPointF(3.5, 3.5));
        painter.drawLine(center + QPointF(-3.5, 3.5), center + QPointF(3.5, -3.5));
    }

private:
    bool tab_active_{};
    bool hovered_{};
};

class ViewerTabBar final : public QTabBar {
public:
    explicit ViewerTabBar(QWidget* parent = nullptr) : QTabBar(parent) {
        setAttribute(Qt::WA_Hover, true);
        setMouseTracking(true);
        setFixedHeight(kTabStripHeight);
        for (auto* button : findChildren<QToolButton*>(Qt::FindDirectChildrenOnly)) {
            connect(button, &QToolButton::clicked, this, [this] { layoutCloseButtons(); });
        }
        connect(this, &QTabBar::currentChanged, this, [this](int) {
            layoutCloseButtons();
            update();
        });
        connect(this, &QTabBar::tabMoved, this, [this](int from, int to) {
            if (from >= 0 && to >= 0 && from < static_cast<int>(close_buttons_.size())
                && to < static_cast<int>(close_buttons_.size()) && from != to) {
                auto* btn = close_buttons_[static_cast<size_t>(from)];
                close_buttons_.erase(close_buttons_.begin() + from);
                close_buttons_.insert(close_buttons_.begin() + to, btn);
            }
            layoutCloseButtons();
            update();
        });
    }

protected:
    void tabInserted(int index) override {
        QTabBar::tabInserted(index);
        auto* close = new TabCloseButton(this);
        close->show();
        connect(close, &QAbstractButton::clicked, this, [this, close] {
            for (int i = 0; i < static_cast<int>(close_buttons_.size()); ++i) {
                if (close_buttons_[static_cast<size_t>(i)] == close) {
                    emit tabCloseRequested(i);
                    return;
                }
            }
        });
        const auto pos = std::clamp(index, 0, static_cast<int>(close_buttons_.size()));
        close_buttons_.insert(close_buttons_.begin() + pos, close);
        layoutCloseButtons();
    }

    void tabRemoved(int index) override {
        QTabBar::tabRemoved(index);
        if (index >= 0 && index < static_cast<int>(close_buttons_.size())) {
            auto* btn = close_buttons_[static_cast<size_t>(index)];
            close_buttons_.erase(close_buttons_.begin() + index);
            btn->hide();
            btn->deleteLater();
        }
        hovered_tab_ = -1;
        layoutCloseButtons();
    }

    void tabLayoutChange() override {
        QTabBar::tabLayoutChange();
        layoutCloseButtons();
    }

    void resizeEvent(QResizeEvent* event) override {
        QTabBar::resizeEvent(event);
        layoutCloseButtons();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        QTabBar::mouseMoveEvent(event);
        const int next = tabAt(event->pos());
        if (next != hovered_tab_) {
            hovered_tab_ = next;
            update();
        }
        layoutCloseButtons();
    }

    void leaveEvent(QEvent* event) override {
        QTabBar::leaveEvent(event);
        if (hovered_tab_ != -1) {
            hovered_tab_ = -1;
            update();
        }
    }

    QSize tabSizeHint(int) const override { return {kTabWidth, kTabStripHeight}; }
    QSize minimumTabSizeHint(int) const override { return {kMinTabWidth, kTabStripHeight}; }

    void paintEvent(QPaintEvent*) override {
        const auto& theme = AppTheme::current();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);

        painter.setClipRect(tabViewport());
        const qreal base_y = static_cast<qreal>(height() - kBridgeHeight) + 0.5;
        const int current = currentIndex();
        const QColor active_bg = tabActiveColor(theme);
        const QColor outline_color = tabOutlineColor(theme);
        const QColor divider_color(theme.border_strong);
        QFont font = this->font();
        font.setPixelSize(theme.font_size);
        font.setWeight(QFont::Normal);
        painter.setFont(font);
        const QFontMetrics metrics(font);

        auto paintTabContent = [&](int i, const QRectF& r, bool selected) {
            constexpr int body_height = kTabStripHeight - kBridgeHeight - kTabTop;
            int text_left = qRound(r.left()) + kTabIconInset;
            const QIcon icon = tabIcon(i);
            if (!icon.isNull()) {
                icon.paint(&painter, QRect(text_left, kTabTop + (body_height - kTabIconSize) / 2,
                    kTabIconSize, kTabIconSize));
                text_left += kTabIconSize + kTabIconGap;
            }

            const int text_width = qRound(r.right()) - kTabCloseInset - kTabCloseSize - kTabTextGap - text_left;
            if (text_width > 0) {
                painter.setPen(QColor(selected || i == hovered_tab_ ? theme.text : theme.text_secondary));
                painter.drawText(QRect(text_left, kTabTop, text_width, body_height),
                    Qt::AlignVCenter | Qt::AlignLeft, metrics.elidedText(tabText(i), Qt::ElideRight, text_width));
            }
        };

        for (int i = 0; i < count(); ++i) {
            if (i == current) continue;
            const QRectF r = tabRect(i);
            if (!r.isValid()) continue;

            if (i == hovered_tab_) {
                const QRectF hover(r.left() + 2.0, kTabTop + 1.0,
                    r.width() - 4.0, base_y - kTabTop - 3.0);
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(theme.is_dark ? theme.surface_hover : theme.surface_pressed));
                painter.drawRoundedRect(hover, 8.0, 8.0);
            }

            const int next = i + (layoutDirection() == Qt::RightToLeft ? -1 : 1);
            if (i != hovered_tab_ && next >= 0 && next < count() && next != current && next != hovered_tab_) {
                painter.setPen(QPen(divider_color, 1.0, Qt::SolidLine, Qt::RoundCap));
                const qreal x = r.right() - 0.5;
                const qreal center = (base_y + kTabTop) / 2.0;
                painter.drawLine(QPointF(x, center - 7.0), QPointF(x, center + 7.0));
            }

            paintTabContent(i, r, false);
        }

        // 2. Paint active tab last so its concave bottom curves sit cleanly above neighbors & bridge
        if (current >= 0 && current < count()) {
            const QRectF r = tabRect(current);
            if (r.isValid()) {
                const qreal left = r.left() + 0.5;
                const qreal right = r.right() - 0.5;
                const qreal top = static_cast<qreal>(kTabTop) + 0.5;
                const qreal tr = kTopRadius;
                const qreal fr = kFootRadius;

                // Chrome-style tab silhouette with outward concave quarter-circle bottom flares
                QPainterPath outline;
                outline.moveTo(left, base_y);
                // Left concave flare: tangent horizontally at (left, base_y), vertically at (left + fr, base_y - fr)
                outline.arcTo(QRectF(left - fr, base_y - 2.0 * fr, 2.0 * fr, 2.0 * fr), 270.0, 90.0);
                outline.lineTo(left + fr, top + tr);
                // Top-left convex corner
                outline.arcTo(QRectF(left + fr, top, 2.0 * tr, 2.0 * tr), 180.0, -90.0);
                outline.lineTo(right - fr - tr, top);
                // Top-right convex corner
                outline.arcTo(QRectF(right - fr - 2.0 * tr, top, 2.0 * tr, 2.0 * tr), 90.0, -90.0);
                outline.lineTo(right - fr, base_y - fr);
                // Right concave flare: tangent vertically at (right - fr, base_y - fr), horizontally at (right, base_y)
                outline.arcTo(QRectF(right - fr, base_y - 2.0 * fr, 2.0 * fr, 2.0 * fr), 180.0, 90.0);

                QPainterPath fill = outline;
                fill.lineTo(right, static_cast<qreal>(height()));
                fill.lineTo(left, static_cast<qreal>(height()));
                fill.closeSubpath();

                painter.setPen(Qt::NoPen);
                painter.setBrush(active_bg);
                painter.drawPath(fill);

                // Crisp rim along the curve that merges seamlessly into the bridge's top hairline
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(outline_color, 1.0));
                painter.drawPath(outline);

                paintTabContent(current, r, true);
            }
        }
    }

private:
    QRect tabViewport() const {
        QRect viewport = rect();
        for (const auto* button : findChildren<QToolButton*>(Qt::FindDirectChildrenOnly)) {
            if (!button->isVisibleTo(this)) continue;
            const auto bounds = button->geometry();
            if (bounds.center().x() < rect().center().x()) {
                viewport.setLeft(std::max(viewport.left(), bounds.right() + 1));
            } else {
                viewport.setRight(std::min(viewport.right(), bounds.left() - 1));
            }
        }
        return viewport;
    }

    void layoutCloseButtons() {
        const int current = currentIndex();
        const int body_h = height() - kBridgeHeight - kTabTop;
        const QRect viewport = tabViewport();
        for (int i = 0; i < static_cast<int>(close_buttons_.size()); ++i) {
            auto* btn = close_buttons_[static_cast<size_t>(i)];
            const QRect r = tabRect(i);
            const QRect bounds(r.x() + r.width() - kTabCloseInset - btn->width(),
                kTabTop + (body_h - btn->height()) / 2, btn->width(), btn->height());
            if (r.width() < kMinTabWidth || !viewport.contains(bounds)) {
                btn->hide();
                continue;
            }
            btn->move(bounds.topLeft());
            btn->setTabActive(i == current);
            btn->show();
            btn->raise();
        }
    }

    int hovered_tab_{-1};
    std::vector<TabCloseButton*> close_buttons_;
};

QIcon sessionStatusIcon(const QColor& color) {
    QIcon icon;
    for (const int scale : {1, 2}) {
        QPixmap pix(kTabIconSize * scale, kTabIconSize * scale);
        pix.setDevicePixelRatio(scale);
        pix.fill(Qt::transparent);
        {
            QPainter painter(&pix);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setPen(Qt::NoPen);
            painter.setBrush(color);
            painter.drawRoundedRect(QRectF(0.5, 0.5, 15, 15), 4, 4);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(QColor("#11151d"), 1.1, Qt::SolidLine, Qt::RoundCap));
            painter.drawRoundedRect(QRectF(3.6, 4.2, 8.8, 6.2), 1.0, 1.0);
            painter.drawLine(QPointF(8, 10.4), QPointF(8, 12.5));
            painter.drawLine(QPointF(6, 12.5), QPointF(10, 12.5));
        }
        icon.addPixmap(pix);
    }
    return icon;
}

void addMenuSection(QMenu& menu, const QString& name) {
    if (!menu.isEmpty()) menu.addSeparator();
    menu.addAction(name)->setEnabled(false);
}

void setMenuOpen(QPushButton& button, bool open) {
    button.setProperty("menuOpen", open);
    button.style()->unpolish(&button);
    button.style()->polish(&button);
    button.update();
}

} // namespace

class RemoteSessionTab final : public QWidget {
public:
    RemoteSessionTab(DeviceSession* session, std::function<void()> on_fullscreen,
        std::function<void()> on_changed, QWidget* parent)
        : QWidget(parent), connection_(session), on_changed_(std::move(on_changed)),
          surface_(session->surface()), driver_(session->driver()) {
        connect(session, &DeviceSession::fullscreenRequested, this, std::move(on_fullscreen));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        auto* container = session->attachDesktop(this);
        layout->addWidget(container);
        container->show();
        video_ = surface_->widget();
        video_->installEventFilter(this);
        if (video_) {
            stage_overlay_ = new ConnectionStageOverlay(this);
            stage_overlay_->setGeometry(video_->geometry());
            stage_overlay_->raise();
            connect(stage_overlay_, &ConnectionStageOverlay::reconnectRequested, this, [this] {
                if (!active() && handle()) start();
            });
            surface_->setFirstFrameCallback([this] {
                first_frame_received_ = true;
                updateStageOverlay();
            });
        }
        if (!driver_->handle()) {
            status_text_ = session->error();
            raw_status_text_ = status_text_;
            state_ = P2P_STOPPED;
            updateStageOverlay();
            return;
        }
        const auto& defaults = AppSettings::instance().data();
        bitrate_mode_ = defaults.default_bitrate_mode;
        custom_bitrate_mbps_ = defaults.custom_bitrate_mbps;
        frame_rate_ = defaults.default_fps;
        speaker_enabled_ = defaults.speaker_enabled;
        speaker_volume_ = static_cast<float>(defaults.speaker_volume) / 100.0f;
        mic_fallback_ = defaults.mic_fallback;
        connect(&overlay_timer_, &QTimer::timeout, this, [this] {
            updateConnectionOverlays(false);
        });
        toast_timer_.setSingleShot(true);
        connect(&toast_timer_, &QTimer::timeout, this, &RemoteSessionTab::advanceToast);
        connect(driver_, &StreamDriver::noticeReceived, this,
            [this](int level, bool toast, const QString&, const QString& text, const QString&) {
                if (toast && playing() && isVisible() && !window()->isMinimized()) {
                    showToast(static_cast<EventLevel>(level), text);
                }
            });
        connect(&AppSettings::instance(), &AppSettings::changed, this, [this](const AppSettingsData&) {
            updateConnectionOverlays();
            if (stage_overlay_) stage_overlay_->refreshTheme();
        });
        connect(&AppSettings::instance(), &AppSettings::pluginConfigChanged, this, [this](const QString& id) {
            bool changed = overlay_configs_.erase(id) != 0;
            if (id == QStringLiteral("connection-status")) {
                changed |= overlay_configs_.erase(QString::fromLatin1(p2premote::retired_stopwatch_plugin)) != 0;
            }
            if (changed) updateConnectionOverlays();
        });

        connect(driver_, &StreamDriver::changed, this, [this](const p2p_stream_snapshot_v2& snap) {
            onSnapshot(snap);
        });
        updateStageOverlay();
    }

    ~RemoteSessionTab() override {
        video_->removeEventFilter(this);
        disconnect(driver_, nullptr, this, nullptr);
        connection_->detachDesktop();
    }

    DeviceSession* connection() const { return connection_; }
    const QString& name() const { return connection_->name; }
    p2p_stream* handle() const { return driver_->handle(); }
    StreamDriver* driver() const { return driver_; }
    bool active() const { return state_ != P2P_IDLE && state_ != P2P_STOPPED; }
    bool playing() const { return state_ == P2P_STREAMING; }
    bool waitingForVideo() const { return playing() && !width_; }
    bool hasPluginMenu() const { return has_plugin_menu_; }
    bool canExport() const { return !active() && seconds_ > 0; }
    int customBitrateMbps() const { return custom_bitrate_mbps_; }
    VideoBitrateMode appliedBitrateMode() const { return applied_bitrate_mode_; }
    int relayState() const { return p2p_stream_relay_state(handle()); }
    void toggleRelay() { if (auto* stream = handle()) driver_->update(p2p_stream_toggle_relay(stream)); }
    p2p_stream_media_state_v1 mediaState() {
        p2p_stream_media_state_v1 state{};
        if (auto* stream = handle()) p2p_stream_read_media(stream, &state);
        if (state.applied_bitrate_bps == bitrateLimit()) applied_bitrate_mode_ = bitrate_mode_;
        return state;
    }
    bool speakerEnabled() const { return speaker_enabled_; }
    bool micEnabled() const { return mic_enabled_; }
    float speakerVolume() const { return speaker_volume_; }
    bool micFallback() const { return mic_fallback_; }
    const QString& statusText() const { return status_text_; }

    bool refreshOverlayItems() {
        using namespace p2premote;
        if (!handle()) return false;
        const auto count = p2p_stream_read_overlays(handle());
        const auto revision = p2p_stream_overlay_revision(handle());
        if (revision == overlay_revision_) return false;
        overlay_revision_ = revision;
        overlay_dirty_ = true;
        overlay_items_.clear();
        for (std::size_t i = 0; i < count; ++i) {
            p2p_overlay_item_v1 item{};
            if (p2p_stream_overlay_item(handle(), i, &item) == P2P_OK) {
                overlay_items_.push_back({item.id, item.plugin_id, item.title, item.text,
                    static_cast<OverlayAnchor>(item.anchor), item.priority, item.font_size, item.bg_rgb, item.text_rgb,
                    item.opacity, item.monospace != 0, item.visible != 0, item.default_visible != 0});
            }
        }
        return true;
    }

    const auto& overlayItems() const { return overlay_items_; }

    QString tabTitle() const {
        if (playing() && width_ && height_) {
            return QStringLiteral("%1 · 屏幕1").arg(name());
        }
        return name();
    }

    QIcon tabIcon() const {
        static const auto connected = sessionStatusIcon(QColor(0x22, 0xc5, 0x5e));
        static const auto connecting = sessionStatusIcon(QColor(0xf5, 0x9e, 0x0b));
        static const auto stopped = sessionStatusIcon(QColor(0x94, 0xa3, 0xb8));
        if (playing()) return connected;
        return active() ? connecting : stopped;
    }

    void start() {
        if (driver_ && driver_->handle()) {
            if (!playing()) {
                clearToast();
                width_ = 0;
                height_ = 0;
                first_frame_received_ = false;
            }
            syncVideo();
            connection_->start();
            pushMediaSettings();
            pushAudioOptions();
        }
    }

    void stop() {
        if (driver_ && driver_->handle()) {
            connection_->stop();
        }
    }

    void setBitrate(VideoBitrateMode mode, int custom_mbps = 0) {
        mediaState();
        bitrate_mode_ = mode;
        if (mode == VideoBitrateMode::custom) custom_bitrate_mbps_ = std::clamp(custom_mbps, 2, 30);
        pushMediaSettings();
    }

    void setFrameRate(int fps) {
        frame_rate_ = fps;
        pushMediaSettings();
    }

    void setColor(p2p_video_color color) {
        color_ = color;
        pushMediaSettings();
    }

    void setSpeakerEnabled(bool enabled) {
        speaker_enabled_ = enabled;
        pushAudioOptions();
    }

    void setMicEnabled(bool enabled) {
        mic_enabled_ = enabled;
        pushAudioOptions();
    }

    void setSpeakerVolume(float volume) {
        speaker_volume_ = std::clamp(volume, 0.0f, 1.0f);
        pushAudioOptions();
    }

    void setMicFallback(bool enabled) {
        mic_fallback_ = enabled;
        pushAudioOptions();
    }

    void setTabFocused(bool focused) {
        if (tab_focused_ == focused) return;
        tab_focused_ = focused;
        pushAudioOptions();
    }

    void pushAudioOptions() {
        if (!driver_ || !driver_->handle()) return;
        const p2p_audio_options_v1 opt{
            (speaker_enabled_ && tab_focused_) ? 1 : 0,
            (mic_enabled_ && tab_focused_) ? 1 : 0,
            speaker_volume_,
            mic_fallback_ ? 1 : 0
        };
        p2p_stream_set_audio(driver_->handle(), &opt);
    }

    void syncVideo() {
        if (!video_) return;
        if (driver_) driver_->resize(video_->isVisible() && !window()->isMinimized());
        updateConnectionOverlays();
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        syncStageOverlayGeometry();
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == video_ && (event->type() == QEvent::Resize || event->type() == QEvent::Show
            || event->type() == QEvent::Hide || event->type() == QEvent::DevicePixelRatioChange)) {
            syncStageOverlayGeometry();
            syncVideo();
        }
        return QWidget::eventFilter(watched, event);
    }

private:
    void syncStageOverlayGeometry() {
        if (!stage_overlay_ || !video_) return;
        const QRect bounds = video_->geometry();
        if (stage_overlay_->geometry() != bounds) {
            stage_overlay_->setGeometry(bounds);
        }
    }

    void updateStageOverlay() {
        if (!stage_overlay_) return;
        syncStageOverlayGeometry();
        const bool has_video = (playing() && width_ > 0 && height_ > 0) || (active() && first_frame_received_);
        stage_overlay_->setSessionState(state_, has_video, raw_status_text_, handle() != nullptr);
    }

    void updateConnectionOverlays(bool force = true) {
        if (!video_ || !playing() || !video_->isVisible() || window()->isMinimized()) {
            overlay_timer_.stop();
            if (surface_) surface_->hideOverlays();
            return;
        }
        const bool diagnostics = AppSettings::instance().data().show_diagnostics;
        if (diagnostics) {
            if (!overlay_timer_.isActive()) overlay_timer_.start(100);
            refreshOverlayItems();
        } else {
            overlay_timer_.stop();
        }
        if (!force && !overlay_dirty_) return;
        auto items = diagnostics ? overlay_items_ : std::vector<p2premote::PluginOverlayItem>{};
        for (auto& item : items) {
            const auto visibility_id = overlayVisibilityId(item);
            const auto [it, added] = overlay_configs_.try_emplace(visibility_id);
            if (added) {
                it->second = {AppSettings::loadPluginConfig(QString::fromStdWString(item.plugin_id)),
                    AppSettings::overlayVisibility(visibility_id)};
            }
            const auto& [settings, enabled] = it->second;
            item.visible = item.visible && enabled.value_or(item.default_visible);
            const auto prefix = isSessionClock(item) ? QStringLiteral("clock_") : QString{};
            if (const auto anchor = p2premote::ParseOverlayAnchor(settings.value(prefix + QStringLiteral("anchor")).toString().toStdString())) {
                item.anchor = *anchor;
            }
            item.font_size = std::clamp(settings.value(prefix + QStringLiteral("font_size")).toInt(item.font_size), 9, 20);
            item.opacity = static_cast<std::uint8_t>(std::clamp(settings.value(prefix + QStringLiteral("opacity")).toInt(item.opacity), 0, 255));
        }
        if (toast_age_.isValid()) items.insert(items.begin(), toast_item_);
        surface_->renderOverlays(width_, height_, std::move(items));
        overlay_dirty_ = false;
    }

    void showToast(EventLevel level, const QString& text) {
        if (text.trimmed().isEmpty()) return;
        const bool repeated = toast_age_.isValid() && toast_age_.elapsed() <= 1500 && toast_level_ == level && toast_text_ == text;
        toast_count_ = repeated ? toast_count_ + 1 : 1;
        toast_text_ = text;
        toast_level_ = level;
        toast_item_.id = L"p2premote:session-toast";
        toast_item_.text = (toast_count_ > 1 ? QStringLiteral("%1  ×%2").arg(text).arg(toast_count_) : text).toStdWString();
        toast_item_.anchor = p2premote::OverlayAnchor::bottom_center;
        toast_item_.priority = 0;
        toast_item_.font_size = 14;
        toast_item_.bg_rgb = 0x20242c;
        toast_item_.text_rgb = 0xf7f9fc;
        toast_item_.toast_accent = level == EventLevel::error ? 0xe5534b : level == EventLevel::warning ? 0xe5ad55 : 0x8ab4ff;
        toast_fade_in_ = !repeated;
        toast_age_.start();
        advanceToast();
    }

    void advanceToast() {
        constexpr int fade_in = 150;
        constexpr int fade_out = 200;
        constexpr int opacity = 238;
        const auto age = toast_age_.elapsed();
        const int duration = toast_level_ == EventLevel::info ? 2500 : toast_level_ == EventLevel::warning ? 3000 : 3500;
        if (age >= duration) {
            toast_age_.invalidate();
        } else if (toast_fade_in_ && age < fade_in) {
            toast_item_.opacity = static_cast<std::uint8_t>(std::max<qint64>(1, opacity * age / fade_in));
            toast_timer_.start(16);
        } else if (age < duration - fade_out) {
            toast_item_.opacity = opacity;
            toast_timer_.start(static_cast<int>(duration - fade_out - age));
        } else {
            toast_item_.opacity = static_cast<std::uint8_t>(opacity * (duration - age) / fade_out);
            toast_timer_.start(16);
        }
        if (stage_overlay_ && state_ == P2P_STOPPED) {
            stage_overlay_->setDisconnectToastOpacity(toast_age_.isValid() ? toast_item_.opacity : 0);
        } else {
            updateConnectionOverlays();
        }
    }

    void clearToast() {
        toast_timer_.stop();
        toast_age_.invalidate();
        if (stage_overlay_) stage_overlay_->setDisconnectToastOpacity(0);
    }

    std::uint32_t bitrateLimit() const {
        return static_cast<std::uint32_t>(videoBitrateMbps(bitrate_mode_, custom_bitrate_mbps_)) * 1'000'000;
    }

    void pushMediaSettings() {
        if (auto* stream = handle()) driver_->update(p2p_stream_set_media_v2(stream, bitrateLimit(), frame_rate_, color_,
            bitrate_mode_ == VideoBitrateMode::automatic));
    }

    void onSnapshot(const p2p_stream_snapshot_v2& snapshot) {
        const bool interrupted = (playing() || state_ == P2P_RECONNECTING) && snapshot.state == P2P_STOPPED
            && !connection_->stopping();
        if (state_ != snapshot.state && (snapshot.state == P2P_STOPPED || snapshot.state == P2P_RECONNECTING)) clearToast();
        state_ = snapshot.state;
        if (!active() || state_ == P2P_RECONNECTING) first_frame_received_ = false;
        seconds_ = snapshot.seconds;
        width_ = snapshot.width;
        height_ = snapshot.height;
        has_plugin_menu_ = snapshot.has_plugin_menu != 0;

        raw_status_text_ = snapshot.status ? QString::fromUtf8(snapshot.status) : QString{};
        status_text_ = raw_status_text_;
        if (snapshot.input_ready && !waitingForVideo()) status_text_ += QStringLiteral("  ·  移入画面接管键鼠，F12 释放");
        updateStageOverlay();
        updateConnectionOverlays();
        if (interrupted && isVisible() && !window()->isMinimized()) {
            showToast(EventLevel::error, QStringLiteral("远程连接已中断"));
        }
        if (on_changed_) on_changed_();
    }

    DeviceSession* connection_;
    std::function<void()> on_changed_;
    VideoSurfaceAdapter* surface_;
    QWidget* video_{};
    ConnectionStageOverlay* stage_overlay_{};
    bool first_frame_received_{};
    StreamDriver* driver_;
    int state_{P2P_IDLE};
    double seconds_{};
    uint32_t width_{}, height_{};
    bool has_plugin_menu_{};
    VideoBitrateMode bitrate_mode_{VideoBitrateMode::automatic};
    VideoBitrateMode applied_bitrate_mode_{VideoBitrateMode::automatic};
    int custom_bitrate_mbps_{14};
    int frame_rate_{60};
    p2p_video_color color_{P2P_COLOR_STANDARD};
    bool speaker_enabled_{true};
    bool mic_enabled_{false};
    float speaker_volume_{1.0f};
    bool mic_fallback_{true};
    bool tab_focused_{true};
    QString raw_status_text_{QStringLiteral("正在连接设备…")};
    QString status_text_{QStringLiteral("正在连接设备…")};
    QTimer overlay_timer_, toast_timer_;
    QElapsedTimer toast_age_;
    p2premote::PluginOverlayItem toast_item_;
    EventLevel toast_level_{EventLevel::info};
    QString toast_text_;
    int toast_count_{};
    bool toast_fade_in_{};
    std::uint64_t overlay_revision_{};
    bool overlay_dirty_{};
    std::vector<p2premote::PluginOverlayItem> overlay_items_;
    std::map<QString, std::pair<QJsonObject, std::optional<bool>>> overlay_configs_;
};

RemoteWindow::RemoteWindow()
    : QWidget(nullptr, kRemoteWindowFlags) {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("remoteWindow"));
    setWindowTitle(QStringLiteral("P2P Remote"));
    setMinimumSize(820, 480);
    resize(1160, 720);

    layout_ = new QVBoxLayout(this);
    layout_->setContentsMargins(0, 0, 0, 0);
    layout_->setSpacing(0);

    topbar_ = new QFrame(this);
    topbar_->setObjectName(QStringLiteral("remoteTopbar"));
    auto* chrome = new QVBoxLayout(topbar_);
    chrome->setContentsMargins(0, 0, 0, 0);
    chrome->setSpacing(0);

    tab_strip_ = new RemoteTabStrip(topbar_);
    tab_strip_->setObjectName(QStringLiteral("remoteTabStrip"));
    tab_strip_->setFixedHeight(kTabStripHeight);
    tab_strip_->installEventFilter(this);
    auto* tab_row = new QHBoxLayout(tab_strip_);
    tab_row->setContentsMargins(6, 0, 0, 0);
    tab_row->setSpacing(0);

    tabs_ = new ViewerTabBar(tab_strip_);
    tabs_->setObjectName(QStringLiteral("remoteTabs"));
    tabs_->setAccessibleName(QStringLiteral("远程会话"));
    tabs_->setMovable(true);
    tabs_->setDrawBase(false);
    tabs_->setExpanding(false);
    tabs_->setUsesScrollButtons(true);
    tabs_->setIconSize(QSize(kTabIconSize, kTabIconSize));
    tabs_->setElideMode(Qt::ElideRight);
    tab_row->addWidget(tabs_, 0, Qt::AlignBottom);

    auto* right_controls = new QHBoxLayout;
    right_controls->setContentsMargins(4, 0, 0, kBridgeHeight);
    right_controls->setSpacing(0);

    add_tab_ = new QPushButton(QStringLiteral("+"), tab_strip_);
    add_tab_->setObjectName(QStringLiteral("barAddBtn"));
    add_tab_->setFocusPolicy(Qt::NoFocus);
    add_tab_->setToolTip(QStringLiteral("连接其他设备"));
    add_tab_->setAccessibleName(QStringLiteral("连接其他设备"));
    right_controls->addWidget(add_tab_, 0, Qt::AlignVCenter);
    right_controls->addStretch(1);

    control_center_ = new QPushButton(QStringLiteral("控制中心 ▾"), tab_strip_);
    control_center_->setObjectName(QStringLiteral("controlCenterBtn"));
    control_center_->setFocusPolicy(Qt::NoFocus);
    control_center_->setIconSize(QSize(14, 14));
    control_center_->setToolTip(QStringLiteral("画面、声音、输入、工具与会话控制"));
    right_controls->addWidget(control_center_, 0, Qt::AlignVCenter);
    right_controls->addSpacing(8);

    exit_fullscreen_ = new QPushButton(QStringLiteral("退出全屏"), tab_strip_);
    exit_fullscreen_->setObjectName(QStringLiteral("controlCenterBtn"));
    exit_fullscreen_->setFocusPolicy(Qt::NoFocus);
    exit_fullscreen_->setToolTip(QStringLiteral("F11"));
    exit_fullscreen_->hide();
    right_controls->addWidget(exit_fullscreen_, 0, Qt::AlignVCenter);
    right_controls->addSpacing(6);

    caption_divider_ = new QFrame(tab_strip_);
    caption_divider_->setObjectName(QStringLiteral("titleSeparator"));
    right_controls->addWidget(caption_divider_, 0, Qt::AlignVCenter);
    right_controls->addSpacing(6);

    win_min_ = new WindowCaptionButton(CaptionButtonKind::Minimize, tab_strip_);
    right_controls->addWidget(win_min_);

    win_max_ = new WindowCaptionButton(CaptionButtonKind::Maximize, tab_strip_);
    right_controls->addWidget(win_max_);

    win_close_ = new WindowCaptionButton(CaptionButtonKind::Close, tab_strip_);
    right_controls->addWidget(win_close_);

    tab_row->addLayout(right_controls, 1);
    chrome->addWidget(tab_strip_);

    layout_->addWidget(topbar_);

    stack_ = new QStackedWidget(this);
    layout_->addWidget(stack_, 1);

    statusbar_ = new QFrame(this);
    statusbar_->setObjectName(QStringLiteral("remoteStatusbar"));
    auto* bottom = new QHBoxLayout(statusbar_);
    bottom->setContentsMargins(12, 4, 12, 4);
    bottom->setSpacing(12);
    status_text_ = new QLabel(statusbar_);
    status_text_->setObjectName(QStringLiteral("remoteStatusText"));
    status_text_->setTextFormat(Qt::PlainText);
    status_text_->setWordWrap(true);
    bottom->addWidget(status_text_, 1);
    layout_->addWidget(statusbar_);

    const auto update_center_icon = [this] {
        const auto& theme = AppTheme::current();
        const auto unread = EventLog::instance().unreadErrors();
        control_center_->setIcon(makeControlCenterIcon(QColor(theme.text), unread ? QColor(theme.danger) : QColor{}));
    };
    update_center_icon();
    connect(&EventLog::instance(), &EventLog::unreadErrorsChanged, this, update_center_icon);
    connect(&AppSettings::instance(), &AppSettings::changed, this, [this, update_center_icon](const AppSettingsData&) {
        update_center_icon();
        if (tab_strip_) tab_strip_->update();
        if (tabs_) tabs_->update();
    });
    connect(tabs_, &QTabBar::currentChanged, this, &RemoteWindow::onTabChanged);
    connect(tabs_, &QTabBar::tabCloseRequested, this, &RemoteWindow::closeTab);
    connect(tabs_, &QTabBar::tabMoved, this, &RemoteWindow::onTabMoved);
    connect(add_tab_, &QPushButton::clicked, this, &RemoteWindow::addTabRequested);
    connect(control_center_, &QPushButton::clicked, this, &RemoteWindow::showControlCenterMenu);
    connect(exit_fullscreen_, &QPushButton::clicked, this, &RemoteWindow::toggleFullscreen);
    connect(win_min_, &QAbstractButton::clicked, this, [this] { minimizeFramelessWindow(this); });
    connect(win_max_, &QAbstractButton::clicked, this, [this] {
        toggleFramelessMaximize(this);
    });
    connect(win_close_, &QAbstractButton::clicked, this, &QWidget::close);

    auto* shortcut = new QShortcut(QKeySequence(Qt::Key_F11), this);
    shortcut->setAutoRepeat(false);
    connect(shortcut, &QShortcut::activated, this, &RemoteWindow::toggleFullscreen);
    hover_.setInterval(60);
    connect(&hover_, &QTimer::timeout, this, &RemoteWindow::positionFullscreenToolbar);
}

RemoteWindow::~RemoteWindow() = default;

void RemoteWindow::showSession(DeviceSession* connection) {
    auto* tab = sessionAt(findSession(connection));
    if (!tab) {
        tab = new RemoteSessionTab(connection, [this] { toggleFullscreen(); },
            [this] { refreshChrome(); }, stack_);
        sessions_.push_back(tab);
        stack_->addWidget(tab);
        const int idx = tabs_->addTab(tab->tabIcon(), tab->tabTitle());
        tabs_->setTabToolTip(idx, connection->name);
        tabs_->setCurrentIndex(idx);
    } else {
        tabs_->setCurrentIndex(findSession(connection));
    }
    show();
    raise();
    activateWindow();
    if (!tab->active()) tab->start();
}

void RemoteWindow::closeCloudTabs() {
    for (int i = static_cast<int>(sessions_.size()) - 1; i >= 0; --i) {
        if (sessions_[i]->connection()->account_bound) closeTab(i);
    }
}

void RemoteWindow::closeEvent(QCloseEvent* event) {
    QWidget::closeEvent(event);
    if (!event->isAccepted()) return;
    const QSignalBlocker block(tabs_);
    while (!sessions_.empty()) {
        auto* tab = sessions_.back();
        sessions_.pop_back();
        tabs_->removeTab(tabs_->count() - 1);
        delete tab;
    }
    emit closing();
}

void RemoteWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    applyWin32FramelessChrome(this, true, FramelessBorder::Hidden);
    syncWindowControls();
}

void RemoteWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        syncWindowControls();
        if (auto* session = currentSession()) session->syncVideo();
    }
}

bool RemoteWindow::eventFilter(QObject* watched, QEvent* event) {
    if (watched == tab_strip_ && !fullscreen_mode_) {
        if (event->type() == QEvent::MouseButtonPress) {
            const auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() == Qt::LeftButton && !tab_strip_->childAt(me->position().toPoint()) && windowHandle()) {
                if (windowHandle()->startSystemMove()) return true;
            }
        } else if (event->type() == QEvent::MouseButtonDblClick) {
            const auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() == Qt::LeftButton && !tab_strip_->childAt(me->position().toPoint())) {
                toggleFramelessMaximize(this);
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

bool RemoteWindow::nativeEvent(const QByteArray& type, void* message, qintptr* result) {
    if (handleWin32FramelessChrome(this, message, result, FramelessBorder::Hidden)) return true;
    return QWidget::nativeEvent(type, message, result);
}

void RemoteWindow::syncWindowControls() {
    const bool show_controls = !fullscreen_mode_;
    if (caption_divider_) caption_divider_->setVisible(show_controls);
    if (exit_fullscreen_) exit_fullscreen_->setVisible(fullscreen_mode_);
    if (win_min_) win_min_->setVisible(show_controls);
    if (win_max_) {
        win_max_->setVisible(show_controls);
        win_max_->setMaximized(isMaximized());
    }
    if (win_close_) win_close_->setVisible(show_controls);
}

void RemoteWindow::openSettings() {
    if (!settings_dialog_) {
        settings_dialog_ = new SettingsDialog(this);
        settings_dialog_->setAttribute(Qt::WA_DeleteOnClose);
    }
    settings_dialog_->show();
    settings_dialog_->raise();
    settings_dialog_->activateWindow();
}

RemoteSessionTab* RemoteWindow::currentSession() const {
    return sessionAt(tabs_->currentIndex());
}

RemoteSessionTab* RemoteWindow::sessionAt(int index) const {
    if (index < 0 || index >= static_cast<int>(sessions_.size())) return nullptr;
    return sessions_[static_cast<size_t>(index)];
}

int RemoteWindow::findSession(const DeviceSession* connection) const {
    for (int i = 0; i < static_cast<int>(sessions_.size()); ++i) {
        const auto* session = sessions_[static_cast<size_t>(i)];
        if (session->connection() == connection) return i;
    }
    return -1;
}

void RemoteWindow::onTabChanged(int index) {
    for (int i = 0; i < static_cast<int>(sessions_.size()); ++i) {
        sessions_[static_cast<size_t>(i)]->setTabFocused(i == index);
    }
    if (auto* session = sessionAt(index)) {
        stack_->setCurrentWidget(session);
        session->syncVideo();
    }
    refreshChrome();
}

void RemoteWindow::onTabMoved(int from, int to) {
    if (from < 0 || to < 0 || from >= static_cast<int>(sessions_.size())
        || to >= static_cast<int>(sessions_.size()) || from == to) {
        return;
    }
    auto* moved = sessions_[static_cast<size_t>(from)];
    sessions_.erase(sessions_.begin() + from);
    sessions_.insert(sessions_.begin() + to, moved);
    onTabChanged(tabs_->currentIndex());
}

void RemoteWindow::closeTab(int index) {
    auto* session = sessionAt(index);
    if (!session) return;
    sessions_.erase(sessions_.begin() + index);
    tabs_->removeTab(index);
    stack_->removeWidget(session);
    delete session;
    if (sessions_.empty()) {
        close();
        return;
    }
    if (auto* next = currentSession()) {
        stack_->setCurrentWidget(next);
        next->syncVideo();
    }
    refreshChrome();
}

void RemoteWindow::refreshChrome() {
    for (int i = 0; i < static_cast<int>(sessions_.size()); ++i) {
        const auto* session = sessions_[static_cast<size_t>(i)];
        const auto title = session->tabTitle();
        if (tabs_->tabText(i) != title) tabs_->setTabText(i, title);
        const auto icon = session->tabIcon();
        if (tabs_->tabIcon(i).cacheKey() != icon.cacheKey()) tabs_->setTabIcon(i, icon);
    }

    auto* current = currentSession();
    plugin_menu_.read(current && current->hasPluginMenu() ? current->handle() : nullptr);
    if (!current) {
        setWindowTitle(QStringLiteral("P2P Remote"));
        control_center_->setEnabled(false);
        statusbar_->hide();
        return;
    }

    setWindowTitle(QStringLiteral("%1 · P2P Remote").arg(current->name()));
    control_center_->setEnabled(true);

    const bool mic_live = current->playing() && current->micEnabled();
    const auto center_label = mic_live ? QStringLiteral("控制中心 · 麦开 ▾") : QStringLiteral("控制中心 ▾");
    if (control_center_->text() != center_label) control_center_->setText(center_label);
    if (control_center_->property("micLive").toBool() != mic_live) {
        control_center_->setProperty("micLive", mic_live);
        control_center_->style()->unpolish(control_center_);
        control_center_->style()->polish(control_center_);
    }

    const bool need_statusbar = current->waitingForVideo() || (!fullscreen_mode_ && !current->playing());
    if (need_statusbar && status_text_->text() != current->statusText()) status_text_->setText(current->statusText());
    statusbar_->setVisible(need_statusbar);
}

PluginMenuLayout::Invoke RemoteWindow::pluginMenuInvoker(RemoteSessionTab* session) {
    return [this, target = QPointer<RemoteSessionTab>(session)](uint32_t id) {
        if (target && currentSession() == target && target->handle()) {
            target->driver()->update(p2p_stream_invoke_menu(target->handle(), id));
        }
    };
}

void RemoteWindow::toggleFullscreen() {
    fullscreen_mode_ = !fullscreen_mode_;
    if (fullscreen_mode_) {
        was_maximized_ = isMaximized();
        layout_->removeWidget(topbar_);
        topbar_->setParent(this, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        topbar_->setAttribute(Qt::WA_ShowWithoutActivating);
        syncWindowControls();
        statusbar_->hide();
        showFullScreen();
        hover_.start();
        positionFullscreenToolbar();
    } else {
        hover_.stop();
        topbar_->hide();
        topbar_->setParent(this, Qt::Widget);
        layout_->insertWidget(0, topbar_);
        syncWindowControls();
        topbar_->show();
        if (was_maximized_) showMaximized();
        else showNormal();
        applyWin32FramelessChrome(this, true, FramelessBorder::Hidden);
        refreshChrome();
    }
    if (auto* session = currentSession()) session->syncVideo();
}

void RemoteWindow::positionFullscreenToolbar() {
    bool associated_popup{};
    for (auto* widget = QApplication::activePopupWidget(); widget; widget = widget->parentWidget()) {
        if (widget == topbar_) {
            associated_popup = true;
            break;
        }
    }
    if (!isActiveWindow() && !topbar_->isActiveWindow() && !associated_popup) {
        topbar_->hide();
        return;
    }
    const auto top = mapToGlobal(QPoint(0, 0));
    const auto point = QCursor::pos();
    const auto inside_top = QRect(top, QSize(width(), 8)).contains(point);
    const auto inside_bar = topbar_->isVisible() && topbar_->frameGeometry().contains(point);
    const auto* session = currentSession();
    const bool playing = session && session->playing();
    if (!playing || inside_top || inside_bar || associated_popup) {
        const auto bar_width = std::min(width(), 1080);
        topbar_->setGeometry(top.x() + (width() - bar_width) / 2, top.y(),
            bar_width, topbar_->sizeHint().height());
        topbar_->show();
    } else {
        topbar_->hide();
    }
}

void RemoteWindow::popupToolbarMenu(QPushButton* button, QMenu* menu, bool align_right) {
    const auto name = QStringLiteral("remoteMenu");
    menu->setObjectName(name);
    for (auto* submenu : menu->findChildren<QMenu*>()) submenu->setObjectName(name);
    setMenuOpen(*button, true);
    connect(menu, &QMenu::aboutToHide, menu, [menu, anchor = QPointer<QPushButton>(button)] {
        if (anchor) setMenuOpen(*anchor, false);
        menu->deleteLater();
    });
    const int x = align_right ? (button->width() - menu->sizeHint().width()) : 0;
    menu->popup(button->mapToGlobal(QPoint(x, button->height() + 4)));
}

void RemoteWindow::showControlCenterMenu() {
    auto* session = currentSession();
    if (!session) return;
    if (session->handle()) plugin_menu_.read(session->handle());
    else plugin_menu_.read(nullptr);

    auto* menu = new QMenu(control_center_);
    const auto invoke = pluginMenuInvoker(session);
    const bool has_handle = session->handle() != nullptr;

    // Quick fullscreen toggle at top
    auto* fs = menu->addAction(fullscreen_mode_ ? QStringLiteral("退出全屏 (F11)") : QStringLiteral("全屏显示 (F11)"));
    connect(fs, &QAction::triggered, this, &RemoteWindow::toggleFullscreen);

    menu->addSeparator();

    // 1. 画面设置
    auto* display_sub = menu->addMenu(QStringLiteral("画质"));
    display_sub->setEnabled(has_handle);
    if (has_handle) populateDisplayMenu(*display_sub, session);

    // 2. 声音设置
    const bool mic_live = has_handle && session->playing() && session->micEnabled();
    const auto audio_title = mic_live ? QStringLiteral("声音设置（麦开）")
        : (!session->speakerEnabled() ? QStringLiteral("声音设置（静音）") : QStringLiteral("声音设置"));
    auto* audio_sub = menu->addMenu(audio_title);
    audio_sub->setEnabled(has_handle);
    if (has_handle) populateAudioMenu(*audio_sub, session);

    // 3. 输入与快捷键 (plugins in "input" slot)
    if (plugin_menu_.hasItems(QStringLiteral("input"))) {
        auto* input_sub = menu->addMenu(QStringLiteral("输入与快捷键"));
        plugin_menu_.append(*input_sub, QStringLiteral("input"), invoke);
    }

    if (plugin_menu_.hasItems(QStringLiteral("tools"))) {
        auto* tools_sub = menu->addMenu(QStringLiteral("远程工具"));
        plugin_menu_.append(*tools_sub, QStringLiteral("tools"), invoke);
    }

    // 5. Custom plugin top-level menus or direct plugin commands
    const auto extra_buttons = plugin_menu_.toolbar();
    if (!extra_buttons.empty()) {
        menu->addSeparator();
        for (const auto& spec : extra_buttons) {
            if (spec.command) {
                auto* act = menu->addAction(spec.label);
                if (spec.checked >= 0) {
                    act->setCheckable(true);
                    act->setChecked(spec.checked > 0);
                }
                connect(act, &QAction::triggered, this, [invoke, id = spec.command] { invoke(id); });
            } else {
                auto* sub = menu->addMenu(spec.label);
                plugin_menu_.append(*sub, spec.menu, invoke);
            }
        }
    }

    // 6. 会话管理 & 本机设置
    menu->addSeparator();
    auto* session_sub = menu->addMenu(QStringLiteral("会话管理"));
    populateActionsMenu(*session_sub, session);

    auto* open_settings = menu->addAction(QStringLiteral("软件设置…"));
    connect(open_settings, &QAction::triggered, this, &RemoteWindow::openSettings);

    auto* close_tab = menu->addAction(QStringLiteral("关闭当前标签页"));
    connect(close_tab, &QAction::triggered, this, [this] {
        closeTab(tabs_->currentIndex());
    });

    popupToolbarMenu(control_center_, menu, true);
}

void RemoteWindow::populateDisplayMenu(QMenu& menu, RemoteSessionTab* session) {
    const auto invoke = pluginMenuInvoker(session);

    std::vector<std::pair<VideoBitrateMode, QAction*>> bitrates;
    const auto guarded = QPointer<RemoteSessionTab>(session);
    for (const auto mode : video_bitrate_modes) {
        QAction* action{};
        if (mode != VideoBitrateMode::custom) {
            action = menu.addAction(videoBitrateLabel(mode));
            connect(action, &QAction::triggered, &menu, [guarded, mode] {
                if (guarded) guarded->setBitrate(mode);
            });
        } else {
            auto* custom = menu.addMenu(videoBitrateLabel(mode));
            action = custom->menuAction();
            auto* slider_action = new QWidgetAction(custom);
            auto* row = new QWidget(custom);
            auto* layout = new QHBoxLayout(row);
            auto* slider = new QSlider(Qt::Horizontal, row);
            slider->setAccessibleName(QStringLiteral("自定义码率上限"));
            slider->setRange(2, 30);
            slider->setMinimumWidth(152);
            slider->setValue(session->customBitrateMbps());
            slider->setTracking(false);
            auto* value = new QLabel(row);
            const auto render_value = [value](int mbps) { value->setText(QStringLiteral("%1 Mbps").arg(mbps)); };
            render_value(slider->value());
            connect(slider, &QSlider::sliderMoved, value, render_value);
            connect(slider, &QSlider::valueChanged, value, render_value);
            const auto apply = [guarded, slider] {
                if (guarded) guarded->setBitrate(VideoBitrateMode::custom, slider->value());
            };
            connect(slider, &QSlider::valueChanged, custom, apply);
            layout->addWidget(slider);
            layout->addWidget(value);
            slider_action->setDefaultWidget(row);
            custom->addAction(slider_action);
            connect(custom->addAction(QStringLiteral("应用自定义码率")), &QAction::triggered, custom, apply);
        }
        action->setCheckable(true);
        bitrates.emplace_back(mode, action);
    }

    menu.addSeparator();
    std::array<QAction*, 2> frame_rates{};
    const std::array fps_values{30, 60};
    for (std::size_t i = 0; i < fps_values.size(); ++i) {
        const auto fps = fps_values[i];
        auto* action = frame_rates[i] = menu.addAction(QStringLiteral("%1 帧").arg(fps));
        action->setCheckable(true);
        connect(action, &QAction::triggered, &menu, [guarded, fps] {
            if (guarded) guarded->setFrameRate(fps);
        });
    }

    menu.addSeparator();
    std::array<QAction*, 3> colors{
        menu.addAction(QStringLiteral("常规色彩")), menu.addAction(QStringLiteral("真彩")),
        menu.addAction(QStringLiteral("HDR"))
    };
    for (std::size_t i = 0; i < colors.size(); ++i) {
        colors[i]->setCheckable(true);
        connect(colors[i], &QAction::triggered, &menu, [guarded, i] {
            if (guarded) guarded->setColor(static_cast<p2p_video_color>(P2P_COLOR_STANDARD + i));
        });
    }

    auto* relay = menu.addAction(QStringLiteral("启动中转"));
    connect(relay, &QAction::triggered, &menu, [guarded] { if (guarded) guarded->toggleRelay(); });
    const auto refresh = [guarded, bitrates, frame_rates, colors, relay] {
        const auto state = guarded ? guarded->mediaState() : p2p_stream_media_state_v1{};
        const auto supported = state.colors_at_30_fps | state.colors_at_60_fps;
        const auto current_color = state.applied_color ? 1u << (state.applied_color - 1) : 1u;
        for (const auto& [mode, action] : bitrates) {
            action->setEnabled(supported != 0);
            const bool selected = state.applied_bitrate_bps && guarded && guarded->appliedBitrateMode() == mode;
            action->setChecked(selected);
            if (mode == VideoBitrateMode::automatic) {
                action->setText(selected ? QStringLiteral("自动 · %1 Mbps").arg(state.applied_bitrate_bps / 1'000'000)
                    : videoBitrateLabel(mode));
            }
        }
        frame_rates[0]->setEnabled((state.colors_at_30_fps & current_color) != 0);
        frame_rates[1]->setEnabled((state.colors_at_60_fps & current_color) != 0);
        frame_rates[0]->setChecked(state.applied_fps == 30);
        frame_rates[1]->setChecked(state.applied_fps == 60);
        const auto current_colors = state.applied_fps == 30 ? state.colors_at_30_fps : state.colors_at_60_fps;
        for (std::size_t i = 0; i < colors.size(); ++i) {
            colors[i]->setEnabled(((state.applied_fps ? current_colors : supported) & (1u << i)) != 0);
            colors[i]->setChecked(state.applied_color == P2P_COLOR_STANDARD + i);
        }
        const auto route = guarded ? guarded->relayState() : P2P_RELAY_UNAVAILABLE;
        relay->setVisible(route != P2P_RELAY_UNAVAILABLE);
        relay->setEnabled(route != P2P_RELAY_SWITCHING);
        relay->setText(route == P2P_RELAY_SWITCHING ? QStringLiteral("正在切换…")
            : route == P2P_RELAY_ACTIVE ? QStringLiteral("停止中转") : QStringLiteral("启动中转"));
    };
    refresh();
    auto* refresh_timer = new QTimer(&menu);
    refresh_timer->setInterval(200);
    connect(refresh_timer, &QTimer::timeout, &menu, refresh);
    connect(&menu, &QMenu::aboutToShow, &menu, [refresh, refresh_timer] {
        refresh();
        refresh_timer->start();
    });
    connect(&menu, &QMenu::aboutToHide, refresh_timer, &QTimer::stop);

    menu.addSeparator();
    auto* overlays = menu.addMenu(QStringLiteral("画面浮层"));
    auto* hide = overlays->addAction(QStringLiteral("隐藏全部浮层"));
    hide->setCheckable(true);
    hide->setChecked(!AppSettings::instance().data().show_diagnostics);
    connect(hide, &QAction::toggled, this, [](bool checked) {
        auto& settings = AppSettings::instance();
        auto next = settings.data();
        next.show_diagnostics = !checked;
        settings.save(next);
    });
    session->refreshOverlayItems();
    std::map<QString, const p2premote::PluginOverlayItem*> plugins;
    for (const auto& item : session->overlayItems()) plugins.try_emplace(overlayVisibilityId(item), &item);
    if (!plugins.empty()) overlays->addSeparator();
    for (const auto& [id, item] : plugins) {
        const auto title = isSessionClock(*item) ? QStringLiteral("会话秒表")
            : item->id == L"connection-status:default" ? QStringLiteral("连接状态") : QString::fromStdWString(item->title);
        auto* toggle = overlays->addAction(title);
        toggle->setCheckable(true);
        toggle->setChecked(AppSettings::overlayVisibility(id).value_or(item->default_visible));
        connect(toggle, &QAction::toggled, this, [id](bool checked) {
            AppSettings::setOverlayVisibility(id, checked);
        });
    }
    plugin_menu_.append(*overlays, QStringLiteral("display"), invoke, QStringLiteral("overlays"));
    plugin_menu_.append(menu, QStringLiteral("display"), invoke);
}

void RemoteWindow::populateAudioMenu(QMenu& menu, RemoteSessionTab* session) {
    addMenuSection(menu, QStringLiteral("音频设备"));

    auto* speaker = menu.addAction(QStringLiteral("远端扬声器声音"));
    speaker->setCheckable(true);
    speaker->setChecked(session->speakerEnabled());
    connect(speaker, &QAction::toggled, this, [this, session](bool checked) {
        if (currentSession() == session) {
            session->setSpeakerEnabled(checked);
            refreshChrome();
        }
    });

    auto* mic = menu.addAction(QStringLiteral("本机麦克风（对讲 / 虚拟麦）"));
    mic->setCheckable(true);
    mic->setChecked(session->micEnabled());
    connect(mic, &QAction::toggled, this, [this, session](bool checked) {
        if (currentSession() == session) {
            session->setMicEnabled(checked);
            refreshChrome();
        }
    });

    addMenuSection(menu, QStringLiteral("扬声器音量"));
    auto* vol_group = new QActionGroup(&menu);
    vol_group->setExclusive(true);
    struct VolumePreset { const char* label; float value; };
    const VolumePreset presets[] = {{"100%", 1.0f}, {"75%", 0.75f}, {"50%", 0.5f}, {"25%", 0.25f}};
    for (const auto& preset : presets) {
        auto* action = menu.addAction(QString::fromUtf8(preset.label));
        action->setCheckable(true);
        action->setChecked(std::abs(session->speakerVolume() - preset.value) < 0.05f);
        vol_group->addAction(action);
        connect(action, &QAction::triggered, this, [this, session, val = preset.value] {
            if (currentSession() == session) {
                session->setSpeakerVolume(val);
                if (!session->speakerEnabled()) session->setSpeakerEnabled(true);
                refreshChrome();
            }
        });
    }

    addMenuSection(menu, QStringLiteral("对讲输出"));
    auto* fallback = menu.addAction(QStringLiteral("远端无虚拟声卡时由扬声器播放"));
    fallback->setCheckable(true);
    fallback->setChecked(session->micFallback());
    connect(fallback, &QAction::toggled, this, [this, session](bool checked) {
        if (currentSession() == session) session->setMicFallback(checked);
    });
    plugin_menu_.append(menu, QStringLiteral("audio"), pluginMenuInvoker(session));
}

void RemoteWindow::populateActionsMenu(QMenu& menu, RemoteSessionTab* session) {
    addMenuSection(menu, QStringLiteral("连接"));

    auto* reconnect = menu.addAction(QStringLiteral("重新连接"));
    reconnect->setEnabled(session->handle() && !session->active());
    connect(reconnect, &QAction::triggered, this, [this, session] {
        if (currentSession() == session) session->start();
    });

    auto* disconnect = menu.addAction(QStringLiteral("断开连接"));
    disconnect->setEnabled(session->handle() && session->active());
    connect(disconnect, &QAction::triggered, this, [this, session] {
        if (currentSession() == session) session->stop();
    });

    addMenuSection(menu, QStringLiteral("诊断"));
    const int unread = EventLog::instance().unreadErrors();
    auto* log = menu.addAction(unread ? QStringLiteral("查看运行日志 (%1)…").arg(unread) : QStringLiteral("查看运行日志…"));
    connect(log, &QAction::triggered, this, &showEventLog);
    auto* csv = menu.addAction(QStringLiteral("导出连接诊断 CSV…"));
    csv->setEnabled(session->canExport());
    connect(csv, &QAction::triggered, this, [this, session] {
        if (currentSession() != session || !session->handle()) return;
        const auto file = QFileDialog::getSaveFileName(this, QStringLiteral("导出连接诊断"),
            QStringLiteral("viewer-stream.csv"), QStringLiteral("CSV 文件 (*.csv)"));
        if (!file.isEmpty() && p2p_stream_export_csv(session->handle(), file.toStdWString().c_str()) != P2P_OK) {
            QMessageBox::warning(this, QStringLiteral("无法导出 CSV"), QString::fromUtf8(p2p_last_error_utf8()));
        }
    });

    plugin_menu_.append(menu, QStringLiteral("actions"), pluginMenuInvoker(session));
}
