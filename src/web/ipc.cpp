#include "web/ipc.hpp"
#include "web/ipc_internal.hpp"

#include "base/clock.hpp"
#include "base/diagnostics.hpp"
#include "base/json.hpp"
#include "base/json_value.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "base/version.hpp"
#include "config/osc_map.hpp"
#include "net/update_check.hpp"
#include "net/ws_codec.hpp"
#include "openvr/driver_reg.hpp"
#include "params/avatar_config.hpp"
#include "params/calibration.hpp"
#include "sources/osc_target.hpp"
#include "params/catalog.hpp"
#include "params/gaze_profile.hpp"
#include "params/preview_tap.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace fgb::web {

using json::JsonWriter;
using namespace detail;

namespace {

// 模块库的安装相位从"下载中/安装中"落到"空闲/失败"就是这次装完了。
// 成功与否看落到哪一端，界面和服务端用同一条判断，谁也不猜。
bool install_phase_finished(const std::string& previous, const std::string& current) {
    const bool was_busy = previous == "downloading" || previous == "installing";
    const bool done     = current == "idle" || current == "error";
    return was_busy && done;
}

// 模块页链接来自 registry 或 module.json，界面只负责展示。这里再回查一遍元数据，
// 避免页面脚本被改坏后把一条 ws 命令变成"用默认浏览器打开任意 URL"。
bool known_module_page(const vrcft::ModuleRegistry* registry, const vrcft::ModuleLibrary* library,
                       const vrcft::NativeLibrary* native_library, std::string_view url) {
    if (url.empty() || url.size() > 2048) {
        return false;
    }
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) {
        return false;
    }
    const auto matches = [url](const std::string& candidate) {
        return !candidate.empty() && candidate == url;
    };
    if (registry != nullptr) {
        for (const vrcft::ModuleInfo& module : registry->modules()) {
            if (matches(module.page_url)) {
                return true;
            }
        }
    }
    if (library != nullptr) {
        const vrcft::LibrarySnapshot snapshot = library->snapshot();
        for (const vrcft::LibraryEntry& entry : snapshot.entries) {
            if (matches(entry.page)) {
                return true;
            }
        }
    }
    if (native_library != nullptr) {
        const vrcft::NativeLibrarySnapshot snapshot = native_library->snapshot();
        for (const vrcft::NativeEntry& entry : snapshot.registry.modules) {
            if (matches(entry.homepage) || matches(entry.icon) || matches(entry.latest.release_url)) {
                return true;
            }
        }
    }
    return false;
}

bool open_in_browser(std::string_view url) {
#ifdef _WIN32
    const int length =
        ::MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wide.data(),
                          length);
    const auto result = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return result > 32;
#else
    (void)url;
    return false;
#endif
}

// 在资源管理器里打开 .zip 所在目录并选中它；文件已不在了就退化成打开目录
bool reveal_in_explorer(const std::filesystem::path& path) {
#ifdef _WIN32
    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(path, ec);
    std::wstring args = exists ? L"/select,\"" + path.wstring() + L"\""
                               : L"\"" + path.parent_path().wstring() + L"\"";
    const auto result = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL));
    return result > 32;
#else
    (void)path;
    return false;
#endif
}

// 推送节奏。10 Hz 对人眼足够（热力图看不出 100 ms 的台阶），
// 又远低于引擎 120 Hz，不会把主循环的时间预算吃掉。
constexpr auto kStatusPeriod = std::chrono::milliseconds(100);
constexpr auto kParamsPeriod = std::chrono::milliseconds(100);
// 注视点比热力图需要更细的时间分辨率：扫视只有几十毫秒
constexpr auto kGazePeriod = std::chrono::milliseconds(33);
// 校准页的面部动画需要比热力图更顺：100 ms 台阶在动态表情上肉眼可见（ADR-0021）
constexpr auto kPreviewPeriod = std::chrono::milliseconds(33);

// 日志积压上限：UI 没连上时日志不该无限吃内存
constexpr std::size_t kMaxLogBacklog = 256;
// 新连接补发的历史行数：够看清"刚才为什么没数据"，又不至于把面板刷满
constexpr std::size_t kRecentLogCount = 120;

bool parse_level(std::string_view text, log::Level& out) noexcept {
    if (text == "trace") {
        out = log::Level::trace;
    } else if (text == "debug") {
        out = log::Level::debug;
    } else if (text == "info") {
        out = log::Level::info;
    } else if (text == "warn") {
        out = log::Level::warn;
    } else if (text == "error") {
        out = log::Level::error;
    } else if (text == "off") {
        out = log::Level::off;
    } else {
        return false;
    }
    return true;
}

// set_outputs 与保存预设共用：payload 里缺省的字段保持原值
bool parse_output_patch(std::string_view text, config::OutputOptions& next, std::string& error) {
    std::string target;
    std::string mode;
    bool flag     = false;
    double number = 0.0;

    if (json::field_string(text, "vrchat", target) &&
        !config::parse_target(target, next.vrchat_host, next.vrchat_port)) {
        error = "vrchat 需要 host:port";
    }
    if (error.empty() && json::field_string(text, "eye_mode", mode)) {
        next.eye_mode = mode;
    }
    if (error.empty() && json::field_string(text, "params_mode", mode)) {
        next.params_mode = mode;
    }
    if (error.empty() && json::field_string(text, "face_mode", mode)) {
        next.face_mode = mode;
    }
    if (error.empty() && json::field_string(text, "output_scope", mode)) {
        next.output_scope = mode;
    }
    if (error.empty() && json::field_string(text, "eye_endpoints", mode)) {
        next.eye_endpoints = mode;
    }
    if (error.empty() && json::field_string(text, "eye_angles", mode)) {
        next.eye_angles = mode;
    }
    if (error.empty() && json::field_bool(text, "vrchat_enabled", flag)) {
        next.vrchat_enabled = flag;
    }
    if (error.empty() && json::field_bool(text, "vmc_enabled", flag)) {
        next.vmc_enabled = flag;
    }
    if (error.empty() && json::field_string(text, "vmc_target", target) &&
        !config::parse_target(target, next.vmc_host, next.vmc_port)) {
        error = "vmc_target 需要 host:port";
    }
    if (error.empty() && json::field_bool(text, "shm_enabled", flag)) {
        next.shm_enabled = flag;
    }
    if (error.empty() && json::field_string(text, "shm_name", mode)) {
        next.shm_name = mode;
    }
    if (error.empty() && json::field_bool(text, "ws_enabled", flag)) {
        next.ws_enabled = flag;
    }
    if (error.empty() && json::field_number(text, "ws_port", number)) {
        if (number < 1 || number > 65535) {
            error = "ws_port 必须是 1..65535";
        } else {
            next.ws_port = static_cast<std::uint16_t>(number);
        }
    }
    if (error.empty() && json::field_number(text, "ws_rate", number)) {
        if (number < 0 || number > 1000) {
            error = "ws_rate 必须在 0..1000";
        } else {
            next.ws_rate_hz = static_cast<int>(number);
        }
    }
    if (error.empty() && json::field_bool(text, "ws_all", flag)) {
        next.ws_all_shapes = flag;
    }
    if (error.empty() && json::field_bool(text, "udp_enabled", flag)) {
        next.udp_enabled = flag;
    }
    if (error.empty() && json::field_string(text, "udp_target", target) &&
        !config::parse_target(target, next.udp_host, next.udp_port)) {
        error = "udp_target 需要 host:port";
    }
    if (error.empty() && json::field_number(text, "udp_rate", number)) {
        if (number < 0 || number > 1000) {
            error = "udp_rate 必须在 0..1000";
        } else {
            next.udp_rate_hz = static_cast<int>(number);
        }
    }
    if (error.empty() && json::field_bool(text, "openvr_enabled", flag)) {
        next.openvr_enabled = flag;
    }
    if (error.empty() && json::field_number(text, "openvr_rate", number)) {
        if (number < 1 || number > 120) {
            error = "openvr_rate 必须在 1..120";
        } else {
            next.openvr_rate_hz = static_cast<int>(number);
        }
    }
    return error.empty();
}

std::string make_log_message(int level, std::string_view tag, std::string_view message) {
    std::string out;
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("log");
    writer.key("level").str(level_name(static_cast<log::Level>(level)));
    writer.key("tag").str(tag);
    writer.key("message").str(message);
    writer.obj_end();
    return out;
}

} // namespace

IpcServer::IpcServer(IpcContext context) : ctx_(std::move(context)) {
    if (ctx_.modules != nullptr) {
        library_ = std::make_unique<vrcft::ModuleLibrary>(ctx_.modules);
        library_->load_cache();
        // 6 小时内不重复联网：启动时先用缓存，过期了才在后台刷新
        library_->refresh_if_stale(std::chrono::hours(6));

        // 原生模块库是另一份索引（registry schema v2），独立缓存与刷新节奏
        native_library_ = std::make_unique<vrcft::NativeLibrary>(ctx_.modules);
        native_library_->load_cache();
        native_library_->refresh_if_stale(std::chrono::hours(6));
    }

    // SteamVR 卡片只在发布布局（app.vrmanifest 与 exe 同目录）下可用；
    // 命令行开发实例没有 exe_dir 时直接不挂服务，界面显示"不可用"。
    if (!ctx_.exe_dir.empty()) {
        steamvr_ = std::make_unique<steamvr::Service>(ctx_.exe_dir);
    }

    // 自动更新（ADR-0036）：数据目录取不到就整个功能不启用，界面显示不可用，
    // 而不是让人对着"检查更新"一直转圈。
    if (const std::filesystem::path data_dir = update::default_data_dir(); !data_dir.empty()) {
        updater_ = std::make_unique<update::Manager>(data_dir, ctx_.exe_dir, fgb::version::full(),
                                                     ctx_.update_assume_installed);
        // 启动 10 秒后再查：模块握手与首帧远比"有没有新版本"重要
        auto_update_due_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    }

    // 启动时读到的档案就是"磁盘上的版本"：界面据此判断哪些改动还没保存
    if (ctx_.calib != nullptr) {
        saved_profile_ = ctx_.calib->profile();
        calib_loaded_  = ctx_.calib_loaded;
    }

    server_.on_open = [this](std::intptr_t conn) {
        FGB_DEBUG(kTag, "UI 已连接");
        std::string message;
        build_hello(message);
        server_.send_text(conn, message);

        if (catalog_dirty_) {
            refresh_catalog();
        }
        server_.send_text(conn, catalog_json_);

        build_modules(message);
        server_.send_text(conn, message);

        if (library_) {
            build_library(message);
            server_.send_text(conn, message);
        }

        build_status(message);
        server_.send_text(conn, message);
        build_params(message);
        server_.send_text(conn, message);
        build_gaze(message);
        server_.send_text(conn, message);
        build_calibration(message);
        server_.send_text(conn, message);
        build_calibration_profiles(message);
        server_.send_text(conn, message);
        build_steamvr(message);
        server_.send_text(conn, message);
        // 更新状态也补发一次：用户可能"下载完就关窗口"，再打开时要看到"可安装"
        build_update(message);
        server_.send_text(conn, message);
        build_output_profiles(message);
        server_.send_text(conn, message);
        build_vrss(message);
        server_.send_text(conn, message);
        build_gaze_calib(message);
        server_.send_text(conn, message);
        send_backlog(conn);
    };

    server_.on_close = [this](std::intptr_t) {
        FGB_DEBUG(kTag, "UI 已断开");
        // 页面走了就停取样：可能还有人连着（第二个页面/探针），所以只看连接数
        if (server_.ready_count() == 0) {
            preview_wanted_ = false;
            if (ctx_.preview != nullptr) {
                ctx_.preview->set_enabled(false);
            }
        }
    };

    server_.on_text = [this](std::intptr_t conn, std::string_view text) {
        handle_text(conn, text);
    };

    server_.on_http = [this](const net::ws::HttpHead& head, std::string& body,
                             std::string& content_type) {
        return handle_http(head, body, content_type);
    };
}

void IpcServer::cleanup_upload_zip() noexcept {
    if (zip_upload_.file != nullptr) {
        std::fclose(zip_upload_.file);
        zip_upload_.file = nullptr;
    }
    if (!zip_upload_.path.empty()) {
        std::error_code ec;
        std::filesystem::remove(zip_upload_.path, ec);
        zip_upload_.path.clear();
    }
    zip_upload_.active   = false;
    zip_upload_.expected = 0;
    zip_upload_.received = 0;
}

IpcServer::~IpcServer() {
    cleanup_upload_zip();
    if (diag_thread_.joinable()) {
        diag_thread_.join(); // 先等后台打包结束，避免它和 stop() 抢 server_
    }
    updater_.reset(); // 更新线程：析构里 join，别让它在 server_ 停掉后还往外发
    stop();
}

bool IpcServer::start(std::uint16_t port, std::string& error) {
    server_.set_require_same_origin(true);
    if (!server_.listen(port, error)) {
        return false;
    }

    // 日志推送给 UI。回调里只入队，真正发出去在 pump()——日志线程（模块宿主等）
    // 不该因为 UI 的连接状态而阻塞。
    log::set_callback([this](log::Level level, std::string_view tag, std::string_view message) {
        std::lock_guard<std::mutex> lock(log_mutex_);
        LogLine line{static_cast<int>(level), std::string{tag}, std::string{message}};
        if (logs_.size() >= kMaxLogBacklog) {
            logs_.pop_front();
        }
        logs_.push_back(line);
        if (recent_logs_.size() >= kRecentLogCount) {
            recent_logs_.pop_front();
        }
        recent_logs_.push_back(std::move(line));
    });

    // 「默认存档」的内容放在自己的文件里（ADR-0054）：升级上来的用户只有
    // calibration.ini，那一套就是他眼里的默认存档，先原样抄一份过去。
    seed_calib_default_slot();

    FGB_INFO(kTag, "控制面 IPC：ws://127.0.0.1:%u/ws", static_cast<unsigned>(server_.port()));
    if (!ctx_.ui_dir.empty()) {
        FGB_INFO(kTag, "界面页面：http://127.0.0.1:%u/（%s）", static_cast<unsigned>(server_.port()),
                 path_to_utf8(ctx_.ui_dir).c_str());
    }
    return true;
}

void IpcServer::stop() {
    log::set_callback({});
    if (library_) {
        library_->stop();
    }
    if (native_library_) {
        native_library_->stop();
    }
    server_.close();
}

void IpcServer::refresh_catalog() {
    build_catalog(catalog_json_);
    catalog_dirty_ = false;
}


void IpcServer::flush_logs() {
    std::deque<LogLine> pending;
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        pending.swap(logs_);
    }
    if (pending.empty()) {
        return;
    }

    for (const LogLine& line : pending) {
        server_.broadcast(make_log_message(line.level, line.tag, line.message));
    }
}

// 新连接补发最近的日志：否则 UI 一打开，日志页是空的，
// 而"为什么没数据"恰恰写在连接之前的那几行里。
void IpcServer::send_backlog(std::intptr_t conn) {
    std::deque<LogLine> lines;
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        lines = recent_logs_;
    }
    for (const LogLine& line : lines) {
        server_.send_text(conn, make_log_message(line.level, line.tag, line.message));
    }
}

std::string IpcServer::persist_settings() {
    if (ctx_.settings_path.empty()) {
        return {};
    }
    std::string error;
    if (!config::save_settings(ctx_.settings_path, ctx_.settings, error)) {
        return error;
    }
    return {};
}

// 选存档本身就是一次"立刻生效"的动作（存档内容已经写进 calibration.ini 了），
// 所以这里写盘失败只留一条警告：让用户因为设置文件写不进去而收不到「已应用」的确认，
// 只会把一个已经成功的操作说成失败。没选过/选回默认存档时记空串，等价于"下次停在默认"。

std::string IpcServer::set_exit_with_steamvr(bool enabled) {
    if (ctx_.outputs.steamvr_exit_with_steamvr == enabled) {
        return {};
    }
    config::OutputOptions next     = ctx_.outputs;
    next.steamvr_exit_with_steamvr = enabled;
    if (ctx_.outputs_path.empty()) {
        // 极简测试环境没有设置文件可写：只改内存，界面上仍然是"生效"的
        ctx_.outputs = next;
        return {};
    }
    std::string error;
    if (!config::save_outputs(ctx_.outputs_path, next, error)) {
        return error.empty() ? "输出设置路径不可用" : error;
    }
    ctx_.outputs = next;
    return {};
}

void IpcServer::apply_openvr_outputs(const config::OutputOptions& next, std::string& note) {
    note.clear();
    if (ctx_.openvr_out != nullptr) {
        OpenVrSinkConfig cfg = ctx_.openvr_out->config();
        cfg.enabled          = next.openvr_enabled;
        cfg.rate_hz          = next.openvr_rate_hz;
        if (cfg.exe_dir.empty() && !ctx_.exe_dir.empty()) {
            cfg.exe_dir = ctx_.exe_dir;
        }
        ctx_.openvr_out->set_config(cfg);
    }
    if (next.openvr_enabled && !ctx_.exe_dir.empty()) {
        const auto driver_dir = steamvr::eye_driver_dir(ctx_.exe_dir);
        if (!steamvr::eye_driver_registered(driver_dir) && !steamvr::find_runtime_dir().empty()) {
            std::string reg_error;
            if (steamvr::register_eye_driver(driver_dir, reg_error)) {
                note = "已注册 SteamVR 眼追驱动（首次开启需重启 SteamVR）";
                if (ctx_.openvr_out != nullptr) {
                    ctx_.openvr_out->trigger_probe();
                }
            } else if (!reg_error.empty()) {
                FGB_WARN(kTag, "自动注册 SteamVR 眼追驱动失败：%s", reg_error.c_str());
                note = "SteamVR 驱动注册失败：" + reg_error;
            }
        }
    }
    sync_auto_hmd_geometry();
}

void IpcServer::sync_auto_hmd_geometry() {
    if (ctx_.engine == nullptr) {
        return;
    }
    const bool needed = ctx_.outputs.vrss_enabled || ctx_.outputs.openvr_enabled ||
                        ctx_.outputs.eye_angles == "gaze" || ctx_.eye_angles == "gaze";
    ctx_.engine->set_auto_hmd_geometry(needed);
}

void IpcServer::handle_text(std::intptr_t conn, std::string_view text) {
    std::string type;
    bool ok                 = false;
    std::string error;
    bool modules_touched    = false;
    bool modules_auto_select = true;
    bool modules_dirty_only = false;
    bool library_touched    = false;
    bool calibration_changed = false;
    // 存档清单或"选中的是哪一份"变了：重推 calibration_profiles，
    // 多个页面/探针同时连着时下拉要一起跟过去（见 remember_cal_archive）
    bool calib_archives_touched = false;
    bool steamvr_touched     = false;
    bool outputs_touched     = false;
    bool catalog_touched     = false;
    bool vrss_touched        = false;
    bool gaze_calib_touched  = false;
    bool profiles_touched    = false;
    std::string modules_message;
    std::string ack_message;
    bool engine_restarting = false;
    bool update_installing = false;

    const bool has_type = json::field_string(text, "type", type);
    FGB_DEBUG(kTag, "命令：%.*s", static_cast<int>(text.size()), text.data());
    if (has_type && type == "set_filter") {
        if (ctx_.filter == nullptr) {
            error = "filter not available";
        } else {
            bool enabled = ctx_.filter->enabled();
            double min_cutoff = ctx_.filter->min_cutoff();
            double beta       = ctx_.filter->beta();
            json::field_bool(text, "enabled", enabled);
            json::field_number(text, "min_cutoff", min_cutoff);
            json::field_number(text, "beta", beta);
            min_cutoff = std::clamp(min_cutoff, 0.01, 20.0);
            beta       = std::clamp(beta, 0.0, 5.0);
            ctx_.filter->set_enabled(enabled);
            ctx_.filter->set_live_params(static_cast<float>(min_cutoff), static_cast<float>(beta));
            // 页面上没有"保存"按钮（写的是"立即生效"）：改完必须落盘，
            // 否则重启就回到默认值，用户白调一遍。
            ctx_.settings.filter_enabled     = enabled;
            ctx_.settings.filter_min_cutoff  = static_cast<float>(min_cutoff);
            ctx_.settings.filter_beta        = static_cast<float>(beta);
            ok = true;
            const std::string save_error = persist_settings();
            if (save_error.empty()) {
                ack_message = "滤波设置已保存";
            } else {
                // 内存里已经生效了，别让用户以为滑杆没起作用
                ok    = false;
                error = "滤波已生效，但保存失败：" + save_error;
            }
        }
    } else if (has_type && type == "set_outputs") {
        config::OutputOptions next = ctx_.outputs;
        if (parse_output_patch(text, next, error)) {
            if (ctx_.outputs_path.empty()) {
                error = "输出设置路径不可用";
            } else if (!config::save_outputs(ctx_.outputs_path, next, error)) {
                // save_outputs 已经写好 error
            } else {
                ctx_.outputs    = next;
                ok              = true;
                outputs_touched = true;
                // OSC 发送开关与输出区域可以热生效；端口/目标类改动仍需重启引擎
                if (ctx_.sink != nullptr) {
                    ctx_.sink->set_enabled(next.vrchat_enabled);
                }
                OutputScope next_scope = OutputScope::all;
                if (parse_output_scope(next.output_scope, next_scope)) {
                    const std::string next_scope_str = to_string(next_scope);
                    if (ctx_.output_scope != next_scope_str || next_scope != catalog_output_scope_) {
                        catalog_touched = true;
                    }
                    ctx_.output_scope = next_scope_str;
                    if (ctx_.sink != nullptr) {
                        ctx_.sink->set_output_scope(next_scope);
                    }
                }
                std::string ovr_note;
                apply_openvr_outputs(next, ovr_note);
                ack_message = "输出设置已保存，重启引擎后生效";
                if (!ovr_note.empty()) {
                    ack_message += "；" + ovr_note;
                }
            }
        }
    } else if (has_type && (type == "save_output_profile" ||
                            type == "apply_output_profile" ||
                            type == "delete_output_profile")) {
        std::string name;
        if (!json::field_string(text, "name", name) || name.empty()) {
            error = "缺少预设名称";
        } else if (ctx_.outputs_profiles_dir.empty()) {
            error = "预设目录不可用";
        } else if (type == "save_output_profile") {
            config::OutputOptions next = ctx_.outputs;
            if (parse_output_patch(text, next, error) &&
                config::save_output_profile(ctx_.outputs_profiles_dir, name, next, error)) {
                ok              = true;
                profiles_touched = true;
                ack_message     = "预设已保存";
            }
        } else if (type == "apply_output_profile") {
            std::vector<config::OutputProfile> profiles;
            if (!config::list_output_profiles(ctx_.outputs_profiles_dir, profiles, error)) {
                // list_output_profiles 已经写好 error
            } else {
                bool found = false;
                config::OutputOptions loaded;
                std::string display_name;
                for (const config::OutputProfile& profile : profiles) {
                    if (profile.name != name) {
                        continue;
                    }
                    found = config::load_output_profile(profile.path, loaded, display_name, error);
                    break;
                }
                if (!found) {
                    error = "预设不存在";
                } else if (ctx_.outputs_path.empty()) {
                    error = "输出设置路径不可用";
                } else if (!config::save_outputs(ctx_.outputs_path, loaded, error)) {
                    // save_outputs 已经写好 error
                } else {
                    ctx_.outputs     = loaded;
                    ok               = true;
                    outputs_touched  = true;
                    profiles_touched = true;
                    if (ctx_.sink != nullptr) {
                        ctx_.sink->set_enabled(loaded.vrchat_enabled);
                    }
                    OutputScope loaded_scope = OutputScope::all;
                    if (parse_output_scope(loaded.output_scope, loaded_scope)) {
                        const std::string loaded_scope_str = to_string(loaded_scope);
                        if (ctx_.output_scope != loaded_scope_str ||
                            loaded_scope != catalog_output_scope_) {
                            catalog_touched = true;
                        }
                        ctx_.output_scope = loaded_scope_str;
                        if (ctx_.sink != nullptr) {
                            ctx_.sink->set_output_scope(loaded_scope);
                        }
                    }
                    std::string ovr_note;
                    apply_openvr_outputs(loaded, ovr_note);
                    ack_message = "预设「" + name + "」已应用，重启引擎后生效";
                    if (!ovr_note.empty()) {
                        ack_message += "；" + ovr_note;
                    }
                }
            }
        } else if (config::delete_output_profile(ctx_.outputs_profiles_dir, name, error)) {
            ok               = true;
            profiles_touched = true;
            ack_message      = "预设「" + name + "」已删除";
        }
    } else if (has_type && type == "set_preview") {
        bool enabled = false;
        json::field_bool(text, "enabled", enabled);
        if (ctx_.preview == nullptr) {
            error = "preview not available";
        } else {
            preview_wanted_ = enabled;
            ctx_.preview->set_enabled(enabled);
            if (enabled) {
                // 立刻回一帧：页面切过来时滑杆和数值不该先空白 33 ms
                last_preview_ = std::chrono::steady_clock::time_point{};
            }
            ok = true;
        }
    } else if (has_type && type == "set_calibration_shape") {
        std::string name;
        json::field_string(text, "name", name);
        Shape shape{};
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (!shape_from_name(name, shape)) {
            error = "unknown shape: " + name;
        } else {
            params::CalibrationProfile profile = ctx_.calib->profile();
            params::ShapeRange& range          = profile.shapes[index_of(shape)];
            double value                       = 0.0;
            const bool lo_given                = json::field_number(text, "lo", value);
            if (lo_given) {
                range.lo = clamp01(static_cast<float>(value));
            }
            const bool hi_given = json::field_number(text, "hi", value);
            if (hi_given) {
                range.hi = clamp01(static_cast<float>(value));
            }

            // 双滑块上两端不允许交叉：越界时把被拖的那一端顶回去，而不是交换。
            // 交换会让两个拇指在手指底下瞬间对调，用户完全没法继续控制，所以这里
            // 改成"碰壁"——拖到贴住就停住，松手后还能往回拖。
            if (range.hi - range.lo < params::kMinSpan) {
                if (lo_given && !hi_given) {
                    range.lo = range.hi - params::kMinSpan;
                    if (range.lo < 0.0f) {
                        range.lo = 0.0f;
                        range.hi = params::kMinSpan;
                    }
                } else if (hi_given && !lo_given) {
                    range.hi = range.lo + params::kMinSpan;
                    if (range.hi > 1.0f) {
                        range.hi = 1.0f;
                        range.lo = 1.0f - params::kMinSpan;
                    }
                } else if (range.lo > range.hi) {
                    std::swap(range.lo, range.hi); // 两端一起给且倒挂：兜底，不丢用户的意图
                }
            }

            std::string curve_text;
            if (json::field_string(text, "curve", curve_text)) {
                range.curve = params::curve_from_text(curve_text);
            }
            if (json::field_number(text, "curve_param", value)) {
                range.curve_param = static_cast<float>(std::clamp(value, 0.0, 1.0));
            }

            bool active = range.active;
            if (json::field_bool(text, "active", active)) {
                range.active = active;
                // 刚启用的形状如果区间是"没调过"的状态（跨度近 0），给一个能用的默认：
                // 否则用户勾了启用、拖滑杆，输出却一点没变
                if (active && range.hi - range.lo < params::kMinSpan) {
                    range.lo = 0.0f;
                    range.hi = 1.0f;
                }
            }
            ctx_.calib->set_profile(profile); // 实时生效：预览与实际输出同时变
            calibration_changed = true;
            ok                  = true;
        }
    } else if (has_type && type == "set_calibration_curve") {
        // 自定义曲线：槽号 + 一串归一化控制点。点用字符串传，是因为 base/json 只做
        // "一层对象里取标量"，为 8×2 的数组单开一个嵌套解析器不值当。
        double slot = 0.0;
        std::string points;
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (!json::field_number(text, "slot", slot) || slot < 0 ||
                   slot >= static_cast<double>(params::kMaxCustomCurves)) {
            error = "曲线槽号超出范围";
        } else if (!json::field_string(text, "points", points)) {
            error = "缺少控制点";
        } else {
            params::CalibrationProfile profile = ctx_.calib->profile();
            params::CurveShape curve;
            std::size_t begin = 0;
            while (begin < points.size() && curve.count < params::kMaxCurvePoints) {
                const std::size_t end    = points.find(' ', begin);
                const std::string token  = points.substr(begin, end == std::string::npos
                                                                     ? std::string::npos
                                                                     : end - begin);
                const std::size_t comma  = token.find(',');
                if (comma != std::string::npos) {
                    curve.points[curve.count].x =
                        static_cast<float>(std::atof(token.substr(0, comma).c_str()));
                    curve.points[curve.count].y =
                        static_cast<float>(std::atof(token.substr(comma + 1).c_str()));
                    ++curve.count;
                }
                if (end == std::string::npos) {
                    break;
                }
                begin = end + 1;
            }
            params::sanitize_curve(curve);
            profile.custom_curves[static_cast<std::size_t>(slot)] = curve;
            ctx_.calib->set_profile(profile);
            calibration_changed = true;
            ok                  = true;
        }
    } else if (has_type && type == "set_calibration_eye") {
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else {
            params::CalibrationProfile profile = ctx_.calib->profile();
            double value                       = 0.0;
            if (json::field_number(text, "gain_x", value)) {
                profile.eye_gain_x = static_cast<float>(std::clamp(value, 0.1, 3.0));
            }
            if (json::field_number(text, "gain_y", value)) {
                profile.eye_gain_y = static_cast<float>(std::clamp(value, 0.1, 3.0));
            }
            if (json::field_number(text, "center_x", value)) {
                profile.eye_center_x = static_cast<float>(std::clamp(value, -30.0, 30.0));
            }
            if (json::field_number(text, "center_y", value)) {
                profile.eye_center_y = static_cast<float>(std::clamp(value, -30.0, 30.0));
            }
            if (json::field_number(text, "eyelid_gain", value)) {
                profile.eyelid_gain = static_cast<float>(std::clamp(value, 0.2, 4.0));
            }
            if (json::field_number(text, "eyelid_lo", value)) {
                profile.eyelid_lo = static_cast<float>(std::clamp(value, 0.0, 0.5));
            }
            if (json::field_number(text, "eyelid_sep", value)) {
                profile.eyelid_sep = static_cast<float>(std::clamp(value, 1.0, 8.0));
            }
            bool active = profile.has_eye;
            if (json::field_bool(text, "active", active)) {
                profile.has_eye = active;
            }
            ctx_.calib->set_profile(profile);
            calibration_changed = true;
            ok                  = true;
        }
    } else if (has_type && type == "set_calibration_linkages") {
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else {
            params::CalibrationProfile profile = ctx_.calib->profile();
            for (const params::LinkageSpec& spec : params::linkage_specs()) {
                bool enabled = profile.*(spec.member);
                if (json::field_bool(text, spec.key, enabled)) {
                    profile.*(spec.member) = enabled;
                }
            }
            ctx_.calib->set_profile(profile);
            calibration_changed = true;
            ok                  = true;
        }
    } else if (has_type && type == "capture_calibration") {
        std::string name;
        std::string which = "lo";
        json::field_string(text, "shape", name);
        json::field_string(text, "which", which);
        params::PreviewFrame raw;
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (ctx_.preview == nullptr || !ctx_.preview->latest(raw) || !raw.valid) {
            error = "没有实时数据：请先打开校准页（预览取样只在校准页打开时开启）";
        } else {
            params::CalibrationProfile profile = ctx_.calib->profile();
            bool apply                         = false;
            if (name.empty()) {
                // 空 shape = 取当前视线角度作为中心：用户平视前方时点一下
                if (!raw.eyes_valid) {
                    error = "输入源没有眼追数据";
                } else {
                    profile.eye_center_x = std::clamp(raw.gaze_x_deg, -30.0f, 30.0f);
                    profile.eye_center_y = std::clamp(raw.gaze_y_deg, -30.0f, 30.0f);
                    profile.has_eye      = true;
                    apply                = true;
                    ack_message          = "已把当前视线角度设为中心";
                }
            } else {
                Shape shape{};
                if (!shape_from_name(name, shape)) {
                    error = "unknown shape: " + name;
                } else {
                    params::ShapeRange& range = profile.shapes[index_of(shape)];
                    const float current       = clamp01(raw.shapes[index_of(shape)]);
                    if (which == "hi") {
                        range.hi = current;
                    } else {
                        range.lo = current;
                    }
                    if (range.lo > range.hi) {
                        std::swap(range.lo, range.hi);
                    }
                    apply = true;
                    // 两端几乎一样时不启用，但必须告诉用户为什么——否则就是
                    // "点了取当前，什么都没发生"的黑箱
                    if (range.hi - range.lo >= params::kMinSpan) {
                        range.active = true;
                        ack_message  = "已取当前值为 " + which;
                    } else {
                        range.active = false;
                        error        = "当前值与该形状的另一端几乎相同，跨度太小，未启用";
                    }
                }
            }
            if (apply) {
                ctx_.calib->set_profile(profile);
                calibration_changed = true;
                // 跨度太小不算成功：页面要弹提示，而不是静静地把启用勾去掉
                ok = error.empty();
            }
        }
    } else if (has_type && type == "save_calibration") {
        std::string archive_name;
        const bool has_archive =
            json::field_string(text, "profile", archive_name) && !archive_name.empty();
        std::string save_error;
        // 手动保存轮转 .bak：那是"上一次保存前的样子"，用户拖错之后靠它回退
        if (save_calibration_now(archive_name, /*rotate_backup=*/true, save_error)) {
            calibration_changed = true;
            ok                  = true;
            const std::string target =
                has_archive ? archive_name : path_to_utf8(calib_default_slot());
            ack_message = (has_archive ? "校准已保存到存档：" : "校准已保存：") + target;
            if (has_archive) {
                calib_archives_touched = true;
                // 保存目标就是这份存档：一并记住，重启后下拉停在同一项
                remember_cal_archive(archive_name);
            }
            FGB_INFO(kTag, "校准档案已保存：%s（%zu 个形状）", target.c_str(),
                     ctx_.calib->profile().active_shape_count());
        } else {
            error = save_error;
        }
    } else if (has_type && type == "autosave_calibration") {
        // 页面在"离开校准页 / 切换存档 / 关窗"时静默落盘（ADR-0055）：没有改动就不写，
        // 免得每次切页都刷新文件时间、把 .bak 一起搅乱
        std::string archive_name;
        json::field_string(text, "profile", archive_name);
        if (ctx_.calib == nullptr) {
            ok = true;
        } else if (ctx_.calib->profile() == saved_profile_) {
            ok = true;
        } else {
            std::string save_error;
            if (save_calibration_now(archive_name, /*rotate_backup=*/false, save_error)) {
                calibration_changed = true;
                ok                  = true;
                ack_message         = "已自动保存校准";
                if (!archive_name.empty()) {
                    calib_archives_touched = true;
                }
            } else {
                error = save_error;
            }
        }
    } else if (has_type && type == "create_calibration_profile") {
        std::string name;
        std::string source = "current";
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (!json::field_string(text, "name", name) || name.empty()) {
            error = "缺少存档名称";
        } else if (ctx_.calib_archives_dir.empty()) {
            error = "存档目录不可用";
        } else if (ctx_.calib_path.empty()) {
            error = "no calibration path";
        } else if (json::field_string(text, "source", source) && source != "default" &&
                   source != "current") {
            error = "未知的存档来源";
        } else {
            // 新建不覆盖同名存档：要改内容请选中它再保存，这样不会一键抹掉旧存档
            std::vector<params::CalibrationArchive> archives;
            std::string list_error;
            bool exists = false;
            if (!params::list_calibration_archives(ctx_.calib_archives_dir, archives, list_error)) {
                error = list_error;
            } else {
                for (const params::CalibrationArchive& archive : archives) {
                    exists = exists || archive.name == name;
                }
            }
            if (error.empty() && exists) {
                error = "存档「" + name + "」已存在";
            }
            if (error.empty()) {
                // default = 与「恢复默认」同一份透传档案；current = 把当前调好的这套复制一份
                const params::CalibrationProfile profile =
                    source == "default" ? params::CalibrationProfile{} : ctx_.calib->profile();
                std::string save_error;
                if (!params::save_calibration_archive(ctx_.calib_archives_dir, name, profile,
                                                      save_error)) {
                    error = save_error;
                } else if (!params::save_profile_atomic(ctx_.calib_path, profile, save_error)) {
                    // 启动档案写不进去就把刚建的存档删掉，不留"建了但没生效"的半成品
                    std::string rollback_error;
                    params::delete_calibration_archive(ctx_.calib_archives_dir, name,
                                                       rollback_error);
                    error = save_error;
                } else {
                    // 这里只写启动镜像，不动默认存档槽（ADR-0054）：源就是"全透传"或
                    // "当前这套"，都不属于默认存档，默认存档的调校必须原样留着
                    ctx_.calib->set_profile(profile);
                    saved_profile_         = profile;
                    calib_loaded_          = true;
                    calibration_changed    = true;
                    calib_archives_touched = true;
                    ok                     = true;
                    ack_message            = "已新建存档「" + name + "」";
                    // 新建即选中：内容和保存目标都是这一份，下拉与 settings.ini 一起跟过去
                    remember_cal_archive(name);
                    FGB_INFO(kTag, "校准存档已新建：%s（source=%s，%zu 个形状）", name.c_str(),
                             source.c_str(), profile.active_shape_count());
                }
            }
        }
    } else if (has_type && (type == "save_calibration_profile" ||
                            type == "apply_calibration_profile" ||
                            type == "delete_calibration_profile")) {
        std::string name;
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (!json::field_string(text, "name", name) || name.empty()) {
            error = "缺少存档名称";
        } else if (ctx_.calib_archives_dir.empty()) {
            error = "存档目录不可用";
        } else if (type == "save_calibration_profile") {
            // 存的是"现在内存里这一套"：用户可以把调好的效果另存一份，不影响当前档案
            const params::CalibrationProfile profile = ctx_.calib->profile();
            if (params::save_calibration_archive(ctx_.calib_archives_dir, name, profile, error)) {
                ok                      = true;
                calib_archives_touched  = true;
                ack_message             = "存档已保存：" + name;
                FGB_INFO(kTag, "校准存档已保存：%s（%zu 个形状）", name.c_str(),
                         profile.active_shape_count());
            }
        } else if (type == "apply_calibration_profile") {
            std::vector<params::CalibrationArchive> archives;
            if (!params::list_calibration_archives(ctx_.calib_archives_dir, archives, error)) {
                // list 已经写好 error
            } else {
                bool found = false;
                bool loaded_ok = false;
                params::CalibrationProfile loaded;
                std::string display_name;
                std::string load_error;
                for (const params::CalibrationArchive& archive : archives) {
                    if (archive.name != name) {
                        continue;
                    }
                    found = true;
                    loaded_ok =
                        params::load_calibration_archive(archive.path, loaded, display_name, load_error);
                    break;
                }
                std::string save_error;
                if (!found) {
                    error = "存档不存在";
                } else if (!loaded_ok) {
                    error = load_error;
                } else if (ctx_.calib_path.empty()) {
                    error = "no calibration path";
                } else if (!params::save_profile_atomic(ctx_.calib_path, loaded, save_error)) {
                    // 先写盘再热加载：写不进去就保持现状，不留下"界面换了、重启又回去了"
                    // 写的是启动镜像，默认存档槽（calib_default_slot）不动——那份存档的
                    // 调校跟这里的命名存档不是一套东西（ADR-0054）
                    error = save_error;
                } else {
                    ctx_.calib->set_profile(loaded);
                    saved_profile_         = loaded;
                    calib_loaded_          = true;
                    calibration_changed    = true;
                    ok                     = true;
                    ack_message            = "已应用存档「" + name + "」";
                    // 记住这份存档：重启后下拉要停在这里，否则用户会以为选择没保存
                    remember_cal_archive(name);
                    calib_archives_touched = true;
                    FGB_INFO(kTag, "校准存档已应用：%s → %s", name.c_str(),
                             path_to_utf8(ctx_.calib_path).c_str());
                }
            }
        } else if (type == "delete_calibration_profile") {
            // 删掉的正是"正在编辑的那一份"时，界面会把它从选中项上摘掉、退回「默认存档」。
            // 只删文件不清内存，就成了"显示默认存档、跑的是已删除存档的参数"——而且这时
            // 按「保存」会把那份已删存档的内容写进默认存档槽，把真正的默认存档覆盖掉。
            // 所以这里等价于一次"切回默认存档"：读槽位、写镜像、热加载（ADR-0054）。
            const bool was_edited = ctx_.settings.calibration_archive == name;
            std::string delete_error;
            if (!params::delete_calibration_archive(ctx_.calib_archives_dir, name, delete_error)) {
                error = delete_error;
            } else {
                ok                     = true;
                calib_archives_touched = true;
                if (!was_edited) {
                    ack_message = "存档「" + name + "」已删除";
                } else {
                    // 删掉的那份已经不存在了：选中项必须回到默认存档，不能停在不存在的名字上
                    remember_cal_archive({});
                    std::string slot_error;
                    if (apply_calib_default_slot(slot_error)) {
                        calibration_changed = true;
                        ack_message = "存档「" + name + "」已删除，已切回默认存档";
                    } else {
                        // 存档确实删掉了：切不回默认存档是另一件事，不能把删除报成失败
                        ack_message = "存档「" + name + "」已删除（默认存档读取失败：" + slot_error +
                                      "）";
                    }
                }
            }
        }
    } else if (has_type && type == "reload_calibration") {
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (ctx_.calib_path.empty()) {
            error = "no calibration path";
        } else if (apply_calib_default_slot(error)) {
            // 这个命令只服务下拉里的「默认存档」（选中命名存档时界面走 apply_calibration_profile）
            calibration_changed = true;
            ok                  = true;
            ack_message         = "已重新加载校准档案";
            // 下拉选的是「默认存档」：记住它，下次启动不要再弹回某份命名存档
            remember_cal_archive({});
            calib_archives_touched = true;
        }
    } else if (has_type && type == "reset_calibration") {
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else {
            // 只改内存，不删文件：用户点错了还能「重新加载」拿回来
            ctx_.calib->set_profile(params::CalibrationProfile{});
            calibration_changed = true;
            ok                  = true;
            ack_message         = "已恢复默认（全部形状透传）";
        }
    } else if (has_type && (type == "export_calibration" || type == "import_calibration")) {
        const bool is_export = type == "export_calibration";
        std::string path_text;
        std::string profile_name;
        json::field_string(text, "path", path_text);
        json::field_string(text, "profile", profile_name);
        if (ctx_.calib == nullptr) {
            error = "calibration not available";
        } else if (calib_dialog_ != nullptr && calib_dialog_->running.load()) {
            // 对话框已经开着：再弹一个只会让用户分不清哪个属于谁
            error = "文件选择窗口已打开，请先完成或取消";
        } else if (!path_text.empty()) {
            // 探针/脚本：显式给路径就同步完成，不弹对话框（同 export_diagnostics）
            std::string file_error;
            const std::filesystem::path path = config::path_from_utf8(path_text);
            const bool done = is_export ? export_calibration_file(path, profile_name, file_error)
                                        : import_calibration_file(path, profile_name, file_error);
            if (done) {
                ok                     = true;
                calibration_changed    = !is_export;
                calib_archives_touched = !is_export && !profile_name.empty();
                ack_message            = (is_export ? "已导出校准：" : "已导入校准：") + path_text;
            } else {
                error = file_error;
            }
        } else if (ctx_.calib_path.empty() && !is_export) {
            // 导入必须落到启动档案上，没有可写的档案就别说"选个文件"
            error = "no calibration path";
        } else {
            start_calibration_dialog(is_export,
                                     is_export ? calibration_export_name(profile_name) : "",
                                     profile_name);
            ok          = true;
            ack_message = is_export ? "请选择导出位置…" : "请选择要导入的校准档案…";
        }
    } else if (has_type && type == "refresh_steamvr") {
        if (steamvr_ == nullptr) {
            error = "steamvr not available";
        } else {
            steamvr_->request(steamvr::Service::Op::Refresh);
            steamvr_touched = true;
            ack_message     = "正在检测 SteamVR…";
            ok              = true;
        }
    } else if (has_type && type == "set_steamvr_autolaunch") {
        bool enabled = false;
        if (steamvr_ == nullptr) {
            error = "steamvr not available";
        } else if (!json::field_bool(text, "enabled", enabled)) {
            error = "missing enabled";
        } else {
            // 只有"从关打到开"才算一次开启：这时候把配套的自动退出一起打开。
            // 用户之后可以单独把它关掉；下次再从关打到开时会重新同步（ADR-0047）。
            const bool was_autolaunch = steamvr_->snapshot().autolaunch;
            steamvr_->request(enabled ? steamvr::Service::Op::Enable
                                      : steamvr::Service::Op::Disable);
            steamvr_touched = true;
            ack_message     = enabled ? "正在注册 SteamVR 启动项…" : "正在关闭 SteamVR 启动项…";
            ok              = true;
            if (enabled && !was_autolaunch) {
                const std::string save_error = set_exit_with_steamvr(true);
                ack_message += save_error.empty()
                                   ? "；已同步打开「SteamVR 退出后自动退出」"
                                   : "；同步自动退出失败：" + save_error;
            }
        }
    } else if (has_type && type == "set_steamvr_exit_with_steamvr") {
        bool enabled = false;
        if (!json::field_bool(text, "enabled", enabled)) {
            error = "missing enabled";
        } else {
            const std::string save_error = set_exit_with_steamvr(enabled);
            if (!save_error.empty()) {
                error = "自动退出开关保存失败：" + save_error;
            } else {
                ok              = true;
                // 走 steamvr 消息回推：这个开关和「随 SteamVR 启动」在同一张卡片上，
                // 两条消息分开推会让页面出现两个真值来源。
                steamvr_touched = true;
                ack_message     = enabled ? "已开启：SteamVR 退出后 FGB 一起退出"
                                          : "已关闭：SteamVR 退出后 FGB 继续运行";
            }
        }
    } else if (has_type && type == "remove_steamvr_manifest") {
        if (steamvr_ == nullptr) {
            error = "steamvr not available";
        } else {
            steamvr_->request(steamvr::Service::Op::Remove);
            steamvr_touched = true;
            ack_message     = "正在移除 SteamVR 注册…";
            ok              = true;
        }
    } else if (has_type && type == "openvr_register_driver") {
        if (ctx_.exe_dir.empty()) {
            error = "程序目录不可用";
        } else {
            const auto driver_dir = steamvr::eye_driver_dir(ctx_.exe_dir);
            if (steamvr::register_eye_driver(driver_dir, error)) {
                ok              = true;
                outputs_touched = true;
                ack_message     = "已注册 SteamVR 眼追驱动（重启 SteamVR 后加载）";
                if (ctx_.openvr_out != nullptr) {
                    ctx_.openvr_out->trigger_probe();
                }
            }
        }
    } else if (has_type && type == "openvr_unregister_driver") {
        if (ctx_.exe_dir.empty()) {
            error = "程序目录不可用";
        } else {
            const auto driver_dir = steamvr::eye_driver_dir(ctx_.exe_dir);
            if (steamvr::unregister_eye_driver(driver_dir, error)) {
                ok              = true;
                outputs_touched = true;
                ack_message     = "已移除 SteamVR 眼追驱动（重启 SteamVR 后生效）";
                if (ctx_.openvr_out != nullptr) {
                    ctx_.openvr_out->trigger_probe();
                }
            }
        }
    } else if (has_type && type == "reload_avatar") {
        if (ctx_.sink == nullptr) {
            error = "sink not available";
        } else {
            ctx_.sink->reload_avatar();
            catalog_dirty_ = true;
            refresh_catalog();
            server_.broadcast(catalog_json_);
            ok = true;
        }
    } else if (has_type && type == "scan_modules") {
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else {
            ctx_.modules->rescan();
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_message       = "模块列表已刷新";
            ack_message = "扫描完成：" + std::to_string(ctx_.modules->modules().size()) +
                          " 个已安装，" + std::to_string(ctx_.modules->importable().size()) +
                          " 个可导入";
            ok = true;
        }
    } else if (has_type && type == "set_module") {
        std::string id;
        json::field_string(text, "id", id); // 空串 = 不加载任何模块
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (ctx_.modules->set_active(id)) {
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_auto_select   = false;
            modules_message       = "启动模块已更新（重启引擎后生效）";
            ok                    = true;
        } else {
            error = "unknown module";
        }
    } else if (has_type && type == "set_module_enabled") {
        std::string id;
        bool enabled = true;
        json::field_string(text, "id", id);
        json::field_bool(text, "enabled", enabled);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (ctx_.modules->set_enabled(id, enabled)) {
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_auto_select   = false;
            modules_message       = enabled ? "模块已启用" : "模块已停用";
            ok                    = true;
        } else {
            error = "unknown module";
        }
    } else if (has_type && type == "add_instance") {
        std::string id;
        std::string name;
        bool host_process = false;
        json::field_string(text, "id", id);
        json::field_string(text, "name", name);
        const bool host_given = json::field_bool(text, "host_process", host_process);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (id.empty() || name.empty()) {
            error = "missing module id or instance name";
        } else if (const vrcft::ModuleInstance* existing = ctx_.modules->find_instance(id)) {
            // 一个模块只允许一个实例：两个实例会抢同一份共享内存/端口，只会互相拖坏
            error = "「" + existing->name + "」已经是这个模块的实例：同一个模块只能添加一次";
        } else {
            if (!host_given) {
                // 没显式指定时看模块类型：原生模块默认独立进程（崩溃不带走引擎，
                // 也才能在不重启引擎的情况下换 DLL）；VRCFT 模块本来就跑在
                // ModuleProcess.exe 里，这个开关对它没有意义。
                const vrcft::ModuleInfo* module = ctx_.modules->find(id);
                host_process =
                    module != nullptr && module->kind == vrcft::ModuleKind::native;
            }
            if (ctx_.modules->add_instance(name, id, host_process)) {
                modules_touched = true;
                modules_message = "启动实例已添加（重启引擎后生效）";
                ack_message     = "实例 " + name + " 已添加";
                ok              = true;
            } else {
                error = "无法添加实例（名字重复或模块不可用）";
            }
        }
    } else if (has_type && type == "remove_instance") {
        std::string name;
        json::field_string(text, "name", name);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (ctx_.modules->remove_instance(name)) {
            modules_touched = true;
            modules_message = "启动实例已移除（重启引擎后生效）";
            ack_message     = "实例 " + name + " 已移除";
            ok              = true;
        } else {
            error = "unknown instance";
        }
    } else if (has_type && type == "set_instance_host") {
        std::string name;
        bool host_process = false;
        json::field_string(text, "name", name);
        json::field_bool(text, "host_process", host_process);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (ctx_.modules->set_instance_host(name, host_process)) {
            modules_touched = true;
            modules_message = host_process ? "实例已改为独立进程（重启引擎后生效）"
                                           : "实例已改为进程内加载（重启引擎后生效）";
            ack_message     = "实例 " + name + " 的加载方式已更新";
            ok              = true;
        } else {
            error = "unknown instance";
        }
    } else if (has_type && type == "restart_instance") {
        std::string name;
        json::field_string(text, "name", name);
        if (ctx_.engine == nullptr) {
            error = "engine not available";
        } else if (name.empty()) {
            error = "missing instance name";
        } else {
            const RunningModule* target = nullptr;
            const std::string suffix = ":" + name;
            for (const RunningModule& module : ctx_.running_modules) {
                if (module.display_name == name ||
                    (module.display_name.size() >= suffix.size() &&
                     module.display_name.compare(module.display_name.size() - suffix.size(),
                                                 suffix.size(), suffix) == 0)) {
                    target = &module;
                    break;
                }
            }
            std::string restart_error;
            if (target == nullptr) {
                error = instance_missing_error(ctx_.modules, name);
            } else if (ctx_.engine->restart_source(target->display_name, restart_error)) {
                modules_touched = true;
                modules_message = "实例已重启";
                ack_message     = target->display_name + " 已重启";
                ok              = true;
            } else {
                error = restart_error;
            }
        }
    } else if (has_type && (type == "stop_instance" || type == "start_instance")) {
        std::string name;
        json::field_string(text, "name", name);
        if (ctx_.engine == nullptr) {
            error = "engine not available";
        } else if (name.empty()) {
            error = "missing instance name";
        } else {
            const RunningModule* target = nullptr;
            const std::string suffix = ":" + name;
            for (const RunningModule& module : ctx_.running_modules) {
                if (module.display_name == name ||
                    (module.display_name.size() >= suffix.size() &&
                     module.display_name.compare(module.display_name.size() - suffix.size(),
                                                 suffix.size(), suffix) == 0)) {
                    target = &module;
                    break;
                }
            }
            std::string op_error;
            const bool start = type == "start_instance";
            const bool changed =
                target != nullptr &&
                (start ? ctx_.engine->start_source(target->display_name, op_error)
                       : ctx_.engine->stop_source(target->display_name, op_error));
            if (target == nullptr) {
                error = instance_missing_error(ctx_.modules, name);
            } else if (changed) {
                modules_touched = true;
                modules_message = start ? "实例已启动" : "实例已停止";
                ack_message     = target->display_name + (start ? " 已启动" : " 已停止");
                ok              = true;
            } else {
                error = op_error;
            }
        }
    } else if (has_type && type == "set_module_roles") {
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else {
            vrcft::ModuleRoles roles;
            json::field_string(text, "expression", roles.expression);
            json::field_string(text, "upper_expression", roles.upper_expression);
            json::field_string(text, "eyes", roles.eyes);
            json::field_string(text, "gaze", roles.gaze);
            json::field_string(text, "head", roles.head);
            ctx_.modules->set_roles(roles);

            if (ctx_.engine != nullptr) {
                const auto lower = [](std::string value) {
                    std::transform(value.begin(), value.end(), value.begin(),
                                   [](unsigned char c) {
                                       return static_cast<char>(std::tolower(c));
                                   });
                    return value;
                };
                const vrcft::ModuleRoles saved = ctx_.modules->roles();
                const auto resolve = [&](const std::string& value) -> std::string {
                    if (value.empty()) {
                        return {};
                    }
                    const std::string needle = lower(value);
                    for (const RunningModule& module : ctx_.running_modules) {
                        if (lower(module.module_id) == needle) {
                            return module.display_name;
                        }
                    }
                    for (const std::string& name : ctx_.source_names) {
                        if (lower(name) == needle) {
                            return name;
                        }
                    }
                    return {};
                };
                MergePolicy policy             = ctx_.engine->merge_policy();
                policy.expression_source       = resolve(saved.expression);
                policy.upper_expression_source = resolve(saved.upper_expression);
                policy.eye_source              = resolve(saved.eyes);
                policy.gaze_source       = resolve(saved.gaze);
                policy.head_source       = resolve(saved.head);
                ctx_.engine->set_merge_policy(policy);
            }

            modules_touched = true;
            modules_message = "角色来源已更新（立即生效）";
            ack_message     = "角色来源已保存";
            ok              = true;
        }
    } else if (has_type && type == "delete_module") {
        std::string id;
        json::field_string(text, "id", id);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (pending_delete_.active) {
            error = "正在删除另一个模块，请稍后再试";
        } else if (const vrcft::ModuleInfo* module = ctx_.modules->find(id); module == nullptr) {
            error = "模块未安装";
        } else {
            const std::string name = module->name.empty() ? id : module->name;

            // DLL 被运行中的实例锁着，删不掉。以前是把"请先停止实例"丢给用户，
            // 现在直接替他停：确认框里已经写明会停实例，用户点确定就是授权。
            const std::vector<std::string> stopped = stop_module_instances(id);
            std::string remove_error;
            if (ctx_.modules->remove_module(id, remove_error)) {
                ctx_.active_module_id = ctx_.modules->active_id();
                modules_touched       = true;
                forget_module_instances(id);
                modules_message = "模块已删除";
                ack_message     = name + " 已删除";
                if (!stopped.empty()) {
                    ack_message += "（已自动停止 " + std::to_string(stopped.size()) + " 个运行中的实例）";
                }
                ok = true;
            } else if (!stopped.empty()) {
                // 停宿主会带走模块自己拉起的子进程（如采集 tap），它们释放文件比宿主晚
                // 几十毫秒。交给 pump() 每 80 ms 非阻塞重试，避免卡住 120 Hz 引擎线程。
                pending_delete_.active        = true;
                pending_delete_.conn          = conn;
                pending_delete_.id            = id;
                pending_delete_.name          = name;
                pending_delete_.stopped       = stopped;
                pending_delete_.attempts_left = 9;
                pending_delete_.next_try      =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
                return;
            } else {
                ctx_.active_module_id = ctx_.modules->active_id();
                modules_touched       = true;
                modules_message       = remove_error;
                error                 = remove_error;
                ack_message           = name + " 删除失败：" + error;
            }
        }
    } else if (has_type && type == "import_module") {
        std::string id;
        json::field_string(text, "id", id);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else {
            std::string import_error;
            const bool imported = ctx_.modules->import_module(id, import_error);
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_message       = imported ? "模块已导入" : import_error;
            ok                    = imported;
            if (!imported) {
                error = import_error;
            }
        }
    } else if (has_type && type == "import_modules") {
        std::string ids_text;
        json::field_string(text, "ids", ids_text);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (ids_text.empty()) {
            error = "missing module ids";
        } else {
            std::vector<std::string> ids;
            std::size_t begin = 0;
            while (begin <= ids_text.size()) {
                const std::size_t comma = ids_text.find(',', begin);
                const std::size_t end = comma == std::string::npos ? ids_text.size() : comma;
                if (end > begin) {
                    ids.push_back(ids_text.substr(begin, end - begin));
                }
                if (comma == std::string::npos) {
                    break;
                }
                begin = comma + 1;
            }
            std::size_t done = 0;
            std::string first_error;
            for (const std::string& id : ids) {
                std::string import_error;
                if (ctx_.modules->import_module(id, import_error)) {
                    ++done;
                } else if (first_error.empty()) {
                    first_error = import_error;
                }
            }
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_message       = "已导入 " + std::to_string(done) + " 个模块";
            ack_message           = modules_message;
            ok                    = done == ids.size();
            if (!ok) {
                error = first_error.empty() ? "部分模块导入失败" : first_error;
            }
        }
    } else if (has_type && type == "import_all") {
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else {
            std::vector<std::string> ids;
            for (const vrcft::ImportCandidate& candidate : ctx_.modules->importable()) {
                ids.push_back(candidate.info.id);
            }
            std::size_t done = 0;
            std::string first_error;
            for (const std::string& id : ids) {
                std::string import_error;
                if (ctx_.modules->import_module(id, import_error)) {
                    ++done;
                } else if (first_error.empty()) {
                    first_error = import_error;
                }
            }
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            modules_message       = "已导入 " + std::to_string(done) + " 个模块";
            ok                    = done == ids.size();
            if (!ok) {
                error = first_error.empty() ? "部分模块导入失败" : first_error;
            }
        }
    } else if (has_type && type == "install_module_archive") {
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (picker_ != nullptr && picker_->running.load()) {
            error = "文件选择器已经打开";
        } else {
            start_picker();
            modules_dirty_only = true;
            ok                 = true;
        }
    } else if (has_type && type == "open_modules_dir") {
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else {
#ifdef _WIN32
            ::ShellExecuteW(nullptr, L"open", ctx_.modules->store_dir().c_str(), nullptr, nullptr,
                            SW_SHOWNORMAL);
#endif
            ok = true;
        }
    } else if (has_type && type == "restart_engine") {
        if (ctx_.restart_engine != nullptr && ctx_.quit != nullptr) {
            ctx_.restart_engine->store(true, std::memory_order_release);
            ctx_.quit->store(true, std::memory_order_release);
            engine_restarting = true;
            ok                = true;
        } else {
            error = "restart not available";
        }
    } else if (has_type && type == "refresh_library") {
        if (library_ == nullptr) {
            error = "library not available";
        } else if (library_->refresh()) {
            library_touched = true;
            ok              = true;
        } else {
            error = "模块库正在刷新或下载，稍后再试";
        }
    } else if (has_type && type == "install_library") {
        std::string id;
        json::field_string(text, "id", id);
        const vrcft::LibrarySnapshot snapshot =
            library_ != nullptr ? library_->snapshot() : vrcft::LibrarySnapshot{};
        const bool downloading = snapshot.status.phase == "downloading" ||
                                 snapshot.status.phase == "installing";
        if (library_ == nullptr) {
            error = "library not available";
        } else if (id.empty()) {
            error = "missing module id";
        } else if (downloading) {
            error = "模块库正在下载，稍后再试";
        } else {
            // 更新要替换的 DLL 正被运行中的实例加载着：先把它们停下，装完再拉起来。
            // 用户点确认时弹窗已经写明这一步，不需要他再去实例行手动点「停止」。
            ModuleJob job;
            job.module_id = id;
            job.update    = ctx_.modules != nullptr && ctx_.modules->find(id) != nullptr;
            for (const vrcft::LibraryEntry& entry : snapshot.entries) {
                if (entry.id == id) {
                    job.name    = entry.name;
                    job.version = entry.version;
                    break;
                }
            }
            job.stopped_instances = stop_module_instances(id);
            if (library_->install(id)) {
                job.active      = true;
                vrcft_job_      = job;
                library_touched = true;
                ok              = true;
                ack_message     = job.stopped_instances.empty()
                                      ? (job.update ? "正在下载更新包…" : "正在下载安装包…")
                                      : "已停止运行中的实例，正在下载" +
                                            std::string(job.update ? "更新包…" : "安装包…");
            } else {
                const vrcft::LibrarySnapshot failed = library_->snapshot();
                error = failed.status.error.empty() ? "模块库正在刷新或下载，稍后再试"
                                                    : failed.status.error;
                // 下载都没开始就把实例恢复了，别让用户白白丢追踪
                const std::string restore = restart_instances(job.stopped_instances, nullptr);
                if (!restore.empty()) {
                    error += "；" + restore;
                }
                ack_message     = "安装未开始：" + error;
                library_touched = true;
            }
        }
    } else if (has_type && type == "refresh_native_library") {
        if (native_library_ == nullptr) {
            error = "native library not available";
        } else if (native_library_->refresh()) {
            library_touched = true;
            ok              = true;
        } else {
            error = "原生模块库正在刷新，稍后再试";
        }
    } else if (has_type && type == "install_native_library") {
        std::string id;
        std::string version;
        json::field_string(text, "id", id);
        json::field_string(text, "version", version);
        const vrcft::NativeLibrarySnapshot snapshot =
            native_library_ != nullptr ? native_library_->snapshot() : vrcft::NativeLibrarySnapshot{};
        const bool downloading = snapshot.status.phase == "downloading" ||
                                 snapshot.status.phase == "installing";
        if (native_library_ == nullptr) {
            error = "native library not available";
        } else if (id.empty()) {
            error = "missing module id";
        } else if (downloading) {
            error = "原生模块库正在下载，稍后再试";
        } else {
            ModuleJob job;
            job.module_id = id;
            job.update    = ctx_.modules != nullptr && ctx_.modules->find(id) != nullptr;
            for (const vrcft::NativeEntry& entry : snapshot.registry.modules) {
                if (entry.id == id) {
                    job.name = entry.name;
                    const vrcft::NativeVersion* selected = vrcft::select_version(entry, version);
                    job.version = selected != nullptr ? selected->version : entry.latest.version;
                    break;
                }
            }
            job.stopped_instances = stop_module_instances(id);
            if (native_library_->install(id, version)) {
                job.active      = true;
                native_job_     = job;
                library_touched = true;
                ok              = true;
                ack_message     = job.stopped_instances.empty()
                                      ? (job.update ? "正在下载更新包…" : "正在下载安装包…")
                                      : "已停止运行中的实例，正在下载" +
                                            std::string(job.update ? "更新包…" : "安装包…");
            } else {
                // install() 把"条目不存在/版本不存在/不兼容/正忙"写进了状态，
                // 界面已经能看到；ack 里也带上同一句，避免点了没反应。
                const vrcft::NativeLibrarySnapshot failed = native_library_->snapshot();
                error = failed.status.error.empty() ? "原生模块库正在下载，稍后再试"
                                                    : failed.status.error;
                const std::string restore = restart_instances(job.stopped_instances, nullptr);
                if (!restore.empty()) {
                    error += "；" + restore;
                }
                ack_message     = "安装未开始：" + error;
                library_touched = true;
            }
        }
    } else if (has_type && type == "export_diagnostics") {
        if (diag_running_.load(std::memory_order_acquire)) {
            error = "诊断包正在导出，请稍候";
        } else {
            std::string output;
            json::field_string(text, "out", output);
            bool reveal = false;
            json::field_bool(text, "reveal", reveal);
            start_diagnostics_export(output.empty() ? std::filesystem::path{}
                                                    : config::path_from_utf8(output),
                                     reveal);
            ok          = true;
            ack_message = "正在导出诊断包…";
        }
    } else if (has_type && type == "check_updates") {
        std::string url;
        json::field_string(text, "url", url);
        if (updater_ == nullptr) {
            error = "更新不可用（没有用户数据目录）";
        } else if (!url.empty() && !update::is_loopback_url(url)) {
            error = "仅允许本机回环测试地址";
        } else if (updater_->busy()) {
            error = "更新检查或下载正在进行";
        } else {
            // 手动检查一律绕过节流；skipped_version 也不拦（用户可能想反悔）。
            // url 留空时由 update::Manager 按 include_beta 决定查正式版还是含预发布版。
            updater_->start_check(url, true);
            ok          = true;
            ack_message = "正在检查更新…";
        }
    } else if (has_type && type == "set_update_beta") {
        bool enabled = false;
        if (updater_ == nullptr) {
            error = "更新不可用（没有用户数据目录）";
        } else if (!json::field_bool(text, "enabled", enabled)) {
            error = "missing enabled";
        } else {
            std::string set_error;
            if (!updater_->set_include_beta(enabled, set_error)) {
                error = set_error;
            } else {
                ok          = true;
                ack_message = enabled ? "已开启：更新检查将包含 Beta 版本"
                                      : "已关闭：更新检查仅限正式版本";
            }
        }
    } else if (has_type && type == "install_update") {
        std::string install_error;
        if (updater_ == nullptr) {
            error = "更新不可用（没有用户数据目录）";
        } else if (!updater_->start_install(install_error)) {
            error = install_error;
        } else {
            ok                = true;
            ack_message       = "正在安装，程序即将重启";
            update_installing = true;
        }
    } else if (has_type && type == "skip_update_version") {
        if (updater_ == nullptr) {
            error = "更新不可用（没有用户数据目录）";
        } else {
            updater_->skip_current_version();
            ok          = true;
            ack_message = "已忽略这个版本";
        }
    } else if (has_type && type == "open_update_page") {
        std::string url;
        json::field_string(text, "url", url);
        constexpr std::string_view kAuthor = "https://github.com/Aqamoe";
        const bool allowed = url == kAuthor ||
            (url.size() > kAuthor.size() &&
             url.compare(0, kAuthor.size(), kAuthor) == 0 && url[kAuthor.size()] == '/');
        if (!allowed) {
            error = "只允许打开 Aqamoe 的 GitHub 页面";
        } else {
            const int length = ::MultiByteToWideChar(CP_UTF8, 0, url.data(),
                                                     static_cast<int>(url.size()), nullptr, 0);
            std::wstring wide(static_cast<std::size_t>(length), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()),
                                  wide.data(), length);
            const auto result = reinterpret_cast<INT_PTR>(
                ::ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            if (result <= 32) {
                error = "无法打开浏览器";
            } else {
                ok = true;
            }
        }
    } else if (has_type && type == "open_module_page") {
        std::string url;
        json::field_string(text, "url", url);
        if (!known_module_page(ctx_.modules, library_.get(), native_library_.get(), url)) {
            error = "链接不在已安装模块或模块库的元数据里";
        } else if (!open_in_browser(url)) {
            error = "无法打开浏览器";
        } else {
            ok = true;
        }
    } else if (has_type && type == "set_log_level") {
        std::string level_text;
        log::Level level = log::level();
        if (json::field_string(text, "level", level_text) && parse_level(level_text, level)) {
            log::set_level(level);
            // 同上：日志级别也是界面上一改就生效，不记下来下次启动就回 info
            ctx_.settings.log_level = level_text;
            ok = true;
            const std::string save_error = persist_settings();
            if (save_error.empty()) {
                ack_message = "日志级别已保存：" + level_text;
            } else {
                ok    = false;
                error = "日志级别已生效，但保存失败：" + save_error;
            }
        } else {
            error = "unknown level";
        }
    } else if (has_type && type == "set_vrss") {
        config::OutputOptions next = ctx_.outputs;
        const bool auto_start_was = ctx_.outputs.vrss_auto_start;
        bool enabled = next.vrss_enabled;
        bool auto_launch = next.vrss_auto_launch_vrchat;
        double port = next.vrss_port;
        double rate = next.vrss_rate_hz;
        double x_gain = next.vrss_x_gain;
        double y_gain = next.vrss_y_gain;
        double x_offset = next.vrss_x_offset;
        double y_offset = next.vrss_y_offset;
        double stereo_offset = next.vrss_stereo_offset;
        bool y_invert = next.vrss_y_invert;
        double area = next.vrss_area_percent;
        bool allow_source = next.vrss_allow_source_points;
        bool auto_start = next.vrss_auto_start;
        bool persist_identity = next.vrss_persist_identity;
        json::field_bool(text, "enabled", enabled);
        json::field_bool(text, "auto_launch_vrchat", auto_launch);
        json::field_bool(text, "allow_source_points", allow_source);
        json::field_bool(text, "auto_start", auto_start);
        json::field_bool(text, "persist_identity", persist_identity);
        json::field_number(text, "port", port);
        json::field_number(text, "rate", rate);
        json::field_number(text, "x_gain", x_gain);
        json::field_number(text, "y_gain", y_gain);
        json::field_number(text, "x_offset", x_offset);
        json::field_number(text, "y_offset", y_offset);
        json::field_number(text, "stereo_offset", stereo_offset);
        json::field_bool(text, "y_invert", y_invert);
        json::field_number(text, "area", area);
        if (port < 1 || port > 65535) {
            error = "VRSS 端口必须是 1..65535";
        } else {
            next.vrss_enabled          = enabled;
            next.vrss_auto_launch_vrchat = auto_launch;
            next.vrss_port             = static_cast<std::uint16_t>(port);
            next.vrss_rate_hz          = static_cast<int>(rate);
            next.vrss_x_gain           = static_cast<float>(x_gain);
            next.vrss_y_gain           = static_cast<float>(y_gain);
            next.vrss_x_offset         = static_cast<float>(x_offset);
            next.vrss_y_offset         = static_cast<float>(y_offset);
            next.vrss_stereo_offset    = static_cast<float>(stereo_offset);
            next.vrss_y_invert         = y_invert;
            next.vrss_area_percent     = static_cast<float>(area);
            next.vrss_auto_start       = auto_start;
            next.vrss_persist_identity = persist_identity;
            next.vrss_allow_source_points = allow_source;
            if (!config::validate_outputs(next, error)) {
                // validate_outputs 已经写好原因
            } else if (ctx_.outputs_path.empty() ||
                       !config::save_outputs(ctx_.outputs_path, next, error)) {
                if (error.empty()) {
                    error = "VRSS 设置路径不可用";
                }
            } else {
                ctx_.outputs = next;
                if (ctx_.vrss_out != nullptr) {
                    // 开关、端口、帧率与微调都实时生效，不必重启引擎。
                    VrssSinkConfig sink_config = ctx_.vrss_out->config();
                    sink_config.enabled        = next.vrss_enabled;
                    sink_config.port           = next.vrss_port;
                    sink_config.rate_hz        = next.vrss_rate_hz;
                    sink_config.x_gain         = next.vrss_x_gain;
                    sink_config.y_gain         = next.vrss_y_gain;
                    sink_config.x_offset       = next.vrss_x_offset;
                    sink_config.y_offset       = next.vrss_y_offset;
                    sink_config.stereo_offset  = next.vrss_stereo_offset;
                    sink_config.invert_y       = next.vrss_y_invert;
                    sink_config.allow_source_points = next.vrss_allow_source_points;
                    ctx_.vrss_out->set_config(sink_config);
                }
                if (ctx_.vrss != nullptr) {
                    ctx_.vrss->configure(next.vrss_enabled, next.vrss_port,
                                         next.vrss_auto_launch_vrchat,
                                         next.vrss_area_percent,
                                         next.vrss_auto_start,
                                         next.vrss_persist_identity);
                }
                sync_auto_hmd_geometry();
                ok           = true;
                vrss_touched = true;
                outputs_touched = true;
                ack_message  = "VRSS 设置已保存并立即生效";
                // 打开自动注册时顺手把 FGB 注册成 SteamVR 启动项，否则"跟随 SteamVR
                // 启动"只是句空话。SteamVR 没在跑时 Service 会返回失败状态而不是卡死。
                if (next.vrss_auto_start && !auto_start_was && steamvr_ != nullptr) {
                    steamvr_->request(steamvr::Service::Op::Enable);
                    steamvr_touched = true;
                    ack_message += "；已请求把 FGB 注册为 SteamVR 启动项";
                }
            }
        }
    } else if (has_type && type == "set_vrss_area") {
        double percent = ctx_.outputs.vrss_area_percent;
        json::field_number(text, "percent", percent);
        if (percent < 1.0 || percent > 50.0) {
            error = "VRSS 抗锯齿范围必须在 1..50%";
        } else {
            config::OutputOptions next = ctx_.outputs;
            next.vrss_area_percent = static_cast<float>(percent);
            if (ctx_.outputs_path.empty() ||
                !config::save_outputs(ctx_.outputs_path, next, error)) {
                if (error.empty()) {
                    error = "VRSS 设置路径不可用";
                }
            } else {
                ctx_.outputs = next;
                if (ctx_.vrss == nullptr) {
                    error = "VRSS 流程不可用";
                } else {
                    ctx_.vrss->apply_area(next.vrss_area_percent);
                    ok           = true;
                    vrss_touched = true;
                    ack_message  = "正在写入 NVIDIA VRChat profile；重启 VRChat 后生效";
                }
            }
        }
    } else if (has_type && type == "vrss_run") {
        if (ctx_.vrss == nullptr) {
            error = "VRSS 流程不可用";
        } else if (!ctx_.vrss->enabled()) {
            error = "请先启用 VRSS";
        } else {
            ctx_.vrss->start();
            ok           = true;
            vrss_touched = true;
            ack_message  = "正在执行 VRSS 流程";
        }
    } else if (has_type && type == "vrss_confirm_msaa") {
        if (ctx_.vrss == nullptr) {
            error = "VRSS 流程不可用";
        } else {
            ctx_.vrss->confirm_msaa();
            ok           = true;
            vrss_touched = true;
            ack_message  = "已确认 MSAA / VRSS 允许，继续下一步";
        }
    } else if (has_type && type == "vrss_launch_vrchat") {
        if (ctx_.vrss == nullptr) {
            error = "VRSS 流程不可用";
        } else {
            ctx_.vrss->request_launch_vrchat();
            ok           = true;
            vrss_touched = true;
            ack_message  = "正在启动 VRChat";
        }
    } else if (has_type && type == "vrss_stop") {
        if (ctx_.vrss == nullptr) {
            error = "VRSS 流程不可用";
        } else {
            ctx_.vrss->stop();
            ok           = true;
            vrss_touched = true;
            ack_message  = "正在停止 VRSS 注视路径";
        }
    } else if (has_type && type == "vrss_clear_identity") {
        if (ctx_.vrss == nullptr) {
            error = "VRSS 流程不可用";
        } else {
            ctx_.vrss->clear_identity();
            ok           = true;
            vrss_touched = true;
            ack_message  = "正在清除持久 HMD 身份（需重启 Steam 后完全生效）";
        }
    } else if (has_type && type == "set_gaze_calib_span") {
        std::string span_text;
        if (ctx_.gaze_calib == nullptr) {
            error = "注视标定不可用（没有控制面或 SteamVR overlay）";
        } else if (!json::field_string(text, "span", span_text)) {
            error = "缺少 span";
        } else if (ctx_.gaze_calib->active()) {
            // 点位已经摆过、样本也在采：中途换范围只会让这一轮的样本和点位对不上
            error = "标定进行中，先结束或取消再改范围";
        } else {
            const gaze_calib::Span span = gaze_calib::span_from_name(span_text);
            ctx_.gaze_calib->set_span(span);
            ctx_.settings.gaze_calib_span = gaze_calib::span_name(span);
            ok                 = true;
            gaze_calib_touched = true;
            ack_message        = span == gaze_calib::Span::wide
                                     ? "标定范围：大（外环 32°）"
                                     : "标定范围：小（外环 20°）";
            const std::string save_error = persist_settings();
            if (!save_error.empty()) {
                ok    = false;
                error = "范围已切换，但保存失败：" + save_error;
            }
        }
    } else if (has_type && type == "gaze_calib_start") {
        if (ctx_.gaze_calib == nullptr) {
            error = "注视标定不可用（没有控制面或 SteamVR overlay）";
        } else {
            if (ctx_.engine != nullptr) {
                std::string geo_error;
                (void)ctx_.engine->refresh_hmd_geometry(&geo_error);
                ctx_.gaze_calib->set_projection(ctx_.engine->gaze_projection());
                ctx_.gaze_calib->set_hmd_identity(ctx_.engine->gaze_identity());
            }
            std::string start_error;
            if (ctx_.gaze_calib->start(start_error)) {
                ok               = true;
                gaze_calib_touched = true;
                ack_message      = "开始注视标定，请戴上头显看圆点";
            } else {
                error = start_error;
            }
        }
    } else if (has_type && type == "gaze_calib_cancel") {
        if (ctx_.gaze_calib == nullptr) {
            error = "注视标定不可用";
        } else {
            ctx_.gaze_calib->cancel();
            ok                 = true;
            gaze_calib_touched = true;
            ack_message        = "已取消注视标定，档案保持原样";
        }
    } else if (has_type && type == "gaze_calib_clear") {
        std::error_code ignored;
        std::filesystem::remove(params::default_gaze_profile_path(), ignored);
        if (ctx_.engine != nullptr) {
            ctx_.engine->set_gaze_profile(GazeProfile{});
        }
        ok                 = true;
        gaze_calib_touched = true;
        ack_message        = "已删除注视标定档案";
    } else if (has_type && type == "gaze_probe_start") {
        if (ctx_.gaze_probe == nullptr) {
            error = "注视点探针不可用（没有控制面或 SteamVR overlay）";
        } else if (ctx_.gaze_calib != nullptr && ctx_.gaze_calib->active()) {
            error = "标定进行中，先完成或取消再开探针";
        } else {
            if (ctx_.engine != nullptr) {
                std::string geo_error;
                (void)ctx_.engine->refresh_hmd_geometry(&geo_error);
                ctx_.gaze_probe->set_projection(ctx_.engine->gaze_projection());
            }
            std::string probe_error;
            if (ctx_.gaze_probe->start(probe_error)) {
                ok                 = true;
                gaze_calib_touched = true;
                ack_message        = "已开启注视点探针：青=左眼 品红=右眼";
            } else {
                error = probe_error;
            }
        }
    } else if (has_type && type == "gaze_probe_stop") {
        if (ctx_.gaze_probe != nullptr) {
            ctx_.gaze_probe->stop();
            ok                 = true;
            gaze_calib_touched = true;
            ack_message        = "已关闭注视点探针";
        } else {
            error = "注视点探针不可用";
        }
    } else if (has_type && type == "set_gaze_stabilizer") {
        if (ctx_.engine == nullptr) {
            error = "engine not available";
        } else {
            GazeStabilizerConfig gs = ctx_.engine->gaze_stabilizer_config();
            bool hold = gs.blink_hold;
            double enter = gs.blink_enter;
            double tail  = gs.tail_ms;
            double deg   = gs.handoff_deg;
            if (json::field_bool(text, "blink_hold", hold)) {
                gs.blink_hold = hold;
            }
            if (json::field_number(text, "blink_enter", enter) && std::isfinite(enter)) {
                gs.blink_enter = std::clamp(static_cast<float>(enter), 0.0f, 0.9f);
            }
            if (json::field_number(text, "tail_ms", tail) && std::isfinite(tail)) {
                gs.tail_ms = std::clamp(static_cast<float>(tail), 0.0f, 2000.0f);
            }
            if (json::field_number(text, "handoff_deg", deg) && std::isfinite(deg)) {
                gs.handoff_deg = std::clamp(static_cast<float>(deg), 0.0f, 30.0f);
            }
            ctx_.engine->set_gaze_stabilizer(gs);
            ctx_.settings.gaze_blink_hold        = gs.blink_hold;
            ctx_.settings.gaze_blink_enter       = gs.blink_enter;
            ctx_.settings.gaze_blink_tail_ms     = gs.tail_ms;
            ctx_.settings.gaze_blink_handoff_deg = gs.handoff_deg;
            const std::string save_err           = persist_settings();
            if (!save_err.empty()) {
                error = save_err;
            } else {
                ok = true;
            }
        }
    } else if (has_type && (type == "open_module_dir" || type == "open_module_config")) {
        std::string id;
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (!json::field_string(text, "id", id) || id.empty()) {
            error = "missing id";
        } else {
            const vrcft::ModuleInfo* info = ctx_.modules->find(id);
            if (info == nullptr) {
                error = "unknown module";
            } else if (info->directory.empty()) {
                error = "模块目录不可用";
            } else {
                std::error_code ec;
                if (type == "open_module_dir") {
                    if (!std::filesystem::is_directory(info->directory, ec)) {
                        error = "模块目录不存在";
                    } else {
#ifdef _WIN32
                        ::ShellExecuteW(nullptr, L"open", info->directory.c_str(), nullptr, nullptr,
                                        SW_SHOWNORMAL);
#endif
                        ok = true;
                    }
                } else {
                    std::filesystem::path target;
                    for (const wchar_t* name : {L"config.ini", L"Config.json", L"config.json"}) {
                        ec.clear();
                        const auto cand = info->directory / name;
                        if (std::filesystem::is_regular_file(cand, ec)) {
                            target = cand;
                            break;
                        }
                    }
                    if (target.empty()) {
                        error = "该模块没有配置文件（config.ini / config.json）";
                    } else {
#ifdef _WIN32
                        ::ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr,
                                        SW_SHOWNORMAL);
#endif
                        ok = true;
                    }
                }
            }
        }
    } else if (has_type && type == "upload_zip_begin") {
        constexpr std::uint64_t kMaxUploadBytes = 64ull * 1024ull * 1024ull;
        double size_val = 0.0;
        std::string name;
        json::field_string(text, "name", name);
        if (ctx_.modules == nullptr) {
            error = "module registry not available";
        } else if (!json::field_number(text, "size", size_val) || !std::isfinite(size_val) ||
                   size_val <= 0.0 ||
                   static_cast<std::uint64_t>(size_val) > kMaxUploadBytes) {
            error = "安装包大小无效（上限 64 MB）";
        } else {
            cleanup_upload_zip();
            std::error_code ec;
            const auto tmp_dir = std::filesystem::temp_directory_path(ec);
            if (ec || tmp_dir.empty()) {
                error = "临时目录不可用";
            } else {
                const auto stamp = static_cast<unsigned long long>(clock::now_ns());
                const auto path = tmp_dir / ("fgb-drop-" + std::to_string(stamp) + ".zip");
                std::FILE* f = nullptr;
#ifdef _WIN32
                if (_wfopen_s(&f, path.c_str(), L"wb") != 0) {
                    f = nullptr;
                }
#else
                f = std::fopen(path.c_str(), "wb");
#endif
                if (f == nullptr) {
                    error = "无法创建临时文件";
                } else {
                    zip_upload_.active   = true;
                    zip_upload_.path     = path;
                    zip_upload_.file     = f;
                    zip_upload_.expected = static_cast<std::uint64_t>(size_val);
                    zip_upload_.received = 0;
                    ok                   = true;
                }
            }
        }
    } else if (has_type && type == "upload_zip_chunk") {
        constexpr std::uint64_t kMaxUploadBytes = 64ull * 1024ull * 1024ull;
        std::string data_b64;
        std::string decoded;
        if (!zip_upload_.active || zip_upload_.file == nullptr) {
            error = "没有进行中的上传";
        } else if (!json::field_string(text, "data", data_b64) ||
                   !net::ws::base64_decode(data_b64, decoded)) {
            cleanup_upload_zip();
            error = "上传分片解码失败";
        } else if (zip_upload_.received + decoded.size() > kMaxUploadBytes) {
            cleanup_upload_zip();
            error = "安装包超过 64 MB 上限";
        } else if (!decoded.empty() &&
                   std::fwrite(decoded.data(), 1, decoded.size(), zip_upload_.file) !=
                       decoded.size()) {
            cleanup_upload_zip();
            error = "写入临时安装包失败";
        } else {
            zip_upload_.received += decoded.size();
            ok = true;
        }
    } else if (has_type && type == "upload_zip_end") {
        if (!zip_upload_.active || zip_upload_.file == nullptr) {
            error = "没有进行中的上传";
        } else {
            std::fclose(zip_upload_.file);
            zip_upload_.file = nullptr;
            const std::filesystem::path archive = zip_upload_.path;
            const std::uint64_t expected        = zip_upload_.expected;
            const std::uint64_t received        = zip_upload_.received;
            unsigned char magic[4]{};
            bool magic_ok = false;
            {
                std::ifstream in(archive, std::ios::binary);
                if (in.read(reinterpret_cast<char*>(magic), 4)) {
                    magic_ok = magic[0] == 'P' && magic[1] == 'K' &&
                               ((magic[2] == 3 && magic[3] == 4) ||
                                (magic[2] == 5 && magic[3] == 6) ||
                                (magic[2] == 7 && magic[3] == 8));
                }
            }
            if (expected != 0 && received != expected) {
                error = "上传数据不完整";
            } else if (!magic_ok) {
                error = "不是有效的 .zip 文件";
            } else {
                vrcft::InstallOutcome outcome;
                if (ctx_.modules->install_path(archive, error, "zip", true, nullptr, &outcome)) {
                    ctx_.active_module_id = ctx_.modules->active_id();
                    modules_touched       = true;
                    modules_message       = outcome.upgraded ? "已通过拖放更新模块（重启引擎生效）"
                                                             : "已通过拖放安装模块（重启引擎生效）";
                    ok = true;
                }
            }
            cleanup_upload_zip();
        }
    } else if (has_type && type == "set_direct_inputs") {
        auto parse_port_field = [&](const char* key, std::uint16_t& port) {
            double v = 0.0;
            if (!json::field_number(text, key, v)) {
                return true;
            }
            if (v < 1.0 || v > 65535.0) {
                error = std::string{"端口必须在 1..65535："} + key;
                return false;
            }
            port = static_cast<std::uint16_t>(v);
            return true;
        };
        config::EngineSettings next = ctx_.settings;
        bool b = false;
        if (json::field_bool(text, "vmc_enabled", b)) next.vmc_in_enabled = b;
        if (json::field_bool(text, "livelink_enabled", b)) next.livelink_in_enabled = b;
        if (json::field_bool(text, "osc_enabled", b)) next.osc_in_enabled = b;
        if (parse_port_field("vmc_port", next.vmc_in_port) &&
            parse_port_field("livelink_port", next.livelink_in_port) &&
            parse_port_field("osc_port", next.osc_in_port)) {
            ctx_.settings = next;
            const std::string save_err = persist_settings();
            if (!save_err.empty()) {
                error = save_err;
            } else {
                ack_message = "直连输入已保存（重启引擎后生效）";
                ok          = true;
            }
        }
    } else if (has_type && type == "get_osc_map") {
        std::string msg;
        build_osc_map(msg);
        server_.send_text(conn, msg);
        ok = true;
    } else if (has_type && type == "set_osc_map") {
        if (ctx_.osc_map_path.empty()) {
            error = "osc_map path not available";
        } else {
            json::Value root;
            std::string parse_err;
            if (!json::parse(text, root, parse_err) || !root.is_object()) {
                error = parse_err.empty() ? "映射表 JSON 无效" : ("映射表 JSON 无效：" + parse_err);
            } else {
                config::OscMapOptions next;
                next.port = 9103;
                if (const json::Value* port_v = root.find("port"); port_v != nullptr && port_v->is_number()) {
                    const double p = port_v->number;
                    if (!std::isfinite(p) || p < 1.0 || p > 65535.0) {
                        error = "OSC 端口必须在 1..65535";
                    } else {
                        next.port = static_cast<std::uint16_t>(p);
                    }
                }
                if (error.empty()) {
                    if (const json::Value* arr = root.find("mappings"); arr != nullptr && arr->is_array()) {
                        for (const json::Value& item : arr->array) {
                            if (!item.is_object()) {
                                continue;
                            }
                            const double raw_scale  = item.number_at("scale", 1.0);
                            const double raw_offset = item.number_at("offset", 0.0);
                            if (!std::isfinite(raw_scale) || !std::isfinite(raw_offset)) {
                                error = "映射表 scale / offset 必须是有限数值";
                                break;
                            }
                            config::OscMapping m;
                            m.address = item.string_at("address");
                            m.target  = item.string_at("target");
                            m.scale   = static_cast<float>(raw_scale);
                            m.offset  = static_cast<float>(raw_offset);
                            m.invert  = item.bool_at("invert", false);
                            if (m.address.empty() || m.target.empty()) {
                                continue;
                            }
                            config::OscMapping checked;
                            std::string row_err;
                            if (!config::parse_osc_mapping(
                                    m.address, config::format_osc_mapping(m), checked, row_err)) {
                                error = "映射表行无效：" + row_err;
                                break;
                            }
                            OscTarget osc_target;
                            if (!parse_osc_target(m.target, osc_target)) {
                                error = "映射表目标形状未知：" + m.target;
                                break;
                            }
                            next.mappings.push_back(std::move(m));
                        }
                    }
                    if (!error.empty()) {
                        ok = false;
                    } else if (!config::save_osc_map(ctx_.osc_map_path, next, error)) {
                        ok = false;
                    } else {
                        ack_message = "osc_map.ini 已保存（重启引擎后生效）";
                        ok          = true;
                        std::string msg;
                        build_osc_map(msg);
                        server_.send_text(conn, msg);
                    }
                }
            }
        }
    } else if (has_type && type == "start_capture") {
        if (ctx_.capture_out == nullptr) {
            error = "capture not available";
        } else if (ctx_.captures_dir.empty()) {
            error = "captures dir not available";
        } else {
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &now);
#else
            localtime_r(&now, &tm);
#endif
            char stamp[32]{};
            std::snprintf(stamp, sizeof(stamp), "capture-%04d%02d%02d-%02d%02d%02d.fgbrec",
                          tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                          tm.tm_hour, tm.tm_min, tm.tm_sec);
            const auto path = ctx_.captures_dir / stamp;
            if (ctx_.capture_out->start_recording(path, error)) {
                ack_message = "已开始录制：" + std::string{stamp};
                ok          = true;
            }
        }
    } else if (has_type && type == "stop_capture") {
        if (ctx_.capture_out == nullptr) {
            error = "capture not available";
        } else {
            const CaptureStatus cs = ctx_.capture_out->stop_recording();
            ack_message = "已停止录制，共 " + std::to_string(cs.frames) + " 帧";
            ok          = true;
            std::string msg;
            build_captures(msg);
            server_.broadcast(msg);
        }
    } else if (has_type && type == "list_captures") {
        std::string msg;
        build_captures(msg);
        server_.send_text(conn, msg);
        ok = true;
    } else if (has_type && type == "set_replay") {
        config::EngineSettings next = ctx_.settings;
        bool b = false;
        double d = 0.0;
        std::string s;
        if (json::field_bool(text, "enabled", b)) next.replay_enabled = b;
        bool path_ok = true;
        if (json::field_string(text, "path", s)) {
            if (s.find('\r') != std::string::npos || s.find('\n') != std::string::npos) {
                error   = "回放文件路径不能包含换行符";
                path_ok = false;
            } else if (!s.empty()) {
                std::string ext = paths::to_utf8(paths::from_utf8(s).extension());
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
                    return static_cast<char>(std::tolower(ch));
                });
                if (ext != ".fgbrec") {
                    error   = "回放文件必须是 .fgbrec 格式";
                    path_ok = false;
                }
            }
            if (path_ok) {
                next.replay_path = s;
            }
        }
        if (path_ok && json::field_number(text, "speed", d) && std::isfinite(d)) {
            next.replay_speed = std::clamp(static_cast<float>(d), 0.0f, 8.0f);
        }
        if (json::field_bool(text, "loop", b)) next.replay_loop = b;
        if (path_ok) {
            ctx_.settings = next;
            const std::string save_err = persist_settings();
            if (!save_err.empty()) {
                error = save_err;
            } else {
                ack_message = "回放设置已保存（重启引擎后生效）";
                ok          = true;
            }
        }
    } else if (has_type && type == "ping") {
        server_.send_text(conn, R"({"type":"pong"})");
        return;
    } else if (has_type && type == "set_paused") {
        // 暂停追踪（ADR-0051）：不再是"停进程"，所以界面不用断开、也不用重连
        bool paused = false;
        if (ctx_.engine == nullptr) {
            error = "engine not available";
        } else if (!json::field_bool(text, "paused", paused)) {
            error = "missing paused";
        } else {
            ctx_.engine->set_paused(paused);
            ack_message = paused ? "已暂停追踪" : "已恢复追踪";
            FGB_INFO(kTag, "%s", paused ? "界面暂停追踪" : "界面恢复追踪");
            ok = true;
        }
    } else if (has_type && type == "quit") {
        if (ctx_.quit != nullptr) {
            if (ctx_.user_stop != nullptr) {
                ctx_.user_stop->store(true, std::memory_order_release);
            }
            ctx_.quit->store(true, std::memory_order_release);
            ok = true;
        } else {
            error = "quit not available";
        }
    } else {
        error = "unknown command";
    }

    std::string reply;
    JsonWriter writer{reply};
    writer.obj_begin();
    writer.key("type").str("ack");
    writer.key("command").str(type);
    writer.key("ok").boolean(ok);
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    if (!ack_message.empty()) {
        writer.key("message").str(ack_message);
    }
    if (engine_restarting) {
        writer.key("restarting").boolean(true);
    }
    if (outputs_touched) {
        writer.key("restart_needed").boolean(true);
    }
    writer.obj_end();
    server_.send_text(conn, reply);

    if (update_installing) {
        // 不在 on_text 回调里重入 server_.poll()（clients_ 扩容/擦除会导致悬空引用）。
        // 改为记录截止时间，由主循环 pump() 正常刷出广播帧后再置位退出标记（退出码 4）。
        std::string message;
        build_update(message);
        server_.broadcast(message);
        pending_update_exit_ = true;
        update_exit_deadline_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        FGB_INFO(kTag, "安装器已启动，引擎退出以覆盖安装");
        return;
    }

    // 忽略版本或切换 Beta 通道后立刻推一次：多开页面时各自状态要一致
    if (ok && (type == "skip_update_version" || type == "set_update_beta")) {
        broadcast_update();
    }

    if (modules_touched) {
        after_module_change(ok, ok ? modules_message : error, modules_auto_select);
    } else if (modules_dirty_only && ok) {
        std::string message;
        build_modules(message);
        server_.broadcast(message);
    }
    // 失败也要推：界面靠 status.phase/error 显示"为什么没开始"，不能只弹一句 toast
    if (library_touched) {
        std::string message;
        build_library(message);
        server_.broadcast(message);
    }
    if (ok && (type == "set_filter" || outputs_touched)) {
        std::string status;
        build_status(status);
        server_.broadcast(status);
    }
    if (ok && catalog_touched) {
        if (ctx_.sink != nullptr) {
            const RouterStatus rs = ctx_.sink->status();
            catalog_output_scope_ = rs.output_scope;
            catalog_face_native_  = rs.face_native;
        } else {
            parse_output_scope(ctx_.output_scope, catalog_output_scope_);
        }
        refresh_catalog();
        server_.broadcast(catalog_json_);
    }
    if (ok && (profiles_touched || outputs_touched)) {
        broadcast_output_profiles();
    }
    if (calibration_changed) {
        // 无论成功与否都推一次：失败时（例如跨度太小没启用）页面要看到真实状态，
        // 不能停在用户以为成功的那一版
        broadcast_calibration();
    }
    if (calib_archives_touched) {
        broadcast_calibration_profiles();
    }
    if (steamvr_touched) {
        // 立刻推一次 busy 状态：多个页面同时开着时，按钮要一起禁用
        std::string message;
        build_steamvr(message);
        server_.broadcast(message);
    }
    if (vrss_touched) {
        std::string message;
        build_vrss(message);
        server_.broadcast(message);
    }
    if (gaze_calib_touched) {
        std::string message;
        build_gaze_calib(message);
        server_.broadcast(message);
    }
}


void IpcServer::pump(int timeout_ms) {
    server_.poll(timeout_ms);
    if (pending_update_exit_ && std::chrono::steady_clock::now() >= update_exit_deadline_) {
        pending_update_exit_ = false;
        if (ctx_.apply_update != nullptr) {
            ctx_.apply_update->store(true, std::memory_order_release);
        }
        if (ctx_.quit != nullptr) {
            ctx_.quit->store(true, std::memory_order_release);
        }
        return;
    }
    poll_pending_delete();
    flush_logs();
    poll_picker();
    poll_calibration_dialog();

    {
        std::filesystem::path reveal_path;
        {
            std::lock_guard<std::mutex> lock(diag_mutex_);
            if (diag_result_pending_) {
                server_.broadcast(diag_result_);
                diag_result_.clear();
                diag_result_pending_ = false;
            }
            if (diag_reveal_pending_) {
                reveal_path          = std::move(diag_reveal_path_);
                diag_reveal_path_.clear();
                diag_reveal_pending_ = false;
            }
        }
        // 资源管理器在锁外拉起：ShellExecute 可能卡几百毫秒
        if (!reveal_path.empty()) {
            reveal_in_explorer(reveal_path);
        }
    }
    tick_auto_update();

    // SteamVR 操作在后台线程：完成的这一刻由主循环统一广播，避免跨线程 send
    if (steamvr_ != nullptr) {
        steamvr::Status result;
        if (steamvr_->take(result)) {
            std::string message;
            build_steamvr(message);
            server_.broadcast(message);
        }
    }

    // 模块库的后台线程与界面是否连着无关：界面断开时下载也要能装完
    if (library_ != nullptr || native_library_ != nullptr) {
        vrcft::LibraryEvents events;
        std::string vrcft_phase  = last_vrcft_phase_;
        std::string native_phase = last_native_phase_;
        std::string vrcft_error;
        std::string native_error;
        if (library_ != nullptr) {
            events = library_->poll();
            const vrcft::LibrarySnapshot snapshot = library_->snapshot();
            vrcft_phase = snapshot.status.phase;
            vrcft_error = snapshot.status.error;
        }
        if (native_library_ != nullptr) {
            const vrcft::NativeLibraryEvents native_events = native_library_->poll();
            events.changed         = events.changed || native_events.changed;
            events.modules_changed = events.modules_changed || native_events.modules_changed;
            const vrcft::NativeLibrarySnapshot snapshot = native_library_->snapshot();
            native_phase = snapshot.status.phase;
            native_error = snapshot.status.error;
        }
        if (events.modules_changed) {
            // 具体的名字/版本由 finish_module_job 组合成人话播出去，这里只做状态重算
            after_module_change(true, "模块库安装完成");
        }
        if (events.changed) {
            std::string message;
            build_library(message);
            server_.broadcast(message);
        }
        // 装完（成功或失败）要把代停的实例拉回来，并给用户一句明确的结果；
        // 这两步都只在相位从"下载/安装中"落到"空闲/失败"的那一拍做一次。
        if (library_ != nullptr && install_phase_finished(last_vrcft_phase_, vrcft_phase)) {
            finish_module_job(false, vrcft_phase == "idle", vrcft_error);
        }
        if (native_library_ != nullptr &&
            install_phase_finished(last_native_phase_, native_phase)) {
            finish_module_job(true, native_phase == "idle", native_error);
        }
        last_vrcft_phase_  = vrcft_phase;
        last_native_phase_ = native_phase;
    }

    // 头显几何由引擎按 VR 模式自动检测/刷新，这里把最新值镜像给标定会话与探针：
    // 两者都是控制面线程独占的状态，每拍赋值比各自再起一份检测便宜也更好查。
    if (ctx_.engine != nullptr && (ctx_.gaze_calib != nullptr || ctx_.gaze_probe != nullptr)) {
        const GazeProjection projection = ctx_.engine->gaze_projection();
        if (ctx_.gaze_calib != nullptr) {
            ctx_.gaze_calib->set_projection(projection);
            ctx_.gaze_calib->set_hmd_identity(ctx_.engine->gaze_identity());
        }
        if (ctx_.gaze_probe != nullptr) {
            ctx_.gaze_probe->set_projection(projection);
        }
    }

    if (ctx_.gaze_calib != nullptr) {
        // 状态机每帧推进：采集需要看每一帧的注视，不能等 2 Hz 推送才动。
        // 页面关掉也继续跑（标定中途切页面不该中断），所以不判 ready_count。
        const auto calib_now = std::chrono::steady_clock::now();
        ctx_.gaze_calib->tick(clock::now_ns(),
                              ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{});
        const bool was_running = ctx_.gaze_calib->active();
        if (ctx_.gaze_probe != nullptr && ctx_.gaze_probe->active()) {
            // 探针点要跟着注视每帧动，否则看起来像"卡住"
            ctx_.gaze_probe->tick(ctx_.engine != nullptr ? ctx_.engine->current_gaze()
                                                         : GazeState{});
        }
        if (calib_now - last_gaze_calib_ >= std::chrono::milliseconds(500) || was_running) {
            last_gaze_calib_ = calib_now;
            if (server_.ready_count() > 0) {
                broadcast_scratch_.clear();
                build_gaze_calib(broadcast_scratch_);
                server_.broadcast(broadcast_scratch_);
            }
        }
    }

    // 「SteamVR 退出后自动退出」：每 200 ms 看一次 vrserver.exe 与 OpenVR 退出事件。
    // 必须在下面 ready_count() 那次提前返回之前：窗口收进托盘时页面没连着，
    // 但用户照样会关 SteamVR，这条判断不能跟着界面一起停。
    {
        const auto watch_now = std::chrono::steady_clock::now();
        if (watch_now - last_steamvr_watch_ >= std::chrono::milliseconds(200)) {
            last_steamvr_watch_   = watch_now;
            const bool wanted     = ctx_.outputs.steamvr_exit_with_steamvr;
            const bool quit_event = wanted && ctx_.openvr_out != nullptr &&
                                    ctx_.openvr_out->steamvr_quit_seen();
            const bool present = wanted && !quit_event && process_running(L"vrserver.exe");
            if (steamvr_exit_watch_.observe(wanted, present, clock::now_ns() / 1'000'000ULL)) {
                FGB_INFO(kTag, "SteamVR 已退出：按设置自动结束 FGB");
                if (ctx_.steamvr_exit != nullptr) {
                    ctx_.steamvr_exit->store(true, std::memory_order_release);
                }
                if (ctx_.quit != nullptr) {
                    ctx_.quit->store(true, std::memory_order_release);
                }
            }
        }
    }

    if (ctx_.vrss != nullptr) {
        // lease 心跳与 provider 状态刷新不依赖页面是否连着：关窗后追踪要继续，
        // provider 不能因为界面断开而 15 秒后自退。
        const auto vrss_now = std::chrono::steady_clock::now();
        if (vrss_now - last_vrss_ >= std::chrono::seconds(2)) {
            ctx_.vrss->refresh();
            last_vrss_ = vrss_now;
            if (server_.ready_count() > 0) {
                broadcast_scratch_.clear();
                build_vrss(broadcast_scratch_);
                server_.broadcast(broadcast_scratch_);
            }
        }
    }

    if (server_.ready_count() == 0) {
        // 页面全走了：停掉取样，引擎热路径回到零额外开销
        if (preview_wanted_) {
            preview_wanted_ = false;
            if (ctx_.preview != nullptr) {
                ctx_.preview->set_enabled(false);
            }
        }
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    if (preview_wanted_ && ctx_.preview != nullptr && now - last_preview_ >= kPreviewPeriod) {
        broadcast_scratch_.clear();
        build_preview(broadcast_scratch_);
        server_.broadcast(broadcast_scratch_);
        last_preview_ = now;
    }

    const bool library_busy =
        (library_ != nullptr && library_->busy()) ||
        (native_library_ != nullptr && native_library_->busy());
    if (library_busy && now - last_library_push_ >= std::chrono::milliseconds(200)) {
        broadcast_scratch_.clear();
        build_library(broadcast_scratch_);
        server_.broadcast(broadcast_scratch_);
        last_library_push_ = now;
    }

    // fps 用两次推送之间的帧数增量算：不用给引擎加埋点，也不受 UI 刷新率影响
    const double dt = std::chrono::duration<double>(now - last_status_).count();
    const EngineStats stats = ctx_.engine != nullptr ? ctx_.engine->stats() : EngineStats{};
    if (dt > 0.02) {
        const std::uint64_t delta = stats.frames_in >= last_frames_ ? stats.frames_in - last_frames_ : 0;
        last_fps_ = static_cast<double>(delta) / dt;
    }

    // 每个输入源单独算：多模块时总和会把"某一路停摆"平均掉，界面按模块分开显示
    if (ctx_.engine != nullptr) {
        const double source_dt =
            std::chrono::duration<double>(now - last_source_fps_).count();
        if (source_dt >= 0.5) {
            std::unordered_map<std::string, double> current;
            for (const SourceReport& report : ctx_.engine->source_report()) {
                const auto it = last_source_frames_.find(report.name);
                const std::uint64_t prev =
                    it != last_source_frames_.end() ? it->second : report.frames;
                const std::uint64_t delta =
                    report.frames >= prev ? report.frames - prev : 0;
                current[report.name] = static_cast<double>(delta) / source_dt;
                last_source_frames_[report.name] = report.frames;
            }
            // 源被摘掉之后别再留着它的帧率，否则界面会显示一个不存在的模块
            for (auto it = last_source_frames_.begin(); it != last_source_frames_.end();) {
                if (current.count(it->first) != 0) {
                    ++it;
                } else {
                    it = last_source_frames_.erase(it);
                }
            }
            source_fps_     = std::move(current);
            last_source_fps_ = now;
        }
    }

    if (now - last_status_ >= kStatusPeriod) {
        if (ctx_.sink != nullptr) {
            const RouterStatus rs = ctx_.sink->status();
            const bool changed =
                !catalog_sync_init_ || rs.avatar_id != catalog_avatar_id_ ||
                rs.avatar_source != catalog_avatar_source_ ||
                rs.face_native != catalog_face_native_ ||
                rs.output_scope != catalog_output_scope_ ||
                rs.matched != catalog_matched_ ||
                rs.param_count != catalog_param_cnt_;
            if (changed) {
                const bool was_init    = catalog_sync_init_;
                catalog_sync_init_     = true;
                catalog_avatar_id_     = rs.avatar_id;
                catalog_avatar_source_ = rs.avatar_source;
                catalog_face_native_   = rs.face_native;
                catalog_output_scope_  = rs.output_scope;
                catalog_matched_       = rs.matched;
                catalog_param_cnt_     = rs.param_count;
                if (was_init) {
                    refresh_catalog();
                    server_.broadcast(catalog_json_);
                }
            }
        }
        broadcast_scratch_.clear();
        build_status(broadcast_scratch_);
        server_.broadcast(broadcast_scratch_);
        last_status_ = now;
        last_frames_ = stats.frames_in;
    }

    if (now - last_params_ >= kParamsPeriod) {
        broadcast_scratch_.clear();
        build_params(broadcast_scratch_);
        server_.broadcast(broadcast_scratch_);
        last_params_ = now;
    }

    if (now - last_gaze_ >= kGazePeriod) {
        broadcast_scratch_.clear();
        build_gaze(broadcast_scratch_);
        server_.broadcast(broadcast_scratch_);
        last_gaze_ = now;
    }
}

} // namespace fgb::web
