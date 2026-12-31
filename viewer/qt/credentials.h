#pragma once

#include <QString>

#include <optional>
#include <string>

class SecretStore {
public:
    static QString readLan(const QString& key);
    static bool saveLan(const QString& key, const QString& secret);
    static bool deleteLan(const QString& key);
    static void eraseTemporary(QByteArray& secret);
};
