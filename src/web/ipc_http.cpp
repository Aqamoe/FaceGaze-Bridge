#include "web/ipc.hpp"
#include "web/ipc_internal.hpp"

#include "base/json.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "base/version.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

namespace fgb::web {

using json::JsonWriter;
using namespace detail;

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

    if (head.path == "/api/quit" || head.path == "/api/restart" || head.path == "/api/pause") {
        // 托盘外壳据此实现「停止 / 重启 / 暂停恢复」：仅允许 POST 且拦截跨站来源（防 CSRF / <img> 触发）。
        if (head.method != "POST") {
            return false;
        }
        if (!head.sec_fetch_site.empty() && head.sec_fetch_site != "same-origin" &&
            head.sec_fetch_site != "none") {
            return false;
        }
        if (!head.origin.empty()) {
            const std::string port_text = std::to_string(static_cast<unsigned>(server_.port()));
            const std::string o1 = "http://127.0.0.1:" + port_text;
            const std::string o2 = "http://localhost:" + port_text;
            const std::string o3 = "http://[::1]:" + port_text;
            auto ieq = [](std::string_view a, std::string_view b) noexcept {
                if (a.size() != b.size()) {
                    return false;
                }
                for (std::size_t i = 0; i < a.size(); ++i) {
                    const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
                    const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
                    if (ca != cb) {
                        return false;
                    }
                }
                return true;
            };
            if (!ieq(head.origin, o1) && !ieq(head.origin, o2) && !ieq(head.origin, o3)) {
                return false;
            }
        }
        if (head.path == "/api/pause") {
            if (ctx_.engine == nullptr) {
                return false;
            }
            const bool next = !ctx_.engine->paused();
            ctx_.engine->set_paused(next);
            FGB_INFO(kTag, "%s", next ? "收到控制面请求：暂停追踪" : "收到控制面请求：恢复追踪");
            body = next ? R"({"ok":true,"paused":true})" : R"({"ok":true,"paused":false})";
            return true;
        }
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

    const std::filesystem::path rel_path = fgb::paths::from_utf8(relative);
    if (rel_path.empty()) {
        return false;
    }
    const std::string extension = path_to_utf8(rel_path.extension());
    const std::string_view mime = mime_type(extension);
    if (mime.empty()) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(ctx_.ui_dir, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path target = std::filesystem::weakly_canonical(root / rel_path, ec);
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
        const std::string stamp = fgb::paths::to_utf8(module->dll) + "|" + std::to_string(dll_size) + "|" +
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

    std::string extension = fgb::paths::to_utf8(target.extension());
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


} // namespace fgb::web
