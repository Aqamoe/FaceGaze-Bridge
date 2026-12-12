#include "base/json.hpp"
#include "base/paths.hpp"
#include "capture/capture_file.hpp"
#include "config/ini.hpp"
#include "params/calibration.hpp"
#include "params/gaze_profile.hpp"

#include "test_framework.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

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

FGB_TEST(ini_strips_utf8_bom_and_sanitizes_newlines) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        from_utf8("fgb-utf8-\xE4\xB8\xAD\xE6\x96\x87 \xE7\xA9\xBA\xE6\xA0\xBC");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const std::filesystem::path bom_ini = dir / from_utf8("\xE9\x85\x8D\xE7\xBD\xAE.ini");
    {
        std::ofstream out(bom_ini, std::ios::binary);
        out << "\xEF\xBB\xBF[sec]\nkey = val\n";
    }
    std::string seen_section;
    std::string seen_key;
    std::string seen_val;
    FGB_CHECK(fgb::config::ini_load(bom_ini, [&](const fgb::config::IniEntry& e) {
        seen_section = e.section;
        seen_key     = e.key;
        seen_val     = e.value;
    }));
    FGB_CHECK(seen_section == "sec");
    FGB_CHECK(seen_key == "key");
    FGB_CHECK(seen_val == "val");

    const std::filesystem::path write_ini = dir / from_utf8("\xE5\xAE\x89\xE5\x85\xA8.ini");
    {
        fgb::config::IniWriter writer;
        FGB_CHECK(writer.open(write_ini));
        writer.section("bad\r\n[injected]");
        writer.kv("k\n1", "v\r\n[evil]=1");
        writer.close();
    }
    int count = 0;
    FGB_CHECK(fgb::config::ini_load(write_ini, [&](const fgb::config::IniEntry& e) {
        ++count;
        FGB_CHECK(e.section == "bad[injected]");
        FGB_CHECK(e.key == "k1");
        FGB_CHECK(e.value == "v[evil]=1");
    }));
    FGB_CHECK(count == 1);

    // 中文路径下校准档案、注视标定档案、抓包文件读写都必须正常
    fgb::params::CalibrationProfile cal;
    cal.shapes[0].active = true;
    cal.shapes[0].lo     = 0.1f;
    cal.shapes[0].hi     = 0.9f;
    std::string err;
    const std::string cal_utf8 = to_utf8(dir / from_utf8("\xE6\xA0\xA1\xE5\x87\x86.ini"));
    FGB_CHECK(fgb::params::save_profile_atomic(cal_utf8, cal, err));
    fgb::params::CalibrationProfile cal_loaded;
    FGB_CHECK(fgb::params::load_profile(from_utf8(cal_utf8), cal_loaded));
    FGB_CHECK(cal_loaded.shapes[0].active);

    fgb::GazeProfile gaze;
    gaze.version        = 2;
    gaze.source_kind    = fgb::GazeSourceKind::points;
    gaze.eyes[0].active = true;
    gaze.eyes[0].a      = 1.0f;
    gaze.eyes[1].active = true;
    gaze.eyes[1].a      = 1.0f;
    const std::string gaze_utf8 = to_utf8(dir / from_utf8("\xE6\xB3\xA8\xE8\xA7\x86.ini"));
    FGB_CHECK(fgb::params::save_gaze_profile(gaze_utf8, gaze, err));
    fgb::GazeProfile gaze_loaded;
    FGB_CHECK(fgb::params::load_gaze_profile(gaze_utf8, gaze_loaded, err));
    FGB_CHECK(gaze_loaded.ready());

    const std::string rec_utf8 = to_utf8(dir / from_utf8("\xE5\xBD\x95\xE5\x88\xB6.fgbrec"));
    std::array<std::byte, fgb::capture::kPayloadSize> body{};
    body[0] = std::byte{0x42};
    {
        fgb::capture::Writer writer;
        FGB_CHECK(writer.open(rec_utf8));
        FGB_CHECK(writer.write(1234, body.data(), body.size()));
    }
    {
        fgb::capture::Reader reader;
        FGB_CHECK(reader.open(rec_utf8));
        FGB_CHECK(reader.next());
        FGB_CHECK(reader.timestamp_ns() == 1234);
        FGB_CHECK(reader.payload()[0] == std::byte{0x42});
    }

    // ec_to_utf8 产出必须是合法 UTF-8（即便中文 Windows 下系统错误消息原本是 GBK）
    (void)std::filesystem::file_size(dir / "definitely_missing_file_xyz", ec);
    FGB_CHECK(static_cast<bool>(ec));
    FGB_CHECK(is_valid_utf8(ec_to_utf8(ec)));

    std::filesystem::remove_all(dir, ec);
}
