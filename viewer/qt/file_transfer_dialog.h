#pragma once

#include "frameless_chrome.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>
#include <functional>

class FilePaneWidget;
class FileTreeWidget;
class QCloseEvent;
class QFrame;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QProgressBar;
class QPushButton;
class QSplitter;
class QToolButton;
class QTreeWidget;

struct FileBreadcrumbSegment {
    QString label;
    QString path;
};

QVector<FileBreadcrumbSegment> splitPathBreadcrumbs(const QString& path);
QString normalizeFilePanePath(const QString& path);
QVector<FileBreadcrumbSegment> ancestorPaths(const QString& path);
QString formatTransferBytes(qint64 bytes);
QString formatTransferDuration(int seconds);

class FilePathBar final : public QFrame {
    Q_OBJECT

public:
    explicit FilePathBar(QWidget* parent = nullptr);

    QString path() const { return current_path_; }
    bool isEditing() const noexcept { return editing_; }

    void setPath(const QString& path);
    void setQuickItems(const QJsonArray& items);
    void setRecentPaths(const QStringList& recents);
    void setPlaceholderText(const QString& text);
    void enterEditMode();
    void exitEditMode(bool revert = true);
    QMenu* buildDropdownMenu(QWidget* menu_parent = nullptr);
    void showDropdownMenu();

    QLineEdit* lineEdit() const noexcept { return edit_; }
    QToolButton* editButton() const noexcept { return edit_btn_; }
    QToolButton* dropdownButton() const noexcept { return dropdown_btn_; }
    QVector<QPushButton*> breadcrumbButtons() const { return crumb_buttons_; }

signals:
    void pathSubmitted(const QString& path);
    void copyPathRequested();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    void rebuildBreadcrumbs();
    void refreshIcons();
    void addPathMenuAction(QMenu* menu, const QIcon& icon, const QString& label, const QString& target_path);

    QString current_path_;
    QJsonArray quick_items_;
    QStringList recent_paths_;
    bool editing_{};

    QHBoxLayout* layout_{};
    QWidget* crumb_host_{};
    QHBoxLayout* crumb_layout_{};
    QWidget* blank_area_{};
    QLineEdit* edit_{};
    QToolButton* edit_btn_{};
    QToolButton* dropdown_btn_{};
    QVector<QPushButton*> crumb_buttons_;
};

class FilePaneWidget final : public QFrame {
    Q_OBJECT

public:
    enum class Side { Local, Remote };

    explicit FilePaneWidget(Side side, const QString& title, QWidget* parent = nullptr);

    Side side() const noexcept { return side_; }
    QString currentPath() const { return current_path_; }
    QString parentPath() const { return parent_path_; }
    bool isReady() const noexcept {
        return side_ == Side::Local ? !current_path_.isEmpty() : (remote_ready_ && !current_path_.isEmpty());
    }
    bool hasEntryNamed(const QString& name) const;
    QStringList selectedNames() const;
    QStringList existingConflicts(const QStringList& candidate_names) const;
    int visibleRowCount() const;
    void selectEntryNames(const QStringList& names);

    void setQuickItems(const QJsonArray& items, const QString& selected = {});
    void setPaneState(const QJsonObject& state);
    void setEntries(const QJsonArray& rows);
    void setStatusInfo(const QString& info);
    void setUpEnabled(bool enabled);
    void setTransferActionEnabled(bool enabled);
    void setTitle(const QString& title);

    void pushHistoryAndNavigate(const QString& path);
    void focusAddressEdit();
    void toggleFilterBar();
    void toggleShowHidden();
    bool showHidden() const noexcept { return show_hidden_; }

    FilePathBar* pathBar() const noexcept { return path_bar_; }
    QTreeWidget* treeWidget() const;
    QToolButton* backButton() const noexcept { return back_btn_; }
    QToolButton* forwardButton() const noexcept { return forward_btn_; }
    QToolButton* upButton() const noexcept { return up_btn_; }
    QToolButton* refreshButton() const noexcept { return refresh_btn_; }
    QToolButton* mkdirButton() const noexcept { return mkdir_btn_; }
    QToolButton* filterButton() const noexcept { return filter_btn_; }
    QToolButton* moreButton() const noexcept { return more_btn_; }
    QLineEdit* filterEdit() const noexcept { return filter_edit_; }
    QPushButton* transferButton() const noexcept { return transfer_btn_; }
    QLabel* summaryLabel() const noexcept { return summary_label_; }
    QLabel* statusPill() const noexcept { return status_pill_; }

signals:
    void navigateRequested(const QString& path);
    void refreshRequested();
    void createFolderRequested(const QString& name);
    void transferSelectedRequested();
    void externalFilesDropped(const QStringList& local_paths);
    void crossPaneDropRequested(FilePaneWidget::Side source_side, const QStringList& names);
    void statusHint(const QString& text);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    struct EntryItem {
        QString name;
        bool is_dir{};
        qint64 size{};
        QString size_text;
        qint64 mtime{};
        QString mtime_text;

        bool operator==(const EntryItem& other) const = default;
    };

    void setupUi(const QString& title);
    void refreshIcons();
    void navigateBack();
    void navigateForward();
    void navigateUp();
    void promptNewFolder();
    void openMoreMenu();
    void openContextMenu(const QPoint& global_pos);
    void copyPathToClipboard(const QString& text, const QString& feedback);
    void openInSystemExplorer(const QString& local_path);
    void applyFilterAndSort(const QStringList& select_names_after = {});
    void updateSelectionSummary();
    void updateOverlayState();
    void updateNavButtons();
    void recordRecentPath(const QString& path);
    void setDropHighlight(bool active);
    void commitHistoryOnPathArrival(const QString& new_path);

    Side side_;
    QLabel* title_label_{};
    QLabel* status_pill_{};
    QToolButton* back_btn_{};
    QToolButton* forward_btn_{};
    QToolButton* up_btn_{};
    QToolButton* refresh_btn_{};
    QToolButton* mkdir_btn_{};
    QToolButton* filter_btn_{};
    QToolButton* more_btn_{};
    FilePathBar* path_bar_{};
    QWidget* filter_bar_{};
    QLineEdit* filter_edit_{};
    QLabel* filter_count_label_{};
    QToolButton* filter_close_btn_{};
    FileTreeWidget* tree_{};
    QFrame* overlay_frame_{};
    QLabel* overlay_label_{};
    QPushButton* overlay_retry_btn_{};
    QLabel* summary_label_{};
    QPushButton* transfer_btn_{};

    QString current_path_;
    QString parent_path_;
    bool truncated_{};
    bool loading_{};
    bool remote_ready_{true};
    bool show_hidden_{};
    bool transfer_allowed_{};
    QString error_text_;
    QString info_text_;
    QJsonArray quick_items_;
    QVector<EntryItem> entries_;
    QStringList back_stack_;
    QStringList forward_stack_;
    QStringList recent_paths_;

    enum class PendingNav { None, Direct, Back, Forward };
    PendingNav pending_nav_{PendingNav::None};
    QString pending_nav_target_;
};

class FileTransferDialog final : public FramelessDialog {
    Q_OBJECT

public:
    enum class ConflictDecision { overwrite, skip, cancel };

    using EventCallback = std::function<void(uint32_t, const QString&, const QString&, const QByteArray&)>;
    using ClosedCallback = std::function<void(uint32_t, bool)>;
    using ConflictHandler = std::function<ConflictDecision(const QStringList& conflicts, bool to_remote)>;

    FileTransferDialog(uint32_t id, const QJsonObject& spec, const QString& remote_device_name,
        EventCallback on_event, ClosedCallback on_closed, QWidget* parent = nullptr);

    void applyPatch(const QJsonObject& patch);
    void closeProgrammatically();
    void setConflictHandler(ConflictHandler handler);

    FilePaneWidget* localPane() const noexcept { return local_pane_; }
    FilePaneWidget* remotePane() const noexcept { return remote_pane_; }
    QProgressBar* progressBar() const noexcept { return progress_bar_; }
    QLabel* statusLabel() const noexcept { return status_label_; }
    QLabel* pacingBadge() const noexcept { return pacing_badge_; }
    QPushButton* queueToggleButton() const noexcept { return queue_toggle_btn_; }
    QPushButton* cancelButton() const noexcept { return cancel_btn_; }
    QFrame* queueDrawer() const noexcept { return queue_drawer_; }
    QTreeWidget* queueTree() const noexcept { return queue_tree_; }

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    QJsonObject snapshotValues(const QStringList& local_override = {}, const QStringList& remote_override = {}) const;
    void emitEvent(const QString& control_id, const QString& event_name, QJsonObject payload = {},
        const QStringList& local_override = {}, const QStringList& remote_override = {});
    void triggerTransfer(FilePaneWidget::Side from_side, const QStringList& explicit_names = {});
    void applyTransferState(const QJsonObject& state);
    void refreshQueueDrawer();
    void updateQueueToggleLabel();
    void syncPaneTransferButtons();

    uint32_t id_{};
    EventCallback on_event_;
    ClosedCallback on_closed_;
    ConflictHandler conflict_handler_;
    bool programmatic_close_{};
    bool closed_notified_{};
    bool remote_ready_{};
    bool busy_{};
    bool scanning_{};

    QSplitter* splitter_{};
    FilePaneWidget* local_pane_{};
    FilePaneWidget* remote_pane_{};

    QFrame* dock_frame_{};
    QFrame* queue_drawer_{};
    QLabel* queue_header_label_{};
    QPushButton* clear_history_btn_{};
    QTreeWidget* queue_tree_{};
    QProgressBar* progress_bar_{};
    QLabel* percent_label_{};
    QLabel* status_label_{};
    QLabel* pacing_badge_{};
    QPushButton* queue_toggle_btn_{};
    QPushButton* cancel_btn_{};

    QJsonObject last_active_;
    QJsonArray last_queue_;
    int last_queue_total_{};
    QJsonArray last_history_;
    QJsonObject last_transfer_state_;
};
