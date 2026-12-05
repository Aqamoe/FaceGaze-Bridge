#include "base/json.hpp"
#include "base/paths.hpp"

#include "test_framework.hpp"

#include <filesystem>
#include <string>

using namespace fgb::paths;

// 回归用例（v1.4.2 之前）：中文安装路径会把 ANSI（GBK）字节写进 WS 的 JSON，
// 浏览器判成非法 UTF-8 后整条快照被丢，界面表现为「引擎已断开 / 未找到 VRCFT 运行时 /
// 模块页空白」。这两条守住"路径进出字符串必须是 UTF-8"。

FGB_TEST(paths_roundtrip_utf8) {
    const std::string utf8 = "D:\\\xE9\x9D\xA2\xE6\x8D\x95\xE6\x96\x87\xE4\xBB\xB6\\FaceGazeBridge";
    const std::filesystem::path path = from_utf8(utf8);
    FGB_CHECK(!path.empty());
    FGB_CHECK(to_utf8(path) == utf8);
}

FGB_TEST(paths_rejects_invalid_utf8) {
    // 孤立的首字节 + 坏续字节：GBK 字节的典型形状
    const std::string gbk_like = "\xC3\xE6\xB2\xD6";
    FGB_CHECK(!is_valid_utf8(gbk_like));
    FGB_CHECK(from_utf8(gbk_like).empty());
}

FGB_TEST(paths_accepts_multibyte_and_rejects_overlong) {
    FGB_CHECK(is_valid_utf8("\xE9\x9D\xA2"));              // 面
    FGB_CHECK(is_valid_utf8("\xF0\x9F\x98\x80"));          // U+1F600
    FGB_CHECK(!is_valid_utf8("\xC0\xAF"));                 // 过长编码
    FGB_CHECK(!is_valid_utf8("\xED\xA0\x80"));             // 代理区
    FGB_CHECK(!is_valid_utf8("\xE9\x9D"));                 // 截断
    FGB_CHECK(utf8_sequence_length("\xE9\x9D\xA2", 0) == 3);
    FGB_CHECK(utf8_sequence_length("\xC3\xE6", 0) == 0);
}

FGB_TEST(paths_from_native_keeps_ascii) {
    const std::filesystem::path path = from_native("C:\\Users\\17584\\AppData");
    FGB_CHECK(!path.empty());
    FGB_CHECK(to_utf8(path) == "C:\\Users\\17584\\AppData");
}

FGB_TEST(json_replaces_invalid_utf8_instead_of_emitting_it) {
    std::string out;
    fgb::json::append_escaped(out, std::string("D:\\") + "\xC3\xE6\xB2\xD6" + "\\ui");
    // 坏字节换成 U+FFFD（EF BF BD），整条消息仍然是合法 UTF-8
    FGB_CHECK(is_valid_utf8(out));
    FGB_CHECK(out.find("\xC3\xE6") == std::string::npos);
    FGB_CHECK(out.find("\xEF\xBF\xBD") != std::string::npos);
}

FGB_TEST(json_escapes_control_characters) {
    std::string out;
    fgb::json::append_escaped(out, "a\x1b[0m b");
    FGB_CHECK(out == "\"a\\u001b[0m b\"");
}

FGB_TEST(json_keeps_valid_utf8_untouched) {
    std::string out;
    fgb::json::append_escaped(out, "\xE9\x9D\xA2\xE6\x8D\x95");
    FGB_CHECK(out == "\"\xE9\x9D\xA2\xE6\x8D\x95\"");
}
