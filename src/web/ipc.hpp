// UI ↔ 引擎的控制面 IPC。
//
// 形态：`ws://127.0.0.1:<port>/ws`，JSON 文本帧。
//   - 引擎 → UI：hello / catalog（参数名表，只在连接建立时发一次）/ status / params / log
//                notice（删除/安装/更新这类异步动作的最终结果，成功失败都推）
//   - UI → 引擎：set_filter / reload_avatar / set_log_level / quit，逐条回 ack
//
// 为什么是 WebSocket 而不是让页面轮询 HTTP：
//   1. 推送，不轮询。参数热力图要 10 Hz 刷新，轮询会把请求-响应延迟抖到画面上
//   2. 一条连接既下行又上行，滑杆改动随手就能回传，不用为每个动作设计一个 URL
//   3. 参数名表只发一次，后续每帧只发数值数组（365 个数字 ≈ 2.4 KB），轮询做不到这个
//
// 同端口仍然保留 `/api/status`、`/api/params` 两个只读 HTTP 接口：curl 能验，
// 自动化测试不依赖浏览器；页面的静态资源也由这里发（WebView2 直接用 http 源加载，
// 省掉 https 页面连 ws:// 回环时的 mixed-content 麻烦）。
#pragma once

#include "base/json.hpp"
#include "base/process_stats.hpp"
#include "config/outputs.hpp"
#include "config/settings.hpp"
#include "core/process/one_euro.hpp"
#include "engine/engine.hpp"
#include "net/update_manager.hpp"
#include "net/ws_server.hpp"
#include "openvr/steamvr.hpp"
#include "openvr/steamvr_watch.hpp"
#include "params/calibration.hpp"
#include "params/preview_tap.hpp"
#include "sinks/capture_sink.hpp"
#include "sinks/openvr_gaze_sink.hpp"
#include "sinks/shm_sink.hpp"
#include "sinks/udp_binary_sink.hpp"
#include "sinks/vmc_sink.hpp"
#include "sinks/vrchat_sink.hpp"
#include "sinks/vrss_gaze_sink.hpp"
#include "sinks/ws_json_sink.hpp"
#include "sources/vrcft_source.hpp"
#include "vrcft/module_library.hpp"
#include "vrcft/module_registry.hpp"
#include "vrcft/native_library.hpp"
#include "gaze_calib/probe.hpp"
#include "gaze_calib/session.hpp"
#include "vrss/workflow.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fgb::web {

// 一个正在跑的模块实例。多实例（两个 vrcft 各加载一个模块，分别供眼追/表情）时，
// 界面上必须能按实例看状态——只显示"第一个"会让另一路的问题被藏起来。
struct RunningModule {
    std::string display_name; // "vrcft[1]"，与 --eye-source 里用的名字一致
    std::string module_id;    // 注册表 id（GUID）
    std::string module_name;  // 展示名（VRCFTPicoModule）
    bool host_process = false; // 是否由 fgb-host-native.exe 承载
    const ISource* source = nullptr;
};

struct IpcContext {
    Engine* engine     = nullptr;
    VrchatSink* sink   = nullptr; // 可能为空（没配 OSC 输出）
    VmcSink* vmc_out   = nullptr; // 可能为空（没开 --vmc-out）
    ShmSink* shm_out   = nullptr; // 可能为空（没开 --shm）
    WsJsonSink* ws_out = nullptr; // 可能为空（没开 --ws-out）
    UdpBinarySink* udp_out = nullptr; // 可能为空（没开 --udp-out）
    VrssGazeSink* vrss_out = nullptr; // 可能为空（没有 VRSS 组件/控制面）
    OpenVrGazeSink* openvr_out = nullptr; // 可能为空（没有 OpenVR 注视输出）
    CaptureSink* capture_out = nullptr;   // 可能为空（无控制面）
    std::filesystem::path osc_map_path;
    std::filesystem::path captures_dir;
    vrss::Workflow* vrss   = nullptr; // 可能为空（没有控制面/未启用 VRSS）
    gaze_calib::Session* gaze_calib = nullptr; // 可能为空（没有控制面/SteamVR overlay）
    gaze_calib::Probe* gaze_probe   = nullptr; // 注视点探针（头显里画两个点）
    FaceFilter* filter = nullptr; // 可能为空（未启用滤波）

    // 校准：tap 固定挂在校准之前；applier 即使没有档案也会挂一个空的（全透传），
    // 否则用户打开校准页时没有可写的 profile，只能重启引擎（ADR-0021 §热更新）。
    params::PreviewTap* preview         = nullptr;
    params::CalibrationApplier* calib   = nullptr;
    std::filesystem::path calib_path;   // 保存目标：--calibration 显式档案优先，否则默认档案
    bool calib_loaded = false;          // 启动时是否真的读到了档案（界面文案用）
    // 命名校准存档的目录；空表示界面上的存档功能不可用
    std::filesystem::path calib_archives_dir;

    std::string source_name;
    std::vector<std::string> source_names; // 逐个实例名，角色解析用
    std::string params_mode;
    std::string eye_mode;
    std::string eye_angles; // 眼动角度来源（gaze / eyes），随输出设置重启生效
    std::string face_mode;
    std::string output_scope;

    // 输出页保存的目标：启动时加载/应用，set_outputs 写回文件；下次启动生效
    config::OutputOptions outputs;
    std::filesystem::path outputs_path;
    // 命名输出预设的目录；空表示界面上的预设功能不可用
    std::filesystem::path outputs_profiles_dir;

    // 运行设置（滤波 / 日志级别 / 标定范围）：启动时由命令行加载，界面改一次写一次。
    // 空路径表示"这次没有设置文件可写"（只在极简测试环境出现），此时只改内存。
    config::EngineSettings settings;
    std::filesystem::path settings_path;

    std::filesystem::path ui_dir;    // 静态页面根目录，空表示不发页面
    std::filesystem::path exe_dir;   // 产品 exe 所在目录；app.vrmanifest 在它旁边

    // 启动后自动查一次更新（默认开）。探针/回放/离线环境用 --no-update-check 关掉，
    // 免得每次跑测试都去访问 GitHub。
    bool auto_update = true;
    // 只给探针：假装自己是安装版，才能验证下载与安装路径（见 update::Manager 构造）
    bool update_assume_installed = false;

    // 模块管理：非 vrcft 输入时为空。列表是"磁盘上有什么"，运行态在每个实例那边。
    vrcft::ModuleRegistry* modules = nullptr;
    // restart_engine 命令：置位后引擎以退出码 3 结束，桌面入口据此重新拉起
    std::atomic<bool>* restart_engine = nullptr;
    // install_update 命令：置位后引擎以退出码 4 结束，桌面入口据此安静退出，
    // 让已经启动的安装器接管（ADR-0036）；与 restart_engine 互斥
    std::atomic<bool>* apply_update = nullptr;
    std::vector<RunningModule> running_modules;
    std::string active_module_id; // 注册表里"下次启动加载"的那个，与运行态不是一回事

    std::atomic<bool>* quit = nullptr;
    // 与 quit 同时置位，但只表示"控制面要求停止"（退出码 6）。外壳据此判断该不该
    // 自动拉起：Ctrl+C / 关控制台 / 崩溃都不置这一位。
    std::atomic<bool>* user_stop = nullptr;
    // 「SteamVR 退出后自动退出」真的触发时置位：引擎以退出码 5 结束，外壳据此
    // 把窗口/托盘一起收掉，而不是当成"引擎被用户停了"继续驻留（ADR-0047）
    std::atomic<bool>* steamvr_exit = nullptr;
};

class IpcServer {
public:
    explicit IpcServer(IpcContext context);
    ~IpcServer();

    IpcServer(const IpcServer&)            = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    bool start(std::uint16_t port, std::string& error);
    void stop();

    std::uint16_t port() const noexcept { return server_.port(); }
    std::size_t client_count() const noexcept { return server_.ready_count(); }

    // 引擎主循环里每帧调用。内部自带节流：状态与参数各 10 Hz 推送。
    void pump(int timeout_ms);

    // 退出前兜底：把还没写盘的那套校准存回"选中的那一份"（ADR-0055）。页面这时可能已经
    // 销毁（关窗即释放 WebView2），退出路径的保存只能由引擎侧做，不能指望页面的自动保存。
    void flush_calibration();

private:
    struct LogLine {
        int level = 2;
        std::string tag;
        std::string message;
    };

    void build_hello(std::string& out) const;
    void build_catalog(std::string& out);
    void build_status(std::string& out);
    void build_params(std::string& out);
    void build_gaze(std::string& out);
    void build_modules(std::string& out);
    void build_library(std::string& out);
    // 原生模块库挂在同一条 library 消息的 native 段里：两个标签页共享一次广播，
    // 也共享"安装完成后重算已装/可更新"的时机。
    void append_native_library(json::JsonWriter& writer);
    void build_metrics(std::string& out); // status 的公共部分，HTTP 接口复用
    void build_calibration(std::string& out);
    void build_calibration_profiles(std::string& out) const;
    void build_preview(std::string& out);
    void build_steamvr(std::string& out) const;
    void build_output_profiles(std::string& out) const;
    void broadcast_output_profiles();
    void start_diagnostics_export(const std::filesystem::path& output = {}, bool reveal = false);
    // 更新状态的唯一出口：快照 → update 消息。晚连上的界面靠 on_open 里补发一次。
    void build_update(std::string& out) const;
    void build_vrss(std::string& out);
    void build_gaze_calib(std::string& out);
    void build_osc_map(std::string& out) const;
    void build_captures(std::string& out) const;
    void cleanup_upload_zip() noexcept;
    void broadcast_update();
    void tick_auto_update();
    // 校准档案变了就广播：多个页面/探针连上来时各自显示一致的状态
    void broadcast_calibration();
    void broadcast_calibration_profiles();
    // per-instance 运行态；state/error 都来自对应的 VrcftSource
    const char* module_state(const RunningModule& module) const noexcept;

    void send_backlog(std::intptr_t conn);
    void handle_text(std::intptr_t conn, std::string_view text);
    bool handle_http(const net::ws::HttpHead& head, std::string& body,
                     std::string& content_type);
    bool serve_static(std::string_view path, std::string& body, std::string& content_type) const;
    bool serve_module_icon(std::string_view encoded_id, std::string& body,
                           std::string& content_type) const;
    void flush_logs();
    void refresh_catalog();
    void poll_picker();
    void start_picker();

    // ---- 校准档案导入 / 导出（ADR-0050）----
    // 系统文件对话框是模态阻塞的，和模块安装包选择一样丢到后台线程，
    // 结果在 pump() 里统一处理（WsServer 不是线程安全的）。
    void start_calibration_dialog(bool save, const std::string& suggested_name,
                                  const std::string& profile_name);
    void poll_calibration_dialog();
    // 导出：把内存里这套校准写到 target。profile_name 非空时一并写 `[profile] name=`，
    // 文件在下拉里再导入时能回到同名存档。
    bool export_calibration_file(const std::filesystem::path& target,
                                 const std::string& profile_name, std::string& error);
    // 导入：读文件 → 热加载 → 写回当前档案（选中存档时连它一起写），失败则原样不动。
    bool import_calibration_file(const std::filesystem::path& source,
                                 const std::string& profile_name, std::string& error);
    void finish_calibration_file(bool save, const std::string& path,
                                 const std::string& profile_name);
    void after_module_change(bool ok, const std::string& message, bool auto_select_if_empty = true);
    // 把 ctx_.settings 写回 settings.ini；返回空串表示成功（没有路径可写也算成功）。
    // 界面没有"保存"按钮，所以每个改设置的命令都要走这里，否则重启就回到默认值。
    std::string persist_settings();
    // 记住校准页下拉里选中的存档（空 = 默认存档）。下次启动界面停在这一项上，
    // 否则每次重开都弹回默认存档，用户会以为自己选的存档没生效。
    void remember_cal_archive(const std::string& name);
    // 「默认存档」这份存档自己的文件（ADR-0054）。calibration.ini 只是启动镜像：
    // 应用/新建任何命名存档都会把它覆盖成那份存档的内容，所以默认存档的修改必须
    // 另存一份，切回来时读这一份，否则新建一次存档就把默认存档的调校抹掉了。
    std::filesystem::path calib_default_slot() const;
    // 把「默认存档」读回内存并同步写启动镜像。下拉退到「默认存档」的每条路径都要走它：
    // 选回默认存档（reload_calibration）、删掉正在编辑的那份存档。只删文件/只改选中项
    // 而内存还留着上一份内容，就会出现"显示默认存档、跑的是别的存档的参数"。
    bool apply_calib_default_slot(std::string& error);
    // 把内存里这套校准写回 selected_name 那一份（空 = 默认存档槽），并同步启动镜像。
    // rotate_backup=false 用于自动保存/退出兜底：不动 .bak（ADR-0055）。
    // 选中的存档已经不存在时直接失败，绝不"顺手把它建回来"。
    bool save_calibration_now(const std::string& selected_name, bool rotate_backup,
                              std::string& error);
    // 启动时补齐默认存档槽：升级上来的用户只有 calibration.ini，它那一套就是默认存档。
    void seed_calib_default_slot();
    // 写「SteamVR 退出后自动退出」并落盘；返回空串表示成功（没有路径可写也算成功）。
    // 自启动开关从关打到开时，这个函数会被顺手调用一次（ADR-0047）。
    std::string set_exit_with_steamvr(bool enabled);
    // OpenVR 注视输出开关/帧率热生效，并在开启时按需自动注册 SteamVR 驱动
    void apply_openvr_outputs(const config::OutputOptions& next, std::string& note);

    // 删除 / 安装 / 更新要替换 DLL，而 Windows 不允许改写正在被加载的文件。
    // 以前的做法是弹窗让用户自己去实例行点「停止」；现在由这三个协助函数代劳。
    std::vector<std::string> stop_module_instances(const std::string& module_id);
    bool start_instance(const std::string& display_name, std::string& error);
    // 模块删除后把它的输入源从引擎里摘掉（否则输入源/帧率还挂着一个不存在的模块）
    void forget_module_instances(const std::string& module_id);

    // 异步安装（模块库下载完才落盘）代停的实例与结果，整理成一次可读的提醒。
    // 一个库同时只有一个安装任务，所以按库各存一条。
    struct ModuleJob {
        std::string module_id;
        std::string name;
        std::string version;
        std::vector<std::string> stopped_instances;
        bool update = false;
        bool active = false;
    };
    ModuleJob& job_for(bool native) { return native ? native_job_ : vrcft_job_; }
    void finish_module_job(bool native, bool ok, const std::string& error);
    // 停掉的实例恢复运行；返回第一条失败原因（空 = 都起来了），restored 回填成功数
    std::string restart_instances(const std::vector<std::string>& names, std::size_t* restored);
    void broadcast_notice(bool ok, const std::string& text);
    void sync_auto_hmd_geometry();
    void poll_pending_delete();
    void finish_pending_delete(bool removed, const std::string& remove_error);

    // 删除模块遇到 DLL 句柄延迟释放时，在 pump() 里按 80 ms 非阻塞重试，
    // 绝不在 120 Hz 引擎线程里 sleep_for(720 ms)。
    struct PendingDeleteJob {
        bool active = false;
        net::WsServer::ConnId conn = -1;
        std::string id;
        std::string name;
        std::vector<std::string> stopped;
        int attempts_left = 0;
        std::chrono::steady_clock::time_point next_try{};
    };
    PendingDeleteJob pending_delete_;

    IpcContext ctx_;
    net::WsServer server_;
    std::string broadcast_scratch_;
    std::string catalog_json_;
    bool catalog_dirty_ = true;
    bool catalog_sync_init_ = false;
    std::string catalog_avatar_id_;
    std::string catalog_avatar_source_;
    bool catalog_face_native_      = false;
    OutputScope catalog_output_scope_ = OutputScope::all;
    std::size_t catalog_matched_   = 0;
    std::size_t catalog_param_cnt_ = 0;

    ProcessSampler process_sampler_;
    ProcessStats last_process_;
    std::chrono::steady_clock::time_point last_process_sample_{};
    std::chrono::steady_clock::time_point last_status_{};
    std::chrono::steady_clock::time_point last_params_{};
    std::chrono::steady_clock::time_point last_gaze_{};
    std::chrono::steady_clock::time_point last_preview_{};
    std::uint64_t last_frames_  = 0; // fps 用两次推送之间的增量算
    double last_fps_            = 0.0;
    // 每个输入源各自的帧率。多模块时总和没有参考价值：一路 30 Hz、一路停摆，
    // 加起来照样像个正常数字，看不出是哪一路不动（ADR-0044）。
    std::unordered_map<std::string, std::uint64_t> last_source_frames_;
    std::unordered_map<std::string, double> source_fps_;
    std::chrono::steady_clock::time_point last_source_fps_{};
    // 只有校准页打开时才推 preview；页面走了要立刻停，别让引擎白拷 88 个值
    bool preview_wanted_ = false;
    // 上次保存/加载的档案：和内存里的比一下就知道有没有未保存改动
    params::CalibrationProfile saved_profile_{};
    bool calib_loaded_ = false;

    struct PickerState {
        std::atomic<bool> running{true};
        std::atomic<bool> ready{false};
        std::mutex mutex;
        std::string path;
    };

    // 校准导入/导出的文件对话框。profile_name 在对话框打开的那一刻定下：
    // 用户等对话框时改了存档下拉，也不该把这次导出/导入写到别的文档上。
    struct FileDialogState {
        std::atomic<bool> running{true};
        std::atomic<bool> ready{false};
        std::mutex mutex;
        std::string path;
        bool save = false;
        std::string profile_name;
    };

    std::deque<LogLine> logs_;        // 待推送（UI 没连上时暂存，有上限）
    std::deque<LogLine> recent_logs_; // 最近若干行，新连接建立时补发
    std::mutex log_mutex_;
    // 诊断包在后台打包，结果交给 pump() 在引擎线程广播（WsServer 不是线程安全的）
    std::thread diag_thread_;
    std::atomic<bool> diag_running_{false};
    std::mutex diag_mutex_;
    std::string diag_result_;
    bool diag_result_pending_ = false;
    // 导出成功后要在资源管理器里选中 zip：交给 pump() 在引擎线程打开
    std::filesystem::path diag_reveal_path_;
    bool diag_reveal_pending_ = false;

    // 自动更新在后台线程跑（检查 + 下载）；引擎主循环只取快照并广播
    std::unique_ptr<update::Manager> updater_;
    std::chrono::steady_clock::time_point auto_update_due_{};
    bool auto_update_kicked_ = false;
    // install_update 不在 on_text 回调里重入 server_.poll()，改为延迟在 pump() 退出，
    // 让"正在安装"广播帧安全刷出，避免 Clients vector 扩容/擦除引发悬空引用。
    bool pending_update_exit_ = false;
    std::chrono::steady_clock::time_point update_exit_deadline_{};

    // 拖放安装 .zip 的分片上传暂存状态
    struct ZipUploadState {
        bool active = false;
        std::filesystem::path path;
        std::FILE* file = nullptr;
        std::uint64_t expected = 0;
        std::uint64_t received = 0;
    };
    ZipUploadState zip_upload_;

    // DLL 内嵌图标提取一次就够：按 DLL 路径/大小/修改时间做戳，模块升级后自动失效
    struct IconCacheEntry {
        std::string stamp;
        std::string content_type;
        std::string bytes;
    };
    mutable std::unordered_map<std::string, IconCacheEntry> icon_cache_;

    std::unique_ptr<vrcft::ModuleLibrary> library_;
    std::unique_ptr<vrcft::NativeLibrary> native_library_;
    // OpenVR 初始化会阻塞，放在后台线程；命令结果由 pump() 广播
    std::unique_ptr<steamvr::Service> steamvr_;
    ModuleJob vrcft_job_;
    ModuleJob native_job_;
    // 库安装的相位只在 pump() 里读一次：下一条命令不会重置它，但两条库各自独立
    std::string last_vrcft_phase_  = "idle";
    std::string last_native_phase_ = "idle";
    std::shared_ptr<PickerState> picker_;
    std::shared_ptr<FileDialogState> calib_dialog_;
    std::chrono::steady_clock::time_point last_library_push_{};
    std::chrono::steady_clock::time_point last_vrss_{};
    std::chrono::steady_clock::time_point last_gaze_calib_{};
    // SteamVR 退出检测：每秒查一次 vrserver.exe，判定去抖在 ExitWatch 里
    steamvr::ExitWatch steamvr_exit_watch_;
    std::chrono::steady_clock::time_point last_steamvr_watch_{};
};

} // namespace fgb::web
