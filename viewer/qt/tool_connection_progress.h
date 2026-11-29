#pragma once

#include <QTimer>
#include <QWidget>

class QLabel;

class ToolConnectionProgress final : public QWidget {
public:
    explicit ToolConnectionProgress(QWidget* parent);
    void setStage(int state, const QString& ready_text);

protected:
    void paintEvent(QPaintEvent*) override;
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;

private:
    QLabel* label_;
    QTimer animation_;
    int angle_{};
};
