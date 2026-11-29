#include "tool_connection_progress.h"
#include "app_theme.h"

#include <p2premote/core_api.h>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>

ToolConnectionProgress::ToolConnectionProgress(QWidget* parent) : QWidget(parent), label_(new QLabel(this)) {
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(32, 6, 0, 6);
    layout->addWidget(label_);
    animation_.setInterval(32);
    connect(&animation_, &QTimer::timeout, this, [this] {
        angle_ = (angle_ + 12) % 360;
        update(0, 0, 28, height());
    });
    setStage(P2P_IDLE, {});
}

void ToolConnectionProgress::setStage(int state, const QString& ready_text) {
    QString text;
    switch (state) {
    case P2P_APPROVAL: text = QStringLiteral("等待对端授权…"); break;
    case P2P_NEGOTIATING: text = QStringLiteral("正在建立安全连接…"); break;
    case P2P_RECONNECTING: text = QStringLiteral("正在重新连接设备…"); break;
    case P2P_STREAMING: text = ready_text; break;
    default: text = QStringLiteral("正在连接设备…"); break;
    }
    if (text != label_->text()) label_->setText(text);
}

void ToolConnectionProgress::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    animation_.start();
}

void ToolConnectionProgress::hideEvent(QHideEvent* event) {
    animation_.stop();
    QWidget::hideEvent(event);
}

void ToolConnectionProgress::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF circle(3, (height() - 18) / 2., 18, 18);
    painter.setPen(QPen(QColor(AppTheme::current().border), 2.5));
    painter.drawEllipse(circle);
    painter.setPen(QPen(QColor(AppTheme::current().accent), 2.5, Qt::SolidLine, Qt::RoundCap));
    painter.drawArc(circle, (90 - angle_) * 16, 105 * 16);
}
