#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

// 进程内的字符串约定：**std::string 一律是 UTF-8**。
//
// Windows 上只有两处例外，它们都必须经过本文件转换后才能变成 std::filesystem::path：
//   1. argv / 控制台输出 / std::error_code::message() —— 系统窄编码（中文系统是 GBK）；
//   2. 文件对话框、Win32 API —— 本来就是 UTF-16，转成 std::string 时统一用 UTF-8。
//
// 之所以单独成文件：`std::filesystem::path(std::string)` 按 ANSI 代码页解释，
// UTF-8 的中文进去就是乱码（ADR-0027 踩过一次，v1.4.2 又踩在界面上）：
// 中文安装路径会把 GBK 字节塞进 WS 的 JSON，浏览器判成非法 UTF-8 直接断链，
// 界面表现为「引擎已断开 / 未找到 VRCFT 运行时 / 模块页空白」。
namespace fgb::paths {

// UTF-8 → UTF-16。输入非法时返回空串（调用方按"路径不可用"处理，不猜编码）。
std::wstring widen(std::string_view utf8);

// UTF-16 → UTF-8。不会失败。
std::string narrow(std::wstring_view wide);

// UTF-8 字符串 → 路径。非法 UTF-8 返回空 path。
std::filesystem::path from_utf8(std::string_view utf8);

// 路径 → UTF-8，供日志 / JSON / 界面显示。**不要再用 path::string()**：
// 它按 ANSI 代码页转，中文会变成 GBK 字节。
std::string to_utf8(const std::filesystem::path& path);

// 系统窄编码（ANSI 代码页）字符串 → 路径。只给 argv、GetLastError/errno 文案这类
// 由 CRT / Win32 产出的窄串用；界面来的 JSON 一律走 from_utf8。
std::filesystem::path from_native(std::string_view native);

// 系统窄编码（如 ec.message()）→ UTF-8。Windows 上防止中文系统的 GBK 字节污染 JSON/日志。
std::string native_to_utf8(std::string_view native);
std::string ec_to_utf8(const std::error_code& ec);

// 环境变量读取（Windows 走 _wgetenv），防止中文用户名在 std::getenv 下丢字或乱码。
std::filesystem::path env_path(const char* name);
std::string env_utf8(const char* name);

// true 表示这段字节是合法 UTF-8。JSON 写出前用它兜底，别让一个坏字节毁掉整条消息。
bool is_valid_utf8(std::string_view text);

// 从 text[i] 开始的一个完整 UTF-8 序列占几个字节；非法返回 0。
// JSON 转义要逐段搬运多字节序列，它同时是 is_valid_utf8 的积木。
std::size_t utf8_sequence_length(std::string_view text, std::size_t i);

} // namespace fgb::paths
