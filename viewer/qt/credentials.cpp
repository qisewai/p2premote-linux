#include "credentials.h"

#include <QByteArray>

#include <windows.h>
#include <wincred.h>

#include <memory>

QString SecretStore::readLan(const QString& key) {
    const auto target = (QStringLiteral("P2PRemote/Qt/LAN/") + key.trimmed()).toStdWString();
    PCREDENTIALW raw{};
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &raw)) return {};
    const std::unique_ptr<CREDENTIALW, decltype(&CredFree)> entry(raw, CredFree);
    if (!entry->CredentialBlob || !entry->CredentialBlobSize || entry->CredentialBlobSize % sizeof(wchar_t)) return {};
    const auto* data = reinterpret_cast<const wchar_t*>(entry->CredentialBlob);
    const auto length = entry->CredentialBlobSize / sizeof(wchar_t);
    auto secret = QString::fromWCharArray(data, static_cast<int>(length));
    SecureZeroMemory(entry->CredentialBlob, entry->CredentialBlobSize);
    return secret;
}

bool SecretStore::saveLan(const QString& key, const QString& secret) {
    auto target = (QStringLiteral("P2PRemote/Qt/LAN/") + key.trimmed()).toStdWString();
    auto user = std::wstring(L"lan");
    auto value = secret.toStdWString();
    const auto bytes = value.size() * sizeof(wchar_t);
    if (bytes > CRED_MAX_CREDENTIAL_BLOB_SIZE) return false;
    CREDENTIALW entry{};
    entry.Type = CRED_TYPE_GENERIC;
    entry.TargetName = target.data();
    entry.UserName = user.data();
    entry.Persist = CRED_PERSIST_LOCAL_MACHINE;
    entry.CredentialBlobSize = static_cast<DWORD>(bytes);
    entry.CredentialBlob = reinterpret_cast<LPBYTE>(value.data());
    const bool ok = CredWriteW(&entry, 0) != FALSE;
    SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    return ok;
}

bool SecretStore::deleteLan(const QString& key) {
    const auto target = (QStringLiteral("P2PRemote/Qt/LAN/") + key.trimmed()).toStdWString();
    return CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
}

void SecretStore::eraseTemporary(QByteArray& secret) { SecureZeroMemory(secret.data(), secret.size()); }
