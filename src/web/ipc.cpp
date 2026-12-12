#include "web/ipc.hpp"

#include "base/diagnostics.hpp"
#include "base/json.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "base/clock.hpp"
#include "base/version.hpp"
#include "net/update_check.hpp"
#include "openvr/driver_reg.hpp"
#include "params/avatar_config.hpp"
#include "params/calibration.hpp"
#include "params/catalog.hpp"
#include "params/gaze_profile.hpp"
#include "params/preview_tap.hpp"

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <thread>
#include <string_view>
#include <system_error>
#include <utility>

namespace fgb::web {

using json::JsonWriter;

namespace {

constexpr char kTag[] = "ipc";

const char* vrss_step_id(vrss::StepId id) {
    switch (id) {
    case vrss::StepId::Env: return "env";
    case vrss::StepId::Driver: return "driver";
    case vrss::StepId::DriverAudit: return "driver_audit";
    case vrss::StepId::Admin: return "admin";
    case vrss::StepId::Provider: return "provider";
    case vrss::StepId::Vrchat: return "vrchat";
    case vrss::StepId::Verify: return "verify";
    }
    return "env";
}

const char* vrss_step_state(vrss::StepState state) {
    switch (state) {
    case vrss::StepState::Pending: return "pending";
    case vrss::StepState::Running: return "running";
    case vrss::StepState::Pass: return "pass";
    case vrss::StepState::Fail: return "fail";
    case vrss::StepState::Blocked: return "blocked";
    case vrss::StepState::Skipped: return "skipped";
    }
    return "pending";
}

// 模块库的安装相位从"下载中/安装中"落到"空闲/失败"就是这次装完了。
// 成功与否看落到哪一端，界面和服务端用同一条判断，谁也不猜。
bool install_phase_finished(const std::string& previous, const std::string& current) {
    const bool was_busy = previous == "downloading" || previous == "installing";
    const bool done     = current == "idle" || current == "error";
    return was_busy && done;
}

// 实例在启动配置里、但引擎启动时还没加载（用户刚添加）：和"名字根本不存在"
// 分开说，否则界面只剩一句 unknown instance。
std::string instance_missing_error(const vrcft::ModuleRegistry* registry,
                                   const std::string& name) {
    if (registry != nullptr) {
        const auto& instances = registry->instances();
        if (std::any_of(instances.begin(), instances.end(),
                        [&name](const vrcft::ModuleInstance& instance) {
                            return instance.name == name;
                        })) {
            return "实例「" + name + "」尚未加载（新增实例需重启引擎后生效）";
        }
    }
    return "未知实例：" + name;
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

bool percent_decode(std::string_view text, std::string& out) {
    out.clear();
    out.reserve(text.size());
    const auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        if (ch >= 'A' && ch <= 'F') {
            return ch - 'A' + 10;
        }
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out.push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size()) {
            return false;
        }
        const int high = hex(text[i + 1]);
        const int low  = hex(text[i + 2]);
        if (high < 0 || low < 0) {
            return false;
        }
        out.push_back(static_cast<char>((high << 4) | low));
        i += 2;
    }
    return true;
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

const char* level_name(log::Level level) noexcept {
    switch (level) {
    case log::Level::trace:
        return "trace";
    case log::Level::debug:
        return "debug";
    case log::Level::info:
        return "info";
    case log::Level::warn:
        return "warn";
    case log::Level::error:
        return "error";
    default:
        return "off";
    }
}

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

std::string_view mime_type(std::string_view extension) noexcept {
    if (extension == ".html" || extension == ".htm") {
        return "text/html; charset=utf-8";
    }
    if (extension == ".js" || extension == ".mjs") {
        return "text/javascript; charset=utf-8";
    }
    if (extension == ".css") {
        return "text/css; charset=utf-8";
    }
    if (extension == ".json") {
        return "application/json; charset=utf-8";
    }
    if (extension == ".svg") {
        return "image/svg+xml";
    }
    if (extension == ".png") {
        return "image/png";
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return "image/jpeg";
    }
    if (extension == ".webp") {
        return "image/webp";
    }
    if (extension == ".woff2") {
        return "font/woff2";
    }
    if (extension == ".ico") {
        return "image/x-icon";
    }
    if (extension == ".fgbface") {
        // 模型二进制：页面 fetch 后交给 WebGL，不需要浏览器理解内容
        return "application/octet-stream";
    }
    return {}; // 未知类型一律不发，避免把配置文件、二进制当静态资源漏出去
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

bool is_v2_group(const params::Group& group) noexcept {
    return group.name_prefix.rfind("v2/", 0) == 0;
}

bool mode_allows(const std::string& params_mode, bool v2) noexcept {
    if (params_mode == "both") {
        return true;
    }
    return v2 ? params_mode != "v1" : params_mode == "v1";
}

bool is_native_face_param(std::size_t group_index, std::string_view name) noexcept {
    if (group_index == 0) {
        return true; // 88 个基础形状全部在 /tracking/face/v1 的 14..101 字节
    }
    if (group_index != 1) {
        return false;
    }
    // 0..13 字节对应的眼动视线、开合与瞳孔参数
    return name == "EyeX" || name == "EyeY" || name == "EyeLeftX" || name == "EyeLeftY" ||
           name == "EyeRightX" || name == "EyeRightY" || name == "EyeOpenLeft" ||
           name == "EyeOpenRight" || name == "EyeClosedLeft" || name == "EyeClosedRight" ||
           name == "PupilDilation" || name == "PupilDiameterLeft" ||
           name == "PupilDiameterRight" || name == "PupilDiameter";
}

#ifdef _WIN32
std::string wide_to_utf8(const wchar_t* text) {
    if (text == nullptr) {
        return {};
    }
    const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    out.resize(static_cast<std::size_t>(bytes - 1));
    return out;
}
#endif

// 路径给界面/日志用：Windows 上 path::string() 按 ANSI 代码页转，中文路径会变成 GBK
// 字节——写进 JSON 后浏览器判成非法 UTF-8，整条 WS 消息被丢、连接被断。统一走 UTF-8。
std::string path_to_utf8(const std::filesystem::path& path) {
    return fgb::paths::to_utf8(path);
}

// 导出对话框的建议文件名。选中存档时就用存档名：导出的文件在别处打开时一眼能认出是哪套；
// 否则带日期时间——连着导出两次不该在同一个名字上互相覆盖。
std::string calibration_export_name(const std::string& profile_name) {
    if (!profile_name.empty()) {
        return profile_name + ".ini";
    }
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "calibration-%04d%02d%02d-%02d%02d.ini",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                  local.tm_min);
    return buffer;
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

IpcServer::~IpcServer() {
    if (diag_thread_.joinable()) {
        diag_thread_.join(); // 先等后台打包结束，避免它和 stop() 抢 server_
    }
    updater_.reset(); // 更新线程：析构里 join，别让它在 server_ 停掉后还往外发
    stop();
}

bool IpcServer::start(std::uint16_t port, std::string& error) {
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

void IpcServer::build_hello(std::string& out) const {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("hello");
    writer.key("protocol").integer(1);
    writer.key("app").str("FaceGazeBridge");
    writer.key("version").str(fgb::version::full());
    writer.key("port").integer(static_cast<long long>(server_.port()));
    writer.obj_end();
}

void IpcServer::build_catalog(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("catalog");

    // 快照一次：引擎线程可能正在因为换头像重绑 router。
    // 用 bound_flags 而不是地址：只声明了 `<名>1/2/4` 的二进制参数没有主地址，
    // 用地址判空会在界面上把 PupilDilation / JawX 这类参数误标成"未绑定"。
    const RouterStatus router_status =
        ctx_.sink != nullptr ? ctx_.sink->status() : RouterStatus{};
    const std::vector<std::uint8_t> bound_flags =
        ctx_.sink != nullptr ? ctx_.sink->bound_flags() : std::vector<std::uint8_t>{};
    std::size_t index = 0;

    writer.key("names").arr_begin();
    for (const params::Group& group : params::groups()) {
        for (const params::ParamEntry& entry : group.entries) {
            std::string name{group.name_prefix};
            name.append(entry.name);
            writer.str(name);
            ++index;
        }
    }
    writer.arr_end();

    index = 0;
    writer.key("sent").arr_begin();
    const auto groups = params::groups();
    for (std::size_t g = 0; g < groups.size(); ++g) {
        const params::Group& group = groups[g];
        const bool allowed         = mode_allows(ctx_.params_mode, is_v2_group(group));
        for (const params::ParamEntry& entry : group.entries) {
            const bool bound = index < bound_flags.size() && bound_flags[index] != 0;
            const bool sent  = router_status.face_native
                                   ? is_native_face_param(g, entry.name)
                                   : (allowed && bound);
            writer.boolean(sent);
            ++index;
        }
    }
    writer.arr_end();

    writer.key("count").integer(static_cast<long long>(index));
    writer.obj_end();
}

void IpcServer::build_metrics(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();

    const EngineStats stats = ctx_.engine != nullptr ? ctx_.engine->stats() : EngineStats{};

    writer.key("source").str(ctx_.source_name);
    // 当前日志级别：设置页的下拉框要显示"真正在用的那一档"。以前只在用户自己改时
    // 才知道，重启（或 --verbose）之后下拉框和实际级别就对不上了。
    writer.key("log_level").str(level_name(log::level()));
    writer.key("source_ok").boolean(stats.frames_in > 0);
    writer.key("frames_in").integer(static_cast<long long>(stats.frames_in));
    writer.key("ticks").integer(static_cast<long long>(stats.ticks));
    writer.key("late_ticks").integer(static_cast<long long>(stats.late_ticks));
    writer.key("resumes").integer(static_cast<long long>(stats.resumes));
    writer.key("fps").num(last_fps_, 1);
    // 暂停状态必须由引擎说了算：页面自己记一个 bool 会在重连/多窗口时和真实状态打架
    writer.key("paused").boolean(ctx_.engine != nullptr && ctx_.engine->paused());

    // tick 工作时间：看引擎主循环本身有没有被某一路输出拖慢
    const TickStats::Snapshot work =
        ctx_.engine != nullptr ? ctx_.engine->tick_stats() : TickStats::Snapshot{};
    writer.key("tick_work");
    writer.obj_begin();
    writer.key("avg_us").num(work.avg_us, 3);
    writer.key("p50_us").num(work.p50_us, 3);
    writer.key("p95_us").num(work.p95_us, 3);
    writer.key("max_us").num(work.max_us, 3);
    writer.key("samples").integer(static_cast<long long>(work.samples));
    writer.obj_end();

    // 进程资源 1 Hz 采样：状态页要看到长跑里有没有内存/句柄增长
    const auto now = std::chrono::steady_clock::now();
    if (last_process_sample_.time_since_epoch().count() == 0 ||
        now - last_process_sample_ >= std::chrono::seconds(1)) {
        last_process_        = process_sampler_.sample();
        last_process_sample_ = now;
    }
    writer.key("process");
    writer.obj_begin();
    writer.key("cpu_percent").num(last_process_.cpu_percent, 1);
    writer.key("working_set_mb").num(last_process_.working_set_mb, 1);
    writer.key("handles").integer(static_cast<long long>(last_process_.handles));
    writer.obj_end();

    const RouterStatus router_status =
        ctx_.sink != nullptr ? ctx_.sink->status() : RouterStatus{};
    if (ctx_.sink != nullptr) {
        const SinkStats sink_stats = ctx_.sink->stats();
        writer.key("messages").integer(static_cast<long long>(sink_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(sink_stats.bytes));
    } else {
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.key("avatar_name").str(router_status.avatar_name);
    writer.key("avatar_id").str(router_status.avatar_id);
    writer.key("avatar_source").str(router_status.avatar_source);
    writer.key("bound_to_avatar").boolean(router_status.bound);
    writer.key("param_count").integer(static_cast<long long>(router_status.param_count));
    writer.key("target_count").integer(static_cast<long long>(router_status.target_count));
    writer.key("binary_count").integer(static_cast<long long>(router_status.binary_count));
    writer.key("matched").integer(static_cast<long long>(router_status.matched));

    writer.key("params_mode").str(ctx_.params_mode);
    writer.key("eye_mode").str(ctx_.eye_mode);
    writer.key("eye_angles").str(ctx_.eye_angles);
    writer.key("face_mode").str(ctx_.face_mode);
    // face_mode 是配置，face_native 是"这一帧实际走哪条"，两者在 auto 下可能不同
    writer.key("face_native").boolean(router_status.face_native);
    writer.key("face_native_known").boolean(router_status.face_native_known);
    // 眼动实际走哪条通道 / 角度取自哪儿：界面上"当前使用的是什么"直接读这几个
    writer.key("eye_blob").boolean(router_status.eye_blob);
    writer.key("eye_params").boolean(router_status.eye_params);
    writer.key("eye_endpoints").boolean(router_status.eye_endpoints);
    writer.key("eye_gaze_channel").boolean(router_status.eye_gaze_channel);
    writer.key("eye_angles_from_gaze").boolean(router_status.eye_angles_from_gaze);
    writer.key("clients").integer(static_cast<long long>(server_.ready_count()));

    // 每个模块实例的运行态。多实例时按 display_name 区分（与 --eye-source 用的是同一个名字）
    writer.key("modules").arr_begin();
    for (const RunningModule& module : ctx_.running_modules) {
        writer.obj_begin();
        writer.key("name").str(module.display_name);
        writer.key("module_id").str(module.module_id);
        writer.key("module_name").str(module.module_name);
        writer.key("state").str(module_state(module));

        // 模块自己报的错优先：它比"等待初始化超时"这类描述具体
        ModuleRuntimeStatus status;
        if (module.source != nullptr) {
            const auto runtime = module.source->module_status();
            if (runtime.has_value()) {
                status = *runtime;
            }
        }
        writer.key("error").str(status.error);
        writer.key("restarts").integer(static_cast<long long>(status.restarts));
        writer.key("alive").boolean(status.alive);
        writer.key("capabilities").integer(static_cast<long long>(status.capabilities));
        writer.key("host_process").boolean(module.host_process);
        writer.obj_end();
    }
    writer.arr_end();

    // 第二路输出（VMC）：界面上要能确认"确实发出去了多少"，否则联调只能靠猜
    writer.key("shm_out");
    writer.obj_begin();
    if (ctx_.shm_out != nullptr) {
        const SinkStats shm_stats = ctx_.shm_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("name").str(ctx_.shm_out->mapping_name());
        writer.key("messages").integer(static_cast<long long>(shm_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(shm_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("name").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("vmc_out");
    writer.obj_begin();
    if (ctx_.vmc_out != nullptr) {
        const SinkStats vmc_stats = ctx_.vmc_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("target").str(ctx_.vmc_out->target());
        writer.key("messages").integer(static_cast<long long>(vmc_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(vmc_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("target").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("ws_out");
    writer.obj_begin();
    if (ctx_.ws_out != nullptr) {
        const SinkStats ws_stats = ctx_.ws_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("listening").boolean(ctx_.ws_out->listening());
        writer.key("target").str("ws://127.0.0.1:" + std::to_string(ctx_.ws_out->port()) + "/ws");
        writer.key("clients").integer(static_cast<long long>(ctx_.ws_out->clients()));
        writer.key("messages").integer(static_cast<long long>(ws_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(ws_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("listening").boolean(false);
        writer.key("target").str("");
        writer.key("clients").integer(0);
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("udp_out");
    writer.obj_begin();
    if (ctx_.udp_out != nullptr) {
        const SinkStats udp_stats = ctx_.udp_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("target").str(ctx_.udp_out->target());
        writer.key("messages").integer(static_cast<long long>(udp_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(udp_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("target").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("openvr_out");
    writer.obj_begin();
    if (ctx_.openvr_out != nullptr) {
        const OpenVrSinkStatus ovr = ctx_.openvr_out->status();
        writer.key("enabled").boolean(ovr.enabled);
        writer.key("active").boolean(ovr.active);
        writer.key("steamvr_running").boolean(ovr.steamvr_running);
        writer.key("driver_registered").boolean(ovr.driver_registered);
        writer.key("driver_loaded").boolean(ovr.driver_loaded);
        writer.key("hmd_attached").boolean(ovr.hmd_attached);
        writer.key("native_gaze").boolean(ovr.native_gaze);
        writer.key("reason").str(openvr_no_data_code(ovr.reason));
        writer.key("reason_text").str(openvr_no_data_message(ovr.reason));
        writer.key("messages").integer(static_cast<long long>(ovr.messages));
        writer.key("errors").integer(static_cast<long long>(ovr.errors));
        writer.key("suppressed").integer(static_cast<long long>(ovr.suppressed));
        writer.key("driver_submitted").integer(static_cast<long long>(ovr.driver_submitted));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("active").boolean(false);
        writer.key("steamvr_running").boolean(false);
        writer.key("driver_registered").boolean(false);
        writer.key("driver_loaded").boolean(false);
        writer.key("hmd_attached").boolean(false);
        writer.key("native_gaze").boolean(false);
        writer.key("reason").str("disabled");
        writer.key("reason_text").str(openvr_no_data_message(OpenVrNoData::Disabled));
        writer.key("messages").integer(0);
        writer.key("errors").integer(0);
        writer.key("suppressed").integer(0);
        writer.key("driver_submitted").integer(0);
    }
    writer.obj_end();

    // 保存的输出设置（输出页表单用）。与上面的 *_out 是两回事：
    // 上面是"这次实际开了什么"，这里是"下次启动会按什么开"。
    writer.key("outputs");
    writer.obj_begin();
    writer.key("vrchat").str(
        config::format_target(ctx_.outputs.vrchat_host, ctx_.outputs.vrchat_port));
    writer.key("eye_mode").str(ctx_.outputs.eye_mode);
    writer.key("params_mode").str(ctx_.outputs.params_mode);
    writer.key("face_mode").str(ctx_.outputs.face_mode);
    writer.key("eye_endpoints").str(ctx_.outputs.eye_endpoints);
    writer.key("eye_angles").str(ctx_.outputs.eye_angles);
    writer.key("vrchat_enabled").boolean(ctx_.outputs.vrchat_enabled);
    writer.key("vmc_enabled").boolean(ctx_.outputs.vmc_enabled);
    writer.key("vmc_target").str(
        config::format_target(ctx_.outputs.vmc_host, ctx_.outputs.vmc_port));
    writer.key("shm_enabled").boolean(ctx_.outputs.shm_enabled);
    writer.key("shm_name").str(ctx_.outputs.shm_name);
    writer.key("ws_enabled").boolean(ctx_.outputs.ws_enabled);
    writer.key("ws_port").integer(static_cast<long long>(ctx_.outputs.ws_port));
    writer.key("ws_rate").integer(ctx_.outputs.ws_rate_hz);
    writer.key("ws_all").boolean(ctx_.outputs.ws_all_shapes);
    writer.key("udp_enabled").boolean(ctx_.outputs.udp_enabled);
    writer.key("udp_target").str(
        config::format_target(ctx_.outputs.udp_host, ctx_.outputs.udp_port));
    writer.key("udp_rate").integer(ctx_.outputs.udp_rate_hz);
    writer.key("openvr_enabled").boolean(ctx_.outputs.openvr_enabled);
    writer.key("openvr_rate").integer(ctx_.outputs.openvr_rate_hz);
    writer.obj_end();

    // 每个输入源的贡献：多源合并后，"谁在喂哪一路"必须看得见，
    // 否则用户只会看到"眼睛不动"，然后去怀疑滤波。
    writer.key("sources").arr_begin();
    if (ctx_.engine != nullptr) {
        for (const SourceReport& report : ctx_.engine->source_report()) {
            writer.obj_begin();
            writer.key("name").str(report.name);
            writer.key("frames").integer(static_cast<long long>(report.frames));
            // 每源帧率：界面按模块分开显示，不再只看一个总和
            const auto fps_it = source_fps_.find(report.name);
            writer.key("fps").num(fps_it != source_fps_.end() ? fps_it->second : 0.0, 1);
            writer.key("age_ms").num(static_cast<double>(report.age_ns) / 1'000'000.0);
            writer.key("fresh").boolean(report.fresh);
            writer.key("expression").boolean(report.used_expression);
            writer.key("eyes").boolean(report.used_eyes);
            writer.key("gaze").boolean(report.used_gaze);
            writer.key("head").boolean(report.used_head);
            writer.key("eyes_left").boolean(report.used_eyes_left);
            writer.key("eyes_right").boolean(report.used_eyes_right);
            writer.key("gaze_left").boolean(report.used_gaze_left);
            writer.key("gaze_right").boolean(report.used_gaze_right);
            writer.key("has_expression").boolean(report.provides_expression);
            writer.key("has_eyes").boolean(report.provides_eyes);
            writer.key("has_gaze").boolean(report.provides_gaze);
            writer.key("has_head").boolean(report.provides_head);
            writer.obj_end();
        }
    }
    writer.arr_end();

    writer.key("filter");
    writer.obj_begin();
    if (ctx_.filter != nullptr) {
        writer.key("available").boolean(true);
        writer.key("enabled").boolean(ctx_.filter->enabled());
        writer.key("min_cutoff").num(ctx_.filter->min_cutoff(), 2);
        writer.key("beta").num(ctx_.filter->beta(), 2);
    } else {
        writer.key("available").boolean(false);
        writer.key("enabled").boolean(false);
        writer.key("min_cutoff").num(0.0, 2);
        writer.key("beta").num(0.0, 2);
    }
    writer.obj_end();

    writer.obj_end();
}

void IpcServer::build_status(std::string& out) {
    // 状态消息 = {"type":"status"} + 指标
    std::string metrics;
    build_metrics(metrics);
    out.assign(R"({"type":"status",)");
    out.append(metrics, 1, metrics.size() - 1); // 跳过 metrics 自己的 '{'
}

void IpcServer::build_vrss(std::string& out) {
    vrss::WorkflowSnapshot snap;
    if (ctx_.vrss != nullptr) {
        snap = ctx_.vrss->snapshot();
    } else {
        snap.enabled = ctx_.outputs.vrss_enabled;
        snap.state   = ctx_.outputs.vrss_enabled ? "blocked" : "off";
        for (std::size_t i = 0; i < snap.steps.size(); ++i) {
            snap.steps[i].id = static_cast<vrss::StepId>(i);
        }
    }
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("vrss");
    writer.key("enabled").boolean(snap.enabled);
    writer.key("state").str(snap.state);

    writer.key("steps").arr_begin();
    for (const vrss::StepStatus& step : snap.steps) {
        writer.obj_begin();
        writer.key("id").str(vrss_step_id(step.id));
        writer.key("state").str(vrss_step_state(step.state));
        writer.key("detail").str(step.detail);
        writer.obj_end();
    }
    writer.arr_end();

    writer.key("provider");
    writer.obj_begin();
    writer.key("running").boolean(snap.provider.running);
    writer.key("registered").boolean(snap.provider.registered);
    writer.key("fresh").boolean(snap.provider.fresh);
    writer.key("pid").integer(snap.provider.pid);
    writer.key("consumer_count").integer(snap.provider.consumer_count);
    writer.key("sent").integer(static_cast<long long>(snap.provider.sent));
    writer.key("submit_failures").integer(static_cast<long long>(snap.provider.submit_failures));
    writer.key("delivery_state").str(snap.provider.delivery_state);
    writer.key("age_s").num(snap.provider.age_seconds, 2);
    writer.obj_end();

    writer.key("driver");
    writer.obj_begin();
    writer.key("nvidia").boolean(snap.driver.nvidia);
    writer.key("supported").boolean(snap.driver.supported);
    writer.key("experimental").boolean(snap.driver.experimental);
    writer.key("version").str(snap.driver.version);
    writer.key("contract").str(snap.driver.contract);
    writer.key("message").str(snap.driver.message);
    writer.obj_end();

    writer.key("setup");
    writer.obj_begin();
    writer.key("steamvr").boolean(snap.steamvr);
    writer.key("geometry").boolean(snap.geometry);
    writer.key("admin").boolean(snap.admin);
    writer.key("vrchat_running").boolean(snap.vrchat_running);
    writer.obj_end();

    // 无 EDID 头显的持久身份：页面要能看出"到底写没写、要不要重启 Steam"，
    // 否则用户只会看到 consumer 一直是 0。
    writer.key("auto_start").boolean(snap.auto_start);
    writer.key("persist_identity").boolean(snap.persist_identity);
    writer.key("identity");
    writer.obj_begin();
    writer.key("set").boolean(snap.identity.set);
    writer.key("ours").boolean(snap.identity.ours);
    writer.key("vendor").integer(static_cast<long long>(snap.identity.vendor));
    writer.key("product").integer(static_cast<long long>(snap.identity.product));
    writer.key("steam_restart_required").boolean(snap.identity.steam_restart_required);
    writer.key("source").str(snap.identity_source);
    writer.key("error").str(snap.identity.error);
    writer.obj_end();

    writer.key("calibration");
    writer.obj_begin();
    writer.key("port").integer(static_cast<long long>(ctx_.outputs.vrss_port));
    writer.key("rate").integer(ctx_.outputs.vrss_rate_hz);
    writer.key("area").num(ctx_.outputs.vrss_area_percent, 1);
    writer.key("x_gain").num(ctx_.outputs.vrss_x_gain, 3);
    writer.key("y_gain").num(ctx_.outputs.vrss_y_gain, 3);
    writer.key("x_offset").num(ctx_.outputs.vrss_x_offset, 3);
    writer.key("y_offset").num(ctx_.outputs.vrss_y_offset, 3);
    writer.key("stereo_offset").num(ctx_.outputs.vrss_stereo_offset, 3);
    writer.key("y_invert").boolean(ctx_.outputs.vrss_y_invert);
    writer.key("auto_launch_vrchat").boolean(ctx_.outputs.vrss_auto_launch_vrchat);
    writer.key("allow_source_points").boolean(ctx_.outputs.vrss_allow_source_points);
    writer.obj_end();

    // 当前注视点处在哪个空间：标定生效后，页面要把手工微调置灰（两套一起用等于校准两次）
    writer.key("point_space")
        .str(gaze_space_name(ctx_.engine != nullptr ? ctx_.engine->current_gaze().space
                                                    : GazeSpace::source));

    writer.key("sink");
    writer.obj_begin();
    if (ctx_.vrss_out != nullptr) {
        const VrssSinkStatus sink = ctx_.vrss_out->status();
        writer.key("enabled").boolean(sink.enabled);
        writer.key("messages").integer(static_cast<long long>(sink.messages));
        writer.key("errors").integer(static_cast<long long>(sink.errors));
        writer.key("suppressed").integer(static_cast<long long>(sink.suppressed));
        writer.key("no_data").integer(static_cast<long long>(sink.no_data));
        writer.key("reason").str(vrss_no_data_code(sink.reason));
        writer.key("message").str(vrss_no_data_message(sink.reason));
        writer.key("ndc").arr_begin();
        for (float v : sink.ndc) {
            writer.num(v, 3);
        }
        writer.arr_end();
        writer.key("ndc_age_s")
            .num(sink.ndc_ts_ns == 0
                     ? -1.0
                     : static_cast<double>(clock::now_ns() - sink.ndc_ts_ns) / 1e9,
                 2);
    } else {
        writer.key("message").str("VRSS 注视输出没有启动（引擎启动时未启用）");
    }
    writer.obj_end();

    writer.key("last_error").str(snap.last_error.empty() ? snap.provider.last_error : snap.last_error);
    writer.key("area_state").str(snap.area_state);
    writer.key("area_detail").str(snap.area_detail);
    writer.obj_end();
}

void IpcServer::build_gaze_calib(std::string& out) {
    gaze_calib::Status snap;
    if (ctx_.gaze_calib != nullptr) {
        snap = ctx_.gaze_calib->status();
    }
    const GazeProfile profile = ctx_.engine != nullptr ? ctx_.engine->gaze_profile() : GazeProfile{};
    // 引擎是唯一事实来源；但刚标定完、热加载还没走完的那几百毫秒里，
    // 会话自己的结果比"未标定"更接近真相，先拿它兜一下。
    const bool use_session_fallback = !profile.ready() && snap.profile_version != 0;
    const GazeProjection projection =
        ctx_.engine != nullptr ? ctx_.engine->gaze_projection() : GazeProjection{};

    // 当前生效的角度粗调（calibration.ini [eye]）：与档案里记的比对，
    // 决定"标定后被改过"的提示要不要亮。仿射是建在它之上的。
    EyeAngleTrim trim;
    if (ctx_.calib != nullptr) {
        const params::CalibrationProfile coarse = ctx_.calib->profile();
        trim.active   = coarse.has_eye;
        trim.gain_x   = coarse.eye_gain_x;
        trim.gain_y   = coarse.eye_gain_y;
        trim.center_x = coarse.eye_center_x;
        trim.center_y = coarse.eye_center_y;
    }

    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("gaze_calib");
    writer.key("state").str(gaze_calib::state_name(snap.state));
    writer.key("target").integer(static_cast<long long>(snap.target));
    writer.key("target_count").integer(static_cast<long long>(gaze_calib::kTargetCount));
    // 点位范围：wide（外环 32°）/ narrow（外环 20°）。界面顶着一个下拉框，
    // 状态消息里必须带上当前值，否则多标签页/重连后下拉框会显示成默认项。
    writer.key("span").str(gaze_calib::span_name(
        ctx_.gaze_calib != nullptr ? ctx_.gaze_calib->span() : gaze_calib::Span::wide));
    writer.key("done").integer(static_cast<long long>(snap.done));
    writer.key("samples").integer(static_cast<long long>(snap.samples));
    writer.key("needed").integer(static_cast<long long>(snap.needed));
    writer.key("progress").num(static_cast<double>(snap.progress), 3);
    writer.key("message").str(snap.message);
    writer.key("profile_version")
        .integer(static_cast<long long>(use_session_fallback ? snap.profile_version
                                                            : profile.version));
    writer.key("residual").num(static_cast<double>(use_session_fallback ? snap.residual
                                                                       : profile.residual_p95),
                               4);
    writer.key("source_kind").str(gaze_source_kind_name(profile.source_kind));
    writer.key("created_utc").str(profile.created_utc);
    writer.key("hmd_identity").str(profile.hmd_identity);
    writer.key("ready").boolean(profile.ready() || use_session_fallback);
    writer.key("geometry").boolean(projection.valid);
    // match / stale / unknown：unknown 是"旧档案没记指纹"，不是"没问题"
    writer.key("eye_trim").str(trim_state_name(trim_state(profile, trim)));
    // 档案里记的粗调数值：让"过期"可核对——把这里和上面四行滑杆对一眼就知道差在哪。
    // 没有 null 的写法，旧档案用 known=false 表达（数字照写 0，前端不看）。
    writer.key("eye_trim_saved").obj_begin();
    writer.key("known").boolean(profile.have_trim);
    writer.key("active").boolean(profile.trim.active);
    writer.key("gain_x").num(static_cast<double>(profile.trim.gain_x), 3);
    writer.key("gain_y").num(static_cast<double>(profile.trim.gain_y), 3);
    writer.key("center_x").num(static_cast<double>(profile.trim.center_x), 2);
    writer.key("center_y").num(static_cast<double>(profile.trim.center_y), 2);
    writer.obj_end();
    // 当前注视点在哪个空间：用户最想知道的"现在到底有没有可用位置"
    writer.key("point_space")
        .str(ctx_.engine != nullptr ? gaze_space_name(ctx_.engine->current_gaze().space)
                                    : "source");
    // 探针：头显里那两个点是否在显示，以及它自己的一句话（没有可用注视点时会说原因）
    writer.key("probe_active").boolean(ctx_.gaze_probe != nullptr && ctx_.gaze_probe->active());
    writer.key("probe_message")
        .str(ctx_.gaze_probe != nullptr ? ctx_.gaze_probe->message() : std::string{});
    writer.obj_end();
}

void IpcServer::build_gaze(std::string& out) {
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();
    const GazeState gaze  = ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{};

    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("gaze");
    writer.key("ts_ns").integer(static_cast<long long>(gaze.ts_ns));
    writer.key("capture_ts_ns").integer(static_cast<long long>(gaze.capture_ts_ns));
    writer.key("valid").boolean(gaze.valid);
    // 眼原点还没有建模（FaceFrame 只带方向）；先固定 0，别假装有世界坐标
    writer.key("origin_local").arr_begin();
    writer.num(0.0, 3);
    writer.num(0.0, 3);
    writer.num(0.0, 3);
    writer.arr_end();
    writer.key("dir_local").arr_begin();
    writer.num(gaze.dir_local.x, 3);
    writer.num(gaze.dir_local.y, 3);
    writer.num(gaze.dir_local.z, 3);
    writer.arr_end();
    writer.key("left_valid").boolean(gaze.left_valid);
    writer.key("right_valid").boolean(gaze.right_valid);
    writer.key("left_dir_local").arr_begin();
    writer.num(gaze.left_dir_local.x, 3);
    writer.num(gaze.left_dir_local.y, 3);
    writer.num(gaze.left_dir_local.z, 3);
    writer.arr_end();
    writer.key("right_dir_local").arr_begin();
    writer.num(gaze.right_dir_local.x, 3);
    writer.num(gaze.right_dir_local.y, 3);
    writer.num(gaze.right_dir_local.z, 3);
    writer.arr_end();
    // 逐眼角度由引擎算好（与 dir_local 同一约定），客户端不要自己反算
    writer.key("left_pitch_deg").num(gaze.left_pitch_deg, 3);
    writer.key("left_yaw_deg").num(gaze.left_yaw_deg, 3);
    writer.key("right_pitch_deg").num(gaze.right_pitch_deg, 3);
    writer.key("right_yaw_deg").num(gaze.right_yaw_deg, 3);
    writer.key("point2d_valid").boolean(gaze.point2d_valid);
    // 逐眼点有效性：只给 2D 点的源 left/right_valid 为假，这几个字段才是真信号
    writer.key("left_point_valid").boolean(gaze.left_point_valid);
    writer.key("right_point_valid").boolean(gaze.right_point_valid);
    // 点的坐标系（ADR-0042 §3）：viewport = 该眼视口归一化（模块声明或几何投影）；
    // calibrated = 过 FGB 拟合映射；source = 来源原始坐标，只能展示/看趋势
    writer.key("point_space").str(gaze_space_name(gaze.space));
    // 方向的口径单独报：点型来源没有角度模型，点能校准而方向不能，
    // 界面要能说出"方向还是原始的"，而不是让两行看起来同源。
    writer.key("dir_space").str(gaze_dir_space_name(gaze.dir_space));
    // 标定前的原始点 + 饱和标记：来源到不了 [0,1] 时，这是判断"边缘为什么不动"的唯一依据
    writer.key("raw_point_valid").boolean(gaze.raw_point_valid);
    writer.key("raw_left_point").arr_begin();
    writer.num(gaze.raw_left_point_2d.x, 4);
    writer.num(gaze.raw_left_point_2d.y, 4);
    writer.arr_end();
    writer.key("raw_right_point").arr_begin();
    writer.num(gaze.raw_right_point_2d.x, 4);
    writer.num(gaze.raw_right_point_2d.y, 4);
    writer.arr_end();
    writer.key("saturated").boolean(gaze.saturated);
    // 闭眼期间这一帧的位置是保持值：点不动时能分清"卡住"和"在眨眼"
    writer.key("blink_hold").boolean(gaze.blink_hold);
    writer.key("profile_version")
        .integer(static_cast<long long>(gaze.profile_version));
    writer.key("residual").num(static_cast<double>(gaze.residual), 4);
    writer.key("geometry_missing").boolean(gaze.geometry_missing);
    writer.key("left_point_2d").arr_begin();
    writer.num(gaze.left_point_2d.x, 4);
    writer.num(gaze.left_point_2d.y, 4);
    writer.arr_end();
    writer.key("right_point_2d").arr_begin();
    writer.num(gaze.right_point_2d.x, 4);
    writer.num(gaze.right_point_2d.y, 4);
    writer.arr_end();
    writer.key("pitch_deg").num(gaze.pitch_deg, 3);
    writer.key("yaw_deg").num(gaze.yaw_deg, 3);
    writer.key("vergence_distance").num(gaze.vergence_m, 3);
    writer.key("confidence").num(gaze.confidence, 3);
    writer.key("fixation").boolean(gaze.fixation);
    writer.key("fixation_ms").num(gaze.fixation_ms, 1);
    writer.key("saccade_vel_deg_s").num(gaze.saccade_vel_deg_s, 1);

    // 逐通道来源：状态页要显示"注视来自哪个实例、多久前"。源名在合并层的 report 里。
    std::string gaze_source;
    std::uint64_t gaze_age_ms = 0;
    // 没有可用注视时给一个原因：用户分不清"模块根本没给方向"和"给了但断了"。
    // 只按能力位与年龄判，不猜引擎内部为什么没产出。
    std::string nodata_reason   = "none";
    std::uint64_t nodata_age_ms = 0;
    const bool no_gaze_at_all = !gaze.valid && !gaze.left_point_valid && !gaze.right_point_valid;
    if (ctx_.engine != nullptr) {
        constexpr std::uint64_t kGazeFreshMs = 500;
        bool any_capability = false;
        bool any_gaze       = false;
        bool any_fresh_gaze = false;
        for (const SourceReport& report : ctx_.engine->source_report()) {
            if (report.used_gaze) {
                gaze_source = report.name;
                gaze_age_ms = report.age_ns / 1'000'000ULL;
            }
            if (!report.provides_gaze && !report.provides_eyes) {
                continue;
            }
            any_capability = true;
            const std::uint64_t age_ms = report.age_ns / 1'000'000ULL;
            nodata_age_ms              = std::max(nodata_age_ms, age_ms);
            if (report.provides_gaze) {
                any_gaze       = true;
                any_fresh_gaze = any_fresh_gaze || age_ms < kGazeFreshMs;
            }
        }
        if (no_gaze_at_all) {
            if (!any_capability) {
                nodata_reason = "no_source";
            } else if (any_gaze && !any_fresh_gaze) {
                nodata_reason = "stale";
            } else {
                nodata_reason = "no_direction";
            }
        }
    }
    writer.key("source").str(gaze_source);
    writer.key("source_age_ms").integer(static_cast<long long>(gaze_age_ms));
    writer.key("nodata").str(nodata_reason);
    writer.key("nodata_age_ms").integer(static_cast<long long>(nodata_age_ms));
    writer.key("source_id").integer(static_cast<long long>(gaze.source));
    writer.key("source_mask").integer(static_cast<long long>(gaze.source_mask));
    writer.key("left_source").integer(static_cast<long long>(gaze.left_source));
    writer.key("right_source").integer(static_cast<long long>(gaze.right_source));
    writer.key("left_capture_ts_ns")
        .integer(static_cast<long long>(gaze.left_capture_ts_ns));
    writer.key("right_capture_ts_ns")
        .integer(static_cast<long long>(gaze.right_capture_ts_ns));
    if (frame.hasHeadPose) {
        writer.key("head_pose").obj_begin();
        writer.key("q").arr_begin();
        writer.num(frame.headRotLocal.x, 3);
        writer.num(frame.headRotLocal.y, 3);
        writer.num(frame.headRotLocal.z, 3);
        writer.num(frame.headRotLocal.w, 3);
        writer.arr_end();
        writer.key("p").arr_begin();
        writer.num(frame.headPosLocal.x, 3);
        writer.num(frame.headPosLocal.y, 3);
        writer.num(frame.headPosLocal.z, 3);
        writer.arr_end();
        writer.obj_end();
    }
    writer.obj_end();
}

void IpcServer::build_params(std::string& out) {
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();
    // 参数页展示的必须是"真正发出去的值"：眼动角度来源选了 gaze 就得带上规范注视，
    // 否则标定之后页面的数字和 VRChat 实际收到的对不上（ADR-0042 P1.6）。
    const GazeState gaze = ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{};
    const bool use_gaze  = ctx_.eye_angles != "eyes";
    const params::EvalContext eval{frame, 30.0f, use_gaze ? &gaze : nullptr};

    out.clear();
    out.reserve(params::kMaxParamCount * 8);
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("params");
    writer.key("values").arr_begin();
    for (const params::Group& group : params::groups()) {
        for (const params::ParamEntry& entry : group.entries) {
            writer.num(static_cast<double>(entry.eval(eval)), 3);
        }
    }
    writer.arr_end();
    writer.obj_end();
}

// 校准档案全量。88 个形状一次给全（约 4 KB），页面自己在本地过滤/搜索：
// 按需分页会让"拖动滑杆的下一帧"多一次往返，实时感就没了。
void IpcServer::build_calibration(std::string& out) {
    out.clear();
    const params::CalibrationProfile profile =
        ctx_.calib != nullptr ? ctx_.calib->profile() : params::CalibrationProfile{};
    const bool available = ctx_.calib != nullptr;

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("calibration");
    writer.key("available").boolean(available);
    writer.key("path").str(path_to_utf8(ctx_.calib_path));
    // 默认"启动档案"的路径；「默认存档」那份内容自己的文件另有其址，
    // 见 calibration_profiles 的 default_path（ADR-0054）
    writer.key("default_path").str(path_to_utf8(params::default_calibration_path()));
    // dirty 是"内存里的档案和磁盘上的不一样"：界面据此决定要不要提示未保存
    writer.key("dirty").boolean(available && profile != saved_profile_);
    writer.key("loaded").boolean(calib_loaded_);
    writer.key("active").integer(static_cast<long long>(profile.active_shape_count()));

    writer.key("shapes").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        const params::ShapeRange& range = profile.shapes[i];
        writer.obj_begin();
        writer.key("name").str(shape_name(static_cast<Shape>(i)));
        writer.key("lo").num(static_cast<double>(range.lo), 4);
        writer.key("hi").num(static_cast<double>(range.hi), 4);
        writer.key("active").boolean(range.active);
        // 曲线只给文字形式 + 阈值：界面据此画缩略图和选中态，不需要理解枚举值
        writer.key("curve").str(params::curve_to_text(range.curve));
        writer.key("curve_param").num(static_cast<double>(range.curve_param), 3);
        writer.obj_end();
    }
    writer.arr_end();

    // 自定义曲线槽。空槽给空串，界面按槽号索引，不用再猜"这一条是不是存在"。
    writer.key("curves").arr_begin();
    for (const params::CurveShape& curve : profile.custom_curves) {
        if (curve.count < 2) {
            writer.str("");
            continue;
        }
        std::string line;
        for (std::size_t p = 0; p < curve.count; ++p) {
            if (p != 0) {
                line += ' ';
            }
            char point[32];
            std::snprintf(point, sizeof(point), "%.3f,%.3f",
                          static_cast<double>(curve.points[p].x),
                          static_cast<double>(curve.points[p].y));
            line += point;
        }
        writer.str(line);
    }
    writer.arr_end();

    writer.key("eye").obj_begin();
    writer.key("active").boolean(profile.has_eye);
    writer.key("gain_x").num(static_cast<double>(profile.eye_gain_x), 3);
    writer.key("gain_y").num(static_cast<double>(profile.eye_gain_y), 3);
    writer.key("center_x").num(static_cast<double>(profile.eye_center_x), 3);
    writer.key("center_y").num(static_cast<double>(profile.eye_center_y), 3);
    // 眼睑两项：不依赖 has_eye（视线校准开关），只调它们也能立刻见效
    writer.key("eyelid_gain").num(static_cast<double>(profile.eyelid_gain), 3);
    writer.key("eyelid_lo").num(static_cast<double>(profile.eyelid_lo), 3);
    writer.key("eyelid_sep").num(static_cast<double>(profile.eyelid_sep), 2);
    writer.obj_end();

    writer.key("linkages").obj_begin();
    for (const params::LinkageSpec& spec : params::linkage_specs()) {
        writer.key(spec.key).boolean(profile.*(spec.member));
    }
    writer.obj_end();

    writer.obj_end();
}

// 命名校准存档清单。刻意不给 active：校准是 88 条滑杆实时改的，任何一次拖动都会
// 让"当前等于某个存档"失效，而为了这个字段每帧重读所有存档并不值得；界面按选中项操作即可。
// 给的是 selected：上次在下拉里选中哪一份（存在 settings.ini 里）。它不是"当前内容等于谁"，
// 只是"这个文件是保存目标"——用户重开软件时下拉应该停在它上面，而不是弹回默认存档。
void IpcServer::build_calibration_profiles(std::string& out) const {
    out.clear();
    std::vector<params::CalibrationArchive> archives;
    std::string error;
    if (!ctx_.calib_archives_dir.empty()) {
        params::list_calibration_archives(ctx_.calib_archives_dir, archives, error);
    } else {
        error = "存档目录不可用";
    }

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("calibration_profiles");
    writer.key("available").boolean(!ctx_.calib_archives_dir.empty());
    writer.key("dir").str(path_to_utf8(ctx_.calib_archives_dir));
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.key("profiles").arr_begin();
    for (const params::CalibrationArchive& archive : archives) {
        writer.str(archive.name);
    }
    writer.arr_end();
    // 上次选中的存档（settings.ini 里记着）：界面首次打开时按下拉停在这一项。
    // 只在清单里确实存在时才认，存档被外部删掉后不该再指着一个不存在的名字。
    std::string selected;
    for (const params::CalibrationArchive& archive : archives) {
        if (archive.name == ctx_.settings.calibration_archive) {
            selected = archive.name;
            break;
        }
    }
    writer.key("selected").str(selected);
    // 与 profiles 同序：界面要在路径那一行显示"当前选中的是哪个文件"
    writer.key("paths").arr_begin();
    for (const params::CalibrationArchive& archive : archives) {
        writer.str(path_to_utf8(archive.path));
    }
    writer.arr_end();
    // 「默认存档」的落点（ADR-0054）：calibration.ini 是启动镜像，应用命名存档会被覆盖，
    // 默认存档本身存在这份文件里。界面选中「默认存档」时路径行显示它。
    writer.key("default_path").str(path_to_utf8(calib_default_slot()));
    writer.obj_end();
}

void IpcServer::broadcast_calibration_profiles() {
    std::string message;
    build_calibration_profiles(message);
    server_.broadcast(message);
}

// 校准页的 30 Hz 预览：raw 是校准前的原始值，out 是校准+滤波之后真正发出去的值。
// 两个都给，是为了让用户看清"我这一条 lo/hi 把原始值压到了哪里"，
// 只给一个的话，滑杆调错时页面和 VRChat 里的差别没人能解释。
void IpcServer::build_preview(std::string& out) {
    out.clear();
    params::PreviewFrame raw;
    const bool have_raw = ctx_.preview != nullptr && ctx_.preview->latest(raw);
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("preview");
    writer.key("seq").integer(static_cast<long long>(have_raw ? raw.sequence : frame.sequence));
    writer.key("raw_valid").boolean(have_raw && raw.valid);

    writer.key("raw").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        writer.num(static_cast<double>(have_raw ? raw.shapes[i] : 0.0f), 4);
    }
    writer.arr_end();

    writer.key("out").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        writer.num(static_cast<double>(frame.shapes[i]), 4);
    }
    writer.arr_end();

    writer.key("eye").obj_begin();
    writer.key("valid").boolean(have_raw && raw.eyes_valid);
    writer.key("open_l").num(static_cast<double>(have_raw ? raw.openness_l : 1.0f), 3);
    writer.key("open_r").num(static_cast<double>(have_raw ? raw.openness_r : 1.0f), 3);
    writer.key("x").num(static_cast<double>(have_raw ? raw.gaze_x_deg : 0.0f), 2);
    writer.key("y").num(static_cast<double>(have_raw ? raw.gaze_y_deg : 0.0f), 2);
    // 校准后的角度（左右平均 + 逐眼 + 校准睁眼度 + 瞳孔），供校准数值与 3D 预览共用
    writer.key("out_valid").boolean(frame.eyes.any_valid());
    writer.key("out_open_l").num(static_cast<double>(frame.eyes.left.openness), 3);
    writer.key("out_open_r").num(static_cast<double>(frame.eyes.right.openness), 3);
    writer.key("out_lx").num(static_cast<double>(frame.eyes.left.gazePitchYawDeg.y), 2);
    writer.key("out_ly").num(static_cast<double>(frame.eyes.left.gazePitchYawDeg.x), 2);
    writer.key("out_rx").num(static_cast<double>(frame.eyes.right.gazePitchYawDeg.y), 2);
    writer.key("out_ry").num(static_cast<double>(frame.eyes.right.gazePitchYawDeg.x), 2);
    writer.key("pupil_l").num(
        static_cast<double>(frame.eyes.left.pupilValid ? frame.eyes.left.pupilDiameterMm : 0.0f), 2);
    writer.key("pupil_r").num(
        static_cast<double>(frame.eyes.right.pupilValid ? frame.eyes.right.pupilDiameterMm : 0.0f), 2);
    writer.key("pupil_dl").num(
        static_cast<double>(frame.eyes.left.pupilValid ? frame.eyes.left.pupilDilation : 0.0f), 3);
    writer.key("pupil_dr").num(
        static_cast<double>(frame.eyes.right.pupilValid ? frame.eyes.right.pupilDilation : 0.0f), 3);
    writer.key("out_x").num(
        static_cast<double>(0.5f * (frame.eyes.left.gazePitchYawDeg.y +
                                    frame.eyes.right.gazePitchYawDeg.y)), 2);
    writer.key("out_y").num(
        static_cast<double>(0.5f * (frame.eyes.left.gazePitchYawDeg.x +
                                    frame.eyes.right.gazePitchYawDeg.x)), 2);
    writer.obj_end();

    writer.obj_end();
}

// SteamVR 状态是后台线程算出来的：这里只读快照，绝不在主循环里调 OpenVR。
void IpcServer::build_steamvr(std::string& out) const {
    out.clear();
    const steamvr::Status status =
        steamvr_ != nullptr ? steamvr_->snapshot() : steamvr::Status{};

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("steamvr");
    writer.key("available").boolean(steamvr_ != nullptr);
    writer.key("state").str(steamvr::state_name(status.state));
    writer.key("ok").boolean(status.ok);
    writer.key("reason").str(status.reason.empty() ? "not_checked" : status.reason);
    writer.key("detail").str(status.detail);
    writer.key("action").str(status.action.empty() ? "refresh" : status.action);
    writer.key("busy").boolean(steamvr_ != nullptr && steamvr_->busy());
    writer.key("runtime_found").boolean(status.runtime_found);
    writer.key("steamvr_running").boolean(status.steamvr_running);
    writer.key("registered").boolean(status.registered);
    writer.key("autolaunch").boolean(status.autolaunch);
    // 配套开关存在 outputs.ini 里（不是 SteamVR 的状态）：注册项状态由 SteamVR 读回，
    // 这个值只能由我们自己回答，界面据此渲染「SteamVR 退出后自动退出」那一行。
    writer.key("exit_with_steamvr").boolean(ctx_.outputs.steamvr_exit_with_steamvr);
    writer.key("runtime_dir").str(status.runtime_dir);
    writer.key("manifest_path").str(status.manifest_path);
    writer.key("binary_path").str(status.binary_path);
    writer.key("app_key").str(status.app_key);
    writer.obj_end();
}

void IpcServer::build_output_profiles(std::string& out) const {
    out.clear();
    std::vector<config::OutputProfile> profiles;
    std::string error;

    std::string active;
    if (!ctx_.outputs_profiles_dir.empty() &&
        config::list_output_profiles(ctx_.outputs_profiles_dir, profiles, error)) {
        // 不额外记"当前预设"：和保存值逐字段比较，用户手改后自然回到"自定义"
        for (const config::OutputProfile& profile : profiles) {
            config::OutputOptions options;
            std::string name;
            if (config::load_output_profile(profile.path, options, name, error) &&
                options == ctx_.outputs) {
                active = name;
                break;
            }
        }
    }

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("outputs_profiles");
    writer.key("dir").str(path_to_utf8(ctx_.outputs_profiles_dir));
    writer.key("active").str(active);
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.key("profiles").arr_begin();
    for (const config::OutputProfile& profile : profiles) {
        writer.str(profile.name);
    }
    writer.arr_end();
    writer.obj_end();
}

void IpcServer::broadcast_output_profiles() {
    std::string message;
    build_output_profiles(message);
    server_.broadcast(message);
}

void IpcServer::build_update(std::string& out) const {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("update");
    if (updater_ == nullptr) {
        // 没有用户数据目录（LOCALAPPDATA 缺失）：明确说不可用，别让界面一直转圈
        writer.key("state").str("idle");
        writer.key("ok").boolean(false);
        writer.key("current").str(fgb::version::full());
        writer.key("available").boolean(false);
        writer.key("eligible").boolean(false);
        writer.key("error").str("更新不可用（没有用户数据目录）");
        writer.obj_end();
        return;
    }
    const update::Snapshot snap = updater_->snapshot();
    writer.key("state").str(update::stage_name(snap.stage));
    // ok 保留给老界面（它只看 ok/available）：只有"检查失败"才叫不 ok
    writer.key("ok").boolean(snap.stage != update::Stage::failed);
    writer.key("current").str(snap.current.empty() ? fgb::version::full() : snap.current);
    writer.key("tag").str(snap.tag);
    writer.key("latest").str(snap.latest);
    writer.key("name").str(snap.name);
    writer.key("url").str(snap.page_url);
    writer.key("available").boolean(snap.available);
    writer.key("eligible").boolean(snap.eligible);
    writer.key("skipped").boolean(snap.skipped);
    writer.key("progress").obj_begin();
    writer.key("received").integer(static_cast<long long>(snap.received));
    writer.key("total").integer(static_cast<long long>(snap.total));
    writer.obj_end();
    if (snap.staged.valid) {
        writer.key("staged").obj_begin();
        writer.key("version").str(snap.staged.version);
        writer.key("size").integer(static_cast<long long>(snap.staged.size));
        writer.obj_end();
    }
    if (!snap.error.empty()) {
        writer.key("error").str(snap.error);
    }
    writer.obj_end();
}

void IpcServer::broadcast_update() {
    std::string message;
    build_update(message);
    server_.broadcast(message);
}

void IpcServer::tick_auto_update() {
    if (updater_ == nullptr) {
        return;
    }
    if (!auto_update_kicked_ && ctx_.auto_update &&
        std::chrono::steady_clock::now() >= auto_update_due_) {
        auto_update_kicked_ = true;
        // manual=false：管理器自己按 update.ini 的 next_check_at 判断该不该查
        updater_->start_check(update::kDefaultUpdateUrl, false);
    }
    update::Snapshot snapshot;
    if (updater_->take(snapshot)) {
        broadcast_update();
    }
}

void IpcServer::start_diagnostics_export(const std::filesystem::path& output, bool reveal) {
    if (diag_running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (diag_thread_.joinable()) {
        diag_thread_.join();
    }

    diagnostics::BundleRequest request;
    // 默认路径只生成一次：打包含义是"构建前定名"，否则跨秒时返回路径会和
    // build_bundle 内部再生成的名字差一秒
    request.output  = output.empty() ? diagnostics::default_bundle_path() : output;
    request.exe_dir = ctx_.exe_dir;
    request.version = fgb::version::full();

    diag_thread_ = std::thread([this, request, reveal] {
        std::string error;
        const bool ok = diagnostics::build_bundle(request, error);

        std::string message;
        JsonWriter writer{message};
        writer.obj_begin();
        writer.key("type").str("diagnostics");
        writer.key("ok").boolean(ok);
        writer.key("path").str(ok ? path_to_utf8(request.output) : std::string{});
        if (!error.empty()) {
            writer.key("error").str(error);
        }
        writer.obj_end();

        {
            std::lock_guard<std::mutex> lock(diag_mutex_);
            diag_result_         = std::move(message);
            diag_result_pending_ = true;
            // 只有界面点「导出」才要求弹目录；探针/脚本给了显式路径时不打扰桌面
            if (ok && reveal) {
                diag_reveal_path_    = request.output;
                diag_reveal_pending_ = true;
            }
        }
        diag_running_.store(false, std::memory_order_release);
        if (ok) {
            FGB_INFO(kTag, "诊断包已导出：%s", path_to_utf8(request.output).c_str());
        } else {
            FGB_WARN(kTag, "诊断包导出失败：%s", error.c_str());
        }
    });
}

void IpcServer::broadcast_calibration() {
    std::string message;
    build_calibration(message);
    server_.broadcast(message);
}

// 单个实例的运行态。界面上的红点必须配一句人话，
// 所以这里只回有限几种状态，细节靠 modules[].error。
const char* IpcServer::module_state(const RunningModule& module) const noexcept {
    if (module.source == nullptr) {
        return "external"; // 模块不归我们管（例如 --module-dll 手工指定）
    }
    const auto status = module.source->module_status();
    if (!status.has_value()) {
        return "external";
    }
    // 模块自己报了错就是故障，哪怕进程还活着（它在重试）
    if (!status->error.empty()) {
        return "error";
    }
    if (status->frames > 0 && status->alive) {
        return "active";
    }
    return status->alive ? "starting" : "stopped";
}

void IpcServer::build_modules(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("modules");

    const vrcft::ModuleRegistry* registry = ctx_.modules;
    writer.key("active").str(ctx_.active_module_id);
    writer.key("store").str(registry != nullptr ? path_to_utf8(registry->store_dir())
                                               : std::string{});
    writer.key("state_path")
        .str(registry != nullptr ? path_to_utf8(registry->state_path()) : std::string{});
    writer.key("picking").boolean(picker_ != nullptr && picker_->running.load());
    // 这个字段描述的是"注册表中的选择是否有对应实例在跑"，不是某个实例的状态
    const bool selected_running =
        !ctx_.active_module_id.empty() &&
        std::any_of(ctx_.running_modules.begin(), ctx_.running_modules.end(),
                    [this](const RunningModule& module) {
                        return module.module_id == ctx_.active_module_id;
                    });
    writer.key("state").str(selected_running ? "active" : (ctx_.active_module_id.empty() ? "none" : "installed"));

    // 配置的实例是否都真的在跑。名字是 "vrcft:face" / "native:gaze"，
    // 这里按 module_id + 后缀匹配，不依赖实例顺序。
    bool instances_match = true;
    if (registry != nullptr) {
        for (const vrcft::ModuleInstance& instance : registry->instances()) {
            const vrcft::ModuleInfo* module = registry->find(instance.module_id);
            // 引擎启动时同样会跳过这些实例，不该因为它们永远提示"配置已变更"
            if (module == nullptr || !module->enabled || module->broken) {
                continue;
            }
            // host_process 只对原生模块有意义：VRCFT 实例永远跑在 ModuleProcess.exe 里，
            // 配置里残留的 true 不代表加载方式不同，拿它比较会让提示永远消不掉。
            const bool native = module->kind == vrcft::ModuleKind::native;
            bool found = false;
            for (const RunningModule& running : ctx_.running_modules) {
                if (running.module_id != instance.module_id ||
                    (native && running.host_process != instance.host_process)) {
                    continue;
                }
                const std::string suffix = ":" + instance.name;
                if (running.display_name.size() >= suffix.size() &&
                    running.display_name.compare(running.display_name.size() - suffix.size(),
                                                 suffix.size(), suffix) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                instances_match = false;
                break;
            }
        }
    }

    // 选了启动模块但没在跑（或者改了启停/实例列表）：界面提示用户点"重启引擎"
    writer.key("restart_needed").boolean(
        (!ctx_.active_module_id.empty() && !selected_running) || !instances_match);

    writer.key("instances").arr_begin();
    if (registry != nullptr) {
        for (const vrcft::ModuleInstance& instance : registry->instances()) {
            const vrcft::ModuleInfo* module = registry->find(instance.module_id);
            writer.obj_begin();
            writer.key("name").str(instance.name);
            writer.key("module_id").str(instance.module_id);
            writer.key("module_name").str(module != nullptr ? module->name : instance.module_id);
            writer.key("enabled").boolean(module != nullptr && module->enabled && !module->broken);
            // kind 决定界面要不要给「独立进程」开关：只有原生模块有两种加载方式，
            // VRCFT 模块固定跑在 ModuleProcess.exe 里。
            writer.key("kind").str(module != nullptr && module->kind == vrcft::ModuleKind::native
                                       ? "native"
                                       : "vrcft");
            writer.key("host_process").boolean(instance.host_process);
            writer.obj_end();
        }
    }
    writer.arr_end();

    writer.key("roles").obj_begin();
    const vrcft::ModuleRoles roles = registry != nullptr ? registry->roles() : vrcft::ModuleRoles{};
    writer.key("expression").str(roles.expression);
    writer.key("eyes").str(roles.eyes);
    writer.key("gaze").str(roles.gaze);
    writer.key("head").str(roles.head);
    writer.obj_end();

    const auto runtime = vrcft::find_vrcft_runtime();
    writer.key("runtime").obj_begin();
    writer.key("available").boolean(runtime.has_value());
    writer.key("path").str(runtime.has_value() ? path_to_utf8(runtime->exe) : std::string{});
    writer.key("origin").str(runtime.has_value() ? runtime->origin : std::string{});
    writer.obj_end();

    writer.key("items").arr_begin();
    if (registry != nullptr) {
        for (const vrcft::ModuleInfo& module : registry->modules()) {
            writer.obj_begin();
            writer.key("id").str(module.id);
            writer.key("name").str(module.name);
            writer.key("author").str(module.author);
            writer.key("version").str(module.version);
            writer.key("description").str(module.description);
            writer.key("usage").str(module.usage);
            writer.key("page").str(module.page_url);
            // 没有图标文件也可能从 DLL 资源里取；让界面先请求，404 时自然回退头像
            writer.key("icon").boolean(!module.icon.empty() || !module.dll.empty());
            writer.key("dir").str(path_to_utf8(module.directory));
            writer.key("dll").str(path_to_utf8(module.dll));
            writer.key("metadata").boolean(module.metadata_ok);
            writer.key("broken").boolean(module.broken);
            writer.key("active").boolean(module.active);
            writer.key("enabled").boolean(module.enabled);
            writer.key("source").str(module.source);
            writer.key("installed_at").str(module.installed_at);
            writer.key("bytes").integer(static_cast<long long>(module.bytes));
            writer.key("kind").str(module.kind == vrcft::ModuleKind::native ? "native" : "vrcft");
            writer.key("declared_capabilities")
                .integer(static_cast<long long>(module.declared_capabilities));
            writer.key("role_hint").str(module.role_hint);
            writer.key("min_host_version").str(module.min_host_version);
            writer.key("abi_version").integer(static_cast<long long>(module.abi_version));
            writer.key("host_compatible").boolean(module.host_compatible);

            // 这个模块现在是不是被某个实例加载着？是的话状态来自那个实例，
            // 而不是注册表里"下次启动加载"的选择——两者可能不一致（用户刚改过选择还没重启）。
            const RunningModule* running = nullptr;
            for (const RunningModule& candidate : ctx_.running_modules) {
                if (candidate.module_id == module.id) {
                    running = &candidate;
                    break;
                }
            }

            const char* state = module.enabled ? "installed" : "disabled";
            if (module.broken) {
                state = "broken";
            } else if (running != nullptr) {
                state = module_state(*running);
            }
            writer.key("state").str(state);
            writer.key("running").boolean(running != nullptr);
            writer.key("instance").str(running != nullptr ? running->display_name : std::string{});
            // 运行时能力以模块自报为准（清单可能没写或写错）
            std::uint32_t capabilities = module.declared_capabilities;
            if (running != nullptr && running->source != nullptr) {
                const auto runtime_status = running->source->module_status();
                if (runtime_status.has_value() && runtime_status->capabilities != 0) {
                    capabilities = runtime_status->capabilities;
                }
            }
            writer.key("capabilities").integer(static_cast<long long>(capabilities));
            writer.obj_end();
        }
    }
    writer.arr_end();

    // 本机检测到、还没导入的模块：只用于界面提示，引擎不会直接加载它们
    writer.key("importable").arr_begin();
    if (registry != nullptr) {
        for (const vrcft::ImportCandidate& candidate : registry->importable()) {
            writer.obj_begin();
            writer.key("id").str(candidate.info.id);
            writer.key("name").str(candidate.info.name);
            writer.key("author").str(candidate.info.author);
            writer.key("version").str(candidate.info.version);
            writer.key("description").str(candidate.info.description);
            writer.key("broken").boolean(candidate.info.broken);
            writer.key("origin").str(candidate.origin);
            writer.key("dir").str(path_to_utf8(candidate.info.directory));
            writer.obj_end();
        }
    }
    writer.arr_end();

    writer.obj_end();
}

void IpcServer::build_library(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("library");

    vrcft::LibrarySnapshot snapshot;
    if (library_) {
        snapshot = library_->snapshot();
    }
    writer.key("status").obj_begin();
    writer.key("stale").boolean(snapshot.status.stale);
    writer.key("fetched_at").str(snapshot.status.fetched_at);
    writer.key("refreshing").boolean(snapshot.status.refreshing);
    writer.key("refresh_error").str(snapshot.status.refresh_error);
    writer.key("phase").str(snapshot.status.phase);
    writer.key("error").str(snapshot.status.error);
    writer.key("install_id").str(snapshot.status.install_id);
    writer.key("received").integer(static_cast<long long>(snapshot.status.received));
    writer.key("total").integer(static_cast<long long>(snapshot.status.total));
    writer.obj_end();

    writer.key("items").arr_begin();
    for (const vrcft::LibraryEntry& entry : snapshot.entries) {
        writer.obj_begin();
        writer.key("id").str(entry.id);
        writer.key("name").str(entry.name);
        writer.key("author").str(entry.author);
        writer.key("version").str(entry.version);
        writer.key("description").str(entry.description);
        writer.key("usage").str(entry.usage);
        writer.key("page").str(entry.page);
        writer.key("downloads").integer(entry.downloads);
        writer.key("ratings").integer(entry.ratings);
        writer.key("rating").num(entry.rating, 2);
        writer.key("updated").str(entry.last_updated);
        writer.obj_end();
    }
    writer.arr_end();

    append_native_library(writer);

    writer.obj_end();
}

namespace {

void write_strings(json::JsonWriter& writer, const std::vector<std::string>& items) {
    writer.arr_begin();
    for (const std::string& item : items) {
        writer.str(item);
    }
    writer.arr_end();
}

void write_native_version(json::JsonWriter& writer, const vrcft::NativeVersion& version) {
    writer.key("version").str(version.version);
    writer.key("channel").str(version.channel);
    writer.key("published").str(version.published_at);
    writer.key("download_url").str(version.download_url);
    writer.key("file_name").str(version.file_name);
    writer.key("size").integer(static_cast<long long>(version.size));
    writer.key("sha256").str(version.sha256);
    writer.key("abi_version").integer(version.abi_version);
    writer.key("downloads").integer(version.downloads);
    writer.key("notes").str(version.notes);
    writer.key("release_url").str(version.release_url);
}

} // namespace

void IpcServer::append_native_library(json::JsonWriter& writer) {
    vrcft::NativeLibrarySnapshot snapshot;
    if (native_library_) {
        snapshot = native_library_->snapshot();
    }

    writer.key("native").obj_begin();

    writer.key("registry").obj_begin();
    writer.key("title").str(snapshot.registry.title);
    writer.key("description").str(snapshot.registry.description);
    writer.key("homepage").str(snapshot.registry.homepage);
    writer.key("generated_at").str(snapshot.registry.generated_at);
    writer.obj_end();

    writer.key("status").obj_begin();
    writer.key("stale").boolean(snapshot.status.stale);
    writer.key("fetched_at").str(snapshot.status.fetched_at);
    writer.key("refreshing").boolean(snapshot.status.refreshing);
    writer.key("refresh_error").str(snapshot.status.refresh_error);
    writer.key("phase").str(snapshot.status.phase);
    writer.key("error").str(snapshot.status.error);
    writer.key("install_id").str(snapshot.status.install_id);
    writer.key("install_version").str(snapshot.status.install_version);
    writer.key("received").integer(static_cast<long long>(snapshot.status.received));
    writer.key("total").integer(static_cast<long long>(snapshot.status.total));
    writer.obj_end();

    writer.key("items").arr_begin();
    for (const vrcft::NativeEntry& entry : snapshot.registry.modules) {
        writer.obj_begin();
        writer.key("id").str(entry.id);
        writer.key("name").str(entry.name);
        writer.key("author").str(entry.author);
        writer.key("author_url").str(entry.author_url);
        writer.key("summary").str(entry.summary);
        writer.key("description").str(entry.description);
        writer.key("usage").str(entry.usage);
        writer.key("homepage").str(entry.homepage);
        writer.key("repo").str(entry.repo);
        writer.key("license").str(entry.license);
        writer.key("icon").str(entry.icon);
        writer.key("screenshots");
        write_strings(writer, entry.screenshots);
        writer.key("tags");
        write_strings(writer, entry.tags);
        writer.key("capabilities");
        write_strings(writer, entry.capabilities);
        writer.key("default_role").str(entry.default_role);
        writer.key("channel").str(entry.channel);
        writer.key("featured").boolean(entry.featured);
        writer.key("verified").boolean(entry.verified);
        writer.key("archived").boolean(entry.archived);

        writer.key("stats").obj_begin();
        writer.key("downloads").integer(entry.stats_downloads);
        writer.key("stars").integer(entry.stats_stars);
        writer.obj_end();

        writer.key("published").str(entry.published_at);
        writer.key("updated").str(entry.updated_at);

        writer.key("requires").obj_begin();
        writer.key("abi").integer(entry.requires_abi);
        writer.key("min_host_version").str(entry.min_host_version);
        writer.key("os");
        write_strings(writer, entry.requires_os);
        writer.key("arch");
        write_strings(writer, entry.requires_arch);
        writer.obj_end();

        // 兼容性由引擎判定：界面只按 code 出本地化文案，不自己猜版本号
        writer.key("compatible").boolean(entry.compatible);
        writer.key("incompatible_code").str(entry.incompatible_code);
        writer.key("incompatible_reason").str(entry.incompatible_reason);

        writer.key("latest").obj_begin();
        write_native_version(writer, entry.latest);
        writer.obj_end();

        writer.key("versions").arr_begin();
        for (const vrcft::NativeVersion& version : entry.versions) {
            writer.obj_begin();
            write_native_version(writer, version);
            writer.obj_end();
        }
        writer.arr_end();

        // i18n 键是 BCP-47 语言标签；界面按当前语言取，缺了就回落到顶层字段
        writer.key("i18n").obj_begin();
        for (const auto& [lang, text] : entry.i18n) {
            writer.key(lang).obj_begin();
            writer.key("summary").str(text.summary);
            writer.key("description").str(text.description);
            writer.key("usage").str(text.usage);
            writer.obj_end();
        }
        writer.obj_end();

        writer.obj_end();
    }
    writer.arr_end();

    writer.obj_end();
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
void IpcServer::remember_cal_archive(const std::string& name) {
    if (ctx_.settings.calibration_archive == name) {
        return;
    }
    ctx_.settings.calibration_archive = name;
    const std::string error           = persist_settings();
    if (!error.empty()) {
        FGB_WARN(kTag, "校准存档选择未能写入设置文件：%s", error.c_str());
    }
}

// 「默认存档」这份存档自己的文件（ADR-0054）。calib_path 为空（极简测试环境）时
// 返回空路径，调用方本来就都在 calib_path 非空的分支里。
std::filesystem::path IpcServer::calib_default_slot() const {
    return params::calibration_default_slot_path(ctx_.calib_path);
}

// 升级/首次运行：除 calibration.ini 之外没有默认存档槽，而 calibration.ini 里放的就是
// 用户眼里的默认存档（旧版本没有独立槽位），原样抄一份过去，别让人一升级就少一套调校。
// 已经存在就不动：槽位是默认存档唯一的权威副本，启动时覆盖等于每次重启都回滚。
void IpcServer::seed_calib_default_slot() {
    if (ctx_.calib_path.empty()) {
        return;
    }
    const std::filesystem::path slot = calib_default_slot();
    if (slot.empty()) {
        return;
    }
    std::error_code ec;
    if (std::filesystem::exists(slot, ec)) {
        return;
    }
    params::CalibrationProfile profile;
    if (!params::load_profile(ctx_.calib_path, profile)) {
        // calibration.ini 都读不出来时把内存里这套写过去：面板模式装的 applier
        // 至少有一份全透传的档案，槽位有文件比空着好（空着会被当成"没保存过"）
        if (ctx_.calib == nullptr) {
            return;
        }
        profile = ctx_.calib->profile();
    }
    std::string error;
    if (!params::save_profile_atomic(slot, profile, error)) {
        FGB_WARN(kTag, "默认存档槽创建失败：%s", error.c_str());
        return;
    }
    FGB_INFO(kTag, "默认存档槽已就位：%s", path_to_utf8(slot).c_str());
}

// 把「默认存档」读回内存（读的是它自己的槽位，不是 calibration.ini——后者可能刚被
// 某份命名存档覆盖过），并把启动镜像同步成同一套：只改内存不写镜像，这次切换就活不过重启。
// 调用方负责置 calibration_changed / ok / ack_message。
bool IpcServer::apply_calib_default_slot(std::string& error) {
    error.clear();
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    const std::filesystem::path slot = calib_default_slot();
    params::CalibrationProfile profile;
    if (!params::load_profile(slot, profile)) {
        error = "读取失败：" + path_to_utf8(slot);
        return false;
    }
    std::string save_error;
    if (!params::save_profile_atomic(ctx_.calib_path, profile, save_error)) {
        error = save_error;
        return false;
    }
    ctx_.calib->set_profile(profile);
    saved_profile_ = profile;
    calib_loaded_  = true;
    return true;
}

// 保存的唯一实现：手动「保存」、页面自动保存、退出兜底都走这里，免得三处各写一遍
// "先写存档再写镜像"（ADR-0054 的顺序要求）。selected_name 为空 = 默认存档槽。
bool IpcServer::save_calibration_now(const std::string& selected_name, bool rotate_backup,
                                     std::string& error) {
    error.clear();
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    const params::CalibrationProfile profile = ctx_.calib->profile();

    if (!selected_name.empty()) {
        // 存到一份已经不存在的存档上等于凭空把它复活（删掉的东西过一会儿自己回来了），
        // 所以先确认它还在。自动保存是"顺手"发生的，更不能悄悄造文件。
        std::vector<params::CalibrationArchive> archives;
        std::string list_error;
        if (!params::list_calibration_archives(ctx_.calib_archives_dir, archives, list_error)) {
            error = list_error;
            return false;
        }
        bool exists = false;
        for (const params::CalibrationArchive& archive : archives) {
            exists = exists || archive.name == selected_name;
        }
        if (!exists) {
            error = "存档不存在：" + selected_name;
            return false;
        }
        if (!params::save_calibration_archive(ctx_.calib_archives_dir, selected_name, profile,
                                              error, rotate_backup)) {
            return false;
        }
    } else if (!params::save_profile_atomic(calib_default_slot(), profile, error, {},
                                            rotate_backup)) {
        return false;
    }

    // 启动镜像：引擎下次启动读的是它，不跟过去这次保存就活不过重启
    if (!params::save_profile_atomic(ctx_.calib_path, profile, error, {}, rotate_backup)) {
        return false;
    }
    saved_profile_ = profile;
    calib_loaded_  = true;
    return true;
}

// 退出兜底（ADR-0055）。关窗就会释放 WebView2，页面那条"自动保存"不一定来得及发；
// 引擎退出前这一把是"编辑不会白做"的最后一道保险。没有改动就不写盘。
void IpcServer::flush_calibration() {
    if (ctx_.calib == nullptr || ctx_.calib_path.empty()) {
        return;
    }
    if (ctx_.calib->profile() == saved_profile_) {
        return;
    }
    const std::string& name = ctx_.settings.calibration_archive;
    std::string error;
    if (!save_calibration_now(name, /*rotate_backup=*/false, error)) {
        // 存不进去（磁盘满/只读/存档被删）不该把退出卡住，但用户得知道改动没落盘
        FGB_WARN(kTag, "退出前自动保存校准失败：%s", error.c_str());
        return;
    }
    FGB_INFO(kTag, "退出前已保存校准：%s",
             name.empty() ? path_to_utf8(calib_default_slot()).c_str() : name.c_str());
}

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
    bool modules_dirty_only = false;
    bool library_touched    = false;
    bool calibration_changed = false;
    // 存档清单或"选中的是哪一份"变了：重推 calibration_profiles，
    // 多个页面/探针同时连着时下拉要一起跟过去（见 remember_cal_archive）
    bool calib_archives_touched = false;
    bool steamvr_touched     = false;
    bool outputs_touched     = false;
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
                // OSC 发送开关可以热生效；端口/目标类改动仍需重启引擎
                if (ctx_.sink != nullptr) {
                    ctx_.sink->set_enabled(next.vrchat_enabled);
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
                MergePolicy policy = ctx_.engine->merge_policy();
                policy.expression_source = resolve(saved.expression);
                policy.eye_source        = resolve(saved.eyes);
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
        } else if (const vrcft::ModuleInfo* module = ctx_.modules->find(id); module == nullptr) {
            error = "模块未安装";
        } else {
            const std::string name = module->name.empty() ? id : module->name;

            // DLL 被运行中的实例锁着，删不掉。以前是把"请先停止实例"丢给用户，
            // 现在直接替他停：确认框里已经写明会停实例，用户点确定就是授权。
            const std::vector<std::string> stopped = stop_module_instances(id);
            std::string remove_error;
            bool removed = false;
            // 停宿主会带走模块自己拉起的子进程（如采集 tap），它们释放文件比宿主晚
            // 几十毫秒。只有真的动过实例才值得等这一下；外部程序占用等多久都没用。
            const int attempts = stopped.empty() ? 1 : 10;
            for (int attempt = 0; attempt < attempts; ++attempt) {
                if (attempt > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                }
                remove_error.clear();
                if (ctx_.modules->remove_module(id, remove_error)) {
                    removed = true;
                    break;
                }
            }
            ctx_.active_module_id = ctx_.modules->active_id();
            modules_touched       = true;
            if (removed) {
                // 文件没了，实例也不可能再起来：把源从引擎里摘掉，别让界面继续显示它
                forget_module_instances(id);
                modules_message = "模块已删除";
                ack_message     = name + " 已删除";
                if (!stopped.empty()) {
                    ack_message += "（已自动停止 " + std::to_string(stopped.size()) + " 个运行中的实例）";
                }
                ok = true;
            } else {
                modules_message = remove_error;
                error           = remove_error;
                // 没删成就得把实例恢复，否则用户既没删掉模块也丢了追踪
                const std::string failed = restart_instances(stopped, nullptr);
                if (!failed.empty()) {
                    error += "；" + failed;
                }
                ack_message = name + " 删除失败：" + error;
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
        } else if (updater_->busy()) {
            error = "更新检查或下载正在进行";
        } else {
            // 手动检查一律绕过节流；skipped_version 也不拦（用户可能想反悔）
            updater_->start_check(url.empty() ? update::kDefaultUpdateUrl : url, true);
            ok          = true;
            ack_message = "正在检查更新…";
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
        // 顺序很重要：先把"正在安装"推出去并真的发一帧，再让引擎退出（退出码 4）。
        // 反过来的话界面一个字都收不到，用户只会觉得"点了没反应"。
        std::string message;
        build_update(message);
        server_.broadcast(message);
        server_.poll(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        server_.poll(0);
        if (ctx_.apply_update != nullptr) {
            ctx_.apply_update->store(true, std::memory_order_release);
        }
        if (ctx_.quit != nullptr) {
            ctx_.quit->store(true, std::memory_order_release);
        }
        FGB_INFO(kTag, "安装器已启动，引擎退出以覆盖安装");
        return;
    }

    // 忽略某个版本后立刻推一次：多开页面时各自状态要一致
    if (ok && type == "skip_update_version") {
        broadcast_update();
    }

    if (modules_touched) {
        after_module_change(ok, ok ? modules_message : error);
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

bool IpcServer::handle_http(const net::ws::HttpHead& head, std::string& body,
                            std::string& content_type) {
    content_type = "application/json; charset=utf-8";

    // 控制类接口只给本机回环，GET/POST 都接受：外壳用最简单的 socket 发 POST，
    // curl 排障时懒得带 -X 也能用（照旧只绑 127.0.0.1）。
    if (head.method != "GET" && head.method != "POST") {
        return false;
    }

    constexpr std::string_view kIconPrefix = "/module-icon/";
    if (head.path.rfind(kIconPrefix, 0) == 0) {
        std::string_view id = std::string_view{head.path}.substr(kIconPrefix.size());
        const std::size_t query = id.find('?');
        if (query != std::string_view::npos) {
            id = id.substr(0, query);
        }
        return serve_module_icon(id, body, content_type);
    }

    if (head.path == "/api/quit" || head.path == "/api/restart") {
        // 托盘外壳据此实现「停止引擎 / 重启引擎」，不需要理解 WebSocket 协议
        if (ctx_.quit == nullptr) {
            return false;
        }
        const bool restart = head.path == "/api/restart";
        if (restart && ctx_.restart_engine == nullptr) {
            return false;
        }
        ctx_.quit->store(true, std::memory_order_release);
        if (!restart && ctx_.user_stop != nullptr) {
            // 重启不算"用户要停"：外壳会按退出码 3 原地拉起，不该走"停止"分支
            ctx_.user_stop->store(true, std::memory_order_release);
        }
        if (restart) {
            ctx_.restart_engine->store(true, std::memory_order_release);
        }
        FGB_INFO(kTag, "%s", restart ? "收到控制面请求：重启引擎" : "收到控制面请求：停止引擎");
        body = R"({"ok":true})";
        return true;
    }

    if (head.path == "/api/status") {
        build_metrics(body);
        return true;
    }

    if (head.path == "/api/calibration") {
        build_calibration(body);
        return true;
    }

    // 只读预览：探针用 curl 就能断言"原始值/输出值与页面一致"，不必先起 WebSocket
    if (head.path == "/api/preview") {
        build_preview(body);
        return true;
    }

    // SteamVR 状态快照：和 WS 的 steamvr 消息同源；动作只能走 WS 命令
    if (head.path == "/api/steamvr") {
        build_steamvr(body);
        return true;
    }

    // 更新状态快照：探针用 curl 就能断言"下载到哪一步"，不必先起 WebSocket
    if (head.path == "/api/update") {
        build_update(body);
        return true;
    }

    if (head.path == "/api/gaze") {
        build_gaze(body);
        return true;
    }

    if (head.path == "/api/gaze_calib") {
        build_gaze_calib(body);
        return true;
    }

    if (head.path == "/api/vrss") {
        build_vrss(body);
        return true;
    }

    if (head.path == "/api/params") {
        // curl 用：名字与数值一次给全，不依赖先收 catalog
        const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest()
                                                       : FaceFrame::neutral();
        // 与 build_params 同一口径：页面/API 看到的眼动角度就是实际发出的那套
        const GazeState gaze = ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{};
        const bool use_gaze  = ctx_.eye_angles != "eyes";
        const params::EvalContext eval{frame, 30.0f, use_gaze ? &gaze : nullptr};
        body.clear();
        JsonWriter writer{body};
        writer.obj_begin();
        writer.key("params").arr_begin();
        for (const params::Group& group : params::groups()) {
            for (const params::ParamEntry& entry : group.entries) {
                writer.obj_begin();
                std::string name{group.name_prefix};
                name.append(entry.name);
                writer.key("name").str(name);
                writer.key("value").num(static_cast<double>(entry.eval(eval)), 3);
                writer.obj_end();
            }
        }
        writer.arr_end();
        writer.obj_end();
        return true;
    }

    if (head.path == "/healthz") {
        body.clear();
        JsonWriter writer{body};
        writer.obj_begin();
        writer.key("ok").boolean(true);
        writer.key("clients").integer(static_cast<long long>(server_.ready_count()));
        writer.obj_end();
        return true;
    }

    return serve_static(head.path, body, content_type);
}

bool IpcServer::serve_static(std::string_view path, std::string& body,
                             std::string& content_type) const {
    if (ctx_.ui_dir.empty()) {
        return false;
    }

    std::string relative{path};
    if (relative == "/" || relative.empty()) {
        relative = "/index.html";
    }
    if (relative.size() > 512 || relative.find("..") != std::string::npos ||
        relative.find('\\') != std::string::npos || relative.find('\0') != std::string::npos) {
        return false;
    }
    if (relative.front() == '/') {
        relative.erase(0, 1);
    }

    const std::string extension = std::filesystem::path(relative).extension().string();
    const std::string_view mime = mime_type(extension);
    if (mime.empty()) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(ctx_.ui_dir, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path target = std::filesystem::weakly_canonical(root / relative, ec);
    if (ec) {
        return false;
    }

    // 前缀校验：即使请求里混进了软链接，也不能读到 ui 目录之外。
    // 必须要求分隔符，否则 root=C:\app\ui 会放行兄弟目录 C:\app\uievil。
    const std::wstring root_text   = root.wstring();
    const std::wstring target_text = target.wstring();
    if (target_text.size() <= root_text.size() ||
        target_text.compare(0, root_text.size(), root_text) != 0) {
        return false;
    }
    const wchar_t next = target_text[root_text.size()];
    if (next != L'\\' && next != L'/') {
        return false;
    }

    std::ifstream input(target, std::ios::binary);
    if (!input) {
        return false;
    }
    body.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    content_type = std::string{mime};
    return true;
}

bool IpcServer::serve_module_icon(std::string_view encoded_id, std::string& body,
                                  std::string& content_type) const {
    if (ctx_.modules == nullptr) {
        return false;
    }
    std::string id;
    if (!percent_decode(encoded_id, id) || id.empty() || id.size() > 256) {
        return false;
    }
    for (const char ch : id) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7F || ch == '/' || ch == '\\') {
            return false;
        }
    }

    const vrcft::ModuleInfo* module = ctx_.modules->find(id);
    if (module == nullptr) {
        return false;
    }

    if (module->icon.empty()) {
        // 模块没带图标文件时，从 DLL 的 Win32 图标资源取（VRCFT 模块常见）
        if (module->dll.empty()) {
            return false;
        }
        std::error_code stamp_ec;
        const std::uintmax_t dll_size = std::filesystem::file_size(module->dll, stamp_ec);
        const auto modified = std::filesystem::last_write_time(module->dll, stamp_ec);
        const std::string stamp = module->dll.string() + "|" + std::to_string(dll_size) + "|" +
                                  std::to_string(modified.time_since_epoch().count());
        const auto cached = icon_cache_.find(module->id);
        if (cached != icon_cache_.end() && cached->second.stamp == stamp) {
            if (cached->second.bytes.empty()) {
                return false; // 上次提取失败（DLL 没图标），别每次刷新都重新 LoadLibrary
            }
            body = cached->second.bytes;
            content_type = cached->second.content_type;
            return true;
        }
        std::string icon;
        std::string mime;
        if (!vrcft::read_dll_icon(module->dll, icon, mime) || icon.empty() ||
            icon.size() > 1024 * 1024) {
            icon_cache_[module->id] = IconCacheEntry{stamp, {}, {}};
            return false;
        }
        IconCacheEntry entry;
        entry.stamp        = stamp;
        entry.content_type = std::move(mime);
        entry.bytes        = std::move(icon);
        auto inserted = icon_cache_.insert_or_assign(module->id, std::move(entry));
        body = inserted.first->second.bytes;
        content_type = inserted.first->second.content_type;
        return true;
    }

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(module->directory, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path target = std::filesystem::weakly_canonical(module->icon, ec);
    if (ec) {
        return false;
    }
    // 扫描时已经校验过，这里再挡一次：图标路径被替换/软链接后也不能读出模块目录
    const std::wstring root_text   = root.wstring();
    const std::wstring target_text = target.wstring();
    if (target_text.size() <= root_text.size() ||
        target_text.compare(0, root_text.size(), root_text) != 0) {
        return false;
    }
    const wchar_t next = target_text[root_text.size()];
    if (next != L'\\' && next != L'/') {
        return false;
    }

    std::string extension = target.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const std::string_view mime = mime_type(extension);
    if (mime.rfind("image/", 0) != 0) {
        return false;
    }
    const std::uintmax_t size = std::filesystem::file_size(target, ec);
    if (ec || size == 0 || size > 1024 * 1024) {
        return false;
    }
    std::ifstream input(target, std::ios::binary);
    if (!input) {
        return false;
    }
    body.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    content_type = std::string{mime};
    return true;
}

void IpcServer::start_picker() {
#ifdef _WIN32
    auto state = std::make_shared<PickerState>();
    picker_    = state;
    std::thread([state] {
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file[MAX_PATH]{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner   = ::GetForegroundWindow();
        dialog.lpstrFilter = L"模块安装包 (*.zip;*.dll)\0*.zip;*.dll\0所有文件 (*.*)\0*.*\0\0";
        dialog.lpstrFile   = file;
        dialog.nMaxFile    = MAX_PATH;
        dialog.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (::GetOpenFileNameW(&dialog) == TRUE) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->path = wide_to_utf8(file);
            state->ready.store(true);
        }
        state->running.store(false);
        ::CoUninitialize();
    }).detach();
#else
    auto state = std::make_shared<PickerState>();
    state->running.store(false);
    picker_ = state;
#endif
}

std::vector<std::string> IpcServer::stop_module_instances(const std::string& module_id) {
    std::vector<std::string> stopped;
    if (ctx_.engine == nullptr || module_id.empty()) {
        return stopped;
    }
    for (const RunningModule& module : ctx_.running_modules) {
        if (module.source == nullptr || module.module_id != module_id) {
            continue;
        }
        // 已经停了的实例不必再动（再停一次也没事，但会让"已停止 N 个"变成假话）
        const auto status = module.source->module_status();
        if (status.has_value() && !status->alive) {
            continue;
        }
        std::string stop_error;
        if (!ctx_.engine->stop_source(module.display_name, stop_error)) {
            FGB_WARN(kTag, "停止实例 %s 失败：%s", module.display_name.c_str(),
                     stop_error.c_str());
            continue;
        }
        stopped.push_back(module.display_name);
    }
    return stopped;
}

bool IpcServer::start_instance(const std::string& display_name, std::string& error) {
    if (ctx_.engine == nullptr) {
        error = "引擎未运行，实例无法自动恢复";
        return false;
    }
    return ctx_.engine->start_source(display_name, error);
}

// 模块被删掉之后，它的实例不可能再起来。只 stop 不摘的话，界面的「运行中的实例」
// 「输入源」「输入帧率」会一直挂着一个已经不存在的模块——用户会以为没删干净。
void IpcServer::forget_module_instances(const std::string& module_id) {
    for (auto it = ctx_.running_modules.begin(); it != ctx_.running_modules.end();) {
        if (it->module_id != module_id) {
            ++it;
            continue;
        }
        const std::string name = it->display_name;
        std::string remove_error;
        if (ctx_.engine != nullptr && !name.empty() &&
            !ctx_.engine->remove_source(name, remove_error)) {
            // 摘不掉也不要紧：条目已经从 running_modules 里删了，界面不会再显示它，
            // 但源还在合并器里就会继续喂数据，所以这条必须留在日志里。
            FGB_WARN(kTag, "摘除实例 %s 的输入源失败：%s", name.c_str(), remove_error.c_str());
        }
        it = ctx_.running_modules.erase(it);
        ctx_.source_names.erase(
            std::remove(ctx_.source_names.begin(), ctx_.source_names.end(), name),
            ctx_.source_names.end());
    }

    // status.source 是启动时拼好的人话（"native:A+native:B"），删完要重拼，
    // 否则输入帧率卡片还会显示那个刚被删掉的模块名。
    std::string joined;
    for (const std::string& name : ctx_.source_names) {
        if (!joined.empty()) {
            joined += "+";
        }
        joined += name;
    }
    ctx_.source_name = joined;
}

std::string IpcServer::restart_instances(const std::vector<std::string>& names,
                                         std::size_t* restored) {
    std::string first_error;
    std::size_t done = 0;
    for (const std::string& name : names) {
        std::string start_error;
        if (start_instance(name, start_error)) {
            ++done;
        } else if (first_error.empty()) {
            first_error = "实例「" + name + "」恢复失败：" + start_error;
        }
    }
    if (restored != nullptr) {
        *restored = done;
    }
    return first_error;
}

void IpcServer::broadcast_notice(bool ok, const std::string& text) {
    if (ok) {
        FGB_INFO(kTag, "%s", text.c_str());
    } else {
        FGB_WARN(kTag, "%s", text.c_str());
    }
    std::string out;
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("notice");
    writer.key("level").str(ok ? "info" : "error");
    writer.key("message").str(text);
    writer.obj_end();
    server_.broadcast(out);
}

// 异步安装（模块库先下载再落盘）的结果只有这里知道：下载线程不碰模块仓，
// 落盘发生在 poll()。装完必须主动告诉界面，否则用户只能去日志里找。
void IpcServer::finish_module_job(bool native, bool ok, const std::string& error) {
    ModuleJob& job = job_for(native);
    if (!job.active) {
        return;
    }
    const std::string name    = job.name.empty() ? job.module_id : job.name;
    const std::string version = job.version.empty() ? std::string{} : " v" + job.version;
    std::string text;
    if (ok) {
        text = "「" + name + "」" + (job.update ? "已更新到" : "已安装") + version;
    } else {
        text = "「" + name + "」" + (job.update ? "更新失败：" : "安装失败：") +
               (error.empty() ? "未知错误" : error);
    }

    std::size_t restored      = 0;
    const std::string failed  = restart_instances(job.stopped_instances, &restored);
    if (!job.stopped_instances.empty()) {
        if (failed.empty()) {
            text += "；已自动恢复 " + std::to_string(restored) + " 个运行中的实例";
        } else {
            text += "；" + failed;
        }
    }
    job = ModuleJob{};

    // 成功装完要刷新模块列表（新版本号/新模块），失败也要让卡片回到可重试状态
    std::string message;
    build_modules(message);
    server_.broadcast(message);
    build_status(message);
    server_.broadcast(message);
    broadcast_notice(ok && failed.empty(), text);
}

void IpcServer::poll_picker() {
    if (!picker_ || picker_->running.load()) {
        return;
    }
    const auto state = picker_;
    picker_.reset();
    if (state->ready.load() && ctx_.modules != nullptr) {
        std::string text;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            text = state->path;
        }
        // 对话框给的是 UTF-8（wide_to_utf8）。直接塞进 path 参数会被当成 ANSI 代码页，
        // 中文路径（比如放在「D:\面捕工具\」下的 zip）就变成不存在的文件。
        const std::filesystem::path path = fgb::paths::from_utf8(text);
        if (path.empty()) {
            std::string message;
            build_modules(message);
            server_.broadcast(message);
            broadcast_notice(false, "安装包路径无法识别（不是合法 UTF-8）");
            return;
        }

        // 手动装包同样可能是覆盖升级：先探出目标模块，它要是正跑着就先停实例，
        // 否则旧 DLL 被锁，用户只会拿到一句"无法替换旧版本"。
        std::string target_id;
        std::string peek_error;
        std::vector<std::string> stopped;
        if (ctx_.modules->peek_package_id(path, target_id, peek_error)) {
            stopped = stop_module_instances(target_id);
        }

        std::string error;
        vrcft::InstallOutcome outcome;
        // replace=true：同一个 ModuleId 的新包就是这个模块的升级包。
        // 手动安装（尤其是原生模块，没有在线注册表）必须能覆盖旧版本，
        // 否则作者改了 Version 重新打包后永远装不进去。
        const bool ok =
            ctx_.modules->install_path(path, error, "zip", true, nullptr, &outcome);
        std::string message;
        if (ok) {
            const std::string name = outcome.name.empty() ? outcome.id : outcome.name;
            if (outcome.upgraded) {
                message = name + " 已升级";
                if (!outcome.previous_version.empty()) {
                    message += " v" + outcome.previous_version;
                }
                if (!outcome.version.empty()) {
                    message += (outcome.previous_version.empty() ? " v" : " → v") + outcome.version;
                }
            } else if (!outcome.version.empty()) {
                message = name + " 已安装 v" + outcome.version;
            } else {
                message = name + " 已安装";
            }
        } else {
            message = "安装失败：" + (error.empty() ? std::string("未知错误") : error);
        }

        std::size_t restored     = 0;
        const std::string failed = restart_instances(stopped, &restored);
        if (!stopped.empty()) {
            if (failed.empty()) {
                message += "；已自动恢复 " + std::to_string(restored) + " 个运行中的实例";
            } else {
                message += "；" + failed;
            }
        }
        after_module_change(ok, ok ? message : (error.empty() ? message : error));
        // 成功和失败都要让用户看见：装完只写日志，用户会以为点了没反应
        broadcast_notice(ok && failed.empty(), message);
    } else {
        std::string message;
        build_modules(message);
        server_.broadcast(message); // 只是把 picking 状态复位
    }
}

// ---- 校准档案导入 / 导出（ADR-0050）----
//
// 【为什么也要走系统对话框】
// 校准档案是用户要拿去备份、发给别人的文件，"导出到应用数据目录再让你自己去拷"
// 等于把一半活儿丢回给用户。页面也拿不到文件系统（http 源 + WebView2），
// 所以对话框由引擎这一侧弹，和模块安装包选择用同一条路子。
//
// 【为什么导出用原子写】
// 用户可以挑一个已有文件覆盖。写一半被杀掉就同时毁掉旧文件和新文件，
// save_profile_atomic 的 tmp→bak→replace 是现成的、踩过的坑都在里面。
void IpcServer::start_calibration_dialog(bool save, const std::string& suggested_name,
                                         const std::string& profile_name) {
    auto state          = std::make_shared<FileDialogState>();
    state->save         = save;
    state->profile_name = profile_name;
    calib_dialog_       = state;
#ifdef _WIN32
    std::thread([state, suggested_name] {
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file[MAX_PATH]{};
        if (!suggested_name.empty()) {
            ::MultiByteToWideChar(CP_UTF8, 0, suggested_name.c_str(), -1, file, MAX_PATH);
        }
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner   = ::GetForegroundWindow();
        dialog.lpstrFilter = L"校准档案 (*.ini)\0*.ini\0所有文件 (*.*)\0*.*\0\0";
        dialog.lpstrFile   = file;
        dialog.nMaxFile    = MAX_PATH;
        dialog.lpstrDefExt = L"ini";
        dialog.lpstrTitle  = state->save ? L"导出校准" : L"导入校准";
        dialog.Flags = state->save
                           ? (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR)
                           : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR);
        const BOOL picked =
            state->save ? ::GetSaveFileNameW(&dialog) : ::GetOpenFileNameW(&dialog);
        if (picked == TRUE) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->path = wide_to_utf8(file);
            state->ready.store(true);
        }
        state->running.store(false);
        ::CoUninitialize();
    }).detach();
#else
    // 其它平台没有对应对话框：直接当作"用户取消"，界面不会停在等待状态
    state->running.store(false);
#endif
}

void IpcServer::poll_calibration_dialog() {
    if (!calib_dialog_ || calib_dialog_->running.load()) {
        return;
    }
    const auto state = calib_dialog_;
    calib_dialog_.reset();
    // 取消：不弹提示。用户主动关掉的对话框，再回一句"已取消"只是噪音。
    if (!state->ready.load()) {
        return;
    }
    std::string path;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        path = state->path;
    }
    if (path.empty()) {
        return;
    }
    finish_calibration_file(state->save, path, state->profile_name);
}

void IpcServer::finish_calibration_file(bool save, const std::string& path,
                                        const std::string& profile_name) {
    std::string error;
    const std::filesystem::path target = config::path_from_utf8(path);
    const bool ok = save ? export_calibration_file(target, profile_name, error)
                         : import_calibration_file(target, profile_name, error);

    // 对话框是异步的，ack 早就回过了，结果只能自己推一条
    std::string message;
    JsonWriter writer{message};
    writer.obj_begin();
    writer.key("type").str("calibration_file");
    writer.key("action").str(save ? "export" : "import");
    writer.key("ok").boolean(ok);
    writer.key("path").str(ok ? path : "");
    if (!profile_name.empty()) {
        writer.key("profile").str(profile_name);
    }
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.obj_end();
    server_.broadcast(message);

    if (ok && save) {
        FGB_INFO(kTag, "校准已导出：%s", path.c_str());
    } else if (ok) {
        broadcast_calibration();
        if (!profile_name.empty()) {
            broadcast_calibration_profiles();
        }
        FGB_INFO(kTag, "校准已导入：%s → %s", path.c_str(),
                 path_to_utf8(ctx_.calib_path).c_str());
    } else {
        FGB_WARN(kTag, "校准%s失败：%s（%s）", save ? "导出" : "导入", path.c_str(),
                 error.c_str());
    }
}

bool IpcServer::export_calibration_file(const std::filesystem::path& target,
                                        const std::string& profile_name, std::string& error) {
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (target.empty()) {
        error = "没有选择文件";
        return false;
    }
    const params::CalibrationProfile profile = ctx_.calib->profile();
    if (!params::save_profile_atomic(target, profile, error, profile_name)) {
        return false;
    }
    return true;
}

bool IpcServer::import_calibration_file(const std::filesystem::path& source,
                                        const std::string& profile_name, std::string& error) {
    if (ctx_.calib == nullptr) {
        error = "calibration not available";
        return false;
    }
    if (ctx_.calib_path.empty()) {
        error = "no calibration path";
        return false;
    }
    // 文件层面的校验（存在/空/过大/读不懂）都在 params 里，单测直接覆盖那一条
    params::CalibrationProfile loaded;
    if (!params::import_profile_file(source, loaded, error)) {
        return false;
    }

    // 选中存档时，导入等价于"把这套写进该存档并保存"：界面上的存档就是保存目标，
    // 只改内存会让下拉指向的文件与页面显示的内容分叉（同 save_calibration 的理由）。
    if (!profile_name.empty() && !ctx_.calib_archives_dir.empty() &&
        !params::save_calibration_archive(ctx_.calib_archives_dir, profile_name, loaded, error)) {
        return false;
    }
    // 没选命名存档 = 导进「默认存档」：它有自己的槽位（ADR-0054），
    // 只写启动镜像会让这次导入在下次切回默认存档时消失
    if (profile_name.empty() && !params::save_profile_atomic(calib_default_slot(), loaded, error)) {
        return false;
    }
    if (!params::save_profile_atomic(ctx_.calib_path, loaded, error)) {
        return false;
    }

    ctx_.calib->set_profile(loaded);
    saved_profile_ = loaded;
    calib_loaded_  = true;
    // 导入到某份存档 = 这份存档成了保存目标：与「应用存档」同样记住它
    if (!profile_name.empty()) {
        remember_cal_archive(profile_name);
    }
    return true;
}

void IpcServer::after_module_change(bool ok, const std::string& message) {
    if (ctx_.modules != nullptr) {
        ctx_.modules->rescan();
        if (ok && ctx_.modules->active_id().empty()) {
            for (const vrcft::ModuleInfo& module : ctx_.modules->modules()) {
                if (module.enabled && !module.broken && ctx_.modules->set_active(module.id)) {
                    break;
                }
            }
        }
        ctx_.active_module_id = ctx_.modules->active_id();
    }
    if (ok) {
        FGB_INFO(kTag, "%s", message.c_str());
    } else {
        FGB_WARN(kTag, "%s", message.c_str());
    }
    std::string modules;
    build_modules(modules);
    server_.broadcast(modules);
    std::string status;
    build_status(status);
    server_.broadcast(status);
}

void IpcServer::pump(int timeout_ms) {
    server_.poll(timeout_ms);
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
                std::string message;
                build_gaze_calib(message);
                server_.broadcast(message);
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
                std::string message;
                build_vrss(message);
                server_.broadcast(message);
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
        std::string message;
        build_preview(message);
        server_.broadcast(message);
        last_preview_ = now;
    }

    const bool library_busy =
        (library_ != nullptr && library_->busy()) ||
        (native_library_ != nullptr && native_library_->busy());
    if (library_busy && now - last_library_push_ >= std::chrono::milliseconds(200)) {
        std::string message;
        build_library(message);
        server_.broadcast(message);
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
                rs.face_native != catalog_face_native_ || rs.matched != catalog_matched_ ||
                rs.param_count != catalog_param_cnt_;
            if (changed) {
                const bool was_init    = catalog_sync_init_;
                catalog_sync_init_     = true;
                catalog_avatar_id_     = rs.avatar_id;
                catalog_avatar_source_ = rs.avatar_source;
                catalog_face_native_   = rs.face_native;
                catalog_matched_       = rs.matched;
                catalog_param_cnt_     = rs.param_count;
                if (was_init) {
                    refresh_catalog();
                    server_.broadcast(catalog_json_);
                }
            }
        }
        std::string message;
        build_status(message);
        server_.broadcast(message);
        last_status_ = now;
        last_frames_ = stats.frames_in;
    }

    if (now - last_params_ >= kParamsPeriod) {
        std::string message;
        build_params(message);
        server_.broadcast(message);
        last_params_ = now;
    }

    if (now - last_gaze_ >= kGazePeriod) {
        std::string message;
        build_gaze(message);
        server_.broadcast(message);
        last_gaze_ = now;
    }
}

} // namespace fgb::web
