#include "core_api_internal.h"

namespace {
thread_local wchar_t error_text[1024]{};
}

void p2premote::abi::SetError(const wchar_t* message) noexcept {
    wcsncpy_s(error_text, message, _TRUNCATE);
}

std::wstring p2premote::abi::FromUtf8(const char* text) {
    if (!text) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (!length) throw std::invalid_argument("输入必须使用有效的 UTF-8");
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), length)) {
        throw std::invalid_argument("输入必须使用有效的 UTF-8");
    }
    result.pop_back();
    return result;
}

const char* p2p_last_error_utf8() {
    thread_local std::string result;
    try {
        result = winrt::to_string(std::wstring_view(error_text));
        return result.c_str();
    } catch (...) {
        return "Core error";
    }
}

int32_t p2premote::abi::ReportException() noexcept {
    try {
        try {
            throw;
        } catch (const winrt::hresult_error& error) {
            SetError(error.message().c_str());
        } catch (const std::exception& error) {
            SetError(winrt::to_hstring(error.what()).c_str());
        }
    } catch (...) {
        SetError(L"核心操作失败");
    }
    return P2P_ERROR;
}

uint32_t p2p_core_abi_version() { return P2P_CORE_ABI_VERSION; }
