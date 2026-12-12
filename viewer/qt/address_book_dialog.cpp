#include "address_book_dialog.h"

#include <p2premote/core_api.h>
#include <p2premote/machine_auth.h>

#include <QFormLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>

namespace {

constexpr auto b64 = QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals;

void clear(QByteArray& value) {
    if (!value.isEmpty()) OPENSSL_cleanse(value.data(), value.size());
    value.clear();
}

QByteArray randomBytes(int count) {
    QByteArray bytes(count, Qt::Uninitialized);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), count) != 1) {
        throw std::runtime_error("无法生成地址簿随机数");
    }
    return bytes;
}

QByteArray deriveKey(const QByteArray& passphrase, const QByteArray& salt) {
    QByteArray key(32, Qt::Uninitialized);
    if (salt.size() != 16 || PKCS5_PBKDF2_HMAC(passphrase.constData(), static_cast<int>(passphrase.size()),
            reinterpret_cast<const unsigned char*>(salt.constData()), static_cast<int>(salt.size()), 600000,
            EVP_sha256(), static_cast<int>(key.size()), reinterpret_cast<unsigned char*>(key.data())) != 1) {
        clear(key);
        throw std::runtime_error("无法生成地址簿密钥");
    }
    return key;
}

QByteArray crypt(bool encrypt, const QByteArray& key, const QByteArray& nonce, const QByteArray& aad, QByteArray data) {
    constexpr int tag_size = 16;
    if (key.size() != 32 || nonce.size() != 12 || data.size() > 256 * 1024 || (!encrypt && data.size() <= tag_size)) {
        throw std::runtime_error("地址簿密文格式无效");
    }
    struct ClearData { QByteArray& bytes; ~ClearData() { clear(bytes); } } cleanup{data};
    const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    const auto* iv = reinterpret_cast<const unsigned char*>(nonce.constData());
    const auto* secret = reinterpret_cast<const unsigned char*>(key.constData());
    QByteArray output(data.size() + tag_size, Qt::Uninitialized);
    auto* write = reinterpret_cast<unsigned char*>(output.data());
    auto* read = reinterpret_cast<unsigned char*>(data.data());
    const auto size = static_cast<int>(data.size()) - (encrypt ? 0 : tag_size);
    int length{}, tail{}, ignored{};
    if (!context || EVP_CipherInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, secret, iv, encrypt) != 1 ||
        EVP_CipherUpdate(context.get(), nullptr, &ignored, reinterpret_cast<const unsigned char*>(aad.constData()),
            static_cast<int>(aad.size())) != 1 ||
        (!encrypt && EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, tag_size, read + size) != 1) ||
        EVP_CipherUpdate(context.get(), write, &length, read, size) != 1 ||
        EVP_CipherFinal_ex(context.get(), write + length, &tail) != 1 ||
        (encrypt && EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG, tag_size, write + length + tail) != 1)) {
        clear(output);
        throw std::runtime_error("地址簿密码不正确，或密文已损坏");
    }
    output.resize(length + tail + (encrypt ? tag_size : 0));
    return output;
}

QByteArray additionalData(const QString& user, qint64 revision, bool legacy = false) {
    auto prefix = legacy ? QByteArrayLiteral("p2premote:address-book:v1\n") : QByteArrayLiteral("p2premote:saved-devices:v1\n");
    return prefix + user.toUtf8() + '\n' + QByteArray::number(revision);
}

QByteArray decode(const QJsonObject& object, const char* key) {
    return QByteArray::fromBase64(object.value(key).toString().toLatin1(),
        QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
}

bool validEntry(const QJsonObject& entry) {
    return p2premote::ValidMachineNumber(entry.value("number").toString().toStdString()) &&
        p2premote::ValidMachineCode(entry.value("code").toString().toStdString()) &&
        entry.value("name").isString() && entry.value("name").toString().size() <= 80;
}

QJsonArray readEntries(const QJsonObject& response, const QByteArray& key, const QByteArray& aad) {
    auto bytes = crypt(false, key, decode(response, "nonce"), aad, decode(response, "data"));
    const auto json = QJsonDocument::fromJson(bytes);
    clear(bytes);
    std::set<QString> numbers;
    if (!json.isArray() || json.array().size() > 100) throw std::runtime_error("地址簿格式无效");
    for (const auto& value : json.array()) {
        const auto entry = value.toObject();
        if (!validEntry(entry) || !numbers.insert(entry.value("number").toString()).second) {
            throw std::runtime_error("地址簿设备格式无效");
        }
    }
    return json.array();
}

} // namespace

AddressBookDialog::AddressBookDialog(QString user, QByteArray secret, Request submit, Connect connect, Changed on_changed, QWidget* parent)
    : FramelessDialog(QStringLiteral("我的设备"), false, parent), user_(user.trimmed().toLower()),
      secret_(std::move(secret)), request_(std::move(submit)), connect_(std::move(connect)),
      on_changed_(std::move(on_changed)) {
    resize(530, 390);

    entries_area_ = new QWidget(this);
    auto* entries = new QVBoxLayout(entries_area_);
    devices_ = new QListWidget(entries_area_);
    entries->addWidget(devices_, 1);
    auto* actions = new QHBoxLayout;
    const auto button = [&](const QString& text, auto action) {
        auto* control = new QPushButton(text, entries_area_);
        QObject::connect(control, &QPushButton::clicked, this, action);
        actions->addWidget(control);
        return control;
    };
    const auto connect_selected = [this] {
        const int index = selectedIndex();
        if (index < 0) return;
        const auto target = entries_.at(index).toObject();
        hide();
        connect_(target.value("number").toString(), target.value("name").toString(), target.value("code").toString());
    };
    connect_button_ = button(QStringLiteral("连接"), connect_selected);
    add_ = button(QStringLiteral("添加"), [this] { addDevice(); });
    edit_ = button(QStringLiteral("编辑"), [this] {
        const int index = selectedIndex();
        if (index >= 0) editDevice(entries_.at(index).toObject().value("number").toString());
    });
    remove_ = button(QStringLiteral("移除"), [this] {
        const int index = selectedIndex();
        if (index >= 0) removeDevice(entries_.at(index).toObject().value("number").toString());
    });
    button(QStringLiteral("刷新"), [this] { load(); });
    import_ = button(QStringLiteral("导入旧地址簿"), [this] { importLegacyBook(); });
    entries->addLayout(actions);
    contentLayout()->addWidget(entries_area_, 1);
    status_ = new QLabel(this);
    status_->setTextFormat(Qt::PlainText);
    status_->setWordWrap(true);
    contentLayout()->addWidget(status_);
    QObject::connect(devices_, &QListWidget::currentRowChanged, this, [this] { updateControls(); });
    QObject::connect(devices_, &QListWidget::itemDoubleClicked, this, connect_selected);
    updateControls();
}

AddressBookDialog::~AddressBookDialog() {
    clear(secret_);
    clear(key_);
    clear(legacy_secret_);
}

QString AddressBookDialog::statusText() const {
    return status_ ? status_->text() : QString{};
}

QVector<AddressBookDialog::Entry> AddressBookDialog::entries() const {
    QVector<Entry> result;
    result.reserve(entries_.size());
    for (const auto& value : entries_) {
        const auto entry = value.toObject();
        const auto number = entry.value("number").toString();
        result.push_back({
            number,
            entry.value("name").toString(),
            entry.value("code").toString(),
            states_.value(number).toString(),
        });
    }
    return result;
}

std::optional<AddressBookDialog::Entry> AddressBookDialog::find(const QString& number) const {
    const int index = indexOf(number);
    if (index < 0) return std::nullopt;
    const auto entry = entries_.at(index).toObject();
    return Entry{
        number,
        entry.value("name").toString(),
        entry.value("code").toString(),
        states_.value(number).toString(),
    };
}

void AddressBookDialog::notifyChanged() {
    if (on_changed_) on_changed_();
}

int AddressBookDialog::indexOf(const QString& number) const {
    for (int i = 0; i < entries_.size(); ++i) {
        if (entries_.at(i).toObject().value("number").toString() == number) return i;
    }
    return -1;
}

void AddressBookDialog::load() {
    if (pending_ == Pending::none) request(Pending::load, P2P_BOOK_LOAD);
}

void AddressBookDialog::addDevice() {
    if (!unlocked()) return;
    edit(false);
}

void AddressBookDialog::editDevice(const QString& number) {
    if (!unlocked() || indexOf(number) < 0) return;
    edit(true, number);
}

void AddressBookDialog::removeDevice(const QString& number) {
    const int index = indexOf(number);
    if (index < 0 || pending_ != Pending::none) return;
    auto* host = isVisible() ? static_cast<QWidget*>(this) : parentWidget();
    const auto entry = entries_.at(index).toObject();
    const auto label = entry.value("name").toString().isEmpty() ? number : entry.value("name").toString();
    QMessageBox confirm(QMessageBox::Question, QStringLiteral("移除设备"),
        QStringLiteral("确定从我的设备中移除「%1」？").arg(label), QMessageBox::Yes | QMessageBox::No, host);
    confirm.setTextFormat(Qt::PlainText);
    confirm.setDefaultButton(QMessageBox::No);
    if (confirm.exec() != QMessageBox::Yes) return;
    auto devices = entries_;
    devices.removeAt(index);
    write(std::move(devices));
}

void AddressBookDialog::importLegacyBook() {
    if (!unlocked()) return;
    auto* host = isVisible() ? static_cast<QWidget*>(this) : parentWidget();
    bool accepted{};
    auto password = QInputDialog::getText(host, QStringLiteral("导入旧地址簿"),
        QStringLiteral("输入旧地址簿的独立密码"), QLineEdit::Password, {}, &accepted);
    if (accepted && !password.isEmpty()) {
        legacy_secret_ = password.toUtf8();
        if (!request(Pending::import_legacy, P2P_BOOK_LOAD_LEGACY)) clear(legacy_secret_);
    }
    password.fill(u'\0');
}

bool AddressBookDialog::request(Pending next, unsigned operation, const QJsonObject& body) {
    if (pending_ != Pending::none || !request_(operation, QJsonDocument(body).toJson(QJsonDocument::Compact))) {
        status_->setText(QStringLiteral("账号正在处理其他请求，请稍后重试。"));
        return false;
    }
    pending_ = next;
    status_->setText(QStringLiteral("正在同步地址簿…"));
    updateControls();
    return true;
}

void AddressBookDialog::complete(const QByteArray& response, const QString& error) {
    const auto completed = pending_;
    pending_ = Pending::none;
    status_->setText(error);
    try {
        if (error.isEmpty()) {
            const auto json = QJsonDocument::fromJson(response);
            if (!json.isObject()) throw std::runtime_error("服务器返回了无效地址簿");
            if (completed == Pending::load) {
                read(json.object());
            } else if (completed == Pending::import_legacy) {
                importLegacy(json.object());
            } else if (completed == Pending::save) {
                if (json.object().value("revision").toInteger() != revision_ + 1) throw std::runtime_error("地址簿版本异常");
                ++revision_;
                entries_ = std::exchange(pending_entries_, {});
                render();
                refreshStatuses();
            } else if (completed == Pending::status) {
                states_ = json.object();
                render();
            }
        }
    } catch (const std::exception& failure) {
        status_->setText(QString::fromUtf8(failure.what()));
    }
    if (completed == Pending::import_legacy) clear(legacy_secret_);
    if (pending_ != Pending::save) pending_entries_ = {};
    while (unlocked() && pending_ == Pending::none && !deferred_.empty()) {
        auto device = std::move(deferred_.front());
        deferred_.pop_front();
        saveDevice(device.number, device.name, device.code, device.mode);
    }
    updateControls();
    notifyChanged();
}

void AddressBookDialog::read(const QJsonObject& response) {
    const auto revision = response.value("revision").toInteger(-1);
    if (revision < revision_) {
        throw std::runtime_error("服务器返回了无效的地址簿版本");
    }
    if (revision == 0) {
        if (!unlocked()) {
            salt_ = randomBytes(16);
            key_ = deriveKey(secret_, salt_);
        }
        render();
        return;
    }
    const auto salt = decode(response, "salt");
    auto key = salt == salt_ && unlocked() ? key_ : deriveKey(secret_, salt);
    struct EraseKey { QByteArray& value; ~EraseKey() { clear(value); } } erase{key};
    entries_ = readEntries(response, key, additionalData(user_, revision));
    key_.swap(key);
    salt_ = salt;
    revision_ = revision;
    render();
    refreshStatuses();
}

void AddressBookDialog::importLegacy(const QJsonObject& response) {
    const auto revision = response.value("revision").toInteger();
    if (revision == 0) {
        status_->setText(QStringLiteral("没有可导入的旧地址簿。"));
        return;
    }
    auto old_key = deriveKey(legacy_secret_, decode(response, "salt"));
    struct EraseKey { QByteArray& value; ~EraseKey() { clear(value); } } erase{old_key};
    const auto legacy = readEntries(response, old_key, additionalData(user_, revision, true));
    auto merged = entries_;
    std::set<QString> numbers;
    for (const auto& value : entries_) numbers.insert(value.toObject().value("number").toString());
    for (const auto& value : legacy) {
        if (numbers.insert(value.toObject().value("number").toString()).second) merged.append(value);
    }
    if (merged.size() == entries_.size()) status_->setText(QStringLiteral("旧地址簿中的设备已保存。"));
    else write(std::move(merged));
}

void AddressBookDialog::write(QJsonArray entries) {
    if (pending_ != Pending::none) return;
    if (entries.size() > 100) {
        status_->setText(QStringLiteral("地址簿最多保存 100 台设备。"));
        return;
    }
    try {
        const auto nonce = randomBytes(12);
        const auto revision = revision_ + 1;
        const auto encrypted = crypt(true, key_, nonce, additionalData(user_, revision),
            QJsonDocument(entries).toJson(QJsonDocument::Compact));
        if (request(Pending::save, P2P_BOOK_SAVE, {{"revision", revision}, {"salt", QString::fromLatin1(salt_.toBase64(b64))},
                {"nonce", QString::fromLatin1(nonce.toBase64(b64))}, {"data", QString::fromLatin1(encrypted.toBase64(b64))}})) {
            pending_entries_ = std::move(entries);
        }
    } catch (const std::exception& error) {
        status_->setText(QString::fromUtf8(error.what()));
    }
}

void AddressBookDialog::refreshStatuses() {
    QJsonArray numbers;
    for (const auto& value : entries_) numbers.append(value.toObject().value("number"));
    if (!numbers.isEmpty()) request(Pending::status, P2P_BOOK_STATUS, {{"numbers", numbers}});
}

void AddressBookDialog::render() {
    const int selected = devices_->currentRow();
    devices_->clear();
    for (const auto& value : entries_) {
        const auto entry = value.toObject();
        const auto number = entry.value("number").toString();
        const auto name = entry.value("name").toString();
        const auto state = states_.value(number).toString();
        auto label = name.isEmpty() ? number : QStringLiteral("%1 · %2").arg(name, number);
        if (state == "online") label += QStringLiteral(" · 在线");
        else if (state == "busy") label += QStringLiteral(" · 使用中");
        else if (state == "offline") label += QStringLiteral(" · 离线");
        devices_->addItem(label);
    }
    if (devices_->count()) devices_->setCurrentRow(std::clamp(selected, 0, devices_->count() - 1));
    updateControls();
}

int AddressBookDialog::selectedIndex() const { return devices_->currentRow(); }

void AddressBookDialog::updateControls() {
    const bool available = pending_ == Pending::none;
    entries_area_->setEnabled(available);
    add_->setEnabled(unlocked());
    import_->setEnabled(unlocked());
    connect_button_->setEnabled(unlocked() && selectedIndex() >= 0);
    edit_->setEnabled(unlocked() && selectedIndex() >= 0);
    remove_->setEnabled(unlocked() && selectedIndex() >= 0);
}

void AddressBookDialog::saveDevice(const QString& number, const QString& name, const QString& code, SaveMode mode) {
    QJsonObject entry{{"number", number}, {"name", name}, {"code", code}};
    if (!validEntry(entry)) return;
    if (!unlocked() || pending_ != Pending::none) {
        deferred_.push_back({number, name, code, mode});
        if (!unlocked()) load();
        return;
    }
    if (mode == SaveMode::update_code) {
        const auto index = indexOf(number);
        if (index == -1) return;
        auto saved = entries_[index].toObject();
        if (saved.value("code").toString() == code) return;
        saved.insert("code", code);
        auto updated = entries_;
        updated.replace(index, saved);
        write(std::move(updated));
        return;
    }
    QJsonArray updated;
    for (const auto& item : entries_) {
        if (item.toObject().value("number").toString() != number) updated.append(item);
        else if (mode == SaveMode::preserve_name) entry.insert("name", item.toObject().value("name"));
    }
    updated.append(entry);
    write(std::move(updated));
}

void AddressBookDialog::edit(bool existing, const QString& target_number) {
    const auto index = existing ? (target_number.isEmpty() ? selectedIndex() : indexOf(target_number)) : -1;
    if (existing && index < 0) return;
    const auto selected = existing ? entries_.at(index).toObject() : QJsonObject{};
    auto* host = isVisible() ? static_cast<QWidget*>(this) : parentWidget();
    FramelessDialog editor(existing ? QStringLiteral("编辑设备") : QStringLiteral("添加设备"), false, host);
    editor.resize(420, 220);
    auto* fields = new QFormLayout;
    auto* number = new QLineEdit(selected.value("number").toString(), &editor);
    number->setMaxLength(14);
    number->setPlaceholderText(QStringLiteral("输入九位机器号"));
    number->setReadOnly(existing);
    auto* name = new QLineEdit(selected.value("name").toString(), &editor);
    name->setMaxLength(80);
    name->setPlaceholderText(QStringLiteral("可选，便于在左侧边栏辨认"));
    auto* code = new QLineEdit(selected.value("code").toString(), &editor);
    code->setEchoMode(QLineEdit::Password);
    code->setMaxLength(64);
    code->setPlaceholderText(QStringLiteral("输入 8 至 64 位连接码"));
    fields->addRow(QStringLiteral("机器号"), number);
    fields->addRow(QStringLiteral("备注"), name);
    fields->addRow(QStringLiteral("连接码"), code);
    editor.contentLayout()->addLayout(fields);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("取消"), &editor);
    auto* save = new QPushButton(QStringLiteral("保存"), &editor);
    save->setObjectName(QStringLiteral("primary"));
    buttons->addWidget(cancel);
    buttons->addWidget(save);
    editor.contentLayout()->addLayout(buttons);
    QObject::connect(cancel, &QPushButton::clicked, &editor, &QDialog::reject);
    QString normalized_number;
    QObject::connect(save, &QPushButton::clicked, &editor, [&] {
        normalized_number = number->text();
        normalized_number.remove(u' ');
        if (!validEntry({{"number", normalized_number}, {"name", name->text().trimmed()}, {"code", code->text()}})) {
            QMessageBox::warning(&editor, editor.windowTitle(), QStringLiteral("请输入九位机器号和 8～64 位连接码。"));
            return;
        }
        editor.accept();
    });
    if (editor.exec() == QDialog::Accepted) saveDevice(normalized_number, name->text().trimmed(), code->text());
}
