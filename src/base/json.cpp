#include "base/json.hpp"

#include "base/paths.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace fgb::json {
namespace {

bool skip_ws(std::string_view text, std::size_t& pos) {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' ||
                                 text[pos] == '\n')) {
        ++pos;
    }
    return pos < text.size();
}

// 词法安全的顶层对象字段定位：跳过字符串字面量与嵌套容器内部，避免被字符串内容或内层撞名字段误命中。
std::size_t find_value_after(std::string_view text, std::string_view key) {
    int brace_depth   = 0;
    int bracket_depth = 0;
    std::size_t i     = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '{') {
            ++brace_depth;
            ++i;
            continue;
        }
        if (c == '}') {
            if (brace_depth > 0) {
                --brace_depth;
            }
            ++i;
            continue;
        }
        if (c == '[') {
            ++bracket_depth;
            ++i;
            continue;
        }
        if (c == ']') {
            if (bracket_depth > 0) {
                --bracket_depth;
            }
            ++i;
            continue;
        }
        if (c != '"') {
            ++i;
            continue;
        }
        const std::size_t str_start = i + 1;
        ++i;
        bool has_escape = false;
        while (i < text.size()) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                has_escape = true;
                i += 2;
                continue;
            }
            if (text[i] == '"') {
                break;
            }
            ++i;
        }
        if (i >= text.size()) {
            break;
        }
        const std::string_view raw_key = text.substr(str_start, i - str_start);
        ++i; // 跳过闭合引号
        std::size_t colon = i;
        if (brace_depth == 1 && bracket_depth == 0 && !has_escape && raw_key == key &&
            skip_ws(text, colon) && text[colon] == ':') {
            std::size_t val = colon + 1;
            if (skip_ws(text, val)) {
                return val;
            }
            return std::string_view::npos;
        }
    }
    return std::string_view::npos;
}

bool read_quoted_string(std::string_view text, std::size_t& i, std::string& out) {
    if (i >= text.size() || text[i] != '"') {
        return false;
    }
    out.clear();
    ++i;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            switch (text[i + 1]) {
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            default:
                out.push_back(text[i + 1]); // \" \\ \/ 等
                break;
            }
            i += 2;
            continue;
        }
        if (c == '"') {
            ++i;
            return true;
        }
        out.push_back(c);
        ++i;
    }
    return false;
}

} // namespace

void append_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        switch (c) {
        case '"':
            out.append("\\\"");
            ++i;
            continue;
        case '\\':
            out.append("\\\\");
            ++i;
            continue;
        case '\n':
            out.append("\\n");
            ++i;
            continue;
        case '\r':
            out.append("\\r");
            ++i;
            continue;
        case '\t':
            out.append("\\t");
            ++i;
            continue;
        default:
            break;
        }
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte < 0x20) {
            // JSON 规范要求 U+0000..U+001F 一律转义；日志行里偶尔会带 \x1b 之类的
            // ANSI 转义，原样写出去浏览器会直接判整条消息非法。
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", byte);
            out.append(buffer);
            ++i;
            continue;
        }
        if (byte < 0x80) {
            out.push_back(c);
            ++i;
            continue;
        }
        // 非 ASCII 必须是合法 UTF-8：Windows 上 path::string() 给的是 ANSI 字节
        // （中文系统 GBK），混进来会让浏览器把整条 WS 消息判成非法并断链——界面
        // 于是显示「引擎已断开 / 未找到 VRCFT 运行时」。坏字节换成 U+FFFD 保命。
        const std::size_t length = fgb::paths::utf8_sequence_length(text, i);
        if (length == 0) {
            out.append("\xEF\xBF\xBD");
            ++i;
            continue;
        }
        out.append(text.substr(i, length));
        i += length;
    }
    out.push_back('"');
}

void JsonWriter::separate() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (need_comma_) {
        out_.push_back(',');
    }
}

JsonWriter& JsonWriter::obj_begin() {
    separate();
    out_.push_back('{');
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::obj_end() {
    out_.push_back('}');
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::arr_begin() {
    separate();
    out_.push_back('[');
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::arr_end() {
    out_.push_back(']');
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view name) {
    separate();
    append_escaped(out_, name);
    out_.push_back(':');
    need_comma_ = false;
    after_key_  = true;
    return *this;
}

JsonWriter& JsonWriter::str(std::string_view value) {
    separate();
    append_escaped(out_, value);
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::num(double value, int decimals) {
    separate();
    if (!std::isfinite(value)) {
        out_.push_back('0');
        need_comma_ = true;
        return *this;
    }
    char buffer[64];
    const int n = std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    if (n >= 0 && static_cast<std::size_t>(n) < sizeof(buffer)) {
        out_.append(buffer, static_cast<std::size_t>(n));
    } else if (n > 0) {
        std::string large(static_cast<std::size_t>(n) + 1, '\0');
        std::snprintf(large.data(), large.size(), "%.*f", decimals, value);
        out_.append(large.data(), static_cast<std::size_t>(n));
    } else {
        out_.push_back('0');
    }
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::integer(long long value) {
    separate();
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%lld", value);
    out_.append(buffer);
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::boolean(bool value) {
    separate();
    out_.append(value ? "true" : "false");
    need_comma_ = true;
    return *this;
}

bool field_number(std::string_view text, std::string_view key, double& out) {
    const std::size_t pos = find_value_after(text, key);
    if (pos == std::string_view::npos) {
        return false;
    }
    const std::string buffer{text.substr(pos, 32)};
    char* stop         = nullptr;
    const double value = std::strtod(buffer.c_str(), &stop);
    if (stop == buffer.c_str() || !std::isfinite(value)) {
        return false;
    }
    out = value;
    return true;
}

bool field_bool(std::string_view text, std::string_view key, bool& out) {
    const std::size_t pos = find_value_after(text, key);
    if (pos == std::string_view::npos) {
        return false;
    }
    const std::string_view rest = text.substr(pos);
    if (rest.rfind("true", 0) == 0) {
        out = true;
        return true;
    }
    if (rest.rfind("false", 0) == 0) {
        out = false;
        return true;
    }
    return false;
}

bool field_string_array(std::string_view text, std::string_view key,
                        std::vector<std::string>& out) {
    const std::size_t pos = find_value_after(text, key);
    if (pos == std::string_view::npos || pos >= text.size() || text[pos] != '[') {
        return false;
    }

    std::vector<std::string> values;
    std::size_t i = pos + 1;
    while (i < text.size()) {
        if (text[i] == ']') {
            out = std::move(values);
            return true;
        }
        if (text[i] != '"') {
            ++i;
            continue;
        }
        std::string value;
        if (!read_quoted_string(text, i, value)) {
            return false;
        }
        values.push_back(std::move(value));
    }
    return false;
}

bool field_string(std::string_view text, std::string_view key, std::string& out) {
    const std::size_t pos = find_value_after(text, key);
    // null 也是"没有值"：module.json 里 FileHash 就是 null
    if (pos == std::string_view::npos || pos >= text.size() || text[pos] != '"') {
        return false;
    }

    std::string value;
    std::size_t i = pos;
    if (!read_quoted_string(text, i, value)) {
        return false;
    }
    out = std::move(value);
    return true;
}

} // namespace fgb::json
