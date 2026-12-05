#include "settings_dialog.h"
#include "plugin_host.h"
#include "port_forward_policy.h"
#include "update_client.h"

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QThread>
#include <QToolButton>
#include <QTreeWidget>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "Settings check failed at line %d: %s\n", __LINE__, #expr); \
        std::exit(1); \
    } \
} while (false)

// The dialog never installs an update during this test.
void cleanPlatformUpdateLeftovers() noexcept {}
bool isPlatformSelfUpdateSupported() { return true; }
UpdateApplyResult applyPlatformUpdate(const std::filesystem::path&, const std::filesystem::path&,
                                      const p2premote::update::UpdateManifest&, bool) { return {}; }

namespace {

void writePlugin(const QString& id, const QByteArray& manifest) {
    const auto dir = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("plugins/") + id);
    CHECK(QDir().mkpath(dir));
    QFile file(QDir(dir).filePath(QStringLiteral("plugin.json")));
    CHECK(file.open(QIODevice::WriteOnly));
    CHECK(file.write(manifest) == manifest.size());
}

QTreeWidgetItem* findItem(const QTreeWidgetItem* parent, const QString& label) {
    CHECK(parent);
    for (int i = 0; i < parent->childCount(); ++i) {
        if (parent->child(i)->text(0) == label) return parent->child(i);
    }
    return nullptr;
}

template <typename T>
T* control(const QWidget& widget, const QString& accessible_name) {
    for (auto* child : widget.findChildren<T*>()) {
        if (child->accessibleName() == accessible_name) return child;
    }
    return nullptr;
}

bool hasLabel(const QWidget& widget, const QString& text) {
    for (const auto* label : widget.findChildren<QLabel*>()) {
        if (label->text() == text) return true;
    }
    return false;
}

QFrame* pluginRow(const QWidget& page, const QString& id) {
    for (auto* card : page.findChildren<QFrame*>()) {
        if (card->property("pluginId").toString() == id) return card;
    }
    return nullptr;
}

void clickButton(const QWidget& dialog, const QString& text) {
    for (auto* button : dialog.findChildren<QAbstractButton*>()) {
        if (button->text() == text || button->toolTip() == text) {
            button->click();
            return;
        }
    }
    CHECK(false);
}

void verifyOverlayRegistration() {
    using namespace p2premote;
    using namespace std::chrono_literals;
    const auto id = QStringLiteral("connection-status");
    const auto root = AppSettings::pluginsDirectory().toStdString();
    const auto config = AppSettings::pluginConfigDirectory().toStdString();
    writePlugin(QStringLiteral("probe"), R"({"id":"probe","enabled":true,"roles":["viewer"],
        "permissions":["overlay"],"entry":"main.lua"})");
    QFile probe(QDir(AppSettings::pluginsDirectory()).filePath(QStringLiteral("probe/main.lua")));
    CHECK(probe.open(QIODevice::WriteOnly));
    CHECK(probe.write(R"(p2p.timer.after(350, function() p2p.overlay.set("default", {text = "probe"}) end))") > 0);
    probe.close();

    for (const auto state : {PluginRegistration::installed, PluginRegistration::disabled,
            PluginRegistration::installed, PluginRegistration::removed}) {
        CHECK(AppSettings::setPluginRegistration(id, state));
        const auto overlays = std::make_shared<PluginOverlays>();
        PluginHost host(false, {}, root, {}, config, true, overlays);
        host.SetConnected(true);
        host.UpdateMetrics({IcePath::host, {}, {}, {}, {}, {}, "udp", 1920, 1080, 5.0, 300});
        PluginOverlaySnapshot snapshot;
        const auto find = [&](std::wstring_view name) {
            return std::ranges::find(snapshot.items, name, &PluginOverlayItem::id);
        };
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        do {
            QThread::msleep(10);
            overlays->Read(snapshot);
        } while (find(L"probe:default") == snapshot.items.end() && std::chrono::steady_clock::now() < deadline);
        CHECK(find(L"probe:default") != snapshot.items.end());
        const auto clock = find(L"connection-status:clock");
        const auto status = find(L"connection-status:default");
        if (state == PluginRegistration::installed) {
            CHECK(clock != snapshot.items.end() && clock->monospace && !clock->default_visible);
            CHECK(clock->anchor == OverlayAnchor::top_right && status != snapshot.items.end());
        } else {
            CHECK(clock == snapshot.items.end() && status == snapshot.items.end());
        }
    }
}

void verifyPortForwardPlugin(const QString& overlay_source) {
    QDir source(overlay_source);
    CHECK(source.cdUp() && source.cd(QStringLiteral("port-forward")));
    const auto id = QStringLiteral("port-forward");
    const QDir plugin(QDir(AppSettings::pluginsDirectory()).filePath(id));
    CHECK(QDir().mkpath(plugin.path()));
    for (const auto& file : {QStringLiteral("plugin.json"), QStringLiteral("main.lua")})
        CHECK(QFile::copy(source.filePath(file), plugin.filePath(file)));
    using namespace p2premote;
    auto viewer_policy = PortForwardPolicy(false);
    auto host_policy = PortForwardPolicy(true);
    CHECK(viewer_policy() && host_policy());
    PluginHost viewer(false, {}, AppSettings::pluginsDirectory().toStdString(), {},
        AppSettings::pluginConfigDirectory().toStdString());
    viewer.SetConnected(true);
    bool opened = false;
    unsigned command{};
    for (int attempt = 0; !opened && attempt < 150; ++attempt) {
        if (!command) {
            for (const auto& item : viewer.Menu()) if (item.plugin_id == "port-forward" && item.menu == "tools") {
                command = item.id;
                viewer.Invoke(command);
            }
        }
        for (const auto& ui : viewer.TakeUiCommands()) opened |= ui.kind == "port_forward";
        QThread::msleep(10);
    }
    CHECK(opened);
    for (auto state : {PluginRegistration::disabled, PluginRegistration::installed, PluginRegistration::removed}) {
        CHECK(AppSettings::setPluginRegistration(id, state));
        CHECK(viewer_policy() == (state == PluginRegistration::installed));
        CHECK(host_policy() == viewer_policy());
        const bool expected = state == PluginRegistration::installed;
        bool visible{};
        unsigned next_command{};
        for (int attempt = 0; attempt < 150; ++attempt) {
            const auto menu = viewer.Menu();
            const auto entry = std::ranges::find(menu, "port-forward", &PluginMenuItem::plugin_id);
            visible = entry != menu.end();
            if (visible == expected) {
                if (visible) next_command = entry->id;
                break;
            }
            QThread::msleep(10);
        }
        CHECK(visible == expected);
        if (expected) {
            CHECK(next_command && next_command != command);
            viewer.Invoke(next_command);
            bool reopened = false;
            for (int attempt = 0; !reopened && attempt < 100; ++attempt) {
                for (const auto& ui : viewer.TakeUiCommands()) reopened |= ui.kind == "port_forward";
                if (!reopened) QThread::msleep(10);
            }
            CHECK(reopened);
        }
    }
}

void runDialogChecks(const QString& overlay_source) {
    QCoreApplication::setOrganizationName(QStringLiteral("P2PRemoteTest"));
    QCoreApplication::setApplicationName(QStringLiteral("SettingsDialogTest"));
    QSettings().setValue(QStringLiteral("lastServer"), QStringLiteral("https://old.invalid"));
    QSettings().setValue(QStringLiteral("stream/defaultBitrate"), 2);
    const auto destination = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("plugins/connection-status"));
    CHECK(QDir().mkpath(destination));
    for (const auto& name : {QStringLiteral("plugin.json"), QStringLiteral("main.lua")}) {
        CHECK(QFile::copy(QDir(overlay_source).filePath(name), QDir(destination).filePath(name)));
    }

    writePlugin(QStringLiteral("templates"), R"({
        "id":"templates","enabled":true, "name":"模板插件", "roles":["viewer"], "description":"总简介",
        "settings_entries":[
            {"path":["自定义分类","开关"], "section":"模板入口", "order":10,
             "fields":[{"key":"active","type":"bool","label":"启用模板","default":false},
                       {"type":"notice","label":"说明一"}, {"type":"notice","label":"说明二"},
                       {"type":"notice","label":"说明三"}, {"type":"notice","label":"说明四"}]},
            {"path":["自定义分类","内容"], "section":"模板编辑", "description":"卡片专用说明", "order":80,
             "fields":[{"key":"text","type":"textarea","label":"模板内容","placeholder":"可搜索占位提示",
                         "default":"默认值","visible_when":{"key":"active","equals":true}},
                       {"key":"strength","type":"slider","label":"强度","min":10,"max":49,"step":5,"default":20,
                         "enabled_when":{"key":"active","equals":true}}]},
            {"section":"默认位置", "fields":[{"key":"mode","type":"select","label":"模式",
                "default":"a", "options":[{"value":"a","label":"自定义下拉选项"}]}]},
            {"path":["插件与扩展","分组名称"], "section":"其他选项", "description":"",
             "fields":[{"key":"tag","type":"string","label":"标记","placeholder":"标记占位提示"}]}
        ]
    })");
    writePlugin(QStringLiteral("legacy"), R"({
        "id":"legacy","enabled":true, "name":"旧插件", "roles":["viewer"], "description":"旧插件简介",
        "settings_ui":{"mode":"embed","page":"appearance"},
        "settings":[{"key":"legacy","type":"bool","label":"旧版开关","default":false}]
    })");
    writePlugin(QStringLiteral("empty"), R"({"id":"empty","enabled":true,"name":"无配置","roles":["viewer"]})");
    writePlugin(QStringLiteral("notice"), R"({"id":"notice","enabled":true,"name":"只有说明","roles":["viewer"],
        "settings_entries":[{"fields":[{"type":"notice","label":"说明"}]}]})");

    CHECK(AppSettings::savePluginConfig(QStringLiteral("templates"),
        {{QStringLiteral("text"), QStringLiteral("已保存内容")}, {QStringLiteral("other"), 42}}, false));
    CHECK(AppSettings::savePluginConfig(QStringLiteral("legacy"), {{QStringLiteral("legacy"), true}}, false));

    writePlugin(QStringLiteral("session-stopwatch"), R"({"id":"session-stopwatch","enabled":true,"roles":["viewer"]})");
    writePlugin(QStringLiteral("ai-agent"), R"({"id":"ai-agent","enabled":true,"roles":["viewer","host"]})");
    writePlugin(QStringLiteral("remote-terminal"),
        R"({"id":"remote-terminal","enabled":true,"roles":["host","viewer"],"permissions":["channel","ui","pty","log"]})");
    CHECK(AppSettings::savePluginConfig(QStringLiteral("session-stopwatch"),
        {{QStringLiteral("font_size"), 17}, {QStringLiteral("anchor"), QStringLiteral("top-left")}}, false));
    auto overlay = AppSettings::loadPluginConfig(QStringLiteral("connection-status"));
    CHECK(overlay.value(QStringLiteral("clock_font_size")).toInt() == 17);
    CHECK(overlay.value(QStringLiteral("clock_anchor")).toString() == QStringLiteral("top-left"));
    CHECK(AppSettings::savePluginConfig(QStringLiteral("connection-status"), {{QStringLiteral("clock_font_size"), 16}}, false));
    CHECK(AppSettings::loadPluginConfig(QStringLiteral("connection-status")).value(QStringLiteral("clock_font_size")).toInt() == 16);

    SettingsDialog dialog;
    dialog.show();
    CHECK(AppSettings::instance().data().default_bitrate_mode == VideoBitrateMode::custom);
    CHECK(AppSettings::instance().data().custom_bitrate_mbps == 24);
    auto* tree = dialog.findChild<QTreeWidget*>(QStringLiteral("settingsNav"));
    auto* search = dialog.findChild<QLineEdit*>(QStringLiteral("settingsSearch"));
    auto* stack = dialog.findChild<QStackedWidget*>();
    CHECK(tree && search && stack);
    auto* root = tree->invisibleRootItem();
    auto* extensions = findItem(root, QStringLiteral("插件与扩展"));
    CHECK(extensions && extensions->childCount() == 0);
    auto* custom = findItem(root, QStringLiteral("自定义分类"));
    CHECK(custom);
    auto* editor = findItem(custom, QStringLiteral("内容"));
    CHECK(editor);

    const auto expectSearch = [&](const QString& query, QTreeWidgetItem* expected) {
        search->clear();
        search->setText(query);
        CHECK(tree->currentItem() == expected);
    };
    expectSearch(QStringLiteral("30 Mbps"), findItem(findItem(root, QStringLiteral("远控与媒体")), QStringLiteral("画面与画质")));
    expectSearch(QStringLiteral("镜像前缀"), findItem(findItem(root, QStringLiteral("常规")), QStringLiteral("软件更新")));
    expectSearch(QStringLiteral("自定义下拉选项"), extensions);
    expectSearch(QStringLiteral("标记占位提示"), extensions);
    expectSearch(QStringLiteral("自定义分类 可搜索占位提示"), editor);
    expectSearch(QStringLiteral("无匹配标题"), nullptr);
    search->clear();

    tree->setCurrentItem(extensions);
    auto* list = stack->currentWidget();
    auto* legacy = pluginRow(*list, QStringLiteral("legacy"));
    auto* plugin = pluginRow(*list, QStringLiteral("templates"));
    auto* empty = pluginRow(*list, QStringLiteral("empty"));
    CHECK(legacy && plugin && empty && pluginRow(*list, QStringLiteral("notice")));
    CHECK(pluginRow(*list, QStringLiteral("connection-status")));
    CHECK(!pluginRow(*list, QStringLiteral("session-stopwatch")));
    CHECK(!pluginRow(*list, QStringLiteral("remote-terminal")));
    CHECK(!pluginRow(*list, QStringLiteral("ai-agent")));
    CHECK(empty->findChildren<QToolButton*>().size() == 1);
    CHECK(plugin->findChildren<QToolButton*>().size() == 2);
    auto* enabled_switch = control<QAbstractButton>(*empty, QStringLiteral("启用「无配置」"));
    CHECK(enabled_switch && enabled_switch->isCheckable() && enabled_switch->isChecked());
    enabled_switch->click();
    const auto enabled = [] {
        for (const auto& spec : AppSettings::discoverPlugins()) {
            if (spec.id == QStringLiteral("empty")) return spec.enabled;
        }
        return false;
    };
    CHECK(!enabled_switch->isChecked() && !enabled());
    enabled_switch->click();
    CHECK(enabled_switch->isChecked() && enabled());
    QTimer::singleShot(0, &dialog, [] {
        auto* confirmation = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        CHECK(confirmation);
        confirmation->button(QMessageBox::Yes)->click();
    });
    clickButton(*empty, QStringLiteral("移除"));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    CHECK(!pluginRow(*list, QStringLiteral("empty")));
    for (const auto& spec : AppSettings::discoverPlugins()) CHECK(spec.id != QStringLiteral("empty"));
    clickButton(*legacy, QStringLiteral("配置"));
    auto* legacy_switch = control<QCheckBox>(*stack->currentWidget(), QStringLiteral("旧版开关"));
    CHECK(legacy_switch && legacy_switch->isChecked());
    CHECK(hasLabel(*stack->currentWidget(), QStringLiteral("旧插件简介")));

    clickButton(*stack->currentWidget(), QStringLiteral("返回插件列表"));
    CHECK(stack->currentWidget() == list);
    clickButton(*plugin, QStringLiteral("配置"));
    auto* active = control<QCheckBox>(*stack->currentWidget(), QStringLiteral("启用模板"));
    auto* text = control<QPlainTextEdit>(*stack->currentWidget(), QStringLiteral("模板内容"));
    auto* slider = control<QSlider>(*stack->currentWidget(), QStringLiteral("强度"));
    CHECK(active && text && slider);
    CHECK(hasLabel(*stack->currentWidget(), QStringLiteral("卡片专用说明")));
    CHECK(!hasLabel(*stack->currentWidget(), QStringLiteral("总简介")));
    CHECK(text->parentWidget()->isHidden() && !slider->isEnabled());
    active->setChecked(true);
    tree->setCurrentItem(editor);
    CHECK(control<QPlainTextEdit>(*stack->currentWidget(), QStringLiteral("模板内容")) == text);
    CHECK(!text->parentWidget()->isHidden() && slider->isEnabled());
    CHECK(text->toPlainText() == QStringLiteral("已保存内容"));
    text->setPlainText(QStringLiteral("第一行\n第二行"));
    slider->setSliderDown(true);
    slider->setSliderPosition(38);
    slider->setSliderDown(false);
    CHECK(slider->value() == 40 && slider->maximum() == 45);
    tree->setCurrentItem(extensions);
    CHECK(stack->currentWidget() == list);
    clickButton(*plugin, QStringLiteral("配置"));
    CHECK(control<QPlainTextEdit>(*stack->currentWidget(), QStringLiteral("模板内容")) == text);

    tree->setCurrentItem(findItem(findItem(root, QStringLiteral("常规")), QStringLiteral("账号服务")));
    auto* server = stack->currentWidget()->findChild<QLineEdit*>();
    CHECK(server && server->text() == QStringLiteral("https://old.invalid"));
    server->clear();
    int saves = 0;
    QObject::connect(&AppSettings::instance(), &AppSettings::pluginConfigChanged, &dialog, [&](const QString& id) {
        if (id == QStringLiteral("templates")) ++saves;
    });
    clickButton(dialog, QStringLiteral("保存设置"));
    CHECK(dialog.result() == QDialog::Accepted && saves == 1);
    CHECK(!QSettings().contains(QStringLiteral("lastServer")));
    const auto saved = AppSettings::loadPluginConfig(QStringLiteral("templates"));
    CHECK(saved.value(QStringLiteral("active")).toBool());
    CHECK(saved.value(QStringLiteral("text")).toString() == QStringLiteral("第一行\n第二行"));
    CHECK(saved.value(QStringLiteral("strength")).toInt() == 40);
    CHECK(saved.value(QStringLiteral("other")).toInt() == 42 && saved.size() == 4);

    SettingsDialog failed_save;
    failed_save.resize(700, 480);
    failed_save.show();
    tree = failed_save.findChild<QTreeWidget*>(QStringLiteral("settingsNav"));
    stack = failed_save.findChild<QStackedWidget*>();
    root = tree->invisibleRootItem();
    tree->setCurrentItem(findItem(findItem(root, QStringLiteral("自定义分类")), QStringLiteral("内容")));
    text = control<QPlainTextEdit>(*stack->currentWidget(), QStringLiteral("模板内容"));
    CHECK(text);
    text->setPlainText(QString(20 * 1024, QLatin1Char('x')));
    clickButton(failed_save, QStringLiteral("保存设置"));
    QCoreApplication::processEvents();
    CHECK(failed_save.isVisible());
    CHECK(tree->currentItem() == findItem(root, QStringLiteral("插件与扩展")));
    const auto* page = qobject_cast<QScrollArea*>(stack->currentWidget());
    CHECK(page && page->verticalScrollBar()->value() > 0);
    CHECK(AppSettings::loadPluginConfig(QStringLiteral("templates")) == saved);
    text->setPlainText(saved.value(QStringLiteral("text")).toString());
    // The login flow may update lastServer while the settings editor is open.
    QSettings().setValue(QStringLiteral("lastServer"), QStringLiteral("https://recent.invalid"));
    clickButton(failed_save, QStringLiteral("保存设置"));
    CHECK(failed_save.result() == QDialog::Accepted);
    CHECK(QSettings().value(QStringLiteral("lastServer")).toString() == QStringLiteral("https://recent.invalid"));

    SettingsDialog reset;
    clickButton(reset, QStringLiteral("恢复默认"));
    text = control<QPlainTextEdit>(reset, QStringLiteral("模板内容"));
    slider = control<QSlider>(reset, QStringLiteral("强度"));
    CHECK(text && text->toPlainText() == QStringLiteral("默认值") && text->parentWidget()->isHidden());
    CHECK(slider && slider->value() == 20 && !slider->isEnabled());
    clickButton(reset, QStringLiteral("取消"));
    CHECK(AppSettings::loadPluginConfig(QStringLiteral("templates")) == saved);
    verifyOverlayRegistration();
    verifyPortForwardPlugin(overlay_source);

}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3) {
        QApplication app(argc, argv);
        runDialogChecks(QString::fromLocal8Bit(argv[2]));
        return 0;
    }
    CHECK(argc == 2);
    QCoreApplication app(argc, argv);
    const QTemporaryDir temporary;
    CHECK(temporary.isValid());
    const auto isolated = temporary.filePath(QStringLiteral("settings_dialog_test"));
    // Discovery looks beside the executable, so run a copy with its own plugin tree.
    CHECK(QFile::copy(QCoreApplication::applicationFilePath(), isolated));
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("XDG_CONFIG_HOME"), temporary.filePath(QStringLiteral("config")));
    environment.insert(QStringLiteral("XDG_DATA_HOME"), temporary.filePath(QStringLiteral("data")));
    environment.insert(QStringLiteral("XDG_CACHE_HOME"), temporary.filePath(QStringLiteral("cache")));
    QProcess process;
    process.setProcessEnvironment(environment);
    process.setProcessChannelMode(QProcess::ForwardedChannels);
    process.start(isolated, {QStringLiteral("--fixture"), QString::fromLocal8Bit(argv[1])});
    CHECK(process.waitForFinished(10000));
    CHECK(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0);
}
