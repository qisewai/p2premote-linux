#pragma once

#include <QAbstractButton>
#include <QDialog>
#include <QFrame>

class QHBoxLayout;
class QLabel;
class QPushButton;
class QVBoxLayout;

enum class FramelessBorder { Default, Hidden };

void applyWin32FramelessChrome(QWidget* window, bool allow_maximize = true,
    FramelessBorder border = FramelessBorder::Default);
bool handleWin32FramelessChrome(QWidget* window, void* native_msg, qintptr* result,
    FramelessBorder border = FramelessBorder::Default);
void minimizeFramelessWindow(QWidget* window);
void toggleFramelessMaximize(QWidget* window);

enum class CaptionButtonKind { Minimize, Maximize, Close };

class WindowCaptionButton final : public QAbstractButton {
    Q_OBJECT

public:
    explicit WindowCaptionButton(CaptionButtonKind kind, QWidget* parent = nullptr);

    void setMaximized(bool maximized);

protected:
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    CaptionButtonKind kind_;
    bool maximized_{};
    bool hovered_{};
};

class TitleBar final : public QFrame {
    Q_OBJECT

public:
    explicit TitleBar(QWidget* host_window, const QString& title, bool show_maximize = true,
        bool show_badge = false, QWidget* parent = nullptr);

    void setTitle(const QString& title);
    void addToolWidget(QWidget* widget);
    void syncMaximizeState();

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    QWidget* host_{};
    QHBoxLayout* layout_{};
    QHBoxLayout* tools_layout_{};
    QLabel* title_label_{};
    WindowCaptionButton* min_btn_{};
    WindowCaptionButton* max_btn_{};
    WindowCaptionButton* close_btn_{};
    bool allow_maximize_{true};
};

class FramelessDialog : public QDialog {
    Q_OBJECT

public:
    explicit FramelessDialog(const QString& title, bool allow_maximize = true, QWidget* parent = nullptr);

    void setDialogTitle(const QString& title);
    TitleBar* titleBar() const noexcept { return title_bar_; }
    QWidget* contentWidget() const noexcept { return content_; }
    QVBoxLayout* contentLayout() const noexcept { return content_layout_; }

protected:
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool nativeEvent(const QByteArray& type, void* message, qintptr* result) override;

private:
    QFrame* shell_{};
    TitleBar* title_bar_{};
    QWidget* content_{};
    QVBoxLayout* content_layout_{};
    bool allow_maximize_{true};
};
