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

void verifyPortForward() {
    const auto id = QStringLiteral("port-forward");
    using namespace p2premote;
    auto viewer_policy = PortForwardPolicy(false);
    auto host_policy = PortForwardPolicy(true);
    CHECK(viewer_policy() && host_policy());
    PluginHost viewer(false, {}, {},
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


void runDialogChecks() {
    QCoreApplication::setOrganizationName(QStringLiteral("P2PRemoteTest"));
    QCoreApplication::setApplicationName(QStringLiteral("SettingsDialogTest"));
    QSettings().setValue(QStringLiteral("stream/defaultBitrate"), 2);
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
    auto* extensions = findItem(root, QStringLiteral("功能开关"));
    CHECK(extensions && extensions->childCount() == 0);
    tree->setCurrentItem(extensions);
    const auto features = AppSettings::builtInFeatures();
    CHECK(features.size() == 7);
    for (const auto& spec : features) {
        auto* card = pluginRow(*stack->currentWidget(), spec.id);
        CHECK(card && hasLabel(*card, spec.name));
        auto* toggle = control<QAbstractButton>(*card, QStringLiteral("启用「%1」").arg(spec.name));
        CHECK(toggle && toggle->isChecked());
        toggle->click();
        for (const auto& current : AppSettings::builtInFeatures()) {
            if (current.id == spec.id) CHECK(!current.enabled);
        }
        toggle->click();
        CHECK(toggle->isChecked());
    }
    auto* shortcut = pluginRow(*stack->currentWidget(), "shortcut-macros");
    clickButton(*shortcut, "配置");
    auto* text = control<QLineEdit>(*stack->currentWidget(), "常用回复模板文本");
    CHECK(text && text->text() == "您好，已收到。");
    text->setText("原生快捷回复");
    clickButton(*stack->currentWidget(), "返回功能列表");
    CHECK(tree->findItems(QStringLiteral("账号服务"), Qt::MatchRecursive).isEmpty());
    clickButton(dialog, "保存设置");
    CHECK(dialog.result() == QDialog::Accepted);
    CHECK(AppSettings::loadPluginConfig("shortcut-macros").value("template").toString() == "原生快捷回复");
    SettingsDialog reset;
    clickButton(reset, "恢复默认");
    text = control<QLineEdit>(reset, "常用回复模板文本");
    CHECK(text && text->text() == "您好，已收到。");
    clickButton(reset, "取消");
    CHECK(AppSettings::loadPluginConfig("shortcut-macros").value("template").toString() == "原生快捷回复");
    verifyPortForward();
}
} // namespace

int main(int argc, char** argv) {
    QTemporaryDir temp;
    CHECK(temp.isValid());
    qputenv("XDG_DATA_HOME", temp.filePath("data").toUtf8());
    qputenv("XDG_CONFIG_HOME", temp.filePath("config").toUtf8());
    qputenv("XDG_CACHE_HOME", temp.filePath("cache").toUtf8());
    QApplication app(argc, argv);
    runDialogChecks();
}
