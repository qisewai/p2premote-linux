#include "cloud_connection.h"

#include <p2premote/core_api.h>
#include <QString>
namespace {

thread_local QString last_error;
} // namespace
void setCoreError(const QString& message) { last_error = message; }

uint32_t p2p_core_abi_version() { return P2P_CORE_ABI_VERSION; }
const char* p2p_last_error_utf8() {
    thread_local QByteArray result;
    result = last_error.toUtf8();
    return result.constData();
}
