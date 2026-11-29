#include "file_transfer_dialog.h"
#include "app_settings.h"
#include "app_theme.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFrame>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>

#include <iostream>
#include <vector>

namespace {

bool check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << '\n';
        return false;
    }
    return true;
}

bool imageHasVariation(const QImage& image) {
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) return false;
    const QRgb first = image.pixel(0, 0);
    for (int y = 0; y < image.height(); y += 4) {
        for (int x = 0; x < image.width(); x += 4) {
            if (image.pixel(x, y) != first) return true;
        }
    }
    return false;
}

QJsonObject makeRow(const QString& name, bool is_dir, qint64 size, qint64 mtime,
    const QString& size_text, const QString& mtime_text) {
    QJsonObject row;
    row.insert(QStringLiteral("id"), name);
    row.insert(QStringLiteral("icon"), is_dir ? QStringLiteral("folder") : QStringLiteral("file"));
    row.insert(QStringLiteral("is_dir"), is_dir);
    row.insert(QStringLiteral("size"), static_cast<double>(size));
    row.insert(QStringLiteral("mtime"), static_cast<double>(mtime));
    row.insert(QStringLiteral("cells"), QJsonArray{name, size_text, mtime_text});
    return row;
}

bool testPathHelpers() {
    if (!check(normalizeFilePanePath(QStringLiteral("C:\\Users\\demo\\")) == QStringLiteral("C:\\Users\\demo"),
            "normalizeFilePanePath Windows trailing slash")) return false;
    if (!check(normalizeFilePanePath(QStringLiteral("C:\\")) == QStringLiteral("C:\\"),
            "normalizeFilePanePath Windows drive root")) return false;
    if (!check(normalizeFilePanePath(QStringLiteral("\\\\server\\share\\dir\\")) == QStringLiteral("\\\\server\\share\\dir"),
            "normalizeFilePanePath UNC trailing slash")) return false;
    if (!check(normalizeFilePanePath(QStringLiteral("/home/user/")) == QStringLiteral("/home/user"),
            "normalizeFilePanePath POSIX trailing slash")) return false;
    if (!check(normalizeFilePanePath(QStringLiteral("/")) == QStringLiteral("/"),
            "normalizeFilePanePath POSIX root")) return false;

    const auto win_segs = splitPathBreadcrumbs(QStringLiteral("C:\\Users\\Alice\\Desktop"));
    if (!check(win_segs.size() == 4
            && win_segs[0].path == QStringLiteral("C:\\")
            && win_segs[1].path == QStringLiteral("C:\\Users")
            && win_segs[2].path == QStringLiteral("C:\\Users\\Alice")
            && win_segs[3].path == QStringLiteral("C:\\Users\\Alice\\Desktop"),
            "splitPathBreadcrumbs Windows path")) return false;

    const auto unc_segs = splitPathBreadcrumbs(QStringLiteral("\\\\files\\public\\team"));
    if (!check(unc_segs.size() == 2
            && unc_segs[0].path == QStringLiteral("\\\\files\\public")
            && unc_segs[1].path == QStringLiteral("\\\\files\\public\\team"),
            "splitPathBreadcrumbs UNC path")) return false;

    const auto posix_segs = splitPathBreadcrumbs(QStringLiteral("/home/alice/docs"));
    if (!check(posix_segs.size() == 4
            && posix_segs[0].path == QStringLiteral("/")
            && posix_segs[1].path == QStringLiteral("/home")
            && posix_segs[2].path == QStringLiteral("/home/alice")
            && posix_segs[3].path == QStringLiteral("/home/alice/docs"),
            "splitPathBreadcrumbs POSIX path")) return false;

    const auto win_anc = ancestorPaths(QStringLiteral("C:\\Users\\Alice\\Desktop"));
    if (!check(win_anc.size() == 3
            && win_anc[0].path == QStringLiteral("C:\\Users\\Alice")
            && win_anc[2].path == QStringLiteral("C:\\"),
            "ancestorPaths Windows path")) return false;

    const auto posix_anc = ancestorPaths(QStringLiteral("/home/alice/docs"));
    if (!check(posix_anc.size() == 3
            && posix_anc[0].path == QStringLiteral("/home/alice")
            && posix_anc[2].path == QStringLiteral("/"),
            "ancestorPaths POSIX path")) return false;

    return true;
}

bool testFilePathBar() {
    QWidget host;
    host.resize(640, 80);
    FilePathBar bar(&host);
    host.show();
    QApplication::processEvents();

    QJsonArray quick;
    quick.append(QJsonObject{
        {QStringLiteral("value"), QStringLiteral("C:\\Users\\Demo\\Desktop")},
        {QStringLiteral("label"), QStringLiteral("桌面")},
        {QStringLiteral("kind"), QStringLiteral("quick")},
    });
    quick.append(QJsonObject{
        {QStringLiteral("value"), QStringLiteral("C:\\")},
        {QStringLiteral("label"), QStringLiteral("C:")},
        {QStringLiteral("kind"), QStringLiteral("drive")},
    });
    quick.append(QJsonObject{
        {QStringLiteral("value"), QStringLiteral("D:\\")},
        {QStringLiteral("label"), QStringLiteral("D:")},
        {QStringLiteral("kind"), QStringLiteral("drive")},
    });
    bar.setQuickItems(quick);
    bar.setPath(QStringLiteral("C:\\Users\\Demo\\Desktop"));
    bar.setPath(QStringLiteral("C:\\Users\\Demo\\Documents\\Sub"));
    bar.setRecentPaths({QStringLiteral("D:\\Work")});

    QStringList submitted;
    QObject::connect(&bar, &FilePathBar::pathSubmitted, &bar, [&](const QString& path) {
        submitted.append(path);
    });

    const auto crumbs = bar.breadcrumbButtons();
    if (!check(bar.findChildren<QPushButton*>(QStringLiteral("ftCrumbBtn")).size() == crumbs.size(),
            "Old breadcrumb buttons must be detached cleanly when path changes")) return false;
    if (!check(!crumbs.isEmpty(), "Breadcrumb buttons should be populated")) return false;
    QPushButton* docs_btn = nullptr;
    for (auto* btn : crumbs) {
        if (btn->text() == QStringLiteral("Documents")) {
            docs_btn = btn;
            break;
        }
    }
    if (!check(docs_btn != nullptr, "Ancestor breadcrumb button 'Documents' missing")) return false;
    docs_btn->click();
    if (!check(submitted.size() == 1 && submitted.back() == QStringLiteral("C:\\Users\\Demo\\Documents"),
            "Clicking breadcrumb must emit ancestor path")) return false;

    QMenu* menu = bar.buildDropdownMenu(&host);
    bool has_desktop = false;
    bool has_drive_c = false;
    bool has_ancestor = false;
    bool has_recent = false;
    QAction* drive_d_act = nullptr;
    for (QAction* act : menu->actions()) {
        const QString txt = act->text();
        if (txt.contains(QStringLiteral("桌面"))) has_desktop = true;
        if (txt.contains(QStringLiteral("C:"))) has_drive_c = true;
        if (txt.contains(QStringLiteral("Documents"))) has_ancestor = true;
        if (txt.contains(QStringLiteral("D:\\Work"))) has_recent = true;
        if (txt.contains(QStringLiteral("D:")) && !txt.contains(QStringLiteral("Work"))) drive_d_act = act;
    }
    if (!check(has_desktop && has_drive_c && has_ancestor && has_recent && drive_d_act != nullptr,
            "Dropdown menu must include quick locations, drives, ancestors, and recent paths")) {
        delete menu;
        return false;
    }
    drive_d_act->trigger();
    delete menu;
    if (!check(submitted.size() == 2 && submitted.back() == QStringLiteral("D:\\"),
            "Triggering dropdown drive item must emit pathSubmitted")) return false;

    bar.enterEditMode();
    if (!check(bar.isEditing(), "enterEditMode must switch bar to editing state")) return false;
    bar.lineEdit()->setText(QStringLiteral("C:\\Temp"));
    QKeyEvent ret_ev(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QCoreApplication::sendEvent(bar.lineEdit(), &ret_ev);
    if (!check(!bar.isEditing() && submitted.size() == 3 && submitted.back() == QStringLiteral("C:\\Temp"),
            "Pressing Return in edit mode must submit path and exit edit mode")) return false;

    bar.enterEditMode();
    bar.lineEdit()->setText(QStringLiteral("C:\\ShouldRevert"));
    QKeyEvent esc_ev(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(bar.lineEdit(), &esc_ev);
    if (!check(!bar.isEditing() && bar.lineEdit()->text() == QStringLiteral("C:\\Users\\Demo\\Documents\\Sub"),
            "Pressing Escape in edit mode must revert edit text")) return false;

    return true;
}

bool testPaneNavigationAndHistory() {
    FilePaneWidget pane(FilePaneWidget::Side::Local, QStringLiteral("本机文件"));
    pane.resize(520, 480);
    pane.show();

    QStringList nav_requests;
    QObject::connect(&pane, &FilePaneWidget::navigateRequested, &pane, [&](const QString& p) {
        nav_requests.append(p);
    });

    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo")},
        {QStringLiteral("parent"), QStringLiteral("/home")},
        {QStringLiteral("loading"), false},
    });
    if (!check(!pane.backButton()->isEnabled() && !pane.forwardButton()->isEnabled() && pane.upButton()->isEnabled(),
            "Initial pane nav button states incorrect")) return false;

    pane.pushHistoryAndNavigate(QStringLiteral("/home/demo/Docs"));
    if (!check(nav_requests.size() == 1 && nav_requests.back() == QStringLiteral("/home/demo/Docs"),
            "pushHistoryAndNavigate must emit navigateRequested")) return false;

    // Failed navigation must not corrupt back history.
    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo")},
        {QStringLiteral("parent"), QStringLiteral("/home")},
        {QStringLiteral("loading"), false},
        {QStringLiteral("error"), QStringLiteral("权限不足")},
    });
    if (!check(!pane.backButton()->isEnabled() && !pane.forwardButton()->isEnabled(),
            "Failed navigation must not push onto back_stack_")) return false;

    pane.pushHistoryAndNavigate(QStringLiteral("/home/demo/Docs"));
    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo/Docs")},
        {QStringLiteral("parent"), QStringLiteral("/home/demo")},
        {QStringLiteral("loading"), false},
    });
    if (!check(pane.backButton()->isEnabled() && !pane.forwardButton()->isEnabled(),
            "Successful navigation must push previous path to back_stack_")) return false;

    pane.backButton()->click();
    if (!check(nav_requests.back() == QStringLiteral("/home/demo"),
            "Back button must request previous path")) return false;
    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo")},
        {QStringLiteral("parent"), QStringLiteral("/home")},
        {QStringLiteral("loading"), false},
    });
    if (!check(!pane.backButton()->isEnabled() && pane.forwardButton()->isEnabled(),
            "Going back must enable forwardButton")) return false;

    pane.forwardButton()->click();
    if (!check(nav_requests.back() == QStringLiteral("/home/demo/Docs"),
            "Forward button must request next path")) return false;
    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo/Docs")},
        {QStringLiteral("parent"), QStringLiteral("/home/demo")},
        {QStringLiteral("loading"), false},
    });
    if (!check(pane.backButton()->isEnabled() && !pane.forwardButton()->isEnabled(),
            "Going forward must restore backButton and empty forward_stack_")) return false;

    pane.upButton()->click();
    if (!check(nav_requests.back() == QStringLiteral("/home/demo"),
            "Up button must request parent path")) return false;

    return true;
}

bool testSortingAndFiltering() {
    FilePaneWidget pane(FilePaneWidget::Side::Local, QStringLiteral("本机文件"));
    pane.resize(520, 480);

    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo")},
        {QStringLiteral("parent"), QStringLiteral("/home")},
        {QStringLiteral("loading"), false},
    });

    QJsonArray rows;
    rows.append(makeRow(QStringLiteral("folder_b"), true, 0, 100, QStringLiteral("文件夹"), QStringLiteral("2026-01-01 00:01")));
    rows.append(makeRow(QStringLiteral("folder_a"), true, 0, 200, QStringLiteral("文件夹"), QStringLiteral("2026-01-01 00:02")));
    rows.append(makeRow(QStringLiteral(".env"), false, 12, 50, QStringLiteral("12 B"), QStringLiteral("2026-01-01 00:00")));
    rows.append(makeRow(QStringLiteral("file2.txt"), false, 2000, 300, QStringLiteral("2.0 KB"), QStringLiteral("2026-01-01 00:03")));
    rows.append(makeRow(QStringLiteral("file10.txt"), false, 500, 150, QStringLiteral("500 B"), QStringLiteral("2026-01-01 00:01")));
    pane.setEntries(rows);

    auto namesInTree = [&]() {
        QStringList list;
        for (int i = 0; i < pane.treeWidget()->topLevelItemCount(); ++i) {
            list.append(pane.treeWidget()->topLevelItem(i)->text(0));
        }
        return list;
    };

    if (!check(pane.visibleRowCount() == 4, "Dotfile '.env' should be hidden by default")) return false;
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_a"), QStringLiteral("folder_b"),
            QStringLiteral("file2.txt"), QStringLiteral("file10.txt")},
            "Name ascending sort must put folders first and sort file2.txt before file10.txt")) return false;

    pane.toggleShowHidden();
    if (!check(pane.visibleRowCount() == 5, "toggleShowHidden must reveal '.env'")) return false;
    pane.toggleShowHidden();
    if (!check(pane.visibleRowCount() == 4, "toggleShowHidden again must hide '.env'")) return false;

    pane.treeWidget()->sortByColumn(0, Qt::DescendingOrder);
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_b"), QStringLiteral("folder_a"),
            QStringLiteral("file10.txt"), QStringLiteral("file2.txt")},
            "Name descending sort must keep folders above files")) return false;

    pane.treeWidget()->sortByColumn(1, Qt::AscendingOrder);
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_a"), QStringLiteral("folder_b"),
            QStringLiteral("file10.txt"), QStringLiteral("file2.txt")},
            "Size ascending sort must compare numerically (500 < 2000) with folders first")) return false;

    pane.treeWidget()->sortByColumn(1, Qt::DescendingOrder);
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_b"), QStringLiteral("folder_a"),
            QStringLiteral("file2.txt"), QStringLiteral("file10.txt")},
            "Size descending sort must compare numerically (2000 > 500) with folders first")) return false;

    pane.treeWidget()->sortByColumn(2, Qt::AscendingOrder);
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_b"), QStringLiteral("folder_a"),
            QStringLiteral("file10.txt"), QStringLiteral("file2.txt")},
            "Mtime ascending sort must compare numerically with folders first")) return false;

    pane.treeWidget()->sortByColumn(2, Qt::DescendingOrder);
    if (!check(namesInTree() == QStringList{QStringLiteral("folder_a"), QStringLiteral("folder_b"),
            QStringLiteral("file2.txt"), QStringLiteral("file10.txt")},
            "Mtime descending sort must compare numerically with folders first")) return false;

    // Selection preservation on identical refresh + selection summary.
    pane.selectEntryNames({QStringLiteral("file2.txt")});
    if (!check(pane.selectedNames() == QStringList{QStringLiteral("file2.txt")},
            "selectEntryNames must select file2.txt")) return false;
    if (!check(pane.summaryLabel()->text().contains(QStringLiteral("已选 1 个文件"))
            && pane.summaryLabel()->text().contains(QStringLiteral("2.0")),
            "Summary label must display selected count and bytes")) return false;
    pane.setEntries(rows);
    if (!check(pane.selectedNames() == QStringList{QStringLiteral("file2.txt")},
            "Identical refresh must preserve selection")) return false;

    // Inline filter bar filters rows and resets on directory arrival.
    pane.toggleFilterBar();
    pane.filterEdit()->setText(QStringLiteral("10"));
    if (!check(pane.visibleRowCount() == 1 && namesInTree() == QStringList{QStringLiteral("file10.txt")},
            "Filter bar must narrow visible rows")) return false;

    pane.setPaneState({
        {QStringLiteral("path"), QStringLiteral("/home/demo/Sub")},
        {QStringLiteral("parent"), QStringLiteral("/home/demo")},
        {QStringLiteral("loading"), false},
    });
    if (!check(pane.filterEdit()->text().isEmpty(),
            "Directory navigation arrival must reset inline filter bar")) return false;

    return true;
}

bool testDialogConflictsDndAndQueue() {
    struct RecordedEvent {
        QString control;
        QString event;
        QJsonObject payload;
    };
    std::vector<RecordedEvent> events;

    QJsonObject spec;
    spec.insert(QStringLiteral("title"), QStringLiteral("文件传输 · 测试设备"));
    FileTransferDialog dlg(1, spec, QStringLiteral("测试设备"),
        [&](uint32_t, const QString& ctrl, const QString& ev, const QByteArray& json) {
            events.push_back({ctrl, ev, QJsonDocument::fromJson(json).object()});
        },
        [](uint32_t, bool) {});
    dlg.resize(980, 640);
    dlg.show();
    QApplication::processEvents();

    QJsonObject init_patch;
    QJsonObject controls;
    controls.insert(QStringLiteral("local_pane"), QJsonObject{
        {QStringLiteral("path"), QStringLiteral("/local")},
        {QStringLiteral("parent"), QStringLiteral("/")},
        {QStringLiteral("loading"), false},
    });
    controls.insert(QStringLiteral("remote_pane"), QJsonObject{
        {QStringLiteral("path"), QStringLiteral("/remote")},
        {QStringLiteral("parent"), QStringLiteral("/")},
        {QStringLiteral("loading"), false},
        {QStringLiteral("ready"), true},
    });
    controls.insert(QStringLiteral("local_table"), QJsonObject{
        {QStringLiteral("rows"), QJsonArray{
            makeRow(QStringLiteral("alpha.txt"), false, 100, 10, QStringLiteral("100 B"), QStringLiteral("01:00")),
            makeRow(QStringLiteral("beta.txt"), false, 200, 20, QStringLiteral("200 B"), QStringLiteral("02:00")),
        }},
    });
    controls.insert(QStringLiteral("remote_table"), QJsonObject{
        {QStringLiteral("rows"), QJsonArray{
            makeRow(QStringLiteral("alpha.txt"), false, 50, 5, QStringLiteral("50 B"), QStringLiteral("00:30")),
        }},
    });
    init_patch.insert(QStringLiteral("controls"), controls);
    dlg.applyPatch(init_patch);

    dlg.localPane()->selectEntryNames({QStringLiteral("alpha.txt"), QStringLiteral("beta.txt")});

    // 1. Conflict cancel
    dlg.setConflictHandler([](const QStringList& conflicts, bool to_remote) {
        if (!to_remote || conflicts != QStringList{QStringLiteral("alpha.txt")}) {
            return FileTransferDialog::ConflictDecision::cancel;
        }
        return FileTransferDialog::ConflictDecision::cancel;
    });
    dlg.localPane()->transferButton()->click();
    if (!check(events.empty() && dlg.statusLabel()->text().contains(QStringLiteral("取消")),
            "Conflict cancel must abort upload without emitting event")) return false;

    // 2. Conflict skip
    dlg.setConflictHandler([](const QStringList&, bool) {
        return FileTransferDialog::ConflictDecision::skip;
    });
    dlg.localPane()->transferButton()->click();
    if (!check(events.size() == 1 && events.back().control == QStringLiteral("upload_btn"),
            "Conflict skip must still emit upload_btn for remaining items")) return false;
    if (!check(events.back().payload.value(QStringLiteral("values")).toObject()
            .value(QStringLiteral("local_table")).toArray() == QJsonArray{QStringLiteral("beta.txt")},
            "Conflict skip must filter out colliding 'alpha.txt'")) return false;

    // 3. Conflict overwrite
    dlg.setConflictHandler([](const QStringList&, bool) {
        return FileTransferDialog::ConflictDecision::overwrite;
    });
    dlg.localPane()->transferButton()->click();
    if (!check(events.size() == 2
            && events.back().payload.value(QStringLiteral("values")).toObject()
                .value(QStringLiteral("local_table")).toArray().size() == 2,
            "Conflict overwrite must send all selected entries")) return false;

    // 4. External file drop onto remote tree with skip handler
    dlg.setConflictHandler([](const QStringList&, bool) {
        return FileTransferDialog::ConflictDecision::skip;
    });
    const QString drop_alpha = QDir::tempPath() + QStringLiteral("/alpha.txt");
    const QString drop_delta = QDir::tempPath() + QStringLiteral("/delta.txt");
    QMimeData ext_mime;
    ext_mime.setUrls({QUrl::fromLocalFile(drop_alpha), QUrl::fromLocalFile(drop_delta)});
    QWidget* remote_vp = dlg.remotePane()->treeWidget()->viewport();
    const QPoint drop_pos = remote_vp->rect().center();
    QDragEnterEvent ext_enter(drop_pos, Qt::CopyAction, &ext_mime, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(remote_vp, &ext_enter);
    QDropEvent ext_drop(drop_pos, Qt::CopyAction, &ext_mime, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(remote_vp, &ext_drop);
    if (!check(events.size() == 3
            && events.back().control == QStringLiteral("upload_paths")
            && events.back().event == QStringLiteral("drop")
            && events.back().payload.value(QStringLiteral("paths")).toArray()
                == QJsonArray{QDir::cleanPath(drop_delta)},
            "External drop onto remote pane must emit upload_paths/drop filtered for skip conflicts")) return false;

    // 5. Internal cross-pane drop from remote to local
    dlg.setConflictHandler([](const QStringList&, bool) {
        return FileTransferDialog::ConflictDecision::overwrite;
    });
    QMimeData internal_mime;
    internal_mime.setData(QStringLiteral("application/x-p2premote-file-pane"),
        QJsonDocument(QJsonObject{
            {QStringLiteral("side"), QStringLiteral("remote")},
            {QStringLiteral("names"), QJsonArray{QStringLiteral("alpha.txt")}},
        }).toJson(QJsonDocument::Compact));
    QWidget* local_vp = dlg.localPane()->treeWidget()->viewport();
    QDragEnterEvent int_enter(local_vp->rect().center(), Qt::CopyAction, &internal_mime, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(local_vp, &int_enter);
    QDropEvent int_drop(local_vp->rect().center(), Qt::CopyAction, &internal_mime, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(local_vp, &int_drop);
    if (!check(events.size() == 4
            && events.back().control == QStringLiteral("download_btn")
            && events.back().payload.value(QStringLiteral("values")).toObject()
                .value(QStringLiteral("remote_table")).toArray() == QJsonArray{QStringLiteral("alpha.txt")},
            "Cross-pane drop from remote to local must emit download_btn")) return false;

    // 6. transfer_state & expandable queue drawer
    QJsonObject state_patch;
    QJsonObject state_controls;
    state_controls.insert(QStringLiteral("transfer_state"), QJsonObject{
        {QStringLiteral("busy"), true},
        {QStringLiteral("scanning"), false},
        {QStringLiteral("pacing"), true},
        {QStringLiteral("active"), QJsonObject{
            {QStringLiteral("id"), 1},
            {QStringLiteral("qid"), 1},
            {QStringLiteral("dir"), QStringLiteral("upload")},
            {QStringLiteral("name"), QStringLiteral("big.iso")},
            {QStringLiteral("done"), 524288.0},
            {QStringLiteral("total"), 1048576.0},
            {QStringLiteral("percent"), 50},
            {QStringLiteral("bps"), 262144.0},
            {QStringLiteral("eta_sec"), 2},
        }},
        {QStringLiteral("queue"), QJsonArray{
            QJsonObject{
                {QStringLiteral("id"), 99},
                {QStringLiteral("kind"), QStringLiteral("upload_file")},
                {QStringLiteral("dir"), QStringLiteral("upload")},
                {QStringLiteral("name"), QStringLiteral("next.zip")},
                {QStringLiteral("size"), 2048.0},
            },
        }},
        {QStringLiteral("queue_total"), 1},
        {QStringLiteral("history"), QJsonArray{
            QJsonObject{
                {QStringLiteral("id"), 90},
                {QStringLiteral("dir"), QStringLiteral("download")},
                {QStringLiteral("name"), QStringLiteral("old.txt")},
                {QStringLiteral("size"), 100.0},
                {QStringLiteral("ok"), true},
                {QStringLiteral("message"), QStringLiteral("已下载：old.txt")},
            },
        }},
    });
    state_patch.insert(QStringLiteral("controls"), state_controls);
    dlg.applyPatch(state_patch);

    if (!check(dlg.progressBar()->value() == 50
            && dlg.pacingBadge()->isVisible()
            && dlg.cancelButton()->isEnabled()
            && dlg.statusLabel()->text().contains(QStringLiteral("big.iso"))
            && dlg.statusLabel()->text().contains(QStringLiteral("2 秒"))
            && dlg.queueToggleButton()->text().contains(QStringLiteral("2")),
            "transfer_state must update progress, pacing badge, cancel button, ETA status, and queue button")) return false;

    dlg.queueToggleButton()->click();
    QApplication::processEvents();
    if (!check(dlg.queueDrawer()->isVisible() && dlg.queueTree()->topLevelItemCount() == 3,
            "Expanding queue drawer must show active + queued + history rows")) return false;

    auto* rm_btn = qobject_cast<QPushButton*>(dlg.queueTree()->itemWidget(dlg.queueTree()->topLevelItem(1), 3));
    if (!check(rm_btn != nullptr, "Queued item row must have remove button")) return false;
    rm_btn->click();
    if (!check(events.size() == 5
            && events.back().control == QStringLiteral("queue_remove")
            && events.back().payload.value(QStringLiteral("id")).toInt() == 99,
            "Clicking remove button must emit queue_remove with item id")) return false;

    QPushButton* clear_btn = nullptr;
    for (auto* btn : dlg.queueDrawer()->findChildren<QPushButton*>()) {
        if (btn->text() == QStringLiteral("清空记录")) {
            clear_btn = btn;
            break;
        }
    }
    if (!check(clear_btn != nullptr && clear_btn->isEnabled(), "Clear history button must exist and be enabled")) return false;
    clear_btn->click();
    if (!check(events.size() == 6 && events.back().control == QStringLiteral("history_clear"),
            "Clicking clear history must emit history_clear")) return false;

    dlg.cancelButton()->click();
    if (!check(events.size() == 7 && events.back().control == QStringLiteral("cancel_btn"),
            "Clicking cancel button must emit cancel_btn")) return false;

    dlg.closeProgrammatically();
    return true;
}

bool testOffscreenThemesRender() {
    const QStringList themes = {
        QStringLiteral("dark"),
        QStringLiteral("midnight"),
        QStringLiteral("light"),
    };
    for (const auto& theme_name : themes) {
        AppSettingsData settings;
        settings.theme = theme_name;
        settings.accent = theme_name == QStringLiteral("light") ? QStringLiteral("emerald") : QStringLiteral("blue");
        AppTheme::apply(settings);

        QJsonObject spec;
        spec.insert(QStringLiteral("title"), QStringLiteral("文件传输 · ") + theme_name);
        FileTransferDialog dlg(2, spec, theme_name,
            [](uint32_t, const QString&, const QString&, const QByteArray&) {},
            [](uint32_t, bool) {});
        dlg.resize(980, 660);
        dlg.show();

        QJsonObject patch;
        patch.insert(QStringLiteral("controls"), QJsonObject{
            {QStringLiteral("local_pane"), QJsonObject{
                {QStringLiteral("path"), QStringLiteral("C:\\Users\\Demo\\Desktop")},
                {QStringLiteral("parent"), QStringLiteral("C:\\Users\\Demo")},
                {QStringLiteral("loading"), false},
            }},
            {QStringLiteral("remote_pane"), QJsonObject{
                {QStringLiteral("path"), QStringLiteral("/home/remote")},
                {QStringLiteral("parent"), QStringLiteral("/home")},
                {QStringLiteral("loading"), false},
                {QStringLiteral("ready"), true},
            }},
            {QStringLiteral("local_table"), QJsonObject{
                {QStringLiteral("rows"), QJsonArray{
                    makeRow(QStringLiteral("Docs"), true, 0, 100, QStringLiteral("文件夹"), QStringLiteral("2026-01-01 08:00")),
                    makeRow(QStringLiteral("report.pdf"), false, 4096, 200, QStringLiteral("4.0 KB"), QStringLiteral("2026-01-01 09:00")),
                }},
            }},
            {QStringLiteral("remote_table"), QJsonObject{
                {QStringLiteral("rows"), QJsonArray{
                    makeRow(QStringLiteral("builds"), true, 0, 100, QStringLiteral("文件夹"), QStringLiteral("2026-01-01 08:00")),
                    makeRow(QStringLiteral("app.tar.gz"), false, 1048576, 200, QStringLiteral("1.0 MB"), QStringLiteral("2026-01-01 09:30")),
                }},
            }},
        });
        dlg.applyPatch(patch);
        dlg.queueToggleButton()->click();
        QApplication::processEvents();

        QImage rendered(dlg.size(), QImage::Format_ARGB32_Premultiplied);
        rendered.fill(Qt::transparent);
        dlg.render(&rendered);
        if (!check(imageHasVariation(rendered), "Offscreen theme render must produce visible pixels")) return false;
        dlg.closeProgrammatically();
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    AppTheme::apply(AppSettingsData{});

    if (!testPathHelpers()) return 1;
    if (!testFilePathBar()) return 1;
    if (!testPaneNavigationAndHistory()) return 1;
    if (!testSortingAndFiltering()) return 1;
    if (!testDialogConflictsDndAndQueue()) return 1;
    if (!testOffscreenThemesRender()) return 1;
    return 0;
}
