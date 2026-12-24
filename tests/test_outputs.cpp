// 输出设置的读写与校验。
//
// 这份文件是"界面保存 → 下次启动生效"的桥：写错一个键，用户重启后输出就悄悄没了。
#include "config/outputs.hpp"
#include "config/settings.hpp"

#include "test_framework.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

using namespace fgb;

namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("fgb-outputs-" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

config::OutputOptions sample() {
    config::OutputOptions out;
    out.vrchat_host    = "127.0.0.2";
    out.vrchat_port    = 9001;
    out.vrchat_enabled = false;
    out.eye_mode       = "both";
    out.params_mode    = "v1";
    out.face_mode      = "native";
    out.eye_endpoints  = "off";
    out.vmc_enabled  = true;
    out.vmc_host     = "127.0.0.3";
    out.vmc_port     = 39540;
    out.shm_enabled  = true;
    out.shm_name     = "unity";
    out.ws_enabled   = true;
    out.ws_port      = 9201;
    out.ws_rate_hz   = 60;
    out.ws_all_shapes = true;
    out.udp_enabled  = true;
    out.udp_host     = "127.0.0.4";
    out.udp_port     = 9301;
    out.udp_rate_hz  = 90;
    out.vrss_enabled = true;
    out.vrss_port    = 5557;
    out.vrss_rate_hz = 120;
    out.vrss_x_gain  = 1.05f;
    out.vrss_y_gain  = 1.10f;
    out.vrss_x_offset  = 0.15f;
    out.vrss_y_offset  = -0.25f;
    out.vrss_stereo_offset = 0.075f;
    out.vrss_y_invert  = true;
    out.vrss_area_percent = 12.5f;
    out.vrss_auto_launch_vrchat = true;
    out.vrss_auto_start       = true;
    out.vrss_persist_identity = false;
    out.openvr_enabled        = true;
    out.openvr_rate_hz        = 72;
    out.steamvr_exit_with_steamvr = true;
    return out;
}

} // namespace

FGB_TEST(outputs_parse_target) {
    std::string host;
    std::uint16_t port = 0;
    FGB_CHECK(config::parse_target("127.0.0.1:9000", host, port));
    FGB_CHECK(host == "127.0.0.1");
    FGB_CHECK(port == 9000);
    FGB_CHECK(config::parse_target(" localhost:1 ", host, port));
    FGB_CHECK(host == "localhost");
    FGB_CHECK(port == 1);

    FGB_CHECK(!config::parse_target("", host, port));
    FGB_CHECK(!config::parse_target("127.0.0.1", host, port));
    FGB_CHECK(!config::parse_target(":9000", host, port));
    FGB_CHECK(!config::parse_target("127.0.0.1:0", host, port));
    FGB_CHECK(!config::parse_target("127.0.0.1:70000", host, port));
    FGB_CHECK(config::format_target("127.0.0.1", 9000) == "127.0.0.1:9000");
}

FGB_TEST(outputs_validate_rejects_bad_values) {
    config::OutputOptions options;
    std::string error;
    FGB_CHECK(config::validate_outputs(options, error));
    FGB_CHECK(error.empty());

    options = {};
    options.eye_mode = "warp";
    FGB_CHECK(!config::validate_outputs(options, error));
    FGB_CHECK(!error.empty());

    // 眼动端点只认 auto / on / off：写错了宁可报错，也别静默退回默认
    options = {};
    options.eye_endpoints = "sometimes";
    FGB_CHECK(!config::validate_outputs(options, error));
    FGB_CHECK(!error.empty());

    // 眼动角度来源只认 eyes / gaze；默认 eyes（只读眼睛通道，最安全）
    FGB_CHECK(config::OutputOptions{}.eye_angles == "eyes");
    options = {};
    options.eye_angles = "auto";
    FGB_CHECK(!config::validate_outputs(options, error));
    options.eye_angles = "eyes";
    FGB_CHECK(config::validate_outputs(options, error));
    options.eye_angles = "gaze";
    FGB_CHECK(config::validate_outputs(options, error));

    options = {};
    options.ws_enabled = true;
    options.ws_port    = 0;
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.udp_enabled = true;
    options.udp_host    = "";
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.vrss_enabled = true;
    options.vrss_rate_hz = 0;
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.vrss_enabled = true;
    options.vrss_x_gain  = 0.05f;
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.vrss_enabled = true;
    options.vrss_x_offset = 1.5f;
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.vrss_enabled = true;
    options.vrss_area_percent = 0.0f;
    FGB_CHECK(!config::validate_outputs(options, error));

    options            = {};
    options.vrss_enabled = true;
    options.vrss_area_percent = 101.0f;
    FGB_CHECK(!config::validate_outputs(options, error));
}

FGB_TEST(outputs_vrchat_enabled_defaults_on_and_persists) {
    TempDir temp;
    const fs::path path = temp.path / "outputs.ini";
    std::string error;

    // 旧配置没有这个键：必须当作开启，否则升级后用户的 OSC 会悄悄断掉
    {
        std::ofstream out(path);
        out << "[output]\nvrchat = 127.0.0.1:9000\n";
    }
    config::OutputOptions loaded;
    FGB_CHECK(config::load_outputs(path, loaded, error));
    FGB_CHECK(loaded.vrchat_enabled);

    config::OutputOptions off;
    off.vrchat_enabled = false;
    FGB_CHECK(config::save_outputs(path, off, error));
    FGB_CHECK(config::load_outputs(path, loaded, error));
    FGB_CHECK(!loaded.vrchat_enabled);
}

FGB_TEST(outputs_scope_defaults_validation_and_roundtrip) {
    FGB_CHECK(config::OutputOptions{}.output_scope == "all");

    TempDir temp;
    const fs::path path = temp.path / "outputs.ini";
    std::string error;

    // 旧配置没有 output_scope 键：回落到 all
    {
        std::ofstream out(path);
        out << "[output]\nvrchat = 127.0.0.1:9000\n";
    }
    config::OutputOptions loaded;
    FGB_CHECK(config::load_outputs(path, loaded, error));
    FGB_CHECK(loaded.output_scope == "all");

    // 非法区域必须拒绝
    config::OutputOptions bad;
    bad.output_scope = "forehead";
    FGB_CHECK(!config::validate_outputs(bad, error));
    FGB_CHECK(!error.empty());

    // native 面捕 blob 与分区域输出冲突，必须拒绝
    bad              = {};
    bad.face_mode    = "native";
    bad.output_scope = "upper_face";
    FGB_CHECK(!config::validate_outputs(bad, error));
    FGB_CHECK(!error.empty());

    // auto / parameters 下三种分区域值均可往返保存（含命名预设）
    const fs::path profiles = temp.path / "profiles";
    for (const char* scope : {"upper_face", "eyes_only", "lower_face"}) {
        config::OutputOptions opt;
        opt.face_mode    = "auto";
        opt.output_scope = scope;
        FGB_CHECK(config::save_outputs(path, opt, error));
        FGB_CHECK(config::load_outputs(path, loaded, error));
        FGB_CHECK(loaded.output_scope == scope);

        const std::string name = std::string{"scope-"} + scope;
        FGB_CHECK(config::save_output_profile(profiles, name, opt, error));
    }

    std::vector<config::OutputProfile> listed;
    FGB_CHECK(config::list_output_profiles(profiles, listed, error));
    FGB_CHECK(listed.size() == 3);
    for (const config::OutputProfile& profile : listed) {
        std::string loaded_name;
        FGB_CHECK(config::load_output_profile(profile.path, loaded, loaded_name, error));
        FGB_CHECK(loaded_name == "scope-" + loaded.output_scope);
    }
}

// 默认值是真机对齐过的：增益 0.5（驱动坐标 1 = 一个视口宽，FGB 按半宽算，差 2 倍）、
// 范围 10%（上限 50%）；Y 轴由代码统一翻转，所以 y_invert 默认关。
// 持久身份默认开——它是"不用从本软件启动游戏"的前提。
FGB_TEST(outputs_vrss_defaults) {
    config::OutputOptions options;
    FGB_CHECK_NEAR(options.vrss_area_percent, 10.0, 1e-6);
    FGB_CHECK_NEAR(options.vrss_x_gain, 0.5, 1e-6);
    FGB_CHECK_NEAR(options.vrss_y_gain, 0.5, 1e-6);
    FGB_CHECK_NEAR(options.vrss_x_offset, 0.0, 1e-6);
    FGB_CHECK_NEAR(options.vrss_stereo_offset, 0.0, 1e-6);
    FGB_CHECK(!options.vrss_y_invert);
    FGB_CHECK(options.vrss_persist_identity);
    FGB_CHECK(!options.vrss_auto_start);
    // 默认值必须本身就是合法的，否则新用户第一次保存就被拦下
    std::string error;
    FGB_CHECK(config::validate_outputs(options, error));
}

// 「SteamVR 退出后自动退出」默认关：手动双击启动的用户不该被 SteamVR 带走。
// 它只由界面/命令打开，配置文件里没写这一项时必须是关的（ADR-0047）。
FGB_TEST(outputs_steamvr_exit_defaults_off) {
    config::OutputOptions options;
    FGB_CHECK(!options.steamvr_exit_with_steamvr);

    // 旧版 outputs.ini 没有 [steamvr] 段：读回来仍是关
    TempDir temp;
    const fs::path path = temp.path / "outputs.ini";
    {
        std::ofstream file{path};
        file << "[output]\nenabled=true\n";
    }
    config::OutputOptions loaded;
    std::string error;
    FGB_CHECK(config::load_outputs(path, loaded, error));
    FGB_CHECK(!loaded.steamvr_exit_with_steamvr);
}

// 抗锯齿范围上限收到 50%：超过就拒绝，别让用户把区域铺满整个视口当"抗锯齿"。
FGB_TEST(outputs_vrss_area_cap) {
    config::OutputOptions options;
    options.vrss_enabled = true;
    std::string error;
    options.vrss_area_percent = 50.0f;
    FGB_CHECK(config::validate_outputs(options, error));
    options.vrss_area_percent = 50.5f;
    FGB_CHECK(!config::validate_outputs(options, error));
}

FGB_TEST(outputs_save_load_roundtrip) {
    TempDir temp;
    const fs::path path = temp.path / "outputs.ini";
    const config::OutputOptions original = sample();

    std::string error;
    FGB_CHECK(config::save_outputs(path, original, error));
    FGB_CHECK(error.empty());
    FGB_CHECK(fs::exists(path));

    config::OutputOptions loaded;
    FGB_CHECK(config::load_outputs(path, loaded, error));
    FGB_CHECK(loaded == original);

    // 再存一次应留下上一版 .bak
    FGB_CHECK(config::save_outputs(path, original, error));
    FGB_CHECK(fs::exists(path.string() + ".bak"));
}

FGB_TEST(output_profiles_roundtrip_and_listing) {
    TempDir temp;
    const fs::path dir = temp.path / "profiles";
    std::string error;

    const config::OutputOptions high = sample();
    FGB_CHECK(config::save_output_profile(dir, "VR 高帧率", high, error));
    FGB_CHECK(error.empty());

    config::OutputOptions desktop = sample();
    desktop.ws_enabled   = false;
    desktop.udp_enabled  = false;
    desktop.shm_enabled  = false;
    desktop.vmc_enabled  = false;
    FGB_CHECK(config::save_output_profile(dir, "桌面", desktop, error));

    std::vector<config::OutputProfile> profiles;
    FGB_CHECK(config::list_output_profiles(dir, profiles, error));
    FGB_CHECK(profiles.size() == 2);

    bool found = false;
    for (const config::OutputProfile& profile : profiles) {
        if (profile.name != "VR 高帧率") {
            continue;
        }
        found = true;
        config::OutputOptions loaded;
        std::string name;
        FGB_CHECK(config::load_output_profile(profile.path, loaded, name, error));
        FGB_CHECK(name == "VR 高帧率");
        FGB_CHECK(loaded == high);
    }
    FGB_CHECK(found);

    // 同名再保存 = 覆盖，不新增文件
    desktop.ws_enabled = true;
    desktop.ws_port    = 9333;
    FGB_CHECK(config::save_output_profile(dir, "桌面", desktop, error));
    FGB_CHECK(config::list_output_profiles(dir, profiles, error));
    FGB_CHECK(profiles.size() == 2);

    FGB_CHECK(config::delete_output_profile(dir, "桌面", error));
    FGB_CHECK(config::list_output_profiles(dir, profiles, error));
    FGB_CHECK(profiles.size() == 1);
    FGB_CHECK(!config::delete_output_profile(dir, "不存在", error));
    FGB_CHECK(!error.empty());
}

FGB_TEST(output_profiles_reject_bad_names_and_values) {
    TempDir temp;
    const fs::path dir = temp.path / "profiles";
    std::string error;

    for (const char* name : {"", " a", "a ", "a/b", "a\\b", "a:b", "a*b", "..", "."}) {
        FGB_CHECK(!config::save_output_profile(dir, name, sample(), error));
        FGB_CHECK(!error.empty());
    }
    FGB_CHECK(!config::save_output_profile(dir, std::string(80, 'x'), sample(), error));
    FGB_CHECK(!config::save_output_profile(dir, "ok", config::OutputOptions{.eye_mode = "warp"},
                                          error));

    config::OutputOptions loaded;
    std::string name;
    FGB_CHECK(!config::load_output_profile(dir / "missing.ini", loaded, name, error));
}

FGB_TEST(output_profiles_skip_corrupt_files) {
    TempDir temp;
    const fs::path dir = temp.path / "profiles";
    std::error_code ec;
    fs::create_directories(dir, ec);
    {
        std::ofstream out(dir / "broken.ini");
        out << "[profile]\nname = 坏预设\n[ws]\nenabled = 1\nport = 0\n";
    }

    std::string error;
    FGB_CHECK(config::save_output_profile(dir, "好的", sample(), error));
    std::vector<config::OutputProfile> profiles;
    FGB_CHECK(config::list_output_profiles(dir, profiles, error));
    FGB_CHECK(profiles.size() == 1);
    FGB_CHECK(profiles.front().name == "好的");
}

FGB_TEST(outputs_load_missing_or_invalid_falls_back) {
    TempDir temp;
    config::OutputOptions options;
    std::string error;

    FGB_CHECK(!config::load_outputs(temp.path / "missing.ini", options, error));
    FGB_CHECK(options == config::OutputOptions{});

    const fs::path bad = temp.path / "bad.ini";
    {
        std::ofstream out(bad);
        out << "[ws]\nenabled = 1\nport = 0\n";
    }
    FGB_CHECK(!config::load_outputs(bad, options, error));
    FGB_CHECK(!error.empty());
    FGB_CHECK(options == config::OutputOptions{});
}

// 运行设置（滤波 / 日志级别 / 标定范围）：界面改一次写一次，重启必须还在。
// 这三项以前是"只改内存"，重启就回到默认值——这条用例就是防止它再退化。
FGB_TEST(settings_roundtrip_keeps_ui_values) {
    TempDir temp;
    const fs::path path = temp.path / "settings.ini";

    config::EngineSettings settings;
    settings.filter_enabled         = true;
    settings.filter_min_cutoff      = 2.5f;
    settings.filter_beta            = 0.85f;
    settings.log_level              = "warn";
    settings.gaze_calib_span        = "narrow";
    settings.calibration_archive    = "夜间低光";
    settings.gaze_blink_hold        = false;
    settings.gaze_blink_enter       = 0.40f;
    settings.gaze_blink_tail_ms     = 320.0f;
    settings.gaze_blink_handoff_deg = 1.5f;

    std::string error;
    FGB_CHECK(config::save_settings(path, settings, error));

    config::EngineSettings loaded;
    FGB_CHECK(config::load_settings(path, loaded, error));
    FGB_CHECK(loaded == settings);
    FGB_CHECK(loaded.filter_enabled);
    FGB_CHECK_NEAR(loaded.filter_min_cutoff, 2.5f, 1e-6f);
    FGB_CHECK_NEAR(loaded.filter_beta, 0.85f, 1e-6f);
    FGB_CHECK(loaded.log_level == "warn");
    FGB_CHECK(loaded.gaze_calib_span == "narrow");
    // 校准页上次选中的存档：重开软件下拉要停在它上面（存档名可以带中文）
    FGB_CHECK(loaded.calibration_archive == "夜间低光");
    // 眨眼保持：关掉之后重启仍然关着（否则用户为了排障关掉的保护会自己回来）
    FGB_CHECK(!loaded.gaze_blink_hold);
    FGB_CHECK_NEAR(loaded.gaze_blink_enter, 0.40f, 1e-5f);
    FGB_CHECK_NEAR(loaded.gaze_blink_tail_ms, 320.0f, 1e-4f);
    FGB_CHECK_NEAR(loaded.gaze_blink_handoff_deg, 1.5f, 1e-5f);
}

// 手改坏的文件不能把程序带崩：数值钳到合法区间，未知名字当"没设置"。
FGB_TEST(settings_load_sanitizes_hand_edited_file) {
    TempDir temp;
    const fs::path path = temp.path / "settings.ini";
    {
        std::ofstream out(path);
        out << "[filter]\nenabled = 1\nmin_cutoff = 999\nbeta = -3\n"
            << "[log]\nlevel = whatever\n"
            << "[gaze_calib]\nspan = diagonal\n"
            << "[gaze]\nblink_hold = 0\nblink_enter = 1.7\n"
            << "[unknown]\nkey = value\n";
    }

    config::EngineSettings loaded;
    std::string error;
    FGB_CHECK(config::load_settings(path, loaded, error));
    FGB_CHECK(loaded.filter_enabled);
    FGB_CHECK_NEAR(loaded.filter_min_cutoff, 20.0f, 1e-6f); // 上限
    FGB_CHECK_NEAR(loaded.filter_beta, 0.0f, 1e-6f);        // 下限
    FGB_CHECK(loaded.log_level.empty());                    // 认不出 → 不覆盖命令行
    FGB_CHECK(loaded.gaze_calib_span.empty());              // 认不出 → 用默认 wide
    FGB_CHECK(!loaded.gaze_blink_hold);                     // 手改也能关
    FGB_CHECK_NEAR(loaded.gaze_blink_enter, 0.9f, 1e-6f);   // 越界钳到 0.9
}

FGB_TEST(settings_missing_file_is_not_an_error) {
    TempDir temp;
    config::EngineSettings loaded;
    loaded.filter_enabled = true; // 预置一个"脏"值，确认失败时会被重置
    std::string error;
    FGB_CHECK(!config::load_settings(temp.path / "missing.ini", loaded, error));
    FGB_CHECK(loaded == config::EngineSettings{});
    FGB_CHECK(!error.empty());
}

FGB_TEST(settings_direct_inputs_replay_and_gaze_roundtrip) {
    TempDir temp;
    const fs::path path = temp.path / "settings_3b.ini";

    config::EngineSettings settings;
    settings.gaze_blink_hold        = false;
    settings.gaze_blink_enter       = 0.35f;
    settings.gaze_blink_tail_ms     = 400.0f;
    settings.gaze_blink_handoff_deg = 4.0f;
    settings.vmc_in_enabled         = true;
    settings.vmc_in_port            = 39540;
    settings.livelink_in_enabled    = true;
    settings.livelink_in_port       = 11112;
    settings.osc_in_enabled         = true;
    settings.osc_in_port            = 9104;
    settings.replay_enabled         = true;
    settings.replay_path            = "C:/tmp/sample.fgbrec";
    settings.replay_speed           = 1.5f;
    settings.replay_loop            = false;

    std::string error;
    FGB_CHECK(config::save_settings(path, settings, error));

    config::EngineSettings loaded;
    FGB_CHECK(config::load_settings(path, loaded, error));
    FGB_CHECK(loaded == settings);
    FGB_CHECK(!loaded.gaze_blink_hold);
    FGB_CHECK_NEAR(loaded.gaze_blink_enter, 0.35f, 1e-5f);
    FGB_CHECK_NEAR(loaded.gaze_blink_tail_ms, 400.0f, 1e-4f);
    FGB_CHECK_NEAR(loaded.gaze_blink_handoff_deg, 4.0f, 1e-5f);
    FGB_CHECK(loaded.vmc_in_enabled && loaded.vmc_in_port == 39540);
    FGB_CHECK(loaded.livelink_in_enabled && loaded.livelink_in_port == 11112);
    FGB_CHECK(loaded.osc_in_enabled && loaded.osc_in_port == 9104);
    FGB_CHECK(loaded.replay_enabled);
    FGB_CHECK(loaded.replay_path == "C:/tmp/sample.fgbrec");
    FGB_CHECK_NEAR(loaded.replay_speed, 1.5f, 1e-5f);
    FGB_CHECK(!loaded.replay_loop);
}
