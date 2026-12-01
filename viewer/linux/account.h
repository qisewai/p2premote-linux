#pragma once

class QString;
struct p2p_account;

int loginVirtualDesktop(p2p_account* account, const QString& server, const QString& user,
    const QString& password, const char* local_installation, const QString& device_name);
