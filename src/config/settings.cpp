#include "config/settings.hpp"

#include "base/paths.hpp"
#include "config/ini.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>

namespace fgb::config {
namespace {

constexpr char kFilterSection[]    = "filter";
constexpr char kLogSection[]       = "log";
constexpr char kGazeCalibSection[] = "gaze_calib";
// 校准存档的界面状态（上次选中的存档名）。不是校准参数本身——参数写在
// calibration.ini 里；这里只记"下拉该停在哪一项"。
constexpr char kCalibrationSection[] = "calibration";
// 注视管线行为（不是标定参数）：眨眼保持。与 [gaze_calib] 分开，因为前者是
// "怎么处理数据"，后者是"标定怎么采点"。
constexpr char kGazeSection[] = "gaze";
constexpr char kDirectInputsSection[] = "direct_inputs";
constexpr char kReplaySection[] = "replay";

// 与 ipc 的 set_filter 钳制一致：界面限制是 UI 的事，落盘这一层要能挡住手改。
constexpr float kMinCutoffLo = 0.01f;
constexpr float kMinCutoffHi = 20.0f;
constexpr float kBetaLo      = 0.0f;
constexpr float kBetaHi      = 5.0f;

bool commit_temp(const std::filesystem::path& path, const std::filesystem::path& temp,
                 std::string& error) {
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        error = "替换设置文件失败";
        return false;
    }
    return true;
}

std::string trimmed(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

} // namespace

bool valid_log_level(const std::string& level) noexcept {
    return level == "trace" || level == "debug" || level == "info" || level == "warn" ||
           level == "error" || level == "off";
}

std::filesystem::path default_settings_path() {
#ifdef _WIN32
    // 与 gaze.ini / outputs.ini 同一个目录；用宽字符环境变量避开中文用户名的乱码
    if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA"); local != nullptr && local[0] != L'\0') {
        return std::filesystem::path{local} / L"FaceGazeBridge" / L"settings.ini";
    }
#endif
    return std::filesystem::path{"settings.ini"};
}

bool load_settings(const std::filesystem::path& path, EngineSettings& out, std::string& error) {
    out   = EngineSettings{};
    error.clear();
    if (path.empty()) {
        error = "设置文件路径为空";
        return false;
    }

    bool saw_any = false;
    const bool opened = ini_load(path, [&](const IniEntry& entry) {
        saw_any = true;
        const std::string value = trimmed(entry.value);
        if (entry.section == kFilterSection) {
            if (entry.key == "enabled") {
                out.filter_enabled = parse_bool(value, out.filter_enabled);
            } else if (entry.key == "min_cutoff") {
                out.filter_min_cutoff = std::clamp(parse_float(value, out.filter_min_cutoff),
                                                   kMinCutoffLo, kMinCutoffHi);
            } else if (entry.key == "beta") {
                out.filter_beta = std::clamp(parse_float(value, out.filter_beta), kBetaLo, kBetaHi);
            }
        } else if (entry.section == kLogSection) {
            if (entry.key == "level" && valid_log_level(value)) {
                out.log_level = value;
            }
        } else if (entry.section == kGazeCalibSection) {
            if (entry.key == "span" && (value == "wide" || value == "narrow")) {
                out.gaze_calib_span = value;
            }
        } else if (entry.section == kCalibrationSection) {
            // 存档名不设白名单：它就是文件名，带中文/空格都合法。
            // 名字对应的文件不在了也不在这里判死——界面收到清单后会自己退回默认存档。
            if (entry.key == "archive") {
                out.calibration_archive = value;
            }
        } else if (entry.section == kGazeSection) {
            if (entry.key == "blink_hold") {
                out.gaze_blink_hold = parse_bool(value, out.gaze_blink_hold);
            } else if (entry.key == "blink_enter") {
                out.gaze_blink_enter =
                    std::clamp(parse_float(value, out.gaze_blink_enter), 0.0f, 0.9f);
            } else if (entry.key == "blink_tail_ms") {
                out.gaze_blink_tail_ms =
                    std::clamp(parse_float(value, out.gaze_blink_tail_ms), 0.0f, 2000.0f);
            } else if (entry.key == "blink_handoff_deg") {
                out.gaze_blink_handoff_deg = std::clamp(
                    parse_float(value, out.gaze_blink_handoff_deg), 0.0f, 30.0f);
            }
        } else if (entry.section == kDirectInputsSection) {
            const auto parse_port = [](const std::string& text, std::uint16_t fallback) {
                char* end = nullptr;
                const unsigned long v = std::strtoul(text.c_str(), &end, 10);
                if (end == text.c_str() || *end != '\0' || v == 0 || v > 65535ul) {
                    return fallback;
                }
                return static_cast<std::uint16_t>(v);
            };
            if (entry.key == "vmc_enabled") {
                out.vmc_in_enabled = parse_bool(value, out.vmc_in_enabled);
            } else if (entry.key == "vmc_port") {
                out.vmc_in_port = parse_port(value, out.vmc_in_port);
            } else if (entry.key == "livelink_enabled") {
                out.livelink_in_enabled = parse_bool(value, out.livelink_in_enabled);
            } else if (entry.key == "livelink_port") {
                out.livelink_in_port = parse_port(value, out.livelink_in_port);
            } else if (entry.key == "osc_enabled") {
                out.osc_in_enabled = parse_bool(value, out.osc_in_enabled);
            } else if (entry.key == "osc_port") {
                out.osc_in_port = parse_port(value, out.osc_in_port);
            }
        } else if (entry.section == kReplaySection) {
            if (entry.key == "enabled") {
                out.replay_enabled = parse_bool(value, out.replay_enabled);
            } else if (entry.key == "path") {
                out.replay_path = value;
            } else if (entry.key == "speed") {
                out.replay_speed = std::clamp(parse_float(value, out.replay_speed), 0.0f, 8.0f);
            } else if (entry.key == "loop") {
                out.replay_loop = parse_bool(value, out.replay_loop);
            }
        }
        // 未知节/键直接忽略：旧版本读新文件不该整份失败
    });

    if (!opened) {
        error = "读不到设置文件：" + fgb::paths::to_utf8(path);
        return false;
    }
    if (!saw_any) {
        error = "设置文件是空的：" + fgb::paths::to_utf8(path);
        return false;
    }
    return true;
}

bool save_settings(const std::filesystem::path& path, const EngineSettings& settings,
                   std::string& error) {
    error.clear();
    if (path.empty()) {
        error = "设置文件路径为空";
        return false;
    }

    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    std::filesystem::path temp = path;
    temp += ".tmp";

    IniWriter writer;
    if (!writer.open(temp)) {
        error = "无法写入设置文件";
        return false;
    }
    writer.comment("FaceGaze Bridge 运行设置；界面改动会自动写到这里，下次启动生效");
    writer.section(kFilterSection);
    writer.kv_bool("enabled", settings.filter_enabled);
    writer.kv("min_cutoff", static_cast<double>(settings.filter_min_cutoff), 4);
    writer.kv("beta", static_cast<double>(settings.filter_beta), 4);
    // 没设置过的项不写空段：手改文件时"空的 [log] 段"只会让人怀疑是不是坏了
    if (!settings.log_level.empty()) {
        writer.section(kLogSection);
        writer.kv("level", std::string_view{settings.log_level});
    }
    if (!settings.gaze_calib_span.empty()) {
        writer.section(kGazeCalibSection);
        writer.kv("span", std::string_view{settings.gaze_calib_span});
    }
    // 选过存档才写：没选过（默认存档）时留空，手改文件的人不会看到一个空的段
    if (!settings.calibration_archive.empty()) {
        writer.section(kCalibrationSection);
        writer.kv("archive", std::string_view{settings.calibration_archive});
    }
    // 总是写：这几项有明确默认值，写出来用户才知道可以调
    writer.section(kGazeSection);
    writer.kv_bool("blink_hold", settings.gaze_blink_hold);
    writer.kv("blink_enter", static_cast<double>(settings.gaze_blink_enter), 3);
    writer.kv("blink_tail_ms", static_cast<double>(settings.gaze_blink_tail_ms), 1);
    writer.kv("blink_handoff_deg", static_cast<double>(settings.gaze_blink_handoff_deg), 2);
    writer.section(kDirectInputsSection);
    writer.kv_bool("vmc_enabled", settings.vmc_in_enabled);
    writer.kv("vmc_port", std::to_string(settings.vmc_in_port));
    writer.kv_bool("livelink_enabled", settings.livelink_in_enabled);
    writer.kv("livelink_port", std::to_string(settings.livelink_in_port));
    writer.kv_bool("osc_enabled", settings.osc_in_enabled);
    writer.kv("osc_port", std::to_string(settings.osc_in_port));
    writer.section(kReplaySection);
    writer.kv_bool("enabled", settings.replay_enabled);
    if (!settings.replay_path.empty()) {
        writer.kv("path", std::string_view{settings.replay_path});
    }
    writer.kv("speed", static_cast<double>(settings.replay_speed), 2);
    writer.kv_bool("loop", settings.replay_loop);
    writer.close();

    if (std::filesystem::is_regular_file(path, ec)) {
        std::filesystem::path backup = path;
        backup += L".bak";
        std::filesystem::copy_file(path, backup,
                                   std::filesystem::copy_options::overwrite_existing, ec);
    }
    return commit_temp(path, temp, error);
}

} // namespace fgb::config
