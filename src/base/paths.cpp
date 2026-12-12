#include "base/paths.hpp"

#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fgb::paths {

namespace {

#ifdef _WIN32
std::wstring code_page_to_wide(std::string_view text, unsigned int code_page, bool strict) {
    if (text.empty()) {
        return {};
    }
    const DWORD flags = strict ? MB_ERR_INVALID_CHARS : 0;
    const int length  = ::MultiByteToWideChar(code_page, flags, text.data(),
                                             static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()),
                          wide.data(), length);
    return wide;
}
#endif

} // namespace

std::wstring widen(std::string_view utf8) {
#ifdef _WIN32
    return code_page_to_wide(utf8, CP_UTF8, /*strict=*/true);
#else
    return std::wstring{utf8.begin(), utf8.end()};
#endif
}

std::string narrow(std::wstring_view wide) {
#ifdef _WIN32
    if (wide.empty()) {
        return {};
    }
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                            static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                            nullptr);
    if (length <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(),
                          length, nullptr, nullptr);
    return utf8;
#else
    return std::string{wide.begin(), wide.end()};
#endif
}

std::filesystem::path from_utf8(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
#ifdef _WIN32
    const std::wstring wide = widen(utf8);
    if (wide.empty()) {
        return {}; // 非法 UTF-8：不猜编码，让调用方报"路径不可用"
    }
    return std::filesystem::path{wide};
#else
    return std::filesystem::path{std::string{utf8}};
#endif
}

std::string to_utf8(const std::filesystem::path& path) {
    if (path.empty()) {
        return {};
    }
#ifdef _WIN32
    // 走 wstring 而不是 u8string：u8string 在个别 CRT 版本上会抛异常，
    // 而这个函数大量出现在日志与错误文案里，不该有抛出的可能。
    return narrow(path.wstring());
#else
    return path.string();
#endif
}

std::filesystem::path from_native(std::string_view native) {
    if (native.empty()) {
        return {};
    }
#ifdef _WIN32
    // 不用 path(std::string)：那等同于这里的 ACP 解释，但写明意图，也避免
    // 将来有人把它换成 u8path 时把 argv 搞坏。
    const std::wstring wide = code_page_to_wide(native, CP_ACP, /*strict=*/false);
    if (wide.empty()) {
        return {};
    }
    return std::filesystem::path{wide};
#else
    return std::filesystem::path{std::string{native}};
#endif
}

std::string native_to_utf8(std::string_view native) {
    if (native.empty()) {
        return {};
    }
#ifdef _WIN32
    const std::wstring wide = code_page_to_wide(native, CP_ACP, /*strict=*/false);
    if (!wide.empty()) {
        return narrow(wide);
    }
#endif
    return std::string{native};
}

std::string ec_to_utf8(const std::error_code& ec) {
    if (!ec) {
        return {};
    }
    return native_to_utf8(ec.message());
}

std::filesystem::path env_path(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return {};
    }
#ifdef _WIN32
    const std::wstring wname = widen(name);
    if (wname.empty()) {
        return {};
    }
    const wchar_t* value = ::_wgetenv(wname.c_str());
    if (value == nullptr || value[0] == L'\0') {
        return {};
    }
    return std::filesystem::path{value};
#else
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return {};
    }
    return std::filesystem::path{value};
#endif
}

std::string env_utf8(const char* name) {
    return to_utf8(env_path(name));
}

std::size_t utf8_sequence_length(std::string_view text, std::size_t i) {
    if (i >= text.size()) {
        return 0;
    }
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x80) {
        return 1;
    }
    std::size_t extra   = 0;
    unsigned int minimum = 0;
    unsigned int code    = 0;
    if ((lead & 0xE0) == 0xC0) {
        extra   = 1;
        minimum = 0x80;
        code    = lead & 0x1Fu;
    } else if ((lead & 0xF0) == 0xE0) {
        extra   = 2;
        minimum = 0x800;
        code    = lead & 0x0Fu;
    } else if ((lead & 0xF8) == 0xF0) {
        extra   = 3;
        minimum = 0x10000;
        code    = lead & 0x07u;
    } else {
        return 0; // 0x80..0xBF 的续字节、0xF8+ 的非法首字节
    }
    if (i + extra >= text.size()) {
        return 0;
    }
    for (std::size_t k = 1; k <= extra; ++k) {
        const unsigned char cont = static_cast<unsigned char>(text[i + k]);
        if ((cont & 0xC0) != 0x80) {
            return 0;
        }
        code = (code << 6) | (cont & 0x3Fu);
    }
    if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
        return 0; // 过长编码 / 代理区 / 超出 Unicode
    }
    return extra + 1;
}

bool is_valid_utf8(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t length = utf8_sequence_length(text, i);
        if (length == 0) {
            return false;
        }
        i += length;
    }
    return true;
}

} // namespace fgb::paths
