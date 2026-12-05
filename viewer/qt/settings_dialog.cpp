#include "settings_dialog.h"

#include <QPointer>
#include "app_theme.h"
#include "update_client.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>
#include <limits>
#include <tuple>

namespace {

constexpr int pageIndexRole = Qt::UserRole;
constexpr int searchTextRole = Qt::UserRole + 1;
const auto extensionsGroup = QStringLiteral("插件与扩展");

enum class PluginIcon { configure, remove, back };

class PluginActionButton final : public QToolButton {
public:
    PluginActionButton(PluginIcon icon, const QString& label, QWidget* parent)
        : QToolButton(parent), icon_(icon) {
        setObjectName(QStringLiteral("pluginAction"));
        setProperty("destructive", icon_ == PluginIcon::remove);
        setFixedSize(32, 32);
        setAutoRaise(true);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setToolTip(label);
        setAccessibleName(label);
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QToolButton::paintEvent(event);
        const auto& theme = AppTheme::current();
        const bool hot = underMouse() || hasFocus();
        const auto color = icon_ == PluginIcon::remove && hot ? theme.danger
            : hot ? theme.text : theme.text_secondary;
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.translate(QRectF(rect()).center() - QPointF(9, 9));
        painter.setPen(QPen(QColor(color), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));

        QPainterPath lines;
        switch (icon_) {
        case PluginIcon::configure:
            painter.drawLine(QPointF(2, 5), QPointF(6, 5));
            painter.drawLine(QPointF(10, 5), QPointF(16, 5));
            painter.drawEllipse(QPointF(8, 5), 2, 2);
            painter.drawLine(QPointF(2, 13), QPointF(10, 13));
            painter.drawLine(QPointF(14, 13), QPointF(16, 13));
            painter.drawEllipse(QPointF(12, 13), 2, 2);
            break;
        case PluginIcon::remove:
            painter.drawLine(QPointF(2.5, 4.5), QPointF(15.5, 4.5));
            lines.moveTo(6.5, 4.5);
            lines.lineTo(7, 2.5);
            lines.lineTo(11, 2.5);
            lines.lineTo(11.5, 4.5);
            lines.moveTo(4.5, 4.5);
            lines.lineTo(5.5, 15.5);
            lines.lineTo(12.5, 15.5);
            lines.lineTo(13.5, 4.5);
            painter.drawLine(QPointF(8, 8), QPointF(8, 12.5));
            painter.drawLine(QPointF(10, 8), QPointF(10, 12.5));
            break;
        case PluginIcon::back:
            lines.moveTo(8, 4);
            lines.lineTo(3, 9);
            lines.lineTo(8, 14);
            painter.drawLine(QPointF(3, 9), QPointF(15, 9));
            break;
        }
        painter.drawPath(lines);
    }

private:
    PluginIcon icon_;
};

QScrollArea* wrapScrollable(QWidget* inner, QWidget* parent) {
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    return scroll;
}

QFrame* makeCard(QWidget* parent, QVBoxLayout** out_layout = nullptr) {
    auto* card = new QFrame(parent);
    card->setObjectName(QStringLiteral("settingsCard"));
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(12);
    if (out_layout) *out_layout = layout;
    return card;
}

QLabel* makeSectionTitle(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("sectionTitle"));
    label->setTextFormat(Qt::PlainText);
    return label;
}

QLabel* makeMuted(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("muted"));
    label->setWordWrap(true);
    label->setTextFormat(Qt::PlainText);
    return label;
}

QScrollArea* makePage(const QString& title, QWidget* parent, QToolButton* back = nullptr) {
    auto* container = new QWidget;
    auto* layout = new QVBoxLayout(container);
    layout->setContentsMargins(22, 18, 22, 18);
    layout->setSpacing(14);
    auto* heading = makeSectionTitle(title, container);
    if (back) {
        auto* header = new QHBoxLayout;
        header->addWidget(back);
        header->addWidget(heading, 1);
        layout->addLayout(header);
    } else {
        layout->addWidget(heading);
    }
    layout->addStretch(1);
    return wrapScrollable(container, parent);
}

QFrame* addPageCard(QScrollArea* page, QVBoxLayout** card_layout) {
    auto* container = page->widget();
    auto* layout = static_cast<QVBoxLayout*>(container->layout());
    auto* card = makeCard(container, card_layout);
    layout->insertWidget(layout->count() - 1, card);
    return card;
}

QVBoxLayout* addCardSlot(QScrollArea* page) {
    auto* layout = static_cast<QVBoxLayout*>(page->widget()->layout());
    auto* slot = new QVBoxLayout;
    layout->insertLayout(layout->count() - 1, slot);
    return slot;
}

void appendSearchTerms(QStringList& terms, const QWidget* widget) {
    for (const auto* label : widget->findChildren<QLabel*>()) terms.append(label->text());
    for (const auto* control : widget->findChildren<QAbstractButton*>()) {
        terms.append(control->text().isEmpty() ? control->accessibleName() : control->text());
    }
    for (const auto* combo : widget->findChildren<QComboBox*>()) {
        for (int i = 0; i < combo->count(); ++i) terms.append(combo->itemText(i));
    }
    for (const auto* edit : widget->findChildren<QLineEdit*>()) terms.append(edit->placeholderText());
    for (const auto* edit : widget->findChildren<QPlainTextEdit*>()) terms.append(edit->placeholderText());
}

} // namespace

SettingsDialog::SettingsDialog(QWidget* parent, UpdateClient* updater, RegistrationWriter writer)
    : FramelessDialog(QStringLiteral("设置 · P2P Remote"), true, parent), updater_(updater),
      write_registration_(std::move(writer)) {
    if (!write_registration_) {
        write_registration_ = [](const QString& id, p2premote::PluginRegistration state, RegistrationResult done) {
            done(AppSettings::setPluginRegistration(id, state) ? QString{} : QStringLiteral("保存插件状态失败"));
        };
    }
    setObjectName(QStringLiteral("settingsDialog"));
    setMinimumSize(700, 480);
    resize(800, 560);

    contentLayout()->setContentsMargins(0, 0, 0, 0);
    contentLayout()->setSpacing(0);

    auto* body = new QWidget(contentWidget());
    auto* body_layout = new QHBoxLayout(body);
    body_layout->setContentsMargins(0, 0, 0, 0);
    body_layout->setSpacing(0);

    auto* sidebar = new QFrame(body);
    sidebar->setObjectName(QStringLiteral("settingsSidebar"));
    sidebar->setFixedWidth(208);
    auto* sidebar_layout = new QVBoxLayout(sidebar);
    sidebar_layout->setContentsMargins(8, 10, 8, 8);
    sidebar_layout->setSpacing(6);
    search_ = new QLineEdit(sidebar);
    search_->setObjectName(QStringLiteral("settingsSearch"));
    search_->setPlaceholderText(QStringLiteral("搜索设置"));
    search_->setAccessibleName(QStringLiteral("搜索设置"));
    search_->setClearButtonEnabled(true);
    sidebar_layout->addWidget(search_);

    nav_ = new QTreeWidget(sidebar);
    nav_->setObjectName(QStringLiteral("settingsNav"));
    nav_->setHeaderHidden(true);
    nav_->setIndentation(14);
    nav_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sidebar_layout->addWidget(nav_, 1);
    body_layout->addWidget(sidebar);

    pages_ = new QStackedWidget(body);
    body_layout->addWidget(pages_, 1);
    contentLayout()->addWidget(body, 1);

    const QString general = QStringLiteral("常规");
    const QString appearance = QStringLiteral("外观");
    const QString media = QStringLiteral("远控与媒体");
    const QString security = QStringLiteral("本机与安全");
    for (const auto& group : {general, appearance, media, security, extensionsGroup}) ensureNavItem({group});
    extensions_ = ensureNavItem({extensionsGroup});

    addPage({general, QStringLiteral("使用与窗口")}, buildWindowPage());
    addPage({general, QStringLiteral("账号服务")}, buildAccountPage());
    addPage({general, QStringLiteral("软件更新")}, buildUpdatePage());
    addPage({appearance, QStringLiteral("主题与配色")}, buildAppearancePage(false));
    addPage({appearance, QStringLiteral("界面字号")}, buildAppearancePage(true));
    addPage({media, QStringLiteral("画面与画质")}, buildPicturePage());
    addPage({media, QStringLiteral("音频")}, buildAudioPage());
#if defined(Q_OS_WIN)
    auto* host_page = makePage(QStringLiteral("被控策略"), pages_);
    QVBoxLayout* host_layout{};
    auto* host_card = addPageCard(host_page, &host_layout);
    auto_receive_ = new QCheckBox(QStringLiteral("登录后自动开启远程接收（本机已添加时）"), host_card);
    host_layout->addWidget(auto_receive_);
    addPage({security, QStringLiteral("被控策略")}, host_page);
#endif
    const auto plugins = AppSettings::discoverPlugins();
    auto* plugin_list = makePage(extensionsGroup, pages_);
    auto* plugin_list_layout = static_cast<QVBoxLayout*>(plugin_list->widget()->layout());
    plugin_list_layout->insertWidget(1, makeMuted(QStringLiteral("停用端口转发会关闭已有转发连接。其他插件变更在下次连接时生效。"),
        plugin_list->widget()));
    addPage({extensionsGroup}, plugin_list);
    ensureNavItem({media, QStringLiteral("输入与控制")});
    addPage({media, QStringLiteral("画面浮层")}, buildOverlayPage());

    struct Contribution {
        const PluginSettingSpec* plugin;
        const PluginSettingsEntry* entry;
        QScrollArea* plugin_page;
    };
    QVector<Contribution> contributions;
    for (const auto& plugin : plugins) {
        auto* page = addPluginListEntry(plugin_list, plugin);
        if (!page) continue;
        for (const auto& entry : plugin.entries) contributions.append({&plugin, &entry, page});
    }
    if (plugins.isEmpty()) plugin_list_layout->insertWidget(2, makeMuted(QStringLiteral("没有已安装的插件。"), plugin_list->widget()));
    std::stable_sort(contributions.begin(), contributions.end(), [](const Contribution& a, const Contribution& b) {
        return std::tie(a.entry->order, a.plugin->id, a.entry->section) <
            std::tie(b.entry->order, b.plugin->id, b.entry->section);
    });
    loading_ = true;
    for (const auto& contribution : contributions) {
        addPluginCard(*contribution.plugin, *contribution.entry, contribution.plugin_page);
    }
    loading_ = false;

    updatePluginConditions();
    indexNavigation();
    no_results_ = makeMuted(QStringLiteral("没有匹配的设置"), pages_);
    no_results_->setAlignment(Qt::AlignCenter);
    pages_->addWidget(no_results_);

    // Bottom footer bar
    auto* footer = new QFrame(contentWidget());
    footer->setObjectName(QStringLiteral("remoteStatusbar"));
    auto* footer_layout = new QHBoxLayout(footer);
    footer_layout->setContentsMargins(16, 10, 16, 10);
    footer_layout->setSpacing(10);

    save_hint_ = makeMuted(QStringLiteral("外观设置会实时预览；插件设置将在下一次连接或插件重新读取配置时生效。"), footer);
    footer_layout->addWidget(save_hint_, 1);

    auto* reset_btn = new QPushButton(QStringLiteral("恢复默认"), footer);
    reset_btn->setProperty("variant", QStringLiteral("subtle"));
    auto* close_btn = new QPushButton(QStringLiteral("取消"), footer);
    auto* save_btn = new QPushButton(QStringLiteral("保存设置"), footer);
    save_btn->setObjectName(QStringLiteral("primary"));
    footer_layout->addWidget(reset_btn);
    footer_layout->addWidget(close_btn);
    footer_layout->addWidget(save_btn);
    contentLayout()->addWidget(footer);

    connect(nav_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
        if (item && item->data(0, pageIndexRole).isValid()) showPage(item);
    });
    connect(nav_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        if (item == extensions_) showPage(item);
    });
    connect(search_, &QLineEdit::textChanged, this, &SettingsDialog::filterNavigation);
    connect(save_btn, &QPushButton::clicked, this, [this] {
        if (saveAll()) accept();
    });
    connect(close_btn, &QPushButton::clicked, this, &QDialog::reject);
    connect(this, &QDialog::rejected, this, [] {
        AppTheme::apply(AppSettings::instance().data());
    });
    connect(reset_btn, &QPushButton::clicked, this, &SettingsDialog::resetAll);

    auto& settings = AppSettings::instance();
    settings.reload();
    initial_server_ = settings.data().default_server;
    loadAppControls(settings.data());
    filterNavigation({});
}

QTreeWidgetItem* SettingsDialog::ensureNavItem(const QStringList& path) {
    auto* parent = nav_->invisibleRootItem();
    for (const auto& label : path) {
        QTreeWidgetItem* item{};
        for (int row = 0; row < parent->childCount(); ++row) {
            if (parent->child(row)->text(0) == label) {
                item = parent->child(row);
                break;
            }
        }
        if (!item) {
            item = new QTreeWidgetItem(parent, {label});
            item->setToolTip(0, label);
            item->setFlags(Qt::ItemIsEnabled);
            if (parent == nav_->invisibleRootItem()) {
                // Let the theme supply the font size so appearance preview still applies.
                QFont font;
                font.setBold(true);
                item->setFont(0, font);
            }
        }
        parent = item;
    }
    return parent;
}

void SettingsDialog::addPage(const QStringList& path, QScrollArea* page) {
    auto* item = ensureNavItem(path);
    item->setData(0, pageIndexRole, pages_->addWidget(page));
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
}

void SettingsDialog::indexNavigation() {
    for (QTreeWidgetItemIterator it(nav_); *it; ++it) {
        auto* item = *it;
        const auto index = item->data(0, pageIndexRole);
        if (!index.isValid()) continue;
        QStringList terms{item->text(0)};
        if (item->parent()) terms.append(item->parent()->text(0));
        const auto* page = pages_->widget(index.toInt());
        if (page->property("pluginOnlyPage").toBool() &&
            page->findChildren<QFrame*>(QStringLiteral("settingsCard")).isEmpty()) {
            item->setData(0, searchTextRole, {});
            continue;
        }
        appendSearchTerms(terms, page);
        if (item == extensions_) {
            for (const auto& card : plugin_cards_) appendSearchTerms(terms, card.card);
        }
        item->setData(0, searchTextRole, terms.join(QLatin1Char('\n')));
    }
}

void SettingsDialog::filterNavigation(const QString& query) {
    const auto words = query.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    const auto* previous = nav_->currentItem();
    QTreeWidgetItem* selected{};
    QTreeWidgetItem* first{};
    const QSignalBlocker block_signals(nav_);
    for (int i = 0; i < nav_->topLevelItemCount(); ++i) {
        auto* group = nav_->topLevelItem(i);
        const auto matches = [&](QTreeWidgetItem* item) {
            const auto index = item->data(0, pageIndexRole);
            const auto text = item->data(0, searchTextRole);
            const bool match = index.isValid() && text.isValid() && std::ranges::all_of(words, [&](const QString& word) {
                return text.toString().contains(word, Qt::CaseInsensitive);
            });
            item->setFlags(match ? Qt::ItemIsEnabled | Qt::ItemIsSelectable : Qt::ItemIsEnabled);
            if (match && !first) first = item;
            if (match && item == previous) selected = item;
            return match;
        };
        bool visible = matches(group);
        for (int j = 0; j < group->childCount(); ++j) {
            auto* page = group->child(j);
            const bool match = matches(page);
            page->setHidden(!match);
            visible |= match;
        }
        group->setHidden(!visible);
        if (visible) group->setExpanded(true);
    }
    if (!selected) selected = first;
    nav_->setCurrentItem(selected);
    showPage(selected);
}

void SettingsDialog::showPage(QTreeWidgetItem* item) {
    showContent(item ? pages_->widget(item->data(0, pageIndexRole).toInt()) : no_results_);
}

void SettingsDialog::showContent(QWidget* page) {
    if (page == pages_->currentWidget()) return;

    // Both entry points display the same editors. Move each card between its
    // slots without rebuilding controls or losing unsaved changes.
    for (const auto& card : plugin_cards_) {
        if (!card.contributed_layout) continue;
        auto* layout = page == card.plugin_page ? card.plugin_layout : card.contributed_layout;
        if (card.card->parentWidget() == layout->parentWidget()) continue;
        layout->addWidget(card.card);
        card.card->show();
    }
    pages_->setCurrentWidget(page);
}

QScrollArea* SettingsDialog::buildAppearancePage(bool font_page) {
    auto* page = makePage(font_page ? QStringLiteral("界面字号") : QStringLiteral("主题与配色"), pages_);
    QVBoxLayout* card_layout{};
    auto* card = addPageCard(page, &card_layout);
    auto* form = new QFormLayout;
    form->setHorizontalSpacing(18);
    form->setVerticalSpacing(14);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    if (font_page) {
        font_combo_ = new QComboBox(card);
        font_combo_->addItem(QStringLiteral("紧凑（13 px）"), 13);
        font_combo_->addItem(QStringLiteral("标准（14 px）"), 14);
        font_combo_->addItem(QStringLiteral("舒适（15 px）"), 15);
        form->addRow(QStringLiteral("界面字号"), font_combo_);
        connect(font_combo_, &QComboBox::currentIndexChanged, this, &SettingsDialog::previewAppearance);
    } else {
        theme_combo_ = new QComboBox(card);
        theme_combo_->addItem(QStringLiteral("深邃暗黑（默认）"), QStringLiteral("dark"));
        theme_combo_->addItem(QStringLiteral("午夜深蓝"), QStringLiteral("midnight"));
        theme_combo_->addItem(QStringLiteral("简约浅色"), QStringLiteral("light"));
        form->addRow(QStringLiteral("主题皮肤"), theme_combo_);

        accent_combo_ = new QComboBox(card);
        accent_combo_->addItem(QStringLiteral("科技蓝"), QStringLiteral("blue"));
        accent_combo_->addItem(QStringLiteral("翡翠绿"), QStringLiteral("emerald"));
        accent_combo_->addItem(QStringLiteral("星云紫"), QStringLiteral("violet"));
        accent_combo_->addItem(QStringLiteral("琥珀橙"), QStringLiteral("amber"));
        form->addRow(QStringLiteral("主题强调色"), accent_combo_);
        connect(theme_combo_, &QComboBox::currentIndexChanged, this, &SettingsDialog::previewAppearance);
        connect(accent_combo_, &QComboBox::currentIndexChanged, this, &SettingsDialog::previewAppearance);
    }

    card_layout->addLayout(form);
    return page;
}

QScrollArea* SettingsDialog::buildWindowPage() {
    auto* page = makePage(QStringLiteral("使用与窗口"), pages_);
    QVBoxLayout* card_layout{};
    auto* card = addPageCard(page, &card_layout);
    close_to_tray_ = new QCheckBox(QStringLiteral("关闭主窗口时最小化到系统托盘"), card);
    card_layout->addWidget(close_to_tray_);
    return page;
}

QScrollArea* SettingsDialog::buildAccountPage() {
    auto* page = makePage(QStringLiteral("账号服务"), pages_);
    QVBoxLayout* card_layout{};
    auto* card = addPageCard(page, &card_layout);
    auto* form = new QFormLayout;
    form->setHorizontalSpacing(18);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    default_server_ = new QLineEdit(card);
    default_server_->setPlaceholderText(QStringLiteral("https://"));
    form->addRow(QStringLiteral("默认服务地址"), default_server_);
    card_layout->addLayout(form);
    return page;
}

QScrollArea* SettingsDialog::buildUpdatePage() {
    auto* page = makePage(QStringLiteral("软件更新"), pages_);
    QVBoxLayout* upd_layout{};
    auto* upd_card = addPageCard(page, &upd_layout);
    auto* upd_hdr = new QHBoxLayout;
    upd_hdr->setContentsMargins(0, 0, 0, 0);
    upd_hdr->setSpacing(10);
    auto* ver_lbl = new QLabel(QStringLiteral("当前版本 v%1").arg(UpdateClient::currentVersion()), upd_card);
    ver_lbl->setObjectName(QStringLiteral("cardTitle"));
    ver_lbl->setTextFormat(Qt::PlainText);
    upd_hdr->addWidget(ver_lbl, 1);

    check_update_btn_ = new QPushButton(QStringLiteral("检查更新"), upd_card);
    check_update_btn_->setProperty("variant", QStringLiteral("subtle"));
    connect(check_update_btn_, &QPushButton::clicked, this, [this] {
        if (!updater_) return;
        updater_->applySettings(auto_check_updates_->isChecked(),
                                auto_download_updates_->isChecked(),
                                update_mirror_url_->text().trimmed());
        if (updater_->state() == UpdateState::ReadyToInstall) {
            updater_->installUpdate();
        } else if (updater_->state() == UpdateState::Available) {
            updater_->downloadUpdate();
        } else {
            updater_->checkForUpdates(true);
        }
    });
    upd_hdr->addWidget(check_update_btn_);
    upd_layout->addLayout(upd_hdr);

    update_status_label_ = makeMuted(QStringLiteral("从 GitHub Releases 自动检查已签名的版本更新。"), upd_card);
    upd_layout->addWidget(update_status_label_);

    auto_check_updates_ = new QCheckBox(QStringLiteral("启动及后台定期自动检查更新"), upd_card);
    upd_layout->addWidget(auto_check_updates_);

    auto_download_updates_ = new QCheckBox(QStringLiteral("自动在后台下载并校验新版本"), upd_card);
    upd_layout->addWidget(auto_download_updates_);

    auto* upd_form = new QFormLayout;
    upd_form->setHorizontalSpacing(18);
    upd_form->setVerticalSpacing(10);
    upd_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    update_mirror_url_ = new QLineEdit(upd_card);
    update_mirror_url_->setPlaceholderText(QStringLiteral("留空使用默认 GitHub Releases；可填镜像前缀或自定义清单 URL"));
    upd_form->addRow(QStringLiteral("更新源/镜像"), update_mirror_url_);
    upd_layout->addLayout(upd_form);

    if (updater_) {
        connect(updater_, &UpdateClient::stateChanged, this, &SettingsDialog::syncUpdateStatus);
        connect(updater_, &UpdateClient::progressChanged, this, [this] { syncUpdateStatus(); });
        syncUpdateStatus();
    } else {
        check_update_btn_->setEnabled(false);
    }

    return page;
}

void SettingsDialog::syncUpdateStatus() {
    if (!updater_ || !update_status_label_ || !check_update_btn_) return;
    const auto st = updater_->state();
    QString msg = updater_->statusMessage();
    if (st == UpdateState::Downloading && updater_->totalBytes() > 0) {
        const int pct = static_cast<int>((updater_->downloadedBytes() * 100) / updater_->totalBytes());
        msg = QStringLiteral("正在下载更新：%1%").arg(pct);
    }
    if (msg.isEmpty()) {
        msg = updater_->isConfigured()
            ? QStringLiteral("从 GitHub Releases 自动检查已签名的版本更新。")
            : QStringLiteral("当前开发构建未配置更新签名公钥。");
    }
    update_status_label_->setText(msg);

    if (st == UpdateState::Checking || st == UpdateState::Downloading ||
        st == UpdateState::Verifying || st == UpdateState::Installing) {
        check_update_btn_->setEnabled(false);
        check_update_btn_->setText(st == UpdateState::Downloading ? QStringLiteral("下载中…") : QStringLiteral("处理中…"));
    } else if (st == UpdateState::ReadyToInstall) {
        check_update_btn_->setEnabled(true);
        check_update_btn_->setText(QStringLiteral("立即重启更新"));
    } else if (st == UpdateState::Available) {
        check_update_btn_->setEnabled(true);
        check_update_btn_->setText(QStringLiteral("下载更新"));
    } else {
        check_update_btn_->setEnabled(true);
        check_update_btn_->setText(QStringLiteral("检查更新"));
    }
}

QScrollArea* SettingsDialog::buildPicturePage() {
    auto* page = makePage(QStringLiteral("画面与画质"), pages_);
    QVBoxLayout* video_layout{};
    auto* video_card = addPageCard(page, &video_layout);
    auto* vform = new QFormLayout;
    vform->setHorizontalSpacing(18);
    vform->setVerticalSpacing(12);
    vform->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    bitrate_combo_ = new QComboBox(video_card);
    for (const auto mode : video_bitrate_modes)
        bitrate_combo_->addItem(videoBitrateLabel(mode), static_cast<int>(mode));
    vform->addRow(QStringLiteral("默认画质码率"), bitrate_combo_);

    auto* custom = new QHBoxLayout;
    custom_bitrate_ = new QSlider(Qt::Horizontal, video_card);
    custom_bitrate_->setRange(2, 30);
    auto* bitrate_value = new QLabel(QStringLiteral("%1 Mbps").arg(custom_bitrate_->value()), video_card);
    connect(custom_bitrate_, &QSlider::valueChanged, bitrate_value, [bitrate_value](int value) {
        bitrate_value->setText(QStringLiteral("%1 Mbps").arg(value));
    });
    connect(bitrate_combo_, &QComboBox::currentIndexChanged, custom_bitrate_, [this] {
        custom_bitrate_->setEnabled(bitrate_combo_->currentData().toInt() == static_cast<int>(VideoBitrateMode::custom));
    });
    custom->addWidget(custom_bitrate_, 1);
    custom->addWidget(bitrate_value);
    auto* custom_row = new QWidget(video_card);
    custom->setContentsMargins(0, 0, 0, 0);
    custom_row->setLayout(custom);
    vform->addRow(QStringLiteral("自定义码率上限"), custom_row);

    fps_combo_ = new QComboBox(video_card);
    fps_combo_->addItem(QStringLiteral("30 帧"), 30);
    fps_combo_->addItem(QStringLiteral("60 帧"), 60);
    vform->addRow(QStringLiteral("默认帧率"), fps_combo_);

    video_layout->addLayout(vform);
    return page;
}

QScrollArea* SettingsDialog::buildAudioPage() {
    auto* page = makePage(QStringLiteral("音频"), pages_);
    QVBoxLayout* audio_layout{};
    auto* audio_card = addPageCard(page, &audio_layout);
    speaker_enabled_ = new QCheckBox(QStringLiteral("默认开启远端扬声器声音"), audio_card);
    audio_layout->addWidget(speaker_enabled_);

    auto* aform = new QFormLayout;
    aform->setHorizontalSpacing(18);
    aform->setVerticalSpacing(12);
    aform->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    volume_combo_ = new QComboBox(audio_card);
    volume_combo_->addItem(QStringLiteral("100%"), 100);
    volume_combo_->addItem(QStringLiteral("75%"), 75);
    volume_combo_->addItem(QStringLiteral("50%"), 50);
    volume_combo_->addItem(QStringLiteral("25%"), 25);
    aform->addRow(QStringLiteral("默认扬声器音量"), volume_combo_);
    audio_layout->addLayout(aform);

    mic_fallback_ = new QCheckBox(QStringLiteral("远端无虚拟声卡时，将对讲麦克风声音由远端扬声器播放"), audio_card);
    audio_layout->addWidget(mic_fallback_);
    return page;
}

QScrollArea* SettingsDialog::buildOverlayPage() {
    auto* page = makePage(QStringLiteral("画面浮层"), pages_);
    QVBoxLayout* card_layout{};
    auto* card = addPageCard(page, &card_layout);
    show_diagnostics_ = new QCheckBox(QStringLiteral("显示画面浮层"), card);
    card_layout->addWidget(show_diagnostics_);
    return page;
}

QScrollArea* SettingsDialog::addPluginListEntry(QScrollArea* list, const PluginSettingSpec& plugin) {
    using p2premote::PluginRegistration;
    QVBoxLayout* layout{};
    auto* card = addPageCard(list, &layout);
    card->setProperty("pluginId", plugin.id);
    layout->setContentsMargins(16, 12, 14, 12);
    auto* row = new QHBoxLayout;
    auto* summary = new QVBoxLayout;
    summary->setSpacing(4);
    auto* title = makeSectionTitle(plugin.name, card);
    title->setWordWrap(true);
    summary->addWidget(title);
    auto details = QStringLiteral("%1 · v%2").arg(plugin.id, plugin.version);
    if (!plugin.roles.isEmpty()) details += QStringLiteral(" · 角色 %1").arg(plugin.roles.join(u'/'));
    if (!plugin.permissions.isEmpty()) details += QStringLiteral(" · 权限 %1").arg(plugin.permissions.join(QStringLiteral(", ")));
    summary->addWidget(makeMuted(details, card));
    if (!plugin.description.isEmpty()) summary->addWidget(makeMuted(plugin.description, card));
    row->addLayout(summary, 1);

    auto* actions = new QHBoxLayout;
    actions->setSpacing(6);
    auto* toggle = new ToggleSwitch(card);
    toggle->setFocusPolicy(Qt::StrongFocus);
    toggle->setAccessibleName(QStringLiteral("启用「%1」").arg(plugin.name));
    toggle->setChecked(plugin.enabled);
    toggle->setEnabled(plugin.can_enable);
    const auto show_enabled = [toggle](bool enabled) {
        toggle->setToolTip(!toggle->isEnabled() ? QStringLiteral("插件清单已停用")
            : enabled ? QStringLiteral("停用插件") : QStringLiteral("启用插件"));
    };
    show_enabled(plugin.enabled);
    connect(toggle, &QAbstractButton::toggled, this, [this, card, toggle, id = plugin.id, show_enabled](bool enabled) {
        card->setEnabled(false);
        const auto next = enabled ? PluginRegistration::installed : PluginRegistration::disabled;
        write_registration_(id, next, [this, guard = QPointer<QFrame>(card), toggle, enabled, show_enabled](QString error) {
            if (!guard) return;
            guard->setEnabled(true);
            if (!error.isEmpty()) {
                const QSignalBlocker blocking(toggle);
                toggle->setChecked(!enabled);
                save_hint_->setText(error);
                return;
            }
            show_enabled(enabled);
        });
    });

    auto* remove = new PluginActionButton(PluginIcon::remove, QStringLiteral("移除"), card);
    remove->setAccessibleName(QStringLiteral("移除「%1」").arg(plugin.name));
    actions->addWidget(remove);
    connect(remove, &QToolButton::clicked, this, [this, list, card, id = plugin.id, name = plugin.name] {
        QMessageBox confirm(QMessageBox::Question, QStringLiteral("移除插件"),
            id == QStringLiteral("port-forward") ? QStringLiteral("移除端口转发并关闭已有转发连接？")
                : QStringLiteral("移除「%1」？下一次在本机连接时将不再加载它。已保存的配置会保留。").arg(name),
            QMessageBox::Yes | QMessageBox::No, this);
        confirm.setTextFormat(Qt::PlainText);
        confirm.setDefaultButton(QMessageBox::No);
        if (confirm.exec() != QMessageBox::Yes) return;
        card->setEnabled(false);
        write_registration_(id, PluginRegistration::removed, [this, guard = QPointer<QFrame>(card), list, card, id](QString error) {
            if (!guard) return;
            if (!error.isEmpty()) {
                card->setEnabled(true);
                save_hint_->setText(error);
                return;
            }
            plugin_cards_.removeIf([&](const PluginCardBinding& binding) {
                if (binding.id != id) return false;
                delete binding.card;
                return true;
            });
            card->hide();
            card->deleteLater();
            QTimer::singleShot(0, list, [this, list] {
                if (list->widget()->findChildren<QFrame*>(QStringLiteral("settingsCard"), Qt::FindDirectChildrenOnly).isEmpty()) {
                    auto* layout = static_cast<QVBoxLayout*>(list->widget()->layout());
                    layout->insertWidget(2, makeMuted(QStringLiteral("没有已安装的插件。"), list->widget()));
                }
                indexNavigation();
                filterNavigation(search_->text());
            });
        });
    });

    const bool configurable = std::ranges::any_of(plugin.entries, [](const auto& entry) {
        return std::ranges::any_of(entry.fields, [](const auto& field) { return field.type != QStringLiteral("notice"); });
    });
    QScrollArea* page{};
    if (configurable) {
        auto* back = new PluginActionButton(PluginIcon::back, QStringLiteral("返回插件列表"), pages_);
        page = makePage(plugin.name, pages_, back);
        connect(back, &QToolButton::clicked, this, [this] { showPage(extensions_); });
        pages_->addWidget(page);
        auto* configure = new PluginActionButton(PluginIcon::configure, QStringLiteral("配置"), card);
        configure->setAccessibleName(QStringLiteral("配置「%1」").arg(plugin.name));
        actions->insertWidget(0, configure);
        connect(configure, &QToolButton::clicked, this, [this, page] { showContent(page); });
    }
    actions->addWidget(toggle, 0, Qt::AlignVCenter);
    row->addLayout(actions);
    row->setAlignment(actions, Qt::AlignTop);
    layout->addLayout(row);
    return page;
}

void SettingsDialog::addPluginCard(const PluginSettingSpec& spec, const PluginSettingsEntry& entry,
    QScrollArea* plugin_page) {
    auto* plugin_layout = addCardSlot(plugin_page);
    QVBoxLayout* contributed_layout{};
    if (!entry.path.isEmpty() && entry.path.front() != extensionsGroup) {
        auto* item = ensureNavItem(entry.path);
        if (!item->data(0, pageIndexRole).isValid()) {
            auto* page = makePage(entry.path.last(), pages_);
            page->setProperty("pluginOnlyPage", true);
            addPage(entry.path, page);
        }
        auto* view = static_cast<QScrollArea*>(pages_->widget(item->data(0, pageIndexRole).toInt()));
        contributed_layout = addCardSlot(view);
    }

    auto* layout = contributed_layout ? contributed_layout : plugin_layout;
    QVBoxLayout* card_layout{};
    auto* card = makeCard(layout->parentWidget(), &card_layout);
    layout->addWidget(card);
    card_layout->addWidget(makeSectionTitle(entry.section, card));
    const auto description = entry.description.value_or(spec.entries.size() == 1 ? spec.description : QString{});
    if (!description.isEmpty()) card_layout->addWidget(makeMuted(description, card));

    PluginCardBinding binding{spec.id, card, plugin_page, plugin_layout, contributed_layout, entry.host_config, {}};
    const auto saved = AppSettings::loadPluginConfig(spec.id, entry.host_config);
    const auto on_change = [this] {
        if (!loading_) updatePluginConditions();
    };
    for (const auto& field : entry.fields) {
        auto* row = new QWidget(card);
        auto* row_layout = new QVBoxLayout(row);
        row_layout->setContentsMargins(0, 0, 0, 0);
        row_layout->setSpacing(4);
        QWidget* control{};
        if (field.type == QStringLiteral("bool")) {
            auto label = field.label;
            label.replace(QLatin1Char('&'), QStringLiteral("&&"));
            auto* check = new QCheckBox(label, row);
            row_layout->addWidget(check);
            connect(check, &QCheckBox::toggled, this, on_change);
            control = check;
        } else if (field.type == QStringLiteral("notice")) {
            if (!field.label.isEmpty()) row_layout->addWidget(makeMuted(field.label, row));
        } else if (field.type == QStringLiteral("textarea")) {
            auto* label = new QLabel(field.label, row);
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            row_layout->addWidget(label);
            auto* edit = new QPlainTextEdit(row);
            edit->setObjectName(QStringLiteral("pluginSettingTextArea"));
            edit->setTabChangesFocus(true);
            edit->setFixedHeight(88);
            edit->setPlaceholderText(field.placeholder);
            row_layout->addWidget(edit);
            connect(edit, &QPlainTextEdit::textChanged, this, on_change);
            control = edit;
        } else {
            auto* form = new QHBoxLayout;
            form->setSpacing(12);
            auto* label = new QLabel(field.label, row);
            label->setTextFormat(Qt::PlainText);
            label->setMinimumWidth(140);
            label->setWordWrap(true);
            form->addWidget(label);
            if (field.type == QStringLiteral("int")) {
                auto* spin = new QSpinBox(row);
                spin->setRange(static_cast<int>(field.min_value), static_cast<int>(field.max_value));
                spin->setSingleStep(static_cast<int>(field.step_value));
                spin->setSuffix(field.suffix);
                connect(spin, &QSpinBox::valueChanged, this, on_change);
                control = spin;
            } else if (field.type == QStringLiteral("number")) {
                auto* spin = new QDoubleSpinBox(row);
                spin->setDecimals(field.decimals);
                spin->setRange(field.min_value, field.max_value);
                spin->setSingleStep(field.step_value > 0 ? field.step_value : 0.1);
                spin->setSuffix(field.suffix);
                connect(spin, &QDoubleSpinBox::valueChanged, this, on_change);
                control = spin;
            } else if (field.type == QStringLiteral("slider")) {
                auto* slider = new QSlider(Qt::Horizontal, row);
                const auto lower = static_cast<int>(field.min_value);
                const auto upper = static_cast<int>(field.max_value);
                const auto step = static_cast<int>(field.step_value);
                const auto range = static_cast<qint64>(upper) - lower;
                slider->setRange(lower, static_cast<int>(lower + (range / step) * step));
                slider->setSingleStep(step);
                slider->setPageStep(static_cast<int>(std::min<qint64>(10LL * step, std::numeric_limits<int>::max())));
                control = slider;
            } else if (field.type == QStringLiteral("select")) {
                auto* combo = new QComboBox(row);
                for (const auto& opt : field.options) combo->addItem(opt.second, opt.first);
                connect(combo, &QComboBox::currentIndexChanged, this, on_change);
                control = combo;
            } else {
                auto* edit = new QLineEdit(row);
                edit->setPlaceholderText(field.placeholder);
                if (field.secret) edit->setEchoMode(QLineEdit::Password);
                connect(edit, &QLineEdit::textChanged, this, on_change);
                control = edit;
            }
            label->setBuddy(control);
            form->addWidget(control, 1);
            if (auto* slider = qobject_cast<QSlider*>(control)) {
                auto* value_label = makeMuted({}, row);
                value_label->setWordWrap(false);
                const auto render_value = [slider, value_label, suffix = field.suffix, on_change](int value) {
                    const auto lower = slider->minimum();
                    const auto step = slider->singleStep();
                    const auto offset = static_cast<qint64>(value) - lower;
                    const auto nearest = static_cast<int>(lower + ((offset + step / 2) / step) * step);
                    if (nearest != value) {
                        const QSignalBlocker block_signals(slider);
                        slider->setValue(nearest);
                    }
                    value_label->setText(QString::number(slider->value()) + suffix);
                    on_change();
                };
                render_value(slider->value());
                connect(slider, &QSlider::valueChanged, value_label, render_value);
                form->addWidget(value_label);
            }
            row_layout->addLayout(form);
        }

        if (!field.description.isEmpty()) row_layout->addWidget(makeMuted(field.description, row));
        card_layout->addWidget(row);
        PluginFieldBinding field_binding{field, row, control, {}};
        if (control) {
            control->setAccessibleName(field.label);
            const QJsonValue initial = saved.value(field.key);
            setFieldValue(field_binding, initial);
            field_binding.initial = fieldValue(field_binding);
        }
        binding.fields.append(std::move(field_binding));
    }
    plugin_cards_.append(std::move(binding));
}

void SettingsDialog::showPluginConfig(qsizetype index) {
    const auto& binding = plugin_cards_[index];
    search_->clear();
    nav_->setCurrentItem(extensions_);
    nav_->scrollToItem(extensions_);
    auto* page = binding.plugin_page;
    showContent(page);
    auto* card = binding.card;
    QTimer::singleShot(0, card, [page = QPointer<QScrollArea>(page), card] {
        if (page && page->isVisible() && page->isAncestorOf(card)) {
            page->ensureWidgetVisible(card->layout()->itemAt(0)->widget());
        }
    });
    const auto highlight = [card](bool selected) {
        card->setProperty("settingFocus", selected);
        card->style()->unpolish(card);
        card->style()->polish(card);
        card->update();
    };
    highlight(true);
    QTimer::singleShot(1400, card, [highlight] { highlight(false); });
}

void SettingsDialog::updatePluginConditions() {
    QMap<QPair<QString, bool>, QJsonObject> values;
    for (const auto& card : plugin_cards_) {
        auto& config = values[{card.id, card.host}];
        for (const auto& field : card.fields) {
            if (field.widget) config.insert(field.field.key, fieldValue(field));
        }
    }
    for (const auto& card : plugin_cards_) {
        const auto config = values.value({card.id, card.host});
        const auto applies = [&config](const auto& condition) {
            return !condition || config.value(condition->key) == condition->equals;
        };
        for (const auto& field : card.fields) {
            field.row->setVisible(applies(field.field.visible_when));
            field.row->setEnabled(applies(field.field.enabled_when));
        }
    }
}

void SettingsDialog::loadAppControls(const AppSettingsData& d) {
    loading_ = true;

    auto setComboData = [](QComboBox* combo, const QVariant& value) {
        const QSignalBlocker b(combo);
        const int idx = combo->findData(value);
        if (idx >= 0) combo->setCurrentIndex(idx);
    };

    setComboData(theme_combo_, d.theme);
    setComboData(accent_combo_, d.accent);
    setComboData(font_combo_, d.font_size);

    close_to_tray_->setChecked(d.close_to_tray);
    if (auto_receive_) auto_receive_->setChecked(d.auto_receive_on_login);
    default_server_->setText(d.default_server);
    if (auto_check_updates_) auto_check_updates_->setChecked(d.auto_check_updates);
    if (auto_download_updates_) auto_download_updates_->setChecked(d.auto_download_updates);
    if (update_mirror_url_) update_mirror_url_->setText(d.update_mirror_url);

    setComboData(fps_combo_, d.default_fps);
    setComboData(bitrate_combo_, static_cast<int>(d.default_bitrate_mode));
    custom_bitrate_->setValue(d.custom_bitrate_mbps);
    custom_bitrate_->setEnabled(d.default_bitrate_mode == VideoBitrateMode::custom);
    show_diagnostics_->setChecked(d.show_diagnostics);
    speaker_enabled_->setChecked(d.speaker_enabled);
    setComboData(volume_combo_, d.speaker_volume);
    mic_fallback_->setChecked(d.mic_fallback);
    loading_ = false;
}

AppSettingsData SettingsDialog::collectAppSettings() const {
    AppSettingsData d = AppSettings::instance().data();
    d.theme = theme_combo_->currentData().toString();
    d.accent = accent_combo_->currentData().toString();
    d.font_size = font_combo_->currentData().toInt();
    d.close_to_tray = close_to_tray_->isChecked();
    if (auto_receive_) d.auto_receive_on_login = auto_receive_->isChecked();
    d.default_server = default_server_->text().trimmed();
    if (auto_check_updates_) d.auto_check_updates = auto_check_updates_->isChecked();
    if (auto_download_updates_) d.auto_download_updates = auto_download_updates_->isChecked();
    if (update_mirror_url_) d.update_mirror_url = update_mirror_url_->text().trimmed();
    d.default_fps = fps_combo_->currentData().toInt();
    d.default_bitrate_mode = static_cast<VideoBitrateMode>(bitrate_combo_->currentData().toInt());
    d.custom_bitrate_mbps = custom_bitrate_->value();
    d.show_diagnostics = show_diagnostics_->isChecked();
    d.speaker_enabled = speaker_enabled_->isChecked();
    d.speaker_volume = volume_combo_->currentData().toInt();
    d.mic_fallback = mic_fallback_->isChecked();
    return d;
}

void SettingsDialog::previewAppearance() {
    if (loading_) return;
    AppTheme::apply(collectAppSettings());
}

QJsonValue SettingsDialog::fieldValue(const PluginFieldBinding& binding) {
    if (const auto* check = qobject_cast<QCheckBox*>(binding.widget)) return check->isChecked();
    if (const auto* spin = qobject_cast<QSpinBox*>(binding.widget)) return spin->value();
    if (const auto* spin = qobject_cast<QDoubleSpinBox*>(binding.widget)) return spin->value();
    if (const auto* slider = qobject_cast<QSlider*>(binding.widget)) return slider->value();
    if (const auto* combo = qobject_cast<QComboBox*>(binding.widget)) return combo->currentData().toString();
    if (const auto* edit = qobject_cast<QPlainTextEdit*>(binding.widget)) return edit->toPlainText();
    return static_cast<QLineEdit*>(binding.widget)->text();
}

void SettingsDialog::setFieldValue(const PluginFieldBinding& binding, const QJsonValue& value) {
    const auto& fallback = binding.field.default_value;
    if (auto* check = qobject_cast<QCheckBox*>(binding.widget)) check->setChecked(value.toBool(fallback.toBool()));
    else if (auto* spin = qobject_cast<QSpinBox*>(binding.widget)) spin->setValue(value.toInt(fallback.toInt()));
    else if (auto* spin = qobject_cast<QDoubleSpinBox*>(binding.widget)) spin->setValue(value.toDouble(fallback.toDouble()));
    else if (auto* slider = qobject_cast<QSlider*>(binding.widget)) slider->setValue(value.toInt(fallback.toInt()));
    else if (auto* combo = qobject_cast<QComboBox*>(binding.widget)) {
        int index = combo->findData(value.toString(fallback.toString()));
        if (index < 0) index = combo->findData(fallback.toString());
        combo->setCurrentIndex(index < 0 && combo->count() > 0 ? 0 : index);
    } else if (auto* edit = qobject_cast<QPlainTextEdit*>(binding.widget)) {
        edit->setPlainText(value.toString(fallback.toString()));
    } else {
        static_cast<QLineEdit*>(binding.widget)->setText(value.toString(fallback.toString()));
    }
}

bool SettingsDialog::saveAll() {
    struct Pending {
        QJsonObject values;
        QVector<qsizetype> cards;
    };
    QMap<QPair<QString, bool>, Pending> updates;
    for (qsizetype index = 0; index < plugin_cards_.size(); ++index) {
        const auto& card = plugin_cards_[index];
        QJsonObject changes;
        for (const auto& field : card.fields) {
            if (!field.widget) continue;
            const auto value = fieldValue(field);
            if (field.reset || value != field.initial) changes.insert(field.field.key, value);
        }
        if (changes.isEmpty()) continue;
        auto& pending = updates[{card.id, card.host}];
        pending.cards.append(index);
        for (auto it = changes.constBegin(); it != changes.constEnd(); ++it) pending.values.insert(it.key(), it.value());
    }
    for (auto it = updates.constBegin(); it != updates.constEnd(); ++it) {
        const auto& [id, host] = it.key();
        const auto& pending = it.value();
        if (!AppSettings::savePluginConfig(id, pending.values, host)) {
            save_hint_->setText(QStringLiteral("无法保存 %1 的设置。").arg(id));
            showPluginConfig(pending.cards.front());
            return false;
        }
        for (const auto index : pending.cards) {
            for (auto& field : plugin_cards_[index].fields) {
                if (!field.widget) continue;
                field.initial = fieldValue(field);
                field.reset = false;
            }
        }
    }
    const auto next = collectAppSettings();
    AppSettings::instance().save(next, next.default_server != initial_server_);
    AppTheme::apply(next);
    return true;
}

void SettingsDialog::resetAll() {
    AppSettingsData defaults;
    defaults.default_server = initial_server_;
    loadAppControls(defaults);
    previewAppearance();
    save_hint_->setText(QStringLiteral("已恢复默认值，保存后生效。"));

    loading_ = true;
    for (auto& card : plugin_cards_) {
        for (auto& field : card.fields) {
            if (!field.widget) continue;
            setFieldValue(field, QJsonValue::fromVariant(field.field.default_value));
            field.reset = true;
        }
    }
    loading_ = false;
    updatePluginConditions();
}
