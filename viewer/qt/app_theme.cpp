#include "app_theme.h"

#include <QApplication>
#include <QEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QProxyStyle>
#include <QStyleFactory>
#include <QStyleOption>

namespace {

ThemePalette g_current_palette;

class AppProxyStyle final : public QProxyStyle {
public:
    explicit AppProxyStyle(QStyle* base) : QProxyStyle(base) {}

    void drawPrimitive(PrimitiveElement element, const QStyleOption* option,
        QPainter* painter, const QWidget* widget) const override {
        const auto& theme = g_current_palette;
        if (element == PE_IndicatorCheckBox && option && painter) {
            painter->save();
            painter->setRenderHint(QPainter::Antialiasing, true);

            const QRectF r = QRectF(option->rect).adjusted(0.5, 0.5, -0.5, -0.5);
            const bool enabled = (option->state & State_Enabled) != 0;
            const bool hovered = enabled && ((option->state & State_MouseOver) != 0);
            const bool checked = (option->state & State_On) != 0;
            const bool partial = (option->state & State_NoChange) != 0;

            QColor bg(theme.input_bg);
            QColor border(hovered ? theme.accent : theme.border_strong);
            if (!enabled) {
                bg = QColor(theme.surface_alt);
                border = QColor(theme.border);
            } else if (checked || partial) {
                bg = QColor(hovered ? theme.accent_hover : theme.accent);
                border = bg;
            }

            painter->setPen(QPen(border, 1.2));
            painter->setBrush(bg);
            painter->drawRoundedRect(r, 4.0, 4.0);

            if (checked) {
                QPen tick(enabled ? QColor(theme.accent_text) : QColor(theme.text_muted),
                    2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
                painter->setPen(tick);
                painter->setBrush(Qt::NoBrush);
                QPainterPath path;
                path.moveTo(r.left() + r.width() * 0.24, r.top() + r.height() * 0.52);
                path.lineTo(r.left() + r.width() * 0.43, r.top() + r.height() * 0.72);
                path.lineTo(r.left() + r.width() * 0.77, r.top() + r.height() * 0.30);
                painter->drawPath(path);
            } else if (partial) {
                QPen dash(enabled ? QColor(theme.accent_text) : QColor(theme.text_muted),
                    2.0, Qt::SolidLine, Qt::RoundCap);
                painter->setPen(dash);
                painter->drawLine(QPointF(r.left() + r.width() * 0.26, r.center().y()),
                    QPointF(r.right() - r.width() * 0.26, r.center().y()));
            }
            painter->restore();
            return;
        }
        if (element == PE_IndicatorMenuCheckMark && option && painter) {
            painter->save();
            painter->setRenderHint(QPainter::Antialiasing, true);
            const QRectF r = option->rect;
            const QColor color((option->state & State_Enabled) ? theme.accent : theme.text_muted);
            painter->setPen(QPen(color, 1.9, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath path;
            path.moveTo(r.center().x() - 4.2, r.center().y() + 0.2);
            path.lineTo(r.center().x() - 1.2, r.center().y() + 3.2);
            path.lineTo(r.center().x() + 4.5, r.center().y() - 3.2);
            painter->drawPath(path);
            painter->restore();
            return;
        }
        if ((element == PE_IndicatorArrowDown || element == PE_IndicatorArrowRight) && option && painter) {
            painter->save();
            painter->setRenderHint(QPainter::Antialiasing, true);
            const QPointF c = QRectF(option->rect).center();
            const QColor color((option->state & State_Enabled) ? theme.text_secondary : theme.text_muted);
            painter->setPen(QPen(color, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath path;
            if (element == PE_IndicatorArrowDown) {
                path.moveTo(c.x() - 3.5, c.y() - 1.5);
                path.lineTo(c.x(), c.y() + 2.0);
                path.lineTo(c.x() + 3.5, c.y() - 1.5);
            } else {
                path.moveTo(c.x() - 1.5, c.y() - 3.5);
                path.lineTo(c.x() + 2.0, c.y());
                path.lineTo(c.x() - 1.5, c.y() + 3.5);
            }
            painter->drawPath(path);
            painter->restore();
            return;
        }
        if (element == PE_FrameFocusRect && option && painter) {
            // Suppress legacy dotted focus rectangles on checkboxes/buttons/lists.
            if (widget && (widget->inherits("QCheckBox") || widget->inherits("QAbstractButton")
                    || widget->inherits("QAbstractItemView"))) {
                return;
            }
        }
        QProxyStyle::drawPrimitive(element, option, painter, widget);
    }

    int pixelMetric(PixelMetric metric, const QStyleOption* option, const QWidget* widget) const override {
        if (metric == PM_IndicatorWidth || metric == PM_IndicatorHeight) return 17;
        return QProxyStyle::pixelMetric(metric, option, widget);
    }
};

struct AccentTokens {
    const char* main;
    const char* hover;
    const char* pressed;
    const char* soft_dark;
    const char* soft_light;
};

AccentTokens accentFor(const QString& name) {
    if (name == QStringLiteral("emerald")) {
        return {"#10b981", "#059669", "#047857", "#11362c", "#d1fae5"};
    }
    if (name == QStringLiteral("violet")) {
        return {"#8b5cf6", "#7c3aed", "#6d28d9", "#281e45", "#ede9fe"};
    }
    if (name == QStringLiteral("amber")) {
        return {"#f59e0b", "#d97706", "#b45309", "#3b2a10", "#fef3c7"};
    }
    return {"#3b82f6", "#2563eb", "#1d4ed8", "#1c2e4a", "#dbeafe"};
}

} // namespace

ToggleSwitch::ToggleSwitch(QWidget* parent) : QAbstractButton(parent) {
    setCheckable(true);
    setAttribute(Qt::WA_Hover);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::PointingHandCursor);
    setFixedSize(48, 26);
}

bool ToggleSwitch::event(QEvent* event) {
    if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave) update();
    return QAbstractButton::event(event);
}

void ToggleSwitch::paintEvent(QPaintEvent*) {
    const auto& theme = AppTheme::current();
    const QRectF track(1.0, 1.0, 46.0, 24.0);
    const bool hovered = isEnabled() && underMouse();
    QColor color = theme.is_dark ? QColor(255, 255, 255, hovered ? 64 : 42)
        : QColor(0, 0, 0, hovered ? 64 : 44);
    if (isEnabled() && isChecked()) color = QColor(hovered ? theme.accent_hover : theme.accent);
    if (!isEnabled()) color = QColor(theme.surface_alt);

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(hasFocus() ? QPen(QColor(theme.accent)) : QPen(Qt::NoPen));
    painter.setBrush(color);
    painter.drawRoundedRect(track, 12.0, 12.0);
    painter.setPen(Qt::NoPen);
    painter.setBrush(isEnabled() ? QColor(Qt::white) : QColor(theme.text_muted));
    painter.drawEllipse(QRectF(isChecked() ? track.right() - 21.0 : track.left() + 3.0,
        track.top() + 3.0, 18.0, 18.0));
}

ThemePalette AppTheme::paletteFor(const AppSettingsData& settings) {
    ThemePalette p;
    p.font_size = settings.font_size;
    const auto acc = accentFor(settings.accent);
    p.accent = QString::fromLatin1(acc.main);
    p.accent_hover = QString::fromLatin1(acc.hover);
    p.accent_pressed = QString::fromLatin1(acc.pressed);
    p.accent_text = QStringLiteral("#ffffff");

    if (settings.theme == QStringLiteral("light")) {
        p.is_dark = false;
        p.bg = QStringLiteral("#f3f6fa");
        p.surface = QStringLiteral("#ffffff");
        p.surface_alt = QStringLiteral("#f8fafc");
        p.surface_hover = QStringLiteral("#eef3f9");
        p.surface_pressed = QStringLiteral("#e2ebf5");
        p.titlebar_bg = QStringLiteral("#eaf0f6");
        p.border = QStringLiteral("#d6e0eb");
        p.border_strong = QStringLiteral("#b6c6d8");
        p.text = QStringLiteral("#132236");
        p.text_secondary = QStringLiteral("#41556d");
        p.text_muted = QStringLiteral("#64788f");
        p.accent_soft = QString::fromLatin1(acc.soft_light);
        p.danger = QStringLiteral("#dc2626");
        p.danger_hover = QStringLiteral("#b91c1c");
        p.danger_surface = QStringLiteral("#fee2e2");
        p.input_bg = QStringLiteral("#ffffff");
        p.scroll_thumb = QStringLiteral("#c5d2e0");
        p.scroll_hover = QStringLiteral("#9eb3c9");
    } else if (settings.theme == QStringLiteral("midnight")) {
        p.is_dark = true;
        p.bg = QStringLiteral("#0b1120");
        p.surface = QStringLiteral("#111a2e");
        p.surface_alt = QStringLiteral("#16223b");
        p.surface_hover = QStringLiteral("#1e2d4d");
        p.surface_pressed = QStringLiteral("#131d33");
        p.titlebar_bg = QStringLiteral("#0e1628");
        p.border = QStringLiteral("#1f3050");
        p.border_strong = QStringLiteral("#334c78");
        p.text = QStringLiteral("#e8eef8");
        p.text_secondary = QStringLiteral("#a8bad6");
        p.text_muted = QStringLiteral("#7389ab");
        p.accent_soft = QString::fromLatin1(acc.soft_dark);
        p.danger = QStringLiteral("#ef4444");
        p.danger_hover = QStringLiteral("#dc2626");
        p.danger_surface = QStringLiteral("#3b1a24");
        p.input_bg = QStringLiteral("#0d1526");
        p.scroll_thumb = QStringLiteral("#2a3f66");
        p.scroll_hover = QStringLiteral("#3e5b8f");
    } else {
        // Default: Deep Slate Dark
        p.is_dark = true;
        p.bg = QStringLiteral("#11151d");
        p.surface = QStringLiteral("#181e29");
        p.surface_alt = QStringLiteral("#1e2634");
        p.surface_hover = QStringLiteral("#263042");
        p.surface_pressed = QStringLiteral("#151a24");
        p.titlebar_bg = QStringLiteral("#141923");
        p.border = QStringLiteral("#273142");
        p.border_strong = QStringLiteral("#3b4a63");
        p.text = QStringLiteral("#e6edf6");
        p.text_secondary = QStringLiteral("#a6b4c8");
        p.text_muted = QStringLiteral("#7888a0");
        p.accent_soft = QString::fromLatin1(acc.soft_dark);
        p.danger = QStringLiteral("#ef4444");
        p.danger_hover = QStringLiteral("#dc2626");
        p.danger_surface = QStringLiteral("#3b1d26");
        p.input_bg = QStringLiteral("#121721");
        p.scroll_thumb = QStringLiteral("#313d52");
        p.scroll_hover = QStringLiteral("#465773");
    }
    return p;
}

const ThemePalette& AppTheme::current() {
    return g_current_palette;
}

QString AppTheme::buildStyleSheet(const ThemePalette& p) {
    QString qss = QStringLiteral(R"(
* {
    font-family: "Segoe UI", "Microsoft YaHei UI", sans-serif;
    font-size: %FONT%px;
}
QWidget {
    color: %TEXT%;
    background: transparent;
}
QDialog, QWidget#accountWindow, QWidget#remoteWindow, QWidget#settingsDialog, QDialog#pluginDialog {
    background: %BG%;
}
QFrame#framelessShell {
    background: %BG%;
    border: 1px solid %BORDER%;
}
QFrame#titleBar {
    background: %TITLEBAR%;
    border-bottom: 1px solid %BORDER%;
}
QFrame#remoteTopbar, QFrame#remoteTabStrip {
    background: %TITLEBAR%;
    border: 0;
}
QFrame#remoteToolbar {
    background: %SURFACE%;
    border-bottom: 1px solid %BORDER%;
}
QLabel#titleLabel {
    color: %TEXT%;
    font-weight: 600;
    font-size: %FONT_SM%px;
}
QLabel#titleBadge {
    background: %ACCENT%;
    color: %ACCENT_TEXT%;
    border-radius: 4px;
    padding: 1px 6px;
    font-size: 11px;
    font-weight: 700;
}
QPushButton#titleBtn, QPushButton#titleCloseBtn, QPushButton#titleToolBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 5px;
    padding: 4px 10px;
    min-height: 22px;
    font-size: %FONT_SM%px;
}
QPushButton#titleBtn {
    min-width: 34px;
    padding: 4px 0px;
    font-size: 13px;
}
QPushButton#titleCloseBtn {
    min-width: 36px;
    padding: 4px 0px;
    font-size: 13px;
}
QPushButton#titleBtn:hover, QPushButton#titleToolBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#titleToolBtn[menuOpen="true"] {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QFrame#accountPopup {
    background: %SURFACE%;
    border: 1px solid %BORDER_STRONG%;
    border-radius: 10px;
}
QPushButton#titleCloseBtn:hover {
    background: %DANGER%;
    color: #ffffff;
}
QStackedWidget, QScrollArea, QScrollArea > QWidget > QWidget {
    background: transparent;
    border: 0;
}
QLabel#heading {
    color: %TEXT%;
    font-size: %FONT_XL%px;
    font-weight: 600;
}
QLabel#sectionTitle {
    color: %TEXT%;
    font-size: %FONT_LG%px;
    font-weight: 600;
}
QLabel#muted, QLabel#status, QLabel#fieldDesc {
    color: %TEXT_MUTED%;
    font-size: %FONT_SM%px;
}
QFrame#accountCard, QFrame#card, QFrame#settingsCard {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 10px;
}
QFrame#settingsCard[settingFocus="true"] {
    border-color: %ACCENT%;
}
QFrame#divider {
    background: %BORDER%;
    max-height: 1px;
    min-height: 1px;
}
QLineEdit, QSpinBox, QDoubleSpinBox, QPlainTextEdit#pluginSettingTextArea {
    background: %INPUT_BG%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 6px;
    min-height: 28px;
    padding: 3px 10px;
    selection-background-color: %ACCENT%;
    selection-color: %ACCENT_TEXT%;
}
QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QPlainTextEdit#pluginSettingTextArea:focus {
    border: 1px solid %ACCENT%;
}
QLineEdit:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled, QPlainTextEdit#pluginSettingTextArea:disabled {
    color: %TEXT_MUTED%;
    background: %SURFACE_ALT%;
}
QSpinBox, QDoubleSpinBox {
    padding-right: 24px;
}
QSpinBox::up-button, QDoubleSpinBox::up-button {
    subcontrol-origin: border;
    subcontrol-position: top right;
    width: 20px;
    right: 2px;
    border: none;
    border-radius: 3px;
    background: transparent;
}
QSpinBox::down-button, QDoubleSpinBox::down-button {
    subcontrol-origin: border;
    subcontrol-position: bottom right;
    width: 20px;
    right: 2px;
    border: none;
    border-radius: 3px;
    background: transparent;
}
QSpinBox::up-arrow, QDoubleSpinBox::up-arrow {
    image: url(:/p2premote/icons/spin-up.png);
    width: 12px;
    height: 8px;
}
QSpinBox::down-arrow, QDoubleSpinBox::down-arrow {
    image: url(:/p2premote/icons/spin-down.png);
    width: 12px;
    height: 8px;
}
QSpinBox::up-button:hover, QDoubleSpinBox::up-button:hover {
    background: %SURF_HOVER%;
}
QSpinBox::down-button:hover, QDoubleSpinBox::down-button:hover {
    background: %SURF_HOVER%;
}
QSpinBox::up-button:pressed, QDoubleSpinBox::up-button:pressed {
    background: %ACCENT_SOFT%;
}
QSpinBox::down-button:pressed, QDoubleSpinBox::down-button:pressed {
    background: %ACCENT_SOFT%;
}
QComboBox {
    background: %INPUT_BG%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 6px;
    min-height: 28px;
    padding: 3px 10px;
}
QComboBox:hover, QComboBox:focus {
    border-color: %ACCENT%;
}
QComboBox:disabled {
    color: %TEXT_MUTED%;
    background: %SURFACE_ALT%;
}
QComboBox::drop-down {
    border: 0;
    width: 22px;
}
QComboBox QAbstractItemView {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER_STRONG%;
    border-radius: 6px;
    padding: 4px;
    selection-background-color: %ACCENT_SOFT%;
    selection-color: %TEXT%;
    outline: 0;
}
QCheckBox {
    color: %TEXT%;
    spacing: 8px;
}
QPushButton {
    background: %SURFACE_ALT%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 6px;
    padding: 5px 14px;
    min-height: 22px;
}
QPushButton:hover {
    background: %SURF_HOVER%;
    border-color: %BORDER_STRONG%;
}
QPushButton:focus {
    border-color: %BORDER_STRONG%;
}
QPushButton:pressed {
    background: %SURF_PRESS%;
}
QPushButton:disabled {
    background: %SURFACE%;
    color: %TEXT_MUTED%;
    border-color: %BORDER%;
}
QPushButton#primary, QPushButton[variant="primary"] {
    background: %ACCENT%;
    color: %ACCENT_TEXT%;
    border-color: %ACCENT%;
    font-weight: 600;
}
QPushButton#primary:hover, QPushButton[variant="primary"]:hover {
    background: %ACCENT_HOVER%;
    border-color: %ACCENT_HOVER%;
}
QPushButton#primary:focus, QPushButton[variant="primary"]:focus {
    border-color: %ACCENT_HOVER%;
}
QPushButton#primary:pressed, QPushButton[variant="primary"]:pressed {
    background: %ACCENT_PRESS%;
}
QPushButton#primary:disabled, QPushButton[variant="primary"]:disabled {
    background: %SURFACE_ALT%;
    color: %TEXT_MUTED%;
    border-color: %BORDER%;
}
QPushButton[variant="danger"] {
    background: %DANGER_SURF%;
    color: %TEXT%;
    border-color: %DANGER%;
}
QPushButton[variant="danger"]:hover {
    background: %DANGER%;
    color: #ffffff;
}
QPushButton[variant="subtle"] {
    background: transparent;
    border-color: transparent;
    color: %TEXT_SEC%;
}
QPushButton[variant="subtle"]:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QToolButton#pluginAction {
    background: transparent;
    border: 1px solid transparent;
    border-radius: 7px;
}
QToolButton#pluginAction:hover {
    background: %SURF_HOVER%;
}
QToolButton#pluginAction:pressed {
    background: %SURF_PRESS%;
}
QToolButton#pluginAction:focus {
    border-color: %ACCENT%;
}
QToolButton#pluginAction[destructive="true"]:hover {
    background: %DANGER_SURF%;
}
QListWidget#deviceList {
    background: transparent;
    border: 0;
    outline: 0;
}
QListWidget#deviceList::item {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 8px;
    padding: 9px 14px;
    min-height: 36px;
    color: %TEXT%;
}
QListWidget#deviceList::item:hover {
    background: %SURF_HOVER%;
    border-color: %BORDER_STRONG%;
}
QListWidget#deviceList::item:selected {
    background: %ACCENT_SOFT%;
    border-color: %ACCENT%;
    color: %TEXT%;
}
QFrame#settingsSidebar {
    background: %TITLEBAR%;
    border: 0;
    border-right: 1px solid %BORDER%;
}
QTreeWidget#settingsNav {
    background: transparent;
    border: 0;
    outline: 0;
    selection-background-color: %ACCENT_SOFT%;
}
QTreeWidget#settingsNav::item {
    color: %TEXT_SEC%;
    border-radius: 6px;
    padding: 5px 6px;
}
QTreeWidget#settingsNav::item:hover:!has-children {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QTreeWidget#settingsNav::item:selected {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
    font-weight: 600;
}
QTreeWidget, QTableWidget, QTableView {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 8px;
    gridline-color: %BORDER%;
    outline: 0;
    alternate-background-color: %SURFACE_ALT%;
}
QTreeWidget::item, QTableWidget::item, QTableView::item {
    padding: 4px 6px;
    min-height: 24px;
}
QTreeWidget::item:hover, QTableWidget::item:hover, QTableView::item:hover {
    background: %SURF_HOVER%;
}
QTreeWidget::item:selected, QTableWidget::item:selected, QTableView::item:selected {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QTableCornerButton::section {
    background: %SURFACE_ALT%;
    border: 0;
}
QHeaderView::section {
    background: %SURFACE_ALT%;
    color: %TEXT_SEC%;
    border: 0;
    border-bottom: 1px solid %BORDER%;
    border-right: 1px solid %BORDER%;
    padding: 6px 8px;
    font-weight: 600;
}
QProgressBar {
    background: %INPUT_BG%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 6px;
    text-align: center;
    min-height: 22px;
    font-weight: 500;
}
QProgressBar::chunk {
    background: %ACCENT%;
    border-radius: 5px;
}
QSlider::groove:horizontal {
    height: 6px;
    background: %BORDER%;
    border-radius: 3px;
}
QSlider::sub-page:horizontal {
    background: %ACCENT%;
    border-radius: 3px;
}
QSlider::handle:horizontal {
    width: 16px;
    height: 16px;
    margin: -5px 0;
    border-radius: 8px;
    background: %ACCENT%;
    border: 2px solid %SURFACE%;
}
QSplitter::handle {
    background: %BORDER%;
    width: 3px;
    height: 3px;
    border-radius: 1px;
}
QTabBar#remoteTabs {
    background: transparent;
    border: 0;
}
QPushButton#barAddBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 13px;
    padding: 0;
    min-width: 26px;
    max-width: 26px;
    min-height: 26px;
    max-height: 26px;
    font-size: 16px;
    font-weight: 500;
}
QPushButton#barAddBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#barAddBtn:pressed {
    background: %SURF_PRESS%;
}
QPushButton#controlCenterBtn {
    background: %SURFACE_ALT%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 13px;
    padding: 0px 12px;
    min-height: 26px;
    max-height: 26px;
    font-size: %FONT_SM%px;
    font-weight: 500;
}
QPushButton#controlCenterBtn:hover {
    background: %SURF_HOVER%;
    border-color: %BORDER_STRONG%;
    color: %TEXT%;
}
QPushButton#controlCenterBtn:pressed {
    background: %SURF_PRESS%;
}
QPushButton#controlCenterBtn[menuOpen="true"] {
    background: %ACCENT_SOFT%;
    border-color: %ACCENT%;
    color: %TEXT%;
}
QPushButton#controlCenterBtn:disabled {
    background: transparent;
    border-color: transparent;
    color: %TEXT_MUTED%;
}
QPushButton#controlCenterBtn[micLive="true"] {
    background: %DANGER_SURF%;
    color: %TEXT%;
    border-color: %DANGER%;
}
)");
    qss += QStringLiteral(R"(
QFrame#titleSeparator {
    background: %BORDER%;
    min-width: 1px;
    max-width: 1px;
    min-height: 16px;
    max-height: 16px;
}
QFrame#navSidebar {
    background: %TITLEBAR%;
    border: 0;
    border-right: 1px solid %BORDER%;
}
QFrame#navFooter {
    background: transparent;
    border: 0;
    border-top: 1px solid %BORDER%;
}
QLabel#sidebarSection {
    color: %TEXT_MUTED%;
    font-size: 12px;
    font-weight: 600;
    padding: 4px 6px 2px 6px;
}
QPushButton#sidebarIconBtn {
    background: transparent;
    color: %TEXT_MUTED%;
    border: 0;
    border-radius: 6px;
    padding: 0;
    min-width: 24px;
    max-width: 24px;
    min-height: 24px;
    max-height: 24px;
    font-size: 13px;
}
QPushButton#sidebarIconBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QListWidget#sidebarList {
    background: transparent;
    border: 0;
    outline: 0;
}
QListWidget#sidebarList::item {
    color: %TEXT_SEC%;
    border-radius: 8px;
    padding: 7px 10px;
    margin: 1px 0px;
    min-height: 22px;
}
QListWidget#sidebarList::item:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QListWidget#sidebarList::item:selected {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
    font-weight: 600;
}
QListWidget#sidebarList::item:disabled {
    color: %TEXT_MUTED%;
    background: transparent;
}
QPushButton#sidebarActionBtn, QPushButton#sidebarFooterBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 8px;
    padding: 8px 10px;
    text-align: left;
    min-height: 20px;
    font-size: %FONT_SM%px;
}
QPushButton#sidebarActionBtn:hover, QPushButton#sidebarFooterBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#sidebarActionBtn:pressed, QPushButton#sidebarFooterBtn:pressed {
    background: %SURF_PRESS%;
}
QPushButton#sidebarNavItem {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 8px;
    padding: 8px 10px;
    text-align: left;
    min-height: 22px;
    font-size: %FONT%px;
}
QPushButton#sidebarNavItem:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#sidebarNavItem:checked {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
    font-weight: 600;
}
QLabel#statusPill {
    background: %SURFACE_ALT%;
    color: %TEXT%;
    border-radius: 12px;
    padding: 4px 11px;
    font-size: 12px;
    font-weight: 600;
}
QLabel#statusPill[state="online"] {
    background: #143628;
    color: #34d399;
}
QLabel#statusPill[state="busy"] {
    background: %ACCENT_SOFT%;
    color: %ACCENT%;
}
QLabel#statusPill[state="offline"] {
    background: %SURFACE_ALT%;
    color: %TEXT_MUTED%;
}
QLabel#deviceTitle {
    color: %TEXT%;
    font-size: 22px;
    font-weight: 700;
}
QLabel#cardTitle {
    color: %TEXT%;
    font-size: 16px;
    font-weight: 600;
}
QLabel#selfTag {
    background: %ACCENT_SOFT%;
    color: %ACCENT%;
    border-radius: 5px;
    padding: 2px 8px;
    font-size: 12px;
    font-weight: 600;
}
QFrame#localLanCard {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 12px;
}
QFrame#localLanCard[active="true"] {
    border-color: %BORDER_STRONG%;
}
QFrame#metricTile {
    background: %SURFACE_ALT%;
    border: 1px solid %BORDER%;
    border-radius: 10px;
}
QLabel#metricLabel {
    color: %TEXT_MUTED%;
    font-size: 12px;
    font-weight: 500;
}
QLabel#ipDisplay {
    color: %TEXT%;
    font-family: "Consolas", "Cascadia Mono", monospace;
    font-size: 21px;
    font-weight: 700;
}
QLabel#codeDisplay {
    color: %TEXT%;
    font-family: "Consolas", "Cascadia Mono", monospace;
    font-size: 23px;
    font-weight: 700;
    letter-spacing: 3px;
}
QLabel#summaryValue {
    color: %TEXT%;
    font-size: 13px;
    font-weight: 600;
}
QFrame#heroContainer {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 12px;
}
QFrame#heroActionBar {
    background: %SURFACE%;
    border: 0;
    border-top: 1px solid %BORDER%;
    border-bottom-left-radius: 11px;
    border-bottom-right-radius: 11px;
}
QPushButton#heroStripBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 6px;
    padding: 8px 12px;
    min-height: 24px;
    font-size: %FONT_SM%px;
}
QPushButton#heroStripBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#heroStripBtn:disabled {
    color: %TEXT_MUTED%;
    background: transparent;
}
QPushButton#quickAddTile {
    background: %SURFACE%;
    color: %TEXT_SEC%;
    border: 1px dashed %BORDER_STRONG%;
    border-radius: 12px;
    padding: 18px 24px;
    min-height: 68px;
    font-size: %FONT_SM%px;
}
QPushButton#quickAddTile:hover {
    background: %SURF_HOVER%;
    border-color: %ACCENT%;
    color: %TEXT%;
}
QLabel#codeBadge {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER%;
    border-radius: 6px;
    padding: 2px 8px;
    font-family: "Consolas", "Cascadia Mono", monospace;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#miniGhostBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 1px solid transparent;
    border-radius: 6px;
    padding: 3px 8px;
    min-height: 20px;
    font-size: 12px;
}
QPushButton#miniGhostBtn:hover {
    background: %SURF_HOVER%;
    border-color: %BORDER%;
    color: %TEXT%;
}
QPushButton#barMenuBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 1px solid transparent;
    border-radius: 6px;
    padding: 3px 9px;
    min-height: 19px;
    font-size: %FONT_SM%px;
}
QPushButton#barMenuBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#barMenuBtn:focus {
    border-color: %BORDER_STRONG%;
}
QPushButton#barMenuBtn[menuOpen="true"], QPushButton#barMenuBtn:checked {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QPushButton#barMenuBtn:disabled {
    color: %TEXT_MUTED%;
}
QPushButton#barMenuBtn[micLive="true"] {
    background: %DANGER_SURF%;
    color: %TEXT%;
    border-color: %DANGER%;
}
QFrame#remoteStatusbar {
    background: %TITLEBAR%;
    border-top: 1px solid %BORDER%;
}
QLabel#remoteStatusText {
    color: %TEXT_MUTED%;
    font-size: 12px;
}
QWidget#video {
    background: #000000;
}
QMenu {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER_STRONG%;
    border-radius: 8px;
    padding: 5px 0;
    font-size: %FONT_SM%px;
}
QMenu::item {
    padding: 6px 24px 6px 26px;
}
QMenu::item:selected {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QMenu::item:disabled {
    color: %TEXT_MUTED%;
}
QMenu::separator {
    height: 1px;
    background: %BORDER%;
    margin: 4px 10px;
}
QMenu#remoteMenu {
    min-width: 156px;
    padding: 5px;
    border-radius: 9px;
}
QMenu#remoteMenu::item {
    padding: 6px 26px;
    border-radius: 5px;
}
QMenu#remoteMenu::item:selected:enabled {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QMenu#remoteMenu::separator {
    margin: 4px 6px;
}
QToolTip {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER_STRONG%;
    border-radius: 6px;
    padding: 4px 8px;
}
QScrollBar:vertical {
    background: transparent;
    width: 8px;
    margin: 2px 0;
}
QScrollBar::handle:vertical {
    background: %SCROLL_THUMB%;
    min-height: 28px;
    border-radius: 4px;
}
QScrollBar::handle:vertical:hover {
    background: %SCROLL_HOVER%;
}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical,
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
    height: 0;
    background: transparent;
}
QScrollBar:horizontal {
    background: transparent;
    height: 8px;
    margin: 0 2px;
}
QScrollBar::handle:horizontal {
    background: %SCROLL_THUMB%;
    min-width: 28px;
    border-radius: 4px;
}
QScrollBar::handle:horizontal:hover {
    background: %SCROLL_HOVER%;
}
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal,
QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal {
    width: 0;
    background: transparent;
}
QFrame#filePaneCard {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 10px;
}
QFrame#filePaneCard[dropTarget="true"] {
    border: 1.5px solid %ACCENT%;
    background: %ACCENT_SOFT%;
}
QFrame#ftPathBar {
    background: %INPUT_BG%;
    border: 1px solid %BORDER%;
    border-radius: 7px;
    min-height: 30px;
    max-height: 30px;
}
QFrame#ftPathBar:hover {
    border-color: %BORDER_STRONG%;
}
QFrame#ftPathBar[editing="true"] {
    border-color: %ACCENT%;
}
QPushButton#ftCrumbBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 0;
    border-radius: 4px;
    padding: 2px 6px;
    min-height: 20px;
    font-size: %FONT_SM%px;
}
QPushButton#ftCrumbBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QPushButton#ftCrumbBtn[current="true"] {
    color: %TEXT%;
    font-weight: 600;
}
QLabel#ftCrumbSep {
    color: %TEXT_MUTED%;
    font-size: %FONT_SM%px;
    padding: 0px 1px;
}
QLineEdit#ftPathEdit {
    background: transparent;
    color: %TEXT%;
    border: 0;
    padding: 0px 4px;
    min-height: 24px;
}
QToolButton#ftIconBtn, QToolButton#ftPathIconBtn {
    background: transparent;
    color: %TEXT_SEC%;
    border: 1px solid transparent;
    border-radius: 6px;
    padding: 0px;
}
QToolButton#ftIconBtn:hover, QToolButton#ftPathIconBtn:hover {
    background: %SURF_HOVER%;
    color: %TEXT%;
}
QToolButton#ftIconBtn:pressed, QToolButton#ftPathIconBtn:pressed {
    background: %SURF_PRESS%;
}
QToolButton#ftIconBtn:checked {
    background: %ACCENT_SOFT%;
    border-color: %ACCENT%;
    color: %TEXT%;
}
QToolButton#ftIconBtn:disabled, QToolButton#ftPathIconBtn:disabled {
    color: %TEXT_MUTED%;
}
QLineEdit#ftFilterEdit {
    min-height: 26px;
    padding: 2px 8px;
    border-radius: 6px;
    font-size: %FONT_SM%px;
}
QTreeWidget#ftFileTree {
    background: transparent;
    color: %TEXT%;
    border: 0;
    border-top: 1px solid %BORDER%;
    border-bottom: 1px solid %BORDER%;
    border-radius: 0;
    alternate-background-color: %SURFACE_ALT%;
    outline: 0;
}
QTreeWidget#ftFileTree::item {
    padding: 4px 8px;
    min-height: 26px;
}
QTreeWidget#ftFileTree::item:hover {
    background: %SURF_HOVER%;
}
QTreeWidget#ftFileTree::item:selected {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QTreeWidget#ftFileTree QHeaderView::section {
    background: %SURFACE_ALT%;
    color: %TEXT_SEC%;
    border: 0;
    border-bottom: 1px solid %BORDER%;
    padding: 5px 8px;
    font-size: %FONT_SM%px;
    font-weight: 600;
}
QFrame#ftTransferDock {
    background: %SURFACE%;
    border: 1px solid %BORDER%;
    border-radius: 10px;
}
QFrame#ftQueueDrawer {
    background: %SURFACE_ALT%;
    border: 0;
    border-bottom: 1px solid %BORDER%;
    border-top-left-radius: 9px;
    border-top-right-radius: 9px;
}
QTreeWidget#ftQueueTree {
    background: transparent;
    color: %TEXT%;
    border: 0;
    outline: 0;
}
QTreeWidget#ftQueueTree::item {
    padding: 4px 6px;
    min-height: 28px;
}
QTreeWidget#ftQueueTree QPushButton#miniGhostBtn {
    padding: 2px 6px;
    min-height: 22px;
    font-size: 12px;
}
QProgressBar#ftProgressBar {
    background: %SURFACE_ALT%;
    border: 0;
    border-radius: 4px;
    min-height: 8px;
    max-height: 8px;
    text-align: center;
}
QProgressBar#ftProgressBar::chunk {
    background: %ACCENT%;
    border-radius: 4px;
}
QLabel#ftBadge {
    background: %ACCENT_SOFT%;
    color: %ACCENT%;
    border-radius: 5px;
    padding: 1px 7px;
    font-size: 11px;
    font-weight: 600;
}
QMenu#ftPathMenu {
    background: %SURFACE%;
    color: %TEXT%;
    border: 1px solid %BORDER_STRONG%;
    border-radius: 9px;
    min-width: 280px;
    padding: 5px;
    font-size: %FONT_SM%px;
}
QMenu#ftPathMenu::item {
    padding: 6px 14px;
    border-radius: 5px;
}
QMenu#ftPathMenu::item:selected:enabled {
    background: %ACCENT_SOFT%;
    color: %TEXT%;
}
QMenu#ftPathMenu::separator {
    height: 1px;
    background: %BORDER%;
    margin: 4px 8px;
}
QMessageBox {
    background: %BG%;
}
)");

    qss.replace(QStringLiteral("%FONT%"), QString::number(p.font_size));
    qss.replace(QStringLiteral("%FONT_SM%"), QString::number(std::max(12, p.font_size - 1)));
    qss.replace(QStringLiteral("%FONT_LG%"), QString::number(p.font_size + 2));
    qss.replace(QStringLiteral("%FONT_XL%"), QString::number(p.font_size + 8));
    qss.replace(QStringLiteral("%BG%"), p.bg);
    qss.replace(QStringLiteral("%SURFACE%"), p.surface);
    qss.replace(QStringLiteral("%SURFACE_ALT%"), p.surface_alt);
    qss.replace(QStringLiteral("%SURF_HOVER%"), p.surface_hover);
    qss.replace(QStringLiteral("%SURF_PRESS%"), p.surface_pressed);
    qss.replace(QStringLiteral("%TITLEBAR%"), p.titlebar_bg);
    qss.replace(QStringLiteral("%BORDER%"), p.border);
    qss.replace(QStringLiteral("%BORDER_STRONG%"), p.border_strong);
    qss.replace(QStringLiteral("%TEXT%"), p.text);
    qss.replace(QStringLiteral("%TEXT_SEC%"), p.text_secondary);
    qss.replace(QStringLiteral("%TEXT_MUTED%"), p.text_muted);
    qss.replace(QStringLiteral("%ACCENT%"), p.accent);
    qss.replace(QStringLiteral("%ACCENT_HOVER%"), p.accent_hover);
    qss.replace(QStringLiteral("%ACCENT_PRESS%"), p.accent_pressed);
    qss.replace(QStringLiteral("%ACCENT_SOFT%"), p.accent_soft);
    qss.replace(QStringLiteral("%ACCENT_TEXT%"), p.accent_text);
    qss.replace(QStringLiteral("%DANGER%"), p.danger);
    qss.replace(QStringLiteral("%DANGER_SURF%"), p.danger_surface);
    qss.replace(QStringLiteral("%INPUT_BG%"), p.input_bg);
    qss.replace(QStringLiteral("%SCROLL_THUMB%"), p.scroll_thumb);
    qss.replace(QStringLiteral("%SCROLL_HOVER%"), p.scroll_hover);
    return qss;
}

void AppTheme::apply(const AppSettingsData& settings) {
    g_current_palette = paletteFor(settings);
    if (!qApp) return;

    static bool style_installed = false;
    if (!style_installed) {
        style_installed = true;
        auto* base = QStyleFactory::create(QStringLiteral("Fusion"));
        qApp->setStyle(new AppProxyStyle(base));
    }

    QPalette pal;
    pal.setColor(QPalette::Window, QColor(g_current_palette.bg));
    pal.setColor(QPalette::WindowText, QColor(g_current_palette.text));
    pal.setColor(QPalette::Base, QColor(g_current_palette.input_bg));
    pal.setColor(QPalette::AlternateBase, QColor(g_current_palette.surface_alt));
    pal.setColor(QPalette::Text, QColor(g_current_palette.text));
    pal.setColor(QPalette::Button, QColor(g_current_palette.surface_alt));
    pal.setColor(QPalette::ButtonText, QColor(g_current_palette.text));
    pal.setColor(QPalette::Highlight, QColor(g_current_palette.accent));
    pal.setColor(QPalette::HighlightedText, QColor(g_current_palette.accent_text));
    pal.setColor(QPalette::PlaceholderText, QColor(g_current_palette.text_muted));
    qApp->setPalette(pal);
    qApp->setStyleSheet(buildStyleSheet(g_current_palette));
}
