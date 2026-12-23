#include "web/ipc.hpp"
#include "web/ipc_internal.hpp"

#include "base/json.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace fgb::web {

using json::JsonWriter;
using namespace detail;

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
    writer.key("upper_expression").str(roles.upper_expression);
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


void IpcServer::after_module_change(bool ok, const std::string& message, bool auto_select_if_empty) {
    if (ctx_.modules != nullptr) {
        ctx_.modules->rescan();
        if (ok && auto_select_if_empty && ctx_.modules->active_id().empty()) {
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

void IpcServer::finish_pending_delete(bool removed, const std::string& remove_error) {
    PendingDeleteJob job = std::move(pending_delete_);
    pending_delete_      = PendingDeleteJob{};

    if (ctx_.modules != nullptr) {
        ctx_.active_module_id = ctx_.modules->active_id();
    }

    std::string modules_message;
    std::string ack_message;
    std::string error;
    if (removed) {
        forget_module_instances(job.id);
        modules_message = "模块已删除";
        ack_message     = job.name + " 已删除";
        if (!job.stopped.empty()) {
            ack_message += "（已自动停止 " + std::to_string(job.stopped.size()) + " 个运行中的实例）";
        }
    } else {
        modules_message = remove_error;
        error           = remove_error;
        const std::string failed = restart_instances(job.stopped, nullptr);
        if (!failed.empty()) {
            error += "；" + failed;
        }
        ack_message = job.name + " 删除失败：" + error;
    }

    after_module_change(removed, modules_message);

    std::string ack;
    json::JsonWriter writer{ack};
    writer.obj_begin();
    writer.key("type").str("ack");
    writer.key("command").str("delete_module");
    writer.key("ok").boolean(removed);
    if (!ack_message.empty()) {
        writer.key("message").str(ack_message);
    }
    if (!removed && !error.empty()) {
        writer.key("error").str(error);
    }
    writer.obj_end();
    server_.send_text(job.conn, ack);
}

void IpcServer::poll_pending_delete() {
    if (!pending_delete_.active) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < pending_delete_.next_try) {
        return;
    }
    if (ctx_.modules == nullptr) {
        finish_pending_delete(false, "module registry not available");
        return;
    }
    std::string remove_error;
    if (ctx_.modules->remove_module(pending_delete_.id, remove_error)) {
        finish_pending_delete(true, {});
        return;
    }
    if (--pending_delete_.attempts_left <= 0) {
        finish_pending_delete(false, remove_error);
        return;
    }
    pending_delete_.next_try = now + std::chrono::milliseconds(80);
}


} // namespace fgb::web
