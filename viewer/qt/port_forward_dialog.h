#pragma once

#include "frameless_chrome.h"

#include <QElapsedTimer>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <optional>
#include <vector>

class QHideEvent;
class QLabel;
class QLineEdit;
class QPushButton;
class QShowEvent;
class QSpinBox;
class QTreeWidget;
class StreamDriver;
class ToolConnectionProgress;

class PortForwardDialog final : public FramelessDialog {
    Q_OBJECT

public:
    PortForwardDialog(StreamDriver* driver, const QString& device_name, QWidget* parent = nullptr);

    bool startingRule() const { return connecting_.isValid(); }
    QWidget* connectionPromptParent() const { return editor_; }
    void waitForConnectionCode(bool waiting);

signals:
    void connectionRequested();
    void usageChanged();

public slots:
    void refresh();

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    struct RuleRow {
        std::uint32_t id{};
        std::uint16_t local_port{};
        std::uint16_t remote_port{};
        std::uint32_t active_connections{};
        std::uint64_t bytes_sent{};
        std::uint64_t bytes_received{};
        bool listening{};
        QString listen_address;
        QString target_address;
        QString label;
        QString last_error;

        bool operator==(const RuleRow&) const = default;
    };

    void createRuleEditor();
    void openRuleEditor();
    void startRule();
    void addRule();
    void finishWaiting();
    void showEditorError(const QString& error);
    void removeSelectedRule();
    void copySelectedAddress();
    void updateActionButtons();
    std::optional<RuleRow> selectedRule() const;
    void showFeedback(const QString& text, bool error);

    QPointer<StreamDriver> driver_;
    QString device_name_;
    QLabel* status_pill_{};
    QPushButton* new_rule_btn_{};
    FramelessDialog* editor_{};
    QLabel* editor_error_{};
    QLineEdit* listen_address_edit_{};
    QLineEdit* target_address_edit_{};
    QSpinBox* local_port_spin_{};
    QSpinBox* remote_port_spin_{};
    QLineEdit* label_edit_{};
    QPushButton* add_btn_{};
    QLabel* feedback_label_{};
    QTreeWidget* tree_{};
    QPushButton* copy_addr_btn_{};
    QPushButton* remove_btn_{};
    QTimer poll_timer_;
    ToolConnectionProgress* progress_{};
    QElapsedTimer connecting_, waiting_for_tunnel_;
    bool waiting_for_code_{};
    QString connection_status_;
    std::vector<RuleRow> cached_rules_;
    std::uint32_t pending_select_id_{};
};
