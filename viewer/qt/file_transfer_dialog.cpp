#include "file_transfer_dialog.h"
#include "app_theme.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFileInfo>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStyle>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace {

constexpr char kInternalDragMime[] = "application/x-p2premote-file-pane";

enum ItemRoles {
    NameRole = Qt::UserRole,
    IsDirRole = Qt::UserRole + 1,
    SizeRole = Qt::UserRole + 2,
    MtimeRole = Qt::UserRole + 3,
    SizeTextRole = Qt::UserRole + 4,
    MtimeTextRole = Qt::UserRole + 5,
};

enum class VectorIconKind {
    Back,
    Forward,
    Up,
    Refresh,
    NewFolder,
    Filter,
    More,
    Dropdown,
    Edit,
    CloseSmall,
    Folder,
    Desktop,
    Downloads,
    Home,
    Drive,
    FileGeneric,
    FileImage,
    FileArchive,
    FileCode,
    FileApp,
};

QString normalizedElide(const QString& text, int max_chars = 46) {
    if (text.size() <= max_chars) return text;
    return QStringLiteral("…") + text.right(max_chars - 1);
}

QString stripTrailingSeparators(const QString& path, bool windows_style) {
    QString out = path;
    const QChar sep = windows_style ? u'\\' : u'/';
    if (windows_style) {
        out.replace(u'/', u'\\');
        if (out.startsWith(QStringLiteral("\\\\"))) {
            while (out.size() > 2 && out.endsWith(sep)) {
                // Keep share root \\server\share without trailing slash.
                const QString body = out.mid(2);
                if (body.count(u'\\') <= 1) break;
                out.chop(1);
            }
            return out;
        }
        if (out.size() == 2 && out[0].isLetter() && out[1] == u':') {
            return out[0].toUpper() + QStringLiteral(":\\");
        }
        if (out.size() >= 3 && out[0].isLetter() && out[1] == u':' && out[2] == u'\\') {
            out[0] = out[0].toUpper();
            while (out.size() > 3 && out.endsWith(sep)) out.chop(1);
            return out;
        }
    } else {
        while (out.contains(QStringLiteral("//"))) {
            out.replace(QStringLiteral("//"), QStringLiteral("/"));
        }
        while (out.size() > 1 && out.endsWith(u'/')) out.chop(1);
    }
    return out;
}

bool isWindowsStylePath(const QString& path) {
    if (path.size() >= 2 && path[0].isLetter() && path[1] == u':') return true;
    return path.startsWith(QStringLiteral("\\\\")) || path.startsWith(QStringLiteral("//"));
}

int naturalCompare(const QString& a, const QString& b) {
    int ia = 0;
    int ib = 0;
    const int na = a.size();
    const int nb = b.size();
    while (ia < na && ib < nb) {
        const QChar ca = a[ia];
        const QChar cb = b[ib];
        if (ca.isDigit() && cb.isDigit()) {
            while (ia < na && a[ia] == u'0') ++ia;
            while (ib < nb && b[ib] == u'0') ++ib;
            int enda = ia;
            while (enda < na && a[enda].isDigit()) ++enda;
            int endb = ib;
            while (endb < nb && b[endb].isDigit()) ++endb;
            const int lena = enda - ia;
            const int lenb = endb - ib;
            if (lena != lenb) return lena < lenb ? -1 : 1;
            for (int k = 0; k < lena; ++k) {
                if (a[ia + k] != b[ib + k]) return a[ia + k] < b[ib + k] ? -1 : 1;
            }
            ia = enda;
            ib = endb;
            continue;
        }
        const QChar la = ca.toCaseFolded();
        const QChar lb = cb.toCaseFolded();
        if (la != lb) return la < lb ? -1 : 1;
        ++ia;
        ++ib;
    }
    if (ia != na || ib != nb) return ia == na ? -1 : 1;
    return QString::compare(a, b, Qt::CaseSensitive);
}

QIcon makeVectorIcon(VectorIconKind kind) {
    const auto& theme = AppTheme::current();
    const QColor ink(theme.text_secondary);
    const QColor ink_strong(theme.text);
    const QColor accent(theme.accent);
    const QColor folder_fill(theme.is_dark ? QStringLiteral("#eab308") : QStringLiteral("#d97706"));
    const QColor image_fill(QStringLiteral("#38bdf8"));
    const QColor archive_fill(QStringLiteral("#a78bfa"));
    const QColor code_fill(QStringLiteral("#34d399"));

    auto render_at = [&](int dpr) {
        const int sz = 16 * dpr;
        QPixmap pm(sz, sz);
        pm.fill(Qt::transparent);
        pm.setDevicePixelRatio(static_cast<qreal>(dpr));

        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(ink, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);

        switch (kind) {
        case VectorIconKind::Back:
            p.drawLine(QPointF(12.5, 8.0), QPointF(3.5, 8.0));
            p.drawLine(QPointF(7.5, 4.0), QPointF(3.5, 8.0));
            p.drawLine(QPointF(7.5, 12.0), QPointF(3.5, 8.0));
            break;
        case VectorIconKind::Forward:
            p.drawLine(QPointF(3.5, 8.0), QPointF(12.5, 8.0));
            p.drawLine(QPointF(8.5, 4.0), QPointF(12.5, 8.0));
            p.drawLine(QPointF(8.5, 12.0), QPointF(12.5, 8.0));
            break;
        case VectorIconKind::Up:
            p.drawLine(QPointF(8.0, 12.5), QPointF(8.0, 3.5));
            p.drawLine(QPointF(4.0, 7.5), QPointF(8.0, 3.5));
            p.drawLine(QPointF(12.0, 7.5), QPointF(8.0, 3.5));
            break;
        case VectorIconKind::Refresh: {
            QPainterPath arc;
            arc.arcMoveTo(QRectF(3.0, 3.0, 10.0, 10.0), 40.0);
            arc.arcTo(QRectF(3.0, 3.0, 10.0, 10.0), 40.0, 285.0);
            p.drawPath(arc);
            p.drawLine(QPointF(11.8, 2.5), QPointF(12.3, 5.5));
            p.drawLine(QPointF(9.3, 5.2), QPointF(12.3, 5.5));
            break;
        }
        case VectorIconKind::NewFolder: {
            QPainterPath fp;
            fp.moveTo(2.0, 4.5);
            fp.lineTo(2.0, 12.5);
            fp.lineTo(14.0, 12.5);
            fp.lineTo(14.0, 5.5);
            fp.lineTo(8.0, 5.5);
            fp.lineTo(6.5, 3.5);
            fp.lineTo(2.0, 3.5);
            fp.closeSubpath();
            p.drawPath(fp);
            p.drawLine(QPointF(8.0, 7.2), QPointF(8.0, 10.8));
            p.drawLine(QPointF(6.2, 9.0), QPointF(9.8, 9.0));
            break;
        }
        case VectorIconKind::Filter: {
            QPainterPath path;
            path.moveTo(2.5, 3.5);
            path.lineTo(13.5, 3.5);
            path.lineTo(9.2, 8.2);
            path.lineTo(9.2, 12.5);
            path.lineTo(6.8, 13.5);
            path.lineTo(6.8, 8.2);
            path.closeSubpath();
            p.drawPath(path);
            break;
        }
        case VectorIconKind::More:
            p.setPen(Qt::NoPen);
            p.setBrush(ink);
            p.drawEllipse(QPointF(3.5, 8.0), 1.3, 1.3);
            p.drawEllipse(QPointF(8.0, 8.0), 1.3, 1.3);
            p.drawEllipse(QPointF(12.5, 8.0), 1.3, 1.3);
            break;
        case VectorIconKind::Dropdown:
            p.drawLine(QPointF(4.5, 6.2), QPointF(8.0, 9.8));
            p.drawLine(QPointF(11.5, 6.2), QPointF(8.0, 9.8));
            break;
        case VectorIconKind::Edit:
            p.drawLine(QPointF(10.8, 3.0), QPointF(13.0, 5.2));
            p.drawLine(QPointF(3.2, 10.6), QPointF(10.8, 3.0));
            p.drawLine(QPointF(5.4, 12.8), QPointF(13.0, 5.2));
            p.drawLine(QPointF(3.2, 10.6), QPointF(2.8, 13.2));
            p.drawLine(QPointF(2.8, 13.2), QPointF(5.4, 12.8));
            break;
        case VectorIconKind::CloseSmall:
            p.drawLine(QPointF(4.5, 4.5), QPointF(11.5, 11.5));
            p.drawLine(QPointF(11.5, 4.5), QPointF(4.5, 11.5));
            break;
        case VectorIconKind::Folder: {
            QPainterPath fp;
            fp.moveTo(2.0, 4.0);
            fp.lineTo(6.4, 4.0);
            fp.lineTo(7.8, 5.6);
            fp.lineTo(14.0, 5.6);
            fp.lineTo(14.0, 12.6);
            fp.lineTo(2.0, 12.6);
            fp.closeSubpath();
            p.setPen(QPen(folder_fill, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QColor fill = folder_fill;
            fill.setAlpha(48);
            p.setBrush(fill);
            p.drawPath(fp);
            break;
        }
        case VectorIconKind::Desktop:
            p.setPen(QPen(accent, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawRoundedRect(QRectF(2.0, 3.0, 12.0, 8.5), 1.5, 1.5);
            p.drawLine(QPointF(5.5, 13.2), QPointF(10.5, 13.2));
            p.drawLine(QPointF(8.0, 11.5), QPointF(8.0, 13.2));
            break;
        case VectorIconKind::Downloads:
            p.setPen(QPen(accent, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawLine(QPointF(8.0, 2.5), QPointF(8.0, 10.5));
            p.drawLine(QPointF(5.0, 7.8), QPointF(8.0, 10.8));
            p.drawLine(QPointF(11.0, 7.8), QPointF(8.0, 10.8));
            p.drawLine(QPointF(3.0, 13.2), QPointF(13.0, 13.2));
            break;
        case VectorIconKind::Home: {
            p.setPen(QPen(accent, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath hp;
            hp.moveTo(2.2, 7.8);
            hp.lineTo(8.0, 2.8);
            hp.lineTo(13.8, 7.8);
            hp.lineTo(12.2, 7.8);
            hp.lineTo(12.2, 13.2);
            hp.lineTo(3.8, 13.2);
            hp.lineTo(3.8, 7.8);
            hp.closeSubpath();
            p.drawPath(hp);
            break;
        }
        case VectorIconKind::Drive:
            p.setPen(QPen(ink_strong, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawRoundedRect(QRectF(2.2, 4.0, 11.6, 8.0), 1.8, 1.8);
            p.drawLine(QPointF(2.5, 9.2), QPointF(13.5, 9.2));
            p.drawEllipse(QPointF(11.0, 10.6), 0.7, 0.7);
            break;
        case VectorIconKind::FileImage:
        case VectorIconKind::FileArchive:
        case VectorIconKind::FileCode:
        case VectorIconKind::FileApp:
        case VectorIconKind::FileGeneric: {
            const QColor stroke = kind == VectorIconKind::FileImage ? image_fill
                : kind == VectorIconKind::FileArchive ? archive_fill
                : kind == VectorIconKind::FileCode ? code_fill
                : kind == VectorIconKind::FileApp ? accent
                : ink;
            p.setPen(QPen(stroke, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath doc;
            doc.moveTo(3.5, 2.2);
            doc.lineTo(9.8, 2.2);
            doc.lineTo(12.8, 5.2);
            doc.lineTo(12.8, 13.8);
            doc.lineTo(3.5, 13.8);
            doc.closeSubpath();
            p.drawPath(doc);
            p.drawLine(QPointF(9.6, 2.4), QPointF(9.6, 5.4));
            p.drawLine(QPointF(9.6, 5.4), QPointF(12.6, 5.4));
            if (kind == VectorIconKind::FileCode) {
                p.drawLine(QPointF(5.5, 9.0), QPointF(10.5, 9.0));
                p.drawLine(QPointF(5.5, 11.2), QPointF(9.0, 11.2));
            } else if (kind == VectorIconKind::FileImage) {
                p.drawLine(QPointF(5.0, 11.8), QPointF(7.4, 9.0));
                p.drawLine(QPointF(7.4, 9.0), QPointF(11.0, 11.8));
            } else if (kind == VectorIconKind::FileArchive) {
                p.drawLine(QPointF(8.0, 6.2), QPointF(8.0, 11.8));
                p.drawLine(QPointF(6.5, 8.0), QPointF(9.5, 8.0));
                p.drawLine(QPointF(6.5, 10.2), QPointF(9.5, 10.2));
            } else if (kind == VectorIconKind::FileApp) {
                p.drawLine(QPointF(5.5, 8.5), QPointF(7.5, 10.2));
                p.drawLine(QPointF(7.5, 10.2), QPointF(5.5, 11.8));
                p.drawLine(QPointF(8.4, 11.8), QPointF(10.5, 11.8));
            }
            break;
        }
        }
        return pm;
    };

    QIcon icon;
    icon.addPixmap(render_at(1));
    icon.addPixmap(render_at(2));
    return icon;
}

VectorIconKind fileIconKindForName(const QString& name) {
    const int dot = name.lastIndexOf(u'.');
    if (dot < 0 || dot + 1 >= name.size()) return VectorIconKind::FileGeneric;
    const QString ext = name.mid(dot + 1).toLower();
    if (ext == QLatin1String("png") || ext == QLatin1String("jpg") || ext == QLatin1String("jpeg")
        || ext == QLatin1String("gif") || ext == QLatin1String("bmp") || ext == QLatin1String("webp")
        || ext == QLatin1String("svg") || ext == QLatin1String("ico")) {
        return VectorIconKind::FileImage;
    }
    if (ext == QLatin1String("zip") || ext == QLatin1String("7z") || ext == QLatin1String("tar")
        || ext == QLatin1String("gz") || ext == QLatin1String("xz") || ext == QLatin1String("bz2")
        || ext == QLatin1String("rar") || ext == QLatin1String("zst")) {
        return VectorIconKind::FileArchive;
    }
    if (ext == QLatin1String("c") || ext == QLatin1String("cc") || ext == QLatin1String("cpp")
        || ext == QLatin1String("h") || ext == QLatin1String("hpp") || ext == QLatin1String("lua")
        || ext == QLatin1String("py") || ext == QLatin1String("js") || ext == QLatin1String("ts")
        || ext == QLatin1String("json") || ext == QLatin1String("md") || ext == QLatin1String("txt")
        || ext == QLatin1String("log") || ext == QLatin1String("ini") || ext == QLatin1String("conf")
        || ext == QLatin1String("yaml") || ext == QLatin1String("yml") || ext == QLatin1String("xml")) {
        return VectorIconKind::FileCode;
    }
    if (ext == QLatin1String("exe") || ext == QLatin1String("msi") || ext == QLatin1String("bat")
        || ext == QLatin1String("cmd") || ext == QLatin1String("ps1") || ext == QLatin1String("sh")
        || ext == QLatin1String("appimage") || ext == QLatin1String("deb") || ext == QLatin1String("rpm")) {
        return VectorIconKind::FileApp;
    }
    return VectorIconKind::FileGeneric;
}

class FileTreeItem final : public QTreeWidgetItem {
public:
    bool operator<(const QTreeWidgetItem& other) const override {
        const bool self_dir = data(0, IsDirRole).toBool();
        const bool other_dir = other.data(0, IsDirRole).toBool();
        const auto* tw = treeWidget();
        const Qt::SortOrder order = tw ? tw->header()->sortIndicatorOrder() : Qt::AscendingOrder;
        if (self_dir != other_dir) {
            return order == Qt::AscendingOrder ? self_dir : !self_dir;
        }
        const int col = tw ? tw->sortColumn() : 0;
        if (col == 1) {
            const qint64 a = data(0, SizeRole).toLongLong();
            const qint64 b = other.data(0, SizeRole).toLongLong();
            if (a != b) return a < b;
        } else if (col == 2) {
            const qint64 a = data(0, MtimeRole).toLongLong();
            const qint64 b = other.data(0, MtimeRole).toLongLong();
            if (a != b) return a < b;
        }
        return naturalCompare(data(0, NameRole).toString(), other.data(0, NameRole).toString()) < 0;
    }
};

} // namespace

class FileTreeWidget final : public QTreeWidget {
public:
    using DropValidateFn = std::function<bool(const QMimeData*, bool& external_files, FilePaneWidget::Side& source_side)>;
    using DropHandleFn = std::function<void(const QMimeData*)>;
    using DropStateFn = std::function<void(bool)>;
    using DragNamesFn = std::function<QStringList()>;

    FileTreeWidget(FilePaneWidget::Side side, QWidget* parent)
        : QTreeWidget(parent), side_(side) {
        setObjectName(QStringLiteral("ftFileTree"));
        setRootIsDecorated(false);
        setItemsExpandable(false);
        setAllColumnsShowFocus(true);
        setAlternatingRowColors(true);
        setUniformRowHeights(true);
        setSelectionBehavior(QAbstractItemView::SelectRows);
        setSelectionMode(QAbstractItemView::ExtendedSelection);
        setContextMenuPolicy(Qt::CustomContextMenu);
        setDragEnabled(true);
        setAcceptDrops(true);
        viewport()->setAcceptDrops(true);
        setDragDropMode(QAbstractItemView::DragDrop);
        setDefaultDropAction(Qt::CopyAction);
        setDropIndicatorShown(false);
    }

    DropValidateFn on_can_drop;
    DropHandleFn on_drop;
    DropStateFn on_drop_highlight;
    DragNamesFn selected_names_fn;

protected:
    void startDrag(Qt::DropActions) override {
        if (!selected_names_fn) return;
        const QStringList names = selected_names_fn();
        if (names.isEmpty()) return;

        QJsonObject payload;
        payload.insert(QStringLiteral("side"),
            side_ == FilePaneWidget::Side::Local ? QStringLiteral("local") : QStringLiteral("remote"));
        payload.insert(QStringLiteral("names"), QJsonArray::fromStringList(names));

        auto* mime = new QMimeData;
        mime->setData(QString::fromLatin1(kInternalDragMime), QJsonDocument(payload).toJson(QJsonDocument::Compact));

        auto* drag = new QDrag(this);
        drag->setMimeData(mime);

        const QString badge_text = names.size() == 1
            ? names.first()
            : QStringLiteral("%1 个项目").arg(names.size());
        const QFontMetrics fm(font());
        const int w = std::clamp(fm.horizontalAdvance(badge_text) + 22, 72, 240);
        const int h = 28;
        QPixmap pm(w, h);
        pm.fill(Qt::transparent);
        const auto& theme = AppTheme::current();
        QPainter painter(&pm);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(QPen(QColor(theme.accent), 1.2));
        painter.setBrush(QColor(theme.surface));
        painter.drawRoundedRect(QRectF(0.5, 0.5, w - 1.0, h - 1.0), 6.0, 6.0);
        painter.setPen(QColor(theme.text));
        painter.drawText(QRect(10, 0, w - 20, h), Qt::AlignVCenter | Qt::AlignLeft,
            fm.elidedText(badge_text, Qt::ElideMiddle, w - 20));
        drag->setPixmap(pm);
        drag->exec(Qt::CopyAction);
    }

    void dragEnterEvent(QDragEnterEvent* event) override {
        if (accepts(event->mimeData())) {
            event->setDropAction(Qt::CopyAction);
            event->acceptProposedAction();
            if (on_drop_highlight) on_drop_highlight(true);
            return;
        }
        event->ignore();
    }

    void dragMoveEvent(QDragMoveEvent* event) override {
        if (accepts(event->mimeData())) {
            event->setDropAction(Qt::CopyAction);
            event->acceptProposedAction();
            return;
        }
        event->ignore();
    }

    void dragLeaveEvent(QDragLeaveEvent* event) override {
        if (on_drop_highlight) on_drop_highlight(false);
        QTreeWidget::dragLeaveEvent(event);
    }

    void dropEvent(QDropEvent* event) override {
        if (on_drop_highlight) on_drop_highlight(false);
        if (!accepts(event->mimeData())) {
            event->ignore();
            return;
        }
        event->setDropAction(Qt::CopyAction);
        event->acceptProposedAction();
        if (on_drop) on_drop(event->mimeData());
    }

private:
    bool accepts(const QMimeData* mime) const {
        if (!mime || !on_can_drop) return false;
        bool external = false;
        FilePaneWidget::Side src = FilePaneWidget::Side::Local;
        return on_can_drop(mime, external, src);
    }

    FilePaneWidget::Side side_;
};

// ============================================================================
// Pure Path Helpers
// ============================================================================

QString normalizeFilePanePath(const QString& path) {
    QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return {};
    return stripTrailingSeparators(trimmed, isWindowsStylePath(trimmed));
}

QVector<FileBreadcrumbSegment> splitPathBreadcrumbs(const QString& raw_path) {
    QVector<FileBreadcrumbSegment> out;
    const QString path = normalizeFilePanePath(raw_path);
    if (path.isEmpty()) return out;

    if (isWindowsStylePath(path)) {
        if (path.startsWith(QStringLiteral("\\\\"))) {
            const QString rest = path.mid(2);
            const QStringList parts = rest.split(u'\\', Qt::SkipEmptyParts);
            if (parts.isEmpty()) return out;
            if (parts.size() == 1) {
                out.push_back({QStringLiteral("\\\\") + parts[0], QStringLiteral("\\\\") + parts[0]});
                return out;
            }
            const QString root = QStringLiteral("\\\\") + parts[0] + QStringLiteral("\\") + parts[1];
            out.push_back({root, root});
            QString acc = root;
            for (int i = 2; i < parts.size(); ++i) {
                acc += u'\\' + parts[i];
                out.push_back({parts[i], acc});
            }
            return out;
        }
        const QString root = path.left(2).toUpper() + QStringLiteral("\\");
        out.push_back({root, root});
        const QString tail = path.mid(3);
        const QStringList parts = tail.split(u'\\', Qt::SkipEmptyParts);
        QString acc = root;
        for (const auto& part : parts) {
            if (!acc.endsWith(u'\\')) acc += u'\\';
            acc += part;
            out.push_back({part, acc});
        }
        return out;
    }

    out.push_back({QStringLiteral("/"), QStringLiteral("/")});
    const QStringList parts = path.split(u'/', Qt::SkipEmptyParts);
    QString acc;
    for (const auto& part : parts) {
        acc += u'/' + part;
        out.push_back({part, acc});
    }
    return out;
}

QVector<FileBreadcrumbSegment> ancestorPaths(const QString& path) {
    const auto crumbs = splitPathBreadcrumbs(path);
    QVector<FileBreadcrumbSegment> ancestors;
    if (crumbs.size() <= 1) return ancestors;
    for (int i = crumbs.size() - 2; i >= 0; --i) {
        ancestors.push_back(crumbs[i]);
    }
    return ancestors;
}

QString formatTransferBytes(qint64 bytes) {
    if (bytes < 0) return {};
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024) {
        return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 1);
    }
    if (bytes < 1024LL * 1024 * 1024) {
        return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
    }
    return QStringLiteral("%1 GB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

QString formatTransferDuration(int seconds) {
    if (seconds < 0) return {};
    if (seconds < 60) return QStringLiteral("%1 秒").arg(seconds);
    const int hours = seconds / 3600;
    const int mins = (seconds % 3600) / 60;
    const int secs = seconds % 60;
    if (hours > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hours)
            .arg(mins, 2, 10, QChar(u'0'))
            .arg(secs, 2, 10, QChar(u'0'));
    }
    return QStringLiteral("%1:%2").arg(mins, 2, 10, QChar(u'0')).arg(secs, 2, 10, QChar(u'0'));
}

// ============================================================================
// FilePathBar
// ============================================================================

FilePathBar::FilePathBar(QWidget* parent) : QFrame(parent) {
    setObjectName(QStringLiteral("ftPathBar"));
    setFrameShape(QFrame::NoFrame);

    layout_ = new QHBoxLayout(this);
    layout_->setContentsMargins(6, 2, 4, 2);
    layout_->setSpacing(2);

    crumb_host_ = new QWidget(this);
    crumb_layout_ = new QHBoxLayout(crumb_host_);
    crumb_layout_->setContentsMargins(0, 0, 0, 0);
    crumb_layout_->setSpacing(1);

    blank_area_ = new QWidget(crumb_host_);
    blank_area_->setCursor(Qt::IBeamCursor);
    blank_area_->installEventFilter(this);

    layout_->addWidget(crumb_host_, 1);

    edit_ = new QLineEdit(this);
    edit_->setObjectName(QStringLiteral("ftPathEdit"));
    edit_->hide();
    edit_->installEventFilter(this);
    layout_->addWidget(edit_, 1);

    edit_btn_ = new QToolButton(this);
    edit_btn_->setObjectName(QStringLiteral("ftPathIconBtn"));
    edit_btn_->setFixedSize(22, 22);
    edit_btn_->setIconSize(QSize(14, 14));
    edit_btn_->setToolTip(QStringLiteral("编辑路径 (Ctrl+L)"));
    edit_btn_->setCursor(Qt::PointingHandCursor);
    connect(edit_btn_, &QToolButton::clicked, this, [this] {
        if (editing_) exitEditMode(true);
        else enterEditMode();
    });
    layout_->addWidget(edit_btn_);

    dropdown_btn_ = new QToolButton(this);
    dropdown_btn_->setObjectName(QStringLiteral("ftPathIconBtn"));
    dropdown_btn_->setFixedSize(22, 22);
    dropdown_btn_->setIconSize(QSize(14, 14));
    dropdown_btn_->setToolTip(QStringLiteral("快速位置、上级与最近访问目录 (Alt+Down)"));
    dropdown_btn_->setCursor(Qt::PointingHandCursor);
    connect(dropdown_btn_, &QToolButton::clicked, this, &FilePathBar::showDropdownMenu);
    layout_->addWidget(dropdown_btn_);

    connect(edit_, &QLineEdit::returnPressed, this, [this] {
        const QString text = edit_->text().trimmed();
        exitEditMode(false);
        if (!text.isEmpty()) emit pathSubmitted(text);
    });

    refreshIcons();
    rebuildBreadcrumbs();
}

void FilePathBar::setPath(const QString& path) {
    const QString norm = normalizeFilePanePath(path);
    if (norm == current_path_ && !crumb_buttons_.isEmpty()) return;
    current_path_ = norm;
    if (!editing_) edit_->setText(current_path_);
    rebuildBreadcrumbs();
}

void FilePathBar::setQuickItems(const QJsonArray& items) {
    quick_items_ = items;
}

void FilePathBar::setRecentPaths(const QStringList& recents) {
    recent_paths_ = recents;
}

void FilePathBar::setPlaceholderText(const QString& text) {
    edit_->setPlaceholderText(text);
    if (current_path_.isEmpty()) rebuildBreadcrumbs();
}

void FilePathBar::enterEditMode() {
    editing_ = true;
    crumb_host_->hide();
    edit_->setText(current_path_);
    edit_->show();
    edit_->setFocus(Qt::ShortcutFocusReason);
    edit_->selectAll();
    setProperty("editing", true);
    style()->unpolish(this);
    style()->polish(this);
}

void FilePathBar::exitEditMode(bool revert) {
    if (!editing_) return;
    editing_ = false;
    if (revert) edit_->setText(current_path_);
    edit_->hide();
    crumb_host_->show();
    setProperty("editing", false);
    style()->unpolish(this);
    style()->polish(this);
}

void FilePathBar::addPathMenuAction(QMenu* menu, const QIcon& icon, const QString& label, const QString& target_path) {
    QString text = label;
    if (!target_path.isEmpty() && target_path != label) {
        text = QStringLiteral("%1 · %2").arg(label, normalizedElide(target_path, 42));
    }
    auto* action = menu->addAction(icon, text);
    action->setData(target_path);
    action->setToolTip(target_path);
    connect(action, &QAction::triggered, this, [this, target_path] {
        emit pathSubmitted(target_path);
    });
}

QMenu* FilePathBar::buildDropdownMenu(QWidget* menu_parent) {
    auto* menu = new QMenu(menu_parent ? menu_parent : this);
    menu->setObjectName(QStringLiteral("ftPathMenu"));

    QSet<QString> shown_quick;
    QVector<QJsonObject> places;
    QVector<QJsonObject> drives;
    for (const auto& val : quick_items_) {
        if (!val.isObject()) continue;
        const auto obj = val.toObject();
        const QString p = normalizeFilePanePath(obj.value(QStringLiteral("value")).toString());
        if (p.isEmpty()) continue;
        if (obj.value(QStringLiteral("kind")).toString() == QLatin1String("drive") ||
            obj.value(QStringLiteral("label")).toString().startsWith(QStringLiteral("磁盘"))) {
            drives.push_back(obj);
        } else {
            places.push_back(obj);
        }
    }

    auto iconForQuick = [](const QJsonObject& obj) {
        const QString kind = obj.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("desktop")) return makeVectorIcon(VectorIconKind::Desktop);
        if (kind == QLatin1String("downloads")) return makeVectorIcon(VectorIconKind::Downloads);
        if (kind == QLatin1String("home")) return makeVectorIcon(VectorIconKind::Home);
        return makeVectorIcon(VectorIconKind::Folder);
    };

    if (!places.isEmpty()) {
        auto* hdr = menu->addAction(QStringLiteral("常用位置"));
        hdr->setEnabled(false);
        for (const auto& obj : places) {
            const QString target = obj.value(QStringLiteral("value")).toString();
            const QString label = obj.value(QStringLiteral("label")).toString(target);
            shown_quick.insert(normalizeFilePanePath(target));
            addPathMenuAction(menu, iconForQuick(obj), label, target);
        }
    }

    if (!drives.isEmpty()) {
        if (!menu->isEmpty()) menu->addSeparator();
        auto* hdr = menu->addAction(QStringLiteral("磁盘与根目录"));
        hdr->setEnabled(false);
        const QIcon drv_icon = makeVectorIcon(VectorIconKind::Drive);
        for (const auto& obj : drives) {
            const QString target = obj.value(QStringLiteral("value")).toString();
            const QString label = obj.value(QStringLiteral("label")).toString(target);
            shown_quick.insert(normalizeFilePanePath(target));
            addPathMenuAction(menu, drv_icon, label, target);
        }
    }

    const auto ancestors = ancestorPaths(current_path_);
    if (!ancestors.isEmpty()) {
        if (!menu->isEmpty()) menu->addSeparator();
        auto* hdr = menu->addAction(QStringLiteral("上级目录"));
        hdr->setEnabled(false);
        const QIcon dir_icon = makeVectorIcon(VectorIconKind::Folder);
        for (const auto& seg : ancestors) {
            addPathMenuAction(menu, dir_icon, seg.label, seg.path);
        }
    }

    QStringList recents_to_show;
    for (const auto& r : recent_paths_) {
        const QString norm = normalizeFilePanePath(r);
        if (norm.isEmpty() || norm == current_path_) continue;
        if (!recents_to_show.contains(norm)) recents_to_show.append(norm);
        if (recents_to_show.size() >= 10) break;
    }
    if (!recents_to_show.isEmpty()) {
        if (!menu->isEmpty()) menu->addSeparator();
        auto* hdr = menu->addAction(QStringLiteral("最近访问"));
        hdr->setEnabled(false);
        const QIcon dir_icon = makeVectorIcon(VectorIconKind::Folder);
        for (const auto& p : recents_to_show) {
            addPathMenuAction(menu, dir_icon, normalizedElide(p, 46), p);
        }
    }

    if (!menu->isEmpty()) menu->addSeparator();
    auto* edit_action = menu->addAction(makeVectorIcon(VectorIconKind::Edit), QStringLiteral("手动输入路径…"));
    connect(edit_action, &QAction::triggered, this, &FilePathBar::enterEditMode);

    if (!current_path_.isEmpty()) {
        auto* copy_action = menu->addAction(QStringLiteral("复制当前路径"));
        connect(copy_action, &QAction::triggered, this, &FilePathBar::copyPathRequested);
    }
    return menu;
}

void FilePathBar::showDropdownMenu() {
    auto* menu = buildDropdownMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    menu->setMinimumWidth(std::max(width(), 280));
    menu->popup(mapToGlobal(QPoint(0, height() + 4)));
}

bool FilePathBar::eventFilter(QObject* watched, QEvent* event) {
    if (watched == blank_area_ && event->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            enterEditMode();
            return true;
        }
    } else if (watched == edit_) {
        if (event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            if (ke->key() == Qt::Key_Escape) {
                exitEditMode(true);
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            QWidget* next = QApplication::focusWidget();
            if (next != edit_btn_ && next != dropdown_btn_) {
                exitEditMode(true);
            }
        }
    }
    return QFrame::eventFilter(watched, event);
}

void FilePathBar::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && !editing_) {
        enterEditMode();
        event->accept();
        return;
    }
    QFrame::mousePressEvent(event);
}

void FilePathBar::changeEvent(QEvent* event) {
    QFrame::changeEvent(event);
    if (event->type() == QEvent::StyleChange || event->type() == QEvent::PaletteChange) {
        refreshIcons();
    }
}

void FilePathBar::refreshIcons() {
    edit_btn_->setIcon(makeVectorIcon(VectorIconKind::Edit));
    dropdown_btn_->setIcon(makeVectorIcon(VectorIconKind::Dropdown));
}

void FilePathBar::rebuildBreadcrumbs() {
    crumb_buttons_.clear();
    while (QLayoutItem* item = crumb_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            if (w != blank_area_) {
                w->hide();
                w->setParent(nullptr);
                w->deleteLater();
            }
        }
        delete item;
    }

    const auto segments = splitPathBreadcrumbs(current_path_);
    if (segments.isEmpty()) {
        auto* placeholder = new QPushButton(
            edit_->placeholderText().isEmpty() ? QStringLiteral("输入路径或从右侧下拉选择…") : edit_->placeholderText(),
            crumb_host_);
        placeholder->setObjectName(QStringLiteral("ftCrumbBtn"));
        placeholder->setCursor(Qt::IBeamCursor);
        connect(placeholder, &QPushButton::clicked, this, &FilePathBar::enterEditMode);
        crumb_layout_->addWidget(placeholder);
        crumb_layout_->addWidget(blank_area_, 1);
        return;
    }

    auto appendSegmentBtn = [&](const FileBreadcrumbSegment& seg, bool current) {
        auto* btn = new QPushButton(seg.label, crumb_host_);
        btn->setObjectName(QStringLiteral("ftCrumbBtn"));
        btn->setAutoDefault(false);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(seg.path);
        btn->setProperty("current", current);
        connect(btn, &QPushButton::clicked, this, [this, path = seg.path] {
            if (path == current_path_) enterEditMode();
            else emit pathSubmitted(path);
        });
        crumb_layout_->addWidget(btn);
        crumb_buttons_.push_back(btn);
    };

    auto appendSeparator = [&] {
        auto* sep = new QLabel(QStringLiteral("›"), crumb_host_);
        sep->setObjectName(QStringLiteral("ftCrumbSep"));
        crumb_layout_->addWidget(sep);
    };

    if (segments.size() <= 5) {
        for (int i = 0; i < segments.size(); ++i) {
            if (i > 0) appendSeparator();
            appendSegmentBtn(segments[i], i + 1 == segments.size());
        }
    } else {
        appendSegmentBtn(segments.first(), false);
        appendSeparator();

        auto* ellipsis_btn = new QPushButton(QStringLiteral("…"), crumb_host_);
        ellipsis_btn->setObjectName(QStringLiteral("ftCrumbBtn"));
        ellipsis_btn->setAutoDefault(false);
        ellipsis_btn->setToolTip(QStringLiteral("显示已折叠的上级目录"));
        ellipsis_btn->setCursor(Qt::PointingHandCursor);
        QVector<FileBreadcrumbSegment> collapsed;
        for (int i = 1; i < segments.size() - 3; ++i) collapsed.push_back(segments[i]);
        connect(ellipsis_btn, &QPushButton::clicked, this, [this, ellipsis_btn, collapsed] {
            auto* menu = new QMenu(this);
            menu->setObjectName(QStringLiteral("ftPathMenu"));
            menu->setAttribute(Qt::WA_DeleteOnClose);
            const QIcon dir_icon = makeVectorIcon(VectorIconKind::Folder);
            for (const auto& seg : collapsed) {
                addPathMenuAction(menu, dir_icon, seg.label, seg.path);
            }
            menu->popup(ellipsis_btn->mapToGlobal(QPoint(0, ellipsis_btn->height() + 4)));
        });
        crumb_layout_->addWidget(ellipsis_btn);
        crumb_buttons_.push_back(ellipsis_btn);

        for (int i = segments.size() - 3; i < segments.size(); ++i) {
            appendSeparator();
            appendSegmentBtn(segments[i], i + 1 == segments.size());
        }
    }

    crumb_layout_->addWidget(blank_area_, 1);
}

// ============================================================================
// FilePaneWidget
// ============================================================================

FilePaneWidget::FilePaneWidget(Side side, const QString& title, QWidget* parent)
    : QFrame(parent), side_(side) {
    setObjectName(QStringLiteral("filePaneCard"));
    setFrameShape(QFrame::NoFrame);
    setupUi(title);
    refreshIcons();
    updateNavButtons();
    updateOverlayState();
}

void FilePaneWidget::setupUi(const QString& title) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 8);
    root->setSpacing(6);

    // Header + toolbar
    auto* top_row = new QHBoxLayout;
    top_row->setSpacing(4);
    title_label_ = new QLabel(title, this);
    title_label_->setObjectName(QStringLiteral("cardTitle"));
    top_row->addWidget(title_label_);

    status_pill_ = new QLabel(this);
    status_pill_->setObjectName(QStringLiteral("statusPill"));
    if (side_ == Side::Local) status_pill_->hide();
    top_row->addWidget(status_pill_);

    top_row->addStretch(1);

    auto makeToolBtn = [&](const QString& tooltip) {
        auto* btn = new QToolButton(this);
        btn->setObjectName(QStringLiteral("ftIconBtn"));
        btn->setFixedSize(26, 26);
        btn->setIconSize(QSize(15, 15));
        btn->setAutoRaise(true);
        btn->setToolTip(tooltip);
        btn->setCursor(Qt::PointingHandCursor);
        top_row->addWidget(btn);
        return btn;
    };

    back_btn_ = makeToolBtn(QStringLiteral("后退 (Alt+Left)"));
    forward_btn_ = makeToolBtn(QStringLiteral("前进 (Alt+Right)"));
    up_btn_ = makeToolBtn(QStringLiteral("上一级 (Backspace / Alt+Up)"));
    refresh_btn_ = makeToolBtn(QStringLiteral("刷新 (F5)"));
    mkdir_btn_ = makeToolBtn(QStringLiteral("新建文件夹 (Ctrl+Shift+N)"));
    filter_btn_ = makeToolBtn(QStringLiteral("筛选当前目录 (Ctrl+F)"));
    filter_btn_->setCheckable(true);
    more_btn_ = makeToolBtn(QStringLiteral("更多操作"));

    connect(back_btn_, &QToolButton::clicked, this, &FilePaneWidget::navigateBack);
    connect(forward_btn_, &QToolButton::clicked, this, &FilePaneWidget::navigateForward);
    connect(up_btn_, &QToolButton::clicked, this, &FilePaneWidget::navigateUp);
    connect(refresh_btn_, &QToolButton::clicked, this, &FilePaneWidget::refreshRequested);
    connect(mkdir_btn_, &QToolButton::clicked, this, &FilePaneWidget::promptNewFolder);
    connect(filter_btn_, &QToolButton::clicked, this, &FilePaneWidget::toggleFilterBar);
    connect(more_btn_, &QToolButton::clicked, this, &FilePaneWidget::openMoreMenu);

    root->addLayout(top_row);

    // Hybrid path bar
    path_bar_ = new FilePathBar(this);
    path_bar_->setPlaceholderText(side_ == Side::Local
        ? QStringLiteral("输入本机路径后回车…")
        : QStringLiteral("输入远端路径后回车…"));
    connect(path_bar_, &FilePathBar::pathSubmitted, this, &FilePaneWidget::pushHistoryAndNavigate);
    connect(path_bar_, &FilePathBar::copyPathRequested, this, [this] {
        copyPathToClipboard(current_path_, QStringLiteral("已复制当前路径"));
    });
    root->addWidget(path_bar_);

    // Inline filter bar (hidden by default)
    filter_bar_ = new QWidget(this);
    auto* filter_layout = new QHBoxLayout(filter_bar_);
    filter_layout->setContentsMargins(0, 0, 0, 0);
    filter_layout->setSpacing(6);
    filter_edit_ = new QLineEdit(filter_bar_);
    filter_edit_->setObjectName(QStringLiteral("ftFilterEdit"));
    filter_edit_->setPlaceholderText(QStringLiteral("按名称筛选当前目录… (Esc 关闭)"));
    filter_edit_->setClearButtonEnabled(true);
    filter_edit_->installEventFilter(this);
    filter_layout->addWidget(filter_edit_, 1);

    filter_count_label_ = new QLabel(filter_bar_);
    filter_count_label_->setObjectName(QStringLiteral("muted"));
    filter_layout->addWidget(filter_count_label_);

    filter_close_btn_ = new QToolButton(filter_bar_);
    filter_close_btn_->setObjectName(QStringLiteral("ftIconBtn"));
    filter_close_btn_->setFixedSize(22, 22);
    filter_close_btn_->setIconSize(QSize(12, 12));
    filter_close_btn_->setToolTip(QStringLiteral("关闭筛选"));
    filter_close_btn_->setCursor(Qt::PointingHandCursor);
    filter_layout->addWidget(filter_close_btn_);
    filter_bar_->hide();
    root->addWidget(filter_bar_);

    connect(filter_edit_, &QLineEdit::textChanged, this, [this] { applyFilterAndSort(); });
    connect(filter_close_btn_, &QToolButton::clicked, this, &FilePaneWidget::toggleFilterBar);

    // File tree + centered overlay inside viewport
    tree_ = new FileTreeWidget(side_, this);
    tree_->setColumnCount(3);
    tree_->setHeaderLabels({QStringLiteral("名称"), QStringLiteral("大小"), QStringLiteral("修改时间")});
    auto* hdr = tree_->header();
    hdr->setStretchLastSection(false);
    hdr->setSectionResizeMode(0, QHeaderView::Stretch);
    hdr->setSectionResizeMode(1, QHeaderView::Interactive);
    hdr->setSectionResizeMode(2, QHeaderView::Interactive);
    tree_->setColumnWidth(1, 96);
    tree_->setColumnWidth(2, 138);
    tree_->sortByColumn(0, Qt::AscendingOrder);
    tree_->setSortingEnabled(true);
    tree_->installEventFilter(this);

    tree_->selected_names_fn = [this] { return selectedNames(); };
    tree_->on_drop_highlight = [this](bool active) { setDropHighlight(active); };
    tree_->on_can_drop = [this](const QMimeData* mime, bool& external_files, Side& src_side) {
        external_files = false;
        if (!mime) return false;
        if (mime->hasFormat(QString::fromLatin1(kInternalDragMime))) {
            const auto doc = QJsonDocument::fromJson(mime->data(QString::fromLatin1(kInternalDragMime)));
            const auto obj = doc.object();
            const QString s = obj.value(QStringLiteral("side")).toString();
            src_side = s == QLatin1String("local") ? Side::Local : Side::Remote;
            return src_side != side_ && !obj.value(QStringLiteral("names")).toArray().isEmpty() && isReady();
        }
        if (side_ == Side::Remote && mime->hasUrls() && isReady()) {
            for (const QUrl& u : mime->urls()) {
                if (u.isLocalFile()) {
                    external_files = true;
                    return true;
                }
            }
        }
        return false;
    };
    tree_->on_drop = [this](const QMimeData* mime) {
        if (!mime) return;
        if (mime->hasFormat(QString::fromLatin1(kInternalDragMime))) {
            const auto doc = QJsonDocument::fromJson(mime->data(QString::fromLatin1(kInternalDragMime)));
            const auto obj = doc.object();
            const Side src_side = obj.value(QStringLiteral("side")).toString() == QLatin1String("local")
                ? Side::Local : Side::Remote;
            QStringList names;
            for (const auto& v : obj.value(QStringLiteral("names")).toArray()) {
                if (v.isString()) names.append(v.toString());
            }
            if (!names.isEmpty() && src_side != side_) {
                emit crossPaneDropRequested(src_side, names);
            }
            return;
        }
        if (side_ == Side::Remote && mime->hasUrls()) {
            QStringList paths;
            for (const QUrl& u : mime->urls()) {
                if (u.isLocalFile()) paths.append(u.toLocalFile());
            }
            if (!paths.isEmpty()) emit externalFilesDropped(paths);
        }
    };

    overlay_frame_ = new QFrame(tree_->viewport());
    overlay_frame_->setObjectName(QStringLiteral("card"));
    auto* overlay_layout = new QVBoxLayout(overlay_frame_);
    overlay_layout->setContentsMargins(16, 12, 16, 12);
    overlay_layout->setSpacing(8);
    overlay_label_ = new QLabel(overlay_frame_);
    overlay_label_->setObjectName(QStringLiteral("muted"));
    overlay_label_->setAlignment(Qt::AlignCenter);
    overlay_label_->setWordWrap(true);
    overlay_layout->addWidget(overlay_label_);
    overlay_retry_btn_ = new QPushButton(QStringLiteral("重试"), overlay_frame_);
    overlay_retry_btn_->setCursor(Qt::PointingHandCursor);
    overlay_retry_btn_->hide();
    connect(overlay_retry_btn_, &QPushButton::clicked, this, &FilePaneWidget::refreshRequested);
    overlay_layout->addWidget(overlay_retry_btn_, 0, Qt::AlignCenter);
    overlay_frame_->hide();

    connect(tree_, &QTreeWidget::itemSelectionChanged, this, &FilePaneWidget::updateSelectionSummary);
    connect(tree_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        if (!item) return;
        const bool is_dir = item->data(0, IsDirRole).toBool();
        const QString name = item->data(0, NameRole).toString();
        if (is_dir && !current_path_.isEmpty()) {
            const bool win = isWindowsStylePath(current_path_);
            const QString sep = win ? QStringLiteral("\\") : QStringLiteral("/");
            const QString target = current_path_.endsWith(sep) ? (current_path_ + name) : (current_path_ + sep + name);
            pushHistoryAndNavigate(target);
        } else if (!is_dir) {
            emit transferSelectedRequested();
        }
    });
    connect(tree_, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        openContextMenu(tree_->viewport()->mapToGlobal(pos));
    });

    root->addWidget(tree_, 1);

    // Pane footer: selection summary + transfer button
    auto* footer = new QHBoxLayout;
    footer->setSpacing(8);
    summary_label_ = new QLabel(QStringLiteral("正在加载…"), this);
    summary_label_->setObjectName(QStringLiteral("muted"));
    footer->addWidget(summary_label_, 1);

    transfer_btn_ = new QPushButton(side_ == Side::Local ? QStringLiteral("上传到远端 →") : QStringLiteral("← 下载到本机"), this);
    transfer_btn_->setObjectName(QStringLiteral("primary"));
    transfer_btn_->setCursor(Qt::PointingHandCursor);
    transfer_btn_->setEnabled(false);
    connect(transfer_btn_, &QPushButton::clicked, this, &FilePaneWidget::transferSelectedRequested);
    footer->addWidget(transfer_btn_);
    root->addLayout(footer);
}

QTreeWidget* FilePaneWidget::treeWidget() const {
    return tree_;
}

void FilePaneWidget::refreshIcons() {
    back_btn_->setIcon(makeVectorIcon(VectorIconKind::Back));
    forward_btn_->setIcon(makeVectorIcon(VectorIconKind::Forward));
    up_btn_->setIcon(makeVectorIcon(VectorIconKind::Up));
    refresh_btn_->setIcon(makeVectorIcon(VectorIconKind::Refresh));
    mkdir_btn_->setIcon(makeVectorIcon(VectorIconKind::NewFolder));
    filter_btn_->setIcon(makeVectorIcon(VectorIconKind::Filter));
    more_btn_->setIcon(makeVectorIcon(VectorIconKind::More));
    filter_close_btn_->setIcon(makeVectorIcon(VectorIconKind::CloseSmall));
}

void FilePaneWidget::changeEvent(QEvent* event) {
    QFrame::changeEvent(event);
    if (event->type() == QEvent::StyleChange || event->type() == QEvent::PaletteChange) {
        refreshIcons();
        applyFilterAndSort(selectedNames());
    }
}

void FilePaneWidget::setTitle(const QString& title) {
    title_label_->setText(title);
}

void FilePaneWidget::setQuickItems(const QJsonArray& items, const QString& selected) {
    quick_items_ = items;
    path_bar_->setQuickItems(items);
    if (current_path_.isEmpty() && !selected.isEmpty()) {
        path_bar_->setPath(selected);
    }
}

void FilePaneWidget::commitHistoryOnPathArrival(const QString& new_path) {
    if (new_path.isEmpty() || new_path == current_path_) {
        pending_nav_ = PendingNav::None;
        pending_nav_target_.clear();
        return;
    }

    if (pending_nav_ == PendingNav::Back && !back_stack_.isEmpty()) {
        if (!current_path_.isEmpty()) forward_stack_.push_back(current_path_);
        back_stack_.pop_back();
    } else if (pending_nav_ == PendingNav::Forward && !forward_stack_.isEmpty()) {
        if (!current_path_.isEmpty()) back_stack_.push_back(current_path_);
        forward_stack_.pop_back();
    } else {
        if (!current_path_.isEmpty()) {
            if (back_stack_.isEmpty() || back_stack_.back() != current_path_) {
                back_stack_.push_back(current_path_);
                while (back_stack_.size() > 50) back_stack_.pop_front();
            }
            forward_stack_.clear();
        }
    }
    pending_nav_ = PendingNav::None;
    pending_nav_target_.clear();

    if (!filter_edit_->text().isEmpty()) {
        const QSignalBlocker blocker(filter_edit_);
        filter_edit_->clear();
    }
    recordRecentPath(new_path);
}

void FilePaneWidget::recordRecentPath(const QString& path) {
    const QString norm = normalizeFilePanePath(path);
    if (norm.isEmpty()) return;
    recent_paths_.removeAll(norm);
    recent_paths_.prepend(norm);
    while (recent_paths_.size() > 12) recent_paths_.removeLast();
    path_bar_->setRecentPaths(recent_paths_);
}

void FilePaneWidget::setPaneState(const QJsonObject& state) {
    const QString incoming_path = normalizeFilePanePath(state.value(QStringLiteral("path")).toString());
    if (state.contains(QStringLiteral("ready"))) {
        remote_ready_ = state.value(QStringLiteral("ready")).toBool(true);
    }
    if (state.contains(QStringLiteral("loading"))) {
        loading_ = state.value(QStringLiteral("loading")).toBool(false);
    }
    if (state.contains(QStringLiteral("error"))) {
        error_text_ = state.value(QStringLiteral("error")).toString();
        if (!error_text_.isEmpty()) {
            pending_nav_ = PendingNav::None;
            pending_nav_target_.clear();
        }
    }
    if (state.contains(QStringLiteral("truncated"))) {
        truncated_ = state.value(QStringLiteral("truncated")).toBool(false);
    }
    if (state.contains(QStringLiteral("parent"))) {
        parent_path_ = normalizeFilePanePath(state.value(QStringLiteral("parent")).toString());
    }
    if (state.contains(QStringLiteral("path")) && !incoming_path.isEmpty()) {
        const bool changed = incoming_path != current_path_;
        if (changed) commitHistoryOnPathArrival(incoming_path);
        current_path_ = incoming_path;
        path_bar_->setPath(current_path_);
    } else if (state.contains(QStringLiteral("path")) && incoming_path.isEmpty() && !remote_ready_) {
        current_path_.clear();
        path_bar_->setPath(QString{});
    }

    if (side_ == Side::Remote) {
        QString pill_text = QStringLiteral("等待连接");
        QString tone = QStringLiteral("offline");
        if (loading_) {
            pill_text = QStringLiteral("加载中…");
            tone = QStringLiteral("busy");
        } else if (!remote_ready_ || !error_text_.isEmpty()) {
            pill_text = remote_ready_ ? QStringLiteral("读取失败") : QStringLiteral("不可用");
            tone = QStringLiteral("offline");
        } else if (!current_path_.isEmpty()) {
            pill_text = QStringLiteral("已就绪");
            tone = QStringLiteral("online");
        }
        if (status_pill_->text() != pill_text || status_pill_->property("state").toString() != tone) {
            status_pill_->setText(pill_text);
            status_pill_->setProperty("state", tone);
            status_pill_->style()->unpolish(status_pill_);
            status_pill_->style()->polish(status_pill_);
        }
    }

    updateNavButtons();
    updateSelectionSummary();
    updateOverlayState();
}

void FilePaneWidget::setEntries(const QJsonArray& rows) {
    QVector<EntryItem> next;
    next.reserve(rows.size());
    for (const auto& val : rows) {
        if (!val.isObject()) continue;
        const auto obj = val.toObject();
        const auto cells = obj.value(QStringLiteral("cells")).toArray();
        EntryItem item;
        item.name = obj.value(QStringLiteral("id")).toString(cells.isEmpty() ? QString{} : cells[0].toString());
        if (item.name.isEmpty()) continue;
        item.is_dir = obj.value(QStringLiteral("is_dir")).toBool(obj.value(QStringLiteral("icon")).toString() == QLatin1String("dir"));
        item.size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(0.0));
        item.size_text = item.is_dir
            ? QStringLiteral("文件夹")
            : (cells.size() > 1 && !cells[1].toString().isEmpty() ? cells[1].toString() : formatTransferBytes(item.size));
        item.mtime = static_cast<qint64>(obj.value(QStringLiteral("mtime")).toDouble(0.0));
        item.mtime_text = cells.size() > 2 ? cells[2].toString() : QString{};
        next.push_back(std::move(item));
    }

    loading_ = false;
    error_text_.clear();

    if (next == entries_ && (tree_->topLevelItemCount() > 0 || entries_.isEmpty())) {
        updateOverlayState();
        return;
    }

    const QStringList prev_selected = selectedNames();
    const int prev_scroll = tree_->verticalScrollBar() ? tree_->verticalScrollBar()->value() : 0;
    entries_ = std::move(next);
    applyFilterAndSort(prev_selected);
    if (tree_->verticalScrollBar() && !prev_selected.isEmpty()) {
        tree_->verticalScrollBar()->setValue(prev_scroll);
    }
}

void FilePaneWidget::applyFilterAndSort(const QStringList& select_names_after) {
    const QString needle = filter_edit_->text().trimmed();
    const QIcon dir_icon = makeVectorIcon(VectorIconKind::Folder);

    const QSignalBlocker blocker(tree_);
    tree_->setUpdatesEnabled(false);
    tree_->setSortingEnabled(false);
    tree_->clear();

    QList<QTreeWidgetItem*> items;
    items.reserve(entries_.size());
    for (const auto& e : entries_) {
        if (!show_hidden_ && e.name.startsWith(u'.')) continue;
        if (!needle.isEmpty() && !e.name.contains(needle, Qt::CaseInsensitive)) continue;

        auto* item = new FileTreeItem;
        item->setData(0, NameRole, e.name);
        item->setData(0, IsDirRole, e.is_dir);
        item->setData(0, SizeRole, e.is_dir ? -1 : e.size);
        item->setData(0, MtimeRole, e.mtime);
        item->setData(0, SizeTextRole, e.size_text);
        item->setData(0, MtimeTextRole, e.mtime_text);

        item->setText(0, e.name);
        item->setText(1, e.size_text);
        item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(2, e.mtime_text);
        item->setIcon(0, e.is_dir ? dir_icon : makeVectorIcon(fileIconKindForName(e.name)));
        items.append(item);
    }

    tree_->addTopLevelItems(items);
    tree_->setSortingEnabled(true);
    tree_->setUpdatesEnabled(true);

    if (!select_names_after.isEmpty()) {
        selectEntryNames(select_names_after);
    }

    if (!filter_bar_->isHidden()) {
        filter_count_label_->setText(QStringLiteral("%1 / %2").arg(tree_->topLevelItemCount()).arg(entries_.size()));
    }
    updateSelectionSummary();
    updateOverlayState();
}

void FilePaneWidget::setStatusInfo(const QString& info) {
    info_text_ = info;
    if (selectedNames().isEmpty()) {
        updateSelectionSummary();
    }
}

void FilePaneWidget::setUpEnabled(bool enabled) {
    up_btn_->setEnabled(enabled && !parent_path_.isEmpty());
}

void FilePaneWidget::setTransferActionEnabled(bool enabled) {
    transfer_allowed_ = enabled;
    updateSelectionSummary();
}

bool FilePaneWidget::hasEntryNamed(const QString& name) const {
    const bool case_insensitive = isWindowsStylePath(current_path_);
    for (const auto& e : entries_) {
        if (case_insensitive ? (e.name.compare(name, Qt::CaseInsensitive) == 0) : (e.name == name)) {
            return true;
        }
    }
    return false;
}

QStringList FilePaneWidget::existingConflicts(const QStringList& candidate_names) const {
    QStringList conflicts;
    for (const auto& name : candidate_names) {
        if (!name.isEmpty() && hasEntryNamed(name) && !conflicts.contains(name)) {
            conflicts.append(name);
        }
    }
    return conflicts;
}

int FilePaneWidget::visibleRowCount() const {
    return tree_->topLevelItemCount();
}

QStringList FilePaneWidget::selectedNames() const {
    QStringList names;
    for (const auto* item : tree_->selectedItems()) {
        const QString n = item->data(0, NameRole).toString();
        if (!n.isEmpty()) names.append(n);
    }
    return names;
}

void FilePaneWidget::selectEntryNames(const QStringList& names) {
    const QSet<QString> target(names.cbegin(), names.cend());
    const QSignalBlocker blocker(tree_);
    tree_->clearSelection();
    const int count = tree_->topLevelItemCount();
    for (int i = 0; i < count; ++i) {
        auto* item = tree_->topLevelItem(i);
        if (target.contains(item->data(0, NameRole).toString())) {
            item->setSelected(true);
        }
    }
    updateSelectionSummary();
}

void FilePaneWidget::updateSelectionSummary() {
    const auto selected = tree_->selectedItems();
    if (!selected.isEmpty()) {
        int dir_count = 0;
        int file_count = 0;
        qint64 total_bytes = 0;
        for (const auto* item : selected) {
            if (item->data(0, IsDirRole).toBool()) {
                ++dir_count;
            } else {
                ++file_count;
                total_bytes += std::max<qint64>(0, item->data(0, SizeRole).toLongLong());
            }
        }
        QStringList parts;
        if (file_count > 0 && dir_count > 0) {
            parts.append(QStringLiteral("已选 %1 个文件、%2 个文件夹").arg(file_count).arg(dir_count));
        } else if (file_count > 0) {
            parts.append(QStringLiteral("已选 %1 个文件").arg(file_count));
        } else {
            parts.append(QStringLiteral("已选 %1 个文件夹").arg(dir_count));
        }
        if (file_count > 0) {
            parts.append(formatTransferBytes(total_bytes));
        }
        summary_label_->setText(parts.join(QStringLiteral(" · ")));
        transfer_btn_->setText(side_ == Side::Local
            ? QStringLiteral("上传 %1 项 →").arg(selected.size())
            : QStringLiteral("← 下载 %1 项").arg(selected.size()));
        transfer_btn_->setEnabled(transfer_allowed_);
        return;
    }

    int dirs = 0;
    int files = 0;
    int hidden_count = 0;
    for (const auto& e : entries_) {
        if (!show_hidden_ && e.name.startsWith(u'.')) {
            ++hidden_count;
            continue;
        }
        if (e.is_dir) ++dirs;
        else ++files;
    }
    QString text;
    if (entries_.isEmpty() && !info_text_.isEmpty()) {
        text = info_text_;
    } else {
        text = QStringLiteral("共 %1 项（%2 个文件夹，%3 个文件）%4")
            .arg(dirs + files)
            .arg(dirs)
            .arg(files)
            .arg(truncated_ ? QStringLiteral(" · 已截断") : QString{});
        if (hidden_count > 0) {
            text += QStringLiteral(" · 已隐藏 %1 项").arg(hidden_count);
        }
    }
    summary_label_->setText(text);
    transfer_btn_->setText(side_ == Side::Local ? QStringLiteral("上传到远端 →") : QStringLiteral("← 下载到本机"));
    transfer_btn_->setEnabled(false);
}

void FilePaneWidget::updateOverlayState() {
    QString msg;
    bool show_retry = false;
    if (!error_text_.isEmpty()) {
        msg = error_text_;
        show_retry = (side_ == Side::Remote);
    } else if (loading_ && entries_.isEmpty()) {
        msg = side_ == Side::Remote ? QStringLiteral("正在连接或读取远端目录…") : QStringLiteral("正在读取本机目录…");
    } else if (!entries_.isEmpty() && tree_->topLevelItemCount() == 0) {
        msg = filter_edit_->text().trimmed().isEmpty()
            ? QStringLiteral("当前仅包含以 “.” 开头的隐藏项目（Ctrl+H 显示）")
            : QStringLiteral("没有匹配当前筛选条件的项目");
    } else if (entries_.isEmpty() && !current_path_.isEmpty()) {
        msg = QStringLiteral("此文件夹为空");
    }

    if (msg.isEmpty()) {
        overlay_frame_->hide();
        return;
    }

    overlay_label_->setText(msg);
    overlay_retry_btn_->setVisible(show_retry);
    overlay_frame_->adjustSize();
    const QRect vp = tree_->viewport()->rect();
    const int ow = std::clamp(overlay_frame_->sizeHint().width(), 220, std::max(220, vp.width() - 36));
    const int oh = overlay_frame_->sizeHint().height();
    overlay_frame_->setGeometry((vp.width() - ow) / 2, std::max(12, (vp.height() - oh) / 2), ow, oh);
    overlay_frame_->show();
    overlay_frame_->raise();
}

void FilePaneWidget::updateNavButtons() {
    back_btn_->setEnabled(!back_stack_.isEmpty());
    forward_btn_->setEnabled(!forward_stack_.isEmpty());
    up_btn_->setEnabled(!parent_path_.isEmpty());
    mkdir_btn_->setEnabled(isReady());
    refresh_btn_->setEnabled(side_ == Side::Local || remote_ready_ || !error_text_.isEmpty());
}

void FilePaneWidget::pushHistoryAndNavigate(const QString& path) {
    const QString norm = normalizeFilePanePath(path);
    if (norm.isEmpty()) return;
    pending_nav_ = PendingNav::Direct;
    pending_nav_target_ = norm;
    emit navigateRequested(norm);
}

void FilePaneWidget::navigateBack() {
    if (back_stack_.isEmpty()) return;
    pending_nav_ = PendingNav::Back;
    pending_nav_target_ = back_stack_.back();
    emit navigateRequested(pending_nav_target_);
}

void FilePaneWidget::navigateForward() {
    if (forward_stack_.isEmpty()) return;
    pending_nav_ = PendingNav::Forward;
    pending_nav_target_ = forward_stack_.back();
    emit navigateRequested(pending_nav_target_);
}

void FilePaneWidget::navigateUp() {
    if (parent_path_.isEmpty()) return;
    pushHistoryAndNavigate(parent_path_);
}

void FilePaneWidget::focusAddressEdit() {
    path_bar_->enterEditMode();
}

void FilePaneWidget::toggleFilterBar() {
    const bool open = filter_bar_->isHidden();
    filter_bar_->setVisible(open);
    filter_btn_->setChecked(open);
    if (open) {
        filter_count_label_->setText(QStringLiteral("%1 / %2").arg(tree_->topLevelItemCount()).arg(entries_.size()));
        filter_edit_->setFocus(Qt::ShortcutFocusReason);
        filter_edit_->selectAll();
    } else {
        filter_edit_->clear();
        tree_->setFocus(Qt::ShortcutFocusReason);
    }
}

void FilePaneWidget::toggleShowHidden() {
    show_hidden_ = !show_hidden_;
    applyFilterAndSort(selectedNames());
}

void FilePaneWidget::promptNewFolder() {
    if (!isReady()) return;
    bool accepted = false;
    const QString name = QInputDialog::getText(this,
        side_ == Side::Local ? QStringLiteral("新建本机文件夹") : QStringLiteral("新建远端文件夹"),
        QStringLiteral("文件夹名称："),
        QLineEdit::Normal,
        QString{},
        &accepted).trimmed();
    if (!accepted || name.isEmpty()) return;
    emit createFolderRequested(name);
}

void FilePaneWidget::copyPathToClipboard(const QString& text, const QString& feedback) {
    if (text.isEmpty()) return;
    if (auto* cb = QApplication::clipboard()) {
        cb->setText(text);
        emit statusHint(feedback + QStringLiteral("：") + text);
    }
}

void FilePaneWidget::openInSystemExplorer(const QString& local_path) {
    if (local_path.isEmpty() || side_ != Side::Local) return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(local_path));
}

void FilePaneWidget::openMoreMenu() {
    auto* menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("remoteMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);

    auto* hidden_act = menu->addAction(QStringLiteral("显示隐藏文件 (Ctrl+H)"));
    hidden_act->setCheckable(true);
    hidden_act->setChecked(show_hidden_);
    connect(hidden_act, &QAction::triggered, this, &FilePaneWidget::toggleShowHidden);

    if (!current_path_.isEmpty()) {
        auto* copy_act = menu->addAction(QStringLiteral("复制当前路径"));
        connect(copy_act, &QAction::triggered, this, [this] {
            copyPathToClipboard(current_path_, QStringLiteral("已复制当前路径"));
        });
    }
    if (side_ == Side::Local && !current_path_.isEmpty()) {
        auto* explore_act = menu->addAction(QStringLiteral("在系统文件管理器中打开"));
        connect(explore_act, &QAction::triggered, this, [this] { openInSystemExplorer(current_path_); });
    }
    menu->popup(more_btn_->mapToGlobal(QPoint(0, more_btn_->height() + 4)));
}

void FilePaneWidget::openContextMenu(const QPoint& global_pos) {
    auto* menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("remoteMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);

    const auto sel = selectedNames();
    QTreeWidgetItem* clicked = tree_->itemAt(tree_->viewport()->mapFromGlobal(global_pos));
    if (clicked && clicked->data(0, IsDirRole).toBool() && sel.size() <= 1) {
        const QString folder = clicked->data(0, NameRole).toString();
        auto* open_act = menu->addAction(QStringLiteral("打开文件夹"));
        connect(open_act, &QAction::triggered, this, [this, folder] {
            const bool win = isWindowsStylePath(current_path_);
            const QString sep = win ? QStringLiteral("\\") : QStringLiteral("/");
            const QString target = current_path_.endsWith(sep) ? (current_path_ + folder) : (current_path_ + sep + folder);
            pushHistoryAndNavigate(target);
        });
    }

    if (!sel.isEmpty()) {
        auto* tx_act = menu->addAction(side_ == Side::Local
            ? QStringLiteral("上传选中的 %1 项到远端").arg(sel.size())
            : QStringLiteral("下载选中的 %1 项到本机").arg(sel.size()));
        tx_act->setEnabled(transfer_allowed_);
        connect(tx_act, &QAction::triggered, this, &FilePaneWidget::transferSelectedRequested);
    }

    if (!menu->isEmpty()) menu->addSeparator();

    if (clicked && !current_path_.isEmpty()) {
        const QString item_name = clicked->data(0, NameRole).toString();
        const bool win = isWindowsStylePath(current_path_);
        const QString sep = win ? QStringLiteral("\\") : QStringLiteral("/");
        const QString full_item = current_path_.endsWith(sep) ? (current_path_ + item_name) : (current_path_ + sep + item_name);
        auto* copy_item = menu->addAction(QStringLiteral("复制完整路径"));
        connect(copy_item, &QAction::triggered, this, [this, full_item] {
            copyPathToClipboard(full_item, QStringLiteral("已复制路径"));
        });
        auto* copy_name = menu->addAction(QStringLiteral("复制名称"));
        connect(copy_name, &QAction::triggered, this, [this, item_name] {
            copyPathToClipboard(item_name, QStringLiteral("已复制名称"));
        });
    } else if (!current_path_.isEmpty()) {
        auto* copy_cur = menu->addAction(QStringLiteral("复制当前路径"));
        connect(copy_cur, &QAction::triggered, this, [this] {
            copyPathToClipboard(current_path_, QStringLiteral("已复制当前路径"));
        });
    }

    if (side_ == Side::Local && !current_path_.isEmpty()) {
        auto* explore_act = menu->addAction(QStringLiteral("在系统文件管理器中打开"));
        connect(explore_act, &QAction::triggered, this, [this] { openInSystemExplorer(current_path_); });
    }

    menu->addSeparator();
    auto* mkdir_act = menu->addAction(QStringLiteral("新建文件夹…"));
    mkdir_act->setEnabled(isReady());
    connect(mkdir_act, &QAction::triggered, this, &FilePaneWidget::promptNewFolder);

    auto* refresh_act = menu->addAction(QStringLiteral("刷新 (F5)"));
    connect(refresh_act, &QAction::triggered, this, &FilePaneWidget::refreshRequested);

    menu->popup(global_pos);
}

void FilePaneWidget::setDropHighlight(bool active) {
    if (property("dropTarget").toBool() == active) return;
    setProperty("dropTarget", active);
    style()->unpolish(this);
    style()->polish(this);
}

bool FilePaneWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == tree_) {
        if (event->type() == QEvent::Resize) {
            if (overlay_frame_->isVisible()) updateOverlayState();
        } else if (event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            const auto mods = ke->modifiers();
            if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
                const auto sel = tree_->selectedItems();
                if (sel.size() == 1 && sel.first()->data(0, IsDirRole).toBool() && !current_path_.isEmpty()) {
                    const QString folder = sel.first()->data(0, NameRole).toString();
                    const QString sep = isWindowsStylePath(current_path_) ? QStringLiteral("\\") : QStringLiteral("/");
                    const QString target = current_path_.endsWith(sep) ? (current_path_ + folder) : (current_path_ + sep + folder);
                    pushHistoryAndNavigate(target);
                    return true;
                }
            } else if (ke->key() == Qt::Key_Backspace && mods == Qt::NoModifier) {
                navigateUp();
                return true;
            } else if (ke->key() == Qt::Key_Left && mods == Qt::AltModifier) {
                navigateBack();
                return true;
            } else if (ke->key() == Qt::Key_Right && mods == Qt::AltModifier) {
                navigateForward();
                return true;
            } else if (ke->key() == Qt::Key_Up && mods == Qt::AltModifier) {
                navigateUp();
                return true;
            } else if (ke->key() == Qt::Key_Down && mods == Qt::AltModifier) {
                path_bar_->showDropdownMenu();
                return true;
            } else if (ke->key() == Qt::Key_F5 || (ke->key() == Qt::Key_R && mods == Qt::ControlModifier)) {
                emit refreshRequested();
                return true;
            } else if ((ke->key() == Qt::Key_L && mods == Qt::ControlModifier) ||
                       (ke->key() == Qt::Key_D && mods == Qt::AltModifier)) {
                focusAddressEdit();
                return true;
            } else if (ke->key() == Qt::Key_F && mods == Qt::ControlModifier) {
                if (!filter_bar_->isVisible()) toggleFilterBar();
                else {
                    filter_edit_->setFocus(Qt::ShortcutFocusReason);
                    filter_edit_->selectAll();
                }
                return true;
            } else if (ke->key() == Qt::Key_N && mods == (Qt::ControlModifier | Qt::ShiftModifier)) {
                promptNewFolder();
                return true;
            } else if (ke->key() == Qt::Key_H && mods == Qt::ControlModifier) {
                toggleShowHidden();
                return true;
            }
        }
    } else if (watched == filter_edit_ && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Escape) {
            if (filter_bar_->isVisible()) toggleFilterBar();
            return true;
        }
    }
    return QFrame::eventFilter(watched, event);
}

// ============================================================================
// FileTransferDialog
// ============================================================================

FileTransferDialog::FileTransferDialog(uint32_t id, const QJsonObject& spec, const QString& remote_device_name,
    EventCallback on_event, ClosedCallback on_closed, QWidget* parent)
    : FramelessDialog(spec.value(QStringLiteral("title")).toString(QStringLiteral("文件传输 · P2P Remote")), true, parent),
      id_(id),
      on_event_(std::move(on_event)),
      on_closed_(std::move(on_closed)) {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("pluginDialog"));
    setProperty("fileTransferDialog", true);

    const int min_w = std::clamp(spec.value(QStringLiteral("min_width")).toInt(760), 560, 1600);
    const int min_h = std::clamp(spec.value(QStringLiteral("min_height")).toInt(500), 360, 1000);
    setMinimumSize(min_w, min_h);
    const int width = std::clamp(spec.value(QStringLiteral("width")).toInt(1120), min_w, 1600);
    const int height = std::clamp(spec.value(QStringLiteral("height")).toInt(700), min_h, 1000);
    resize(width, height);

    conflict_handler_ = [this](const QStringList& conflicts, bool to_remote) {
        const QString dest = to_remote ? QStringLiteral("远端目录") : QStringLiteral("本机目录");
        const int max_show = 5;
        QStringList preview = conflicts.mid(0, max_show);
        if (conflicts.size() > max_show) {
            preview.append(QStringLiteral("… 等共 %1 个").arg(conflicts.size()));
        }
        QMessageBox box(this);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(QStringLiteral("发现同名文件或文件夹"));
        box.setText(QStringLiteral("%1中已存在 %2 个同名项目：\n%3").arg(dest).arg(conflicts.size()).arg(preview.join(QStringLiteral("\n"))));
        box.setInformativeText(QStringLiteral("请选择处理方式："));
        auto* overwrite_btn = box.addButton(QStringLiteral("全部覆盖"), QMessageBox::AcceptRole);
        auto* skip_btn = box.addButton(QStringLiteral("跳过同名项"), QMessageBox::ActionRole);
        auto* cancel_btn = box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        box.setDefaultButton(overwrite_btn);
        box.exec();
        if (box.clickedButton() == overwrite_btn) return ConflictDecision::overwrite;
        if (box.clickedButton() == skip_btn) return ConflictDecision::skip;
        (void)cancel_btn;
        return ConflictDecision::cancel;
    };

    auto* root = contentLayout();
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(10);

    splitter_ = new QSplitter(Qt::Horizontal, contentWidget());
    splitter_->setChildrenCollapsible(false);

    local_pane_ = new FilePaneWidget(FilePaneWidget::Side::Local, QStringLiteral("本机文件"), splitter_);
    const QString remote_title = remote_device_name.isEmpty()
        ? QStringLiteral("远端设备")
        : QStringLiteral("远端 · %1").arg(remote_device_name);
    remote_pane_ = new FilePaneWidget(FilePaneWidget::Side::Remote, remote_title, splitter_);
    splitter_->addWidget(local_pane_);
    splitter_->addWidget(remote_pane_);
    splitter_->setSizes({540, 540});
    root->addWidget(splitter_, 1);

    // Bottom transfer dock
    dock_frame_ = new QFrame(contentWidget());
    dock_frame_->setObjectName(QStringLiteral("ftTransferDock"));
    auto* dock_layout = new QVBoxLayout(dock_frame_);
    dock_layout->setContentsMargins(0, 0, 0, 0);
    dock_layout->setSpacing(0);

    // Collapsible queue + history drawer
    queue_drawer_ = new QFrame(dock_frame_);
    queue_drawer_->setObjectName(QStringLiteral("ftQueueDrawer"));
    auto* drawer_layout = new QVBoxLayout(queue_drawer_);
    drawer_layout->setContentsMargins(12, 8, 12, 8);
    drawer_layout->setSpacing(6);

    auto* drawer_hdr = new QHBoxLayout;
    drawer_hdr->setSpacing(8);
    queue_header_label_ = new QLabel(QStringLiteral("传输队列与最近记录"), queue_drawer_);
    queue_header_label_->setObjectName(QStringLiteral("sectionTitle"));
    drawer_hdr->addWidget(queue_header_label_);
    drawer_hdr->addStretch(1);
    clear_history_btn_ = new QPushButton(QStringLiteral("清空记录"), queue_drawer_);
    clear_history_btn_->setObjectName(QStringLiteral("miniGhostBtn"));
    clear_history_btn_->setCursor(Qt::PointingHandCursor);
    clear_history_btn_->setEnabled(false);
    connect(clear_history_btn_, &QPushButton::clicked, this, [this] {
        emitEvent(QStringLiteral("history_clear"), QStringLiteral("click"));
    });
    drawer_hdr->addWidget(clear_history_btn_);
    drawer_layout->addLayout(drawer_hdr);

    queue_tree_ = new QTreeWidget(queue_drawer_);
    queue_tree_->setObjectName(QStringLiteral("ftQueueTree"));
    queue_tree_->setColumnCount(4);
    queue_tree_->setHeaderLabels({QStringLiteral("项目"), QStringLiteral("方向"), QStringLiteral("大小 / 状态"), QStringLiteral("操作")});
    queue_tree_->setRootIsDecorated(false);
    queue_tree_->setUniformRowHeights(true);
    queue_tree_->setSelectionMode(QAbstractItemView::NoSelection);
    queue_tree_->setMaximumHeight(168);
    auto* qh = queue_tree_->header();
    qh->setStretchLastSection(false);
    qh->setSectionResizeMode(0, QHeaderView::Stretch);
    qh->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    qh->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    qh->setSectionResizeMode(3, QHeaderView::Fixed);
    queue_tree_->setColumnWidth(3, 68);
    drawer_layout->addWidget(queue_tree_);
    queue_drawer_->hide();
    dock_layout->addWidget(queue_drawer_);

    // Dock summary footer
    auto* bar_widget = new QWidget(dock_frame_);
    auto* bar_layout = new QVBoxLayout(bar_widget);
    bar_layout->setContentsMargins(12, 8, 12, 8);
    bar_layout->setSpacing(6);

    auto* status_row = new QHBoxLayout;
    status_row->setSpacing(8);
    status_label_ = new QLabel(QStringLiteral("双击文件夹进入，选中或拖放文件即可开始上传或下载"), bar_widget);
    status_label_->setObjectName(QStringLiteral("muted"));
    status_row->addWidget(status_label_, 1);

    pacing_badge_ = new QLabel(QStringLiteral("自动保画质"), bar_widget);
    pacing_badge_->setObjectName(QStringLiteral("ftBadge"));
    pacing_badge_->hide();
    status_row->addWidget(pacing_badge_);

    percent_label_ = new QLabel(QStringLiteral("0%"), bar_widget);
    percent_label_->setObjectName(QStringLiteral("muted"));
    status_row->addWidget(percent_label_);

    queue_toggle_btn_ = new QPushButton(QStringLiteral("队列 (0)"), bar_widget);
    queue_toggle_btn_->setObjectName(QStringLiteral("miniGhostBtn"));
    queue_toggle_btn_->setCheckable(true);
    queue_toggle_btn_->setCursor(Qt::PointingHandCursor);
    connect(queue_toggle_btn_, &QPushButton::toggled, this, [this](bool checked) {
        queue_drawer_->setVisible(checked);
        if (checked) refreshQueueDrawer();
    });
    status_row->addWidget(queue_toggle_btn_);

    cancel_btn_ = new QPushButton(QStringLiteral("取消传输"), bar_widget);
    cancel_btn_->setProperty("variant", QStringLiteral("danger"));
    cancel_btn_->setCursor(Qt::PointingHandCursor);
    cancel_btn_->setEnabled(false);
    connect(cancel_btn_, &QPushButton::clicked, this, [this] {
        emitEvent(QStringLiteral("cancel_btn"), QStringLiteral("click"));
    });
    status_row->addWidget(cancel_btn_);
    bar_layout->addLayout(status_row);

    progress_bar_ = new QProgressBar(bar_widget);
    progress_bar_->setObjectName(QStringLiteral("ftProgressBar"));
    progress_bar_->setRange(0, 100);
    progress_bar_->setValue(0);
    progress_bar_->setTextVisible(false);
    bar_layout->addWidget(progress_bar_);

    dock_layout->addWidget(bar_widget);
    root->addWidget(dock_frame_);

    // Wire pane signals
    connect(local_pane_, &FilePaneWidget::navigateRequested, this, [this](const QString& path) {
        QJsonObject payload;
        payload.insert(QStringLiteral("text"), path);
        emitEvent(QStringLiteral("local_path"), QStringLiteral("submit"), std::move(payload));
    });
    connect(local_pane_, &FilePaneWidget::refreshRequested, this, [this] {
        emitEvent(QStringLiteral("local_refresh"), QStringLiteral("click"));
    });
    connect(local_pane_, &FilePaneWidget::createFolderRequested, this, [this](const QString& name) {
        QJsonObject payload;
        payload.insert(QStringLiteral("text"), name);
        emitEvent(QStringLiteral("local_mkdir"), QStringLiteral("click"), std::move(payload));
    });
    connect(local_pane_, &FilePaneWidget::transferSelectedRequested, this, [this] {
        triggerTransfer(FilePaneWidget::Side::Local);
    });
    connect(local_pane_, &FilePaneWidget::crossPaneDropRequested, this, [this](FilePaneWidget::Side src, const QStringList& names) {
        if (src == FilePaneWidget::Side::Remote) triggerTransfer(FilePaneWidget::Side::Remote, names);
    });
    connect(local_pane_, &FilePaneWidget::statusHint, this, [this](const QString& msg) {
        status_label_->setText(msg);
    });

    connect(remote_pane_, &FilePaneWidget::navigateRequested, this, [this](const QString& path) {
        QJsonObject payload;
        payload.insert(QStringLiteral("text"), path);
        emitEvent(QStringLiteral("remote_path"), QStringLiteral("submit"), std::move(payload));
    });
    connect(remote_pane_, &FilePaneWidget::refreshRequested, this, [this] {
        emitEvent(QStringLiteral("remote_refresh"), QStringLiteral("click"));
    });
    connect(remote_pane_, &FilePaneWidget::createFolderRequested, this, [this](const QString& name) {
        QJsonObject payload;
        payload.insert(QStringLiteral("text"), name);
        emitEvent(QStringLiteral("remote_mkdir"), QStringLiteral("click"), std::move(payload));
    });
    connect(remote_pane_, &FilePaneWidget::transferSelectedRequested, this, [this] {
        triggerTransfer(FilePaneWidget::Side::Remote);
    });
    connect(remote_pane_, &FilePaneWidget::crossPaneDropRequested, this, [this](FilePaneWidget::Side src, const QStringList& names) {
        if (src == FilePaneWidget::Side::Local) triggerTransfer(FilePaneWidget::Side::Local, names);
    });
    connect(remote_pane_, &FilePaneWidget::externalFilesDropped, this, [this](const QStringList& local_paths) {
        if (!remote_ready_ || !remote_pane_->isReady()) {
            status_label_->setText(QStringLiteral("远端目录尚未就绪，暂无法上传拖入的文件"));
            return;
        }
        QStringList basenames;
        basenames.reserve(local_paths.size());
        for (const auto& p : local_paths) {
            const QString base = QFileInfo(p).fileName();
            if (!base.isEmpty()) basenames.append(base);
        }
        QStringList chosen = local_paths;
        const QStringList conflicts = remote_pane_->existingConflicts(basenames);
        if (!conflicts.isEmpty() && conflict_handler_) {
            const auto decision = conflict_handler_(conflicts, true);
            if (decision == ConflictDecision::cancel) {
                status_label_->setText(QStringLiteral("已取消拖放上传"));
                return;
            }
            if (decision == ConflictDecision::skip) {
                QStringList filtered;
                const bool case_insensitive = isWindowsStylePath(remote_pane_->currentPath());
                for (const auto& p : local_paths) {
                    const QString base = QFileInfo(p).fileName();
                    bool skip = false;
                    for (const auto& c : conflicts) {
                        if (case_insensitive ? (base.compare(c, Qt::CaseInsensitive) == 0) : (base == c)) {
                            skip = true;
                            break;
                        }
                    }
                    if (!skip && !base.isEmpty()) filtered.append(p);
                }
                chosen = filtered;
                if (chosen.isEmpty()) {
                    status_label_->setText(QStringLiteral("所选拖放项目在远端已存在，已全部跳过"));
                    return;
                }
            }
        }
        QJsonObject payload;
        payload.insert(QStringLiteral("paths"), QJsonArray::fromStringList(chosen));
        emitEvent(QStringLiteral("upload_paths"), QStringLiteral("drop"), std::move(payload));
    });
    connect(remote_pane_, &FilePaneWidget::statusHint, this, [this](const QString& msg) {
        status_label_->setText(msg);
    });

    // Seed initial spec quick items & paths if supplied
    if (const auto lq = spec.value(QStringLiteral("local_quick")); lq.isArray()) {
        local_pane_->setQuickItems(lq.toArray(), spec.value(QStringLiteral("local_dir")).toString());
    }
    if (const auto rq = spec.value(QStringLiteral("remote_quick")); rq.isArray()) {
        remote_pane_->setQuickItems(rq.toArray(), spec.value(QStringLiteral("remote_dir")).toString());
    }
}

void FileTransferDialog::setConflictHandler(ConflictHandler handler) {
    conflict_handler_ = std::move(handler);
}

void FileTransferDialog::closeProgrammatically() {
    programmatic_close_ = true;
    close();
}

void FileTransferDialog::closeEvent(QCloseEvent* event) {
    if (!closed_notified_) {
        closed_notified_ = true;
        if (on_closed_) on_closed_(id_, programmatic_close_);
    }
    FramelessDialog::closeEvent(event);
}

QJsonObject FileTransferDialog::snapshotValues(const QStringList& local_override, const QStringList& remote_override) const {
    QJsonObject values;
    values.insert(QStringLiteral("local_path"), local_pane_->currentPath());
    values.insert(QStringLiteral("remote_path"), remote_pane_->currentPath());
    values.insert(QStringLiteral("local_table"),
        QJsonArray::fromStringList(local_override.isEmpty() ? local_pane_->selectedNames() : local_override));
    values.insert(QStringLiteral("remote_table"),
        QJsonArray::fromStringList(remote_override.isEmpty() ? remote_pane_->selectedNames() : remote_override));
    return values;
}

void FileTransferDialog::emitEvent(const QString& control_id, const QString& event_name, QJsonObject payload,
    const QStringList& local_override, const QStringList& remote_override) {
    if (!on_event_ || programmatic_close_) return;
    payload.insert(QStringLiteral("values"), snapshotValues(local_override, remote_override));
    on_event_(id_, control_id, event_name, QJsonDocument(payload).toJson(QJsonDocument::Compact));
}

void FileTransferDialog::triggerTransfer(FilePaneWidget::Side from_side, const QStringList& explicit_names) {
    const bool to_remote = (from_side == FilePaneWidget::Side::Local);
    auto* src = to_remote ? local_pane_ : remote_pane_;
    auto* dst = to_remote ? remote_pane_ : local_pane_;

    if (!remote_ready_ || !local_pane_->isReady() || !remote_pane_->isReady()) {
        status_label_->setText(QStringLiteral("目录尚未就绪，请稍候再试"));
        return;
    }

    QStringList names = explicit_names.isEmpty() ? src->selectedNames() : explicit_names;
    if (names.isEmpty()) {
        status_label_->setText(to_remote ? QStringLiteral("请先在左侧选择要上传的项目")
                                         : QStringLiteral("请先在右侧选择要下载的项目"));
        return;
    }

    const QStringList conflicts = dst->existingConflicts(names);
    if (!conflicts.isEmpty() && conflict_handler_) {
        const auto decision = conflict_handler_(conflicts, to_remote);
        if (decision == ConflictDecision::cancel) {
            status_label_->setText(QStringLiteral("已取消传输"));
            return;
        }
        if (decision == ConflictDecision::skip) {
            QStringList filtered;
            const bool case_insensitive = isWindowsStylePath(dst->currentPath());
            for (const auto& name : names) {
                bool matched = false;
                for (const auto& c : conflicts) {
                    if (case_insensitive ? (name.compare(c, Qt::CaseInsensitive) == 0) : (name == c)) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) filtered.append(name);
            }
            names = filtered;
            if (names.isEmpty()) {
                status_label_->setText(QStringLiteral("所选项目在目标目录均已存在，已跳过"));
                return;
            }
        }
    }

    if (to_remote) {
        emitEvent(QStringLiteral("upload_btn"), QStringLiteral("click"), {}, names, {});
    } else {
        emitEvent(QStringLiteral("download_btn"), QStringLiteral("click"), {}, {}, names);
    }
}

void FileTransferDialog::syncPaneTransferButtons() {
    const bool both_ready = local_pane_->isReady() && remote_pane_->isReady() && remote_ready_;
    local_pane_->setTransferActionEnabled(both_ready);
    remote_pane_->setTransferActionEnabled(both_ready);
}

void FileTransferDialog::applyPatch(const QJsonObject& patch) {
    if (patch.value(QStringLiteral("activate")).toBool()) {
        if (isMinimized()) showNormal();
        raise();
        activateWindow();
    }
    if (const auto title = patch.value(QStringLiteral("title")); title.isString()) {
        setDialogTitle(title.toString());
    }

    const auto controls = patch.value(QStringLiteral("controls")).isObject()
        ? patch.value(QStringLiteral("controls")).toObject()
        : patch;

    if (const auto lq = controls.value(QStringLiteral("local_quick")); lq.isObject()) {
        const auto obj = lq.toObject();
        local_pane_->setQuickItems(obj.value(QStringLiteral("items")).toArray(),
            obj.value(QStringLiteral("selected")).toString());
    }
    if (const auto rq = controls.value(QStringLiteral("remote_quick")); rq.isObject()) {
        const auto obj = rq.toObject();
        remote_pane_->setQuickItems(obj.value(QStringLiteral("items")).toArray(),
            obj.value(QStringLiteral("selected")).toString());
    }

    // Apply pane metadata before row updates so current_path_ is current.
    if (const auto lp = controls.value(QStringLiteral("local_pane")); lp.isObject()) {
        local_pane_->setPaneState(lp.toObject());
    } else if (const auto lpath = controls.value(QStringLiteral("local_path")); lpath.isObject()) {
        QJsonObject synth;
        synth.insert(QStringLiteral("path"), lpath.toObject().value(QStringLiteral("text")).toString());
        local_pane_->setPaneState(synth);
    }

    if (const auto rp = controls.value(QStringLiteral("remote_pane")); rp.isObject()) {
        const auto rpo = rp.toObject();
        if (rpo.contains(QStringLiteral("ready"))) remote_ready_ = rpo.value(QStringLiteral("ready")).toBool(true);
        remote_pane_->setPaneState(rpo);
    } else {
        if (controls.contains(QStringLiteral("remote_path"))) {
            const auto text = controls.value(QStringLiteral("remote_path")).toObject().value(QStringLiteral("text")).toString();
            if (!text.isEmpty()) remote_ready_ = true;
            QJsonObject synth;
            synth.insert(QStringLiteral("path"), text);
            synth.insert(QStringLiteral("ready"), remote_ready_);
            remote_pane_->setPaneState(synth);
        }
    }

    if (const auto lup = controls.value(QStringLiteral("local_up")); lup.isObject()) {
        local_pane_->setUpEnabled(lup.toObject().value(QStringLiteral("enabled")).toBool(true));
    }
    if (const auto rup = controls.value(QStringLiteral("remote_up")); rup.isObject()) {
        remote_pane_->setUpEnabled(rup.toObject().value(QStringLiteral("enabled")).toBool(true));
    }

    if (const auto lt = controls.value(QStringLiteral("local_table")); lt.isObject()) {
        local_pane_->setEntries(lt.toObject().value(QStringLiteral("rows")).toArray());
    }
    if (const auto rt = controls.value(QStringLiteral("remote_table")); rt.isObject()) {
        const auto rows = rt.toObject().value(QStringLiteral("rows")).toArray();
        if (!rows.isEmpty()) remote_ready_ = true;
        remote_pane_->setEntries(rows);
    }

    if (const auto li = controls.value(QStringLiteral("local_info")); li.isObject()) {
        local_pane_->setStatusInfo(li.toObject().value(QStringLiteral("text")).toString());
    }
    if (const auto ri = controls.value(QStringLiteral("remote_info")); ri.isObject()) {
        remote_pane_->setStatusInfo(ri.toObject().value(QStringLiteral("text")).toString());
    }

    if (const auto err = controls.value(QStringLiteral("file_transfer_error")); err.isString()) {
        remote_ready_ = false;
        QJsonObject synth;
        synth.insert(QStringLiteral("ready"), false);
        synth.insert(QStringLiteral("loading"), false);
        synth.insert(QStringLiteral("error"), err.toString());
        remote_pane_->setPaneState(synth);
    }

    if (const auto ts = controls.value(QStringLiteral("transfer_state")); ts.isObject()) {
        applyTransferState(ts.toObject());
    } else {
        if (const auto tp = controls.value(QStringLiteral("transfer_progress")); tp.isObject()) {
            const int val = std::clamp(tp.toObject().value(QStringLiteral("value")).toInt(progress_bar_->value()), 0, 100);
            progress_bar_->setValue(val);
            percent_label_->setText(QStringLiteral("%1%").arg(val));
        }
        if (const auto sl = controls.value(QStringLiteral("status_label")); sl.isObject()) {
            const QString txt = sl.toObject().value(QStringLiteral("text")).toString();
            if (!txt.isEmpty()) status_label_->setText(txt);
        }
    }

    if (const auto cb = controls.value(QStringLiteral("cancel_btn")); cb.isObject()) {
        cancel_btn_->setEnabled(cb.toObject().value(QStringLiteral("enabled")).toBool(busy_));
    }

    syncPaneTransferButtons();
}

void FileTransferDialog::applyTransferState(const QJsonObject& state) {
    if (state == last_transfer_state_) return;
    last_transfer_state_ = state;

    busy_ = state.value(QStringLiteral("busy")).toBool(false);
    scanning_ = state.value(QStringLiteral("scanning")).toBool(false);
    const bool pacing = state.value(QStringLiteral("pacing")).toBool(false);
    pacing_badge_->setVisible(pacing);
    cancel_btn_->setEnabled(busy_);

    const auto active_val = state.value(QStringLiteral("active"));
    last_active_ = active_val.isObject() ? active_val.toObject() : QJsonObject{};
    last_queue_ = state.value(QStringLiteral("queue")).toArray();
    last_queue_total_ = state.value(QStringLiteral("queue_total")).toInt(last_queue_.size());
    last_history_ = state.value(QStringLiteral("history")).toArray();

    if (!last_active_.isEmpty()) {
        const int pct = std::clamp(last_active_.value(QStringLiteral("percent")).toInt(0), 0, 100);
        const qint64 done = static_cast<qint64>(last_active_.value(QStringLiteral("done")).toDouble(0.0));
        const qint64 total = static_cast<qint64>(last_active_.value(QStringLiteral("total")).toDouble(0.0));
        const qint64 bps = static_cast<qint64>(last_active_.value(QStringLiteral("bps")).toDouble(0.0));
        const int eta_sec = last_active_.value(QStringLiteral("eta_sec")).toInt(-1);
        const bool is_up = last_active_.value(QStringLiteral("dir")).toString() == QLatin1String("upload");
        const QString name = last_active_.value(QStringLiteral("name")).toString();

        progress_bar_->setValue(pct);
        percent_label_->setText(QStringLiteral("%1%").arg(pct));

        QStringList parts;
        parts.append(QStringLiteral("%1 %2").arg(is_up ? QStringLiteral("上传") : QStringLiteral("下载"), name));
        if (total > 0 || done > 0) {
            parts.append(QStringLiteral("%1 / %2").arg(formatTransferBytes(done), formatTransferBytes(total)));
        }
        if (bps > 0) {
            parts.append(formatTransferBytes(bps) + QStringLiteral("/s"));
        }
        if (eta_sec >= 0) {
            parts.append(QStringLiteral("剩余 %1").arg(formatTransferDuration(eta_sec)));
        }
        if (last_queue_total_ > 0) {
            parts.append(QStringLiteral("待传 %1 项").arg(last_queue_total_));
        }
        status_label_->setText(parts.join(QStringLiteral(" · ")));
    } else if (scanning_) {
        progress_bar_->setValue(0);
        percent_label_->setText(QStringLiteral("…"));
    }

    updateQueueToggleLabel();
    if (queue_drawer_->isVisible()) {
        refreshQueueDrawer();
    }
}

void FileTransferDialog::updateQueueToggleLabel() {
    const int pending = last_queue_total_ + (last_active_.isEmpty() ? 0 : 1);
    const int hist = last_history_.size();
    queue_toggle_btn_->setText(pending > 0
        ? QStringLiteral("队列 (%1)").arg(pending)
        : QStringLiteral("记录 (%1)").arg(hist));
}

void FileTransferDialog::refreshQueueDrawer() {
    const QSignalBlocker blocker(queue_tree_);
    queue_tree_->setUpdatesEnabled(false);
    queue_tree_->clear();

    const QColor muted(AppTheme::current().text_muted);
    const QColor danger(AppTheme::current().danger);

    if (!last_active_.isEmpty()) {
        auto* row = new QTreeWidgetItem(queue_tree_);
        row->setSizeHint(0, QSize(0, 30));
        const bool is_up = last_active_.value(QStringLiteral("dir")).toString() == QLatin1String("upload");
        const int pct = last_active_.value(QStringLiteral("percent")).toInt(0);
        row->setText(0, last_active_.value(QStringLiteral("name")).toString());
        row->setText(1, is_up ? QStringLiteral("上传中") : QStringLiteral("下载中"));
        row->setText(2, QStringLiteral("%1% · %2").arg(pct).arg(
            formatTransferBytes(static_cast<qint64>(last_active_.value(QStringLiteral("total")).toDouble(0.0)))));
        auto* act_lbl = new QLabel(QStringLiteral("进行中"), queue_tree_);
        act_lbl->setObjectName(QStringLiteral("muted"));
        act_lbl->setAlignment(Qt::AlignCenter);
        queue_tree_->setItemWidget(row, 3, act_lbl);
    }

    for (const auto& v : last_queue_) {
        if (!v.isObject()) continue;
        const auto obj = v.toObject();
        const qint64 qid = static_cast<qint64>(obj.value(QStringLiteral("id")).toDouble(0.0));
        const bool is_up = obj.value(QStringLiteral("dir")).toString() == QLatin1String("upload");
        const bool is_mkdir = obj.value(QStringLiteral("kind")).toString() == QLatin1String("mkdir_remote");

        auto* row = new QTreeWidgetItem(queue_tree_);
        row->setSizeHint(0, QSize(0, 30));
        row->setText(0, obj.value(QStringLiteral("name")).toString());
        row->setText(1, is_mkdir ? QStringLiteral("建目录") : (is_up ? QStringLiteral("待上传") : QStringLiteral("待下载")));
        row->setText(2, is_mkdir ? QStringLiteral("—")
            : formatTransferBytes(static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(0.0))));

        auto* rm_btn = new QPushButton(QStringLiteral("移除"), queue_tree_);
        rm_btn->setObjectName(QStringLiteral("miniGhostBtn"));
        rm_btn->setCursor(Qt::PointingHandCursor);
        connect(rm_btn, &QPushButton::clicked, this, [this, qid] {
            QJsonObject payload;
            payload.insert(QStringLiteral("id"), qid);
            emitEvent(QStringLiteral("queue_remove"), QStringLiteral("click"), std::move(payload));
        });
        queue_tree_->setItemWidget(row, 3, rm_btn);
    }

    for (const auto& v : last_history_) {
        if (!v.isObject()) continue;
        const auto obj = v.toObject();
        const bool ok = obj.value(QStringLiteral("ok")).toBool(true);
        const bool is_up = obj.value(QStringLiteral("dir")).toString() == QLatin1String("upload");

        auto* row = new QTreeWidgetItem(queue_tree_);
        row->setSizeHint(0, QSize(0, 30));
        row->setText(0, obj.value(QStringLiteral("name")).toString());
        row->setText(1, is_up ? QStringLiteral("已上传") : QStringLiteral("已下载"));
        row->setText(2, ok
            ? QStringLiteral("✓ %1").arg(formatTransferBytes(static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(0.0))))
            : QStringLiteral("✕ %1").arg(obj.value(QStringLiteral("message")).toString()));
        row->setForeground(2, ok ? muted : danger);
        row->setText(3, ok ? QStringLiteral("完成") : QStringLiteral("失败"));
        row->setTextAlignment(3, Qt::AlignCenter);
        row->setForeground(3, ok ? muted : danger);
    }

    clear_history_btn_->setEnabled(!last_history_.isEmpty());
    queue_header_label_->setText(last_queue_total_ > last_queue_.size()
        ? QStringLiteral("传输队列（显示前 %1 / %2 项）与最近记录").arg(last_queue_.size()).arg(last_queue_total_)
        : QStringLiteral("传输队列与最近记录"));
    queue_tree_->setUpdatesEnabled(true);
}
