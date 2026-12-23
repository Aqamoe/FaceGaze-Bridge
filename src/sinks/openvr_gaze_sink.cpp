#include "sinks/openvr_gaze_sink.hpp"

#include "base/log.hpp"
#include "base/process_stats.hpp"
#include "openvr/driver_reg.hpp"
#include "openvr/steamvr_watch.hpp"

#include <chrono>
#include <cmath>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fgb {
namespace {

constexpr char kTag[]                      = "openvr-out";
constexpr std::uint64_t kFreshLimitNs      = 100'000'000ull; // 100 ms：兼顾 30 Hz 摄像头与低延迟停发
constexpr std::uint64_t kDriverHeartbeatMs = 2000;

std::uint64_t qpc_now() noexcept {
#ifdef _WIN32
    LARGE_INTEGER counter{};
    if (::QueryPerformanceCounter(&counter)) {
        return static_cast<std::uint64_t>(counter.QuadPart);
    }
#endif
    return 0;
}

std::uint64_t qpc_freq() noexcept {
#ifdef _WIN32
    static const std::uint64_t freq = [] {
        LARGE_INTEGER f{};
        if (::QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            return static_cast<std::uint64_t>(f.QuadPart);
        }
        return 10'000'000ull;
    }();
    return freq;
#else
    return 1'000'000'000ull;
#endif
}

std::uint64_t qpc_elapsed_ms(std::uint64_t from, std::uint64_t to) noexcept {
    if (from == 0 || to <= from) {
        return 0;
    }
    return ((to - from) * 1000ull) / qpc_freq();
}

bool fresh(std::uint64_t ts, std::uint64_t now_ns) noexcept {
    if (ts == 0 || ts > now_ns) {
        return true;
    }
    return now_ns - ts <= kFreshLimitNs;
}

bool finite_vec3(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

} // namespace

const char* openvr_no_data_code(OpenVrNoData reason) noexcept {
    switch (reason) {
    case OpenVrNoData::None: return "ok";
    case OpenVrNoData::Disabled: return "disabled";
    case OpenVrNoData::SteamVrNotRunning: return "steamvr-not-running";
    case OpenVrNoData::DriverNotRegistered: return "driver-not-registered";
    case OpenVrNoData::DriverNotLoaded: return "driver-not-loaded";
    case OpenVrNoData::HmdNotAttached: return "hmd-not-attached";
    case OpenVrNoData::NativeGazePresent: return "native-gaze-present";
    case OpenVrNoData::NoGaze: return "waiting-gaze";
    case OpenVrNoData::StaleGaze: return "stale-gaze";
    }
    return "waiting-gaze";
}

const char* openvr_no_data_message(OpenVrNoData reason) noexcept {
    switch (reason) {
    case OpenVrNoData::None: return "正在向 OpenVR 输出注视点";
    case OpenVrNoData::Disabled: return "OpenVR 注视输出已关闭";
    case OpenVrNoData::SteamVrNotRunning: return "等待 SteamVR 启动";
    case OpenVrNoData::DriverNotRegistered: return "SteamVR 眼追驱动未注册";
    case OpenVrNoData::DriverNotLoaded: return "驱动已注册，请重启 SteamVR 以加载";
    case OpenVrNoData::HmdNotAttached: return "驱动已加载，等待 SteamVR 挂载头显";
    case OpenVrNoData::NativeGazePresent:
        return "检测到 SteamVR 已有原生注视点数据，已自动暂停输出以避免冲突";
    case OpenVrNoData::NoGaze: return "注视源当前没有可用注视方向";
    case OpenVrNoData::StaleGaze: return "注视数据已过期";
    }
    return "注视源当前没有可用注视方向";
}

OpenVrGazeSink::OpenVrGazeSink(OpenVrSinkConfig config) : config_(std::move(config)) {
    enabled_flag_.store(config_.enabled, std::memory_order_release);
    exe_dir_copy_ = config_.exe_dir;
}

OpenVrGazeSink::~OpenVrGazeSink() { stop(); }

bool OpenVrGazeSink::open_shm() noexcept {
#ifdef _WIN32
    if (shm_ != nullptr) {
        return true;
    }
    HANDLE mapping = ::CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(openvr_gaze::OpenVrGazeShm)), openvr_gaze::kShmNameW);
    if (mapping == nullptr) {
        return false;
    }
    void* view = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                 sizeof(openvr_gaze::OpenVrGazeShm));
    if (view == nullptr) {
        ::CloseHandle(mapping);
        return false;
    }
    shm_mapping_ = mapping;
    shm_         = static_cast<openvr_gaze::OpenVrGazeShm*>(view);
    openvr_gaze::init_shm_header(*shm_);
    return true;
#else
    return false;
#endif
}

void OpenVrGazeSink::close_shm() noexcept {
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(mutex_);
    if (shm_ != nullptr) {
        ::UnmapViewOfFile(shm_);
        shm_ = nullptr;
    }
    if (shm_mapping_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(shm_mapping_));
        shm_mapping_ = nullptr;
    }
#endif
}

void OpenVrGazeSink::write_disabled_shm() noexcept {
    if (shm_ == nullptr) {
        return;
    }
    openvr_gaze::EngineToDriver empty{};
    empty.publish_qpc = qpc_now();
    empty.enabled     = 0;
    openvr_gaze::write_engine(*shm_, empty);
}

bool OpenVrGazeSink::start() {
    if (started_) {
        return true;
    }
    if (config_.rate_hz < 1 || config_.rate_hz > 120) {
        FGB_ERROR(kTag, "OpenVR 帧率必须在 1..120 Hz，当前 %d", config_.rate_hz);
        return false;
    }
    if (!open_shm()) {
        FGB_ERROR(kTag, "无法创建 OpenVR 注视共享内存");
        return false;
    }
    interval_ns_ = 1'000'000'000ull / static_cast<std::uint64_t>(config_.rate_hz);
    throttle_.reset();
    enabled_flag_.store(config_.enabled, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_        = true;
        status_         = OpenVrSinkStatus{};
        status_.enabled = config_.enabled;
        status_.reason  = config_.enabled ? OpenVrNoData::SteamVrNotRunning
                                          : OpenVrNoData::Disabled;
    }
    write_disabled_shm();

    stop_monitor_.store(false, std::memory_order_release);
    monitor_thread_ = std::thread(&OpenVrGazeSink::monitor_loop, this);

    FGB_INFO(kTag, "OpenVR 注视输出就绪（%d Hz，%s）", config_.rate_hz,
             config_.enabled ? "已启用" : "未启用");
    return true;
}

void OpenVrGazeSink::stop() noexcept {
    stop_monitor_.store(true, std::memory_order_release);
    trigger_probe();
    if (monitor_thread_.joinable()) {
        monitor_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
    }
    steamvr_quit_seen_.store(false, std::memory_order_release);
    write_disabled_shm();
    close_shm();
}

void OpenVrGazeSink::set_config(const OpenVrSinkConfig& config) noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        if (config_.rate_hz >= 1 && config_.rate_hz <= 120) {
            interval_ns_ = 1'000'000'000ull / static_cast<std::uint64_t>(config_.rate_hz);
        }
        status_.enabled = config_.enabled;
        if (!config_.enabled) {
            status_.active = false;
            status_.reason = OpenVrNoData::Disabled;
        }
    }
    {
        std::lock_guard<std::mutex> plock(probe_mutex_);
        exe_dir_copy_ = config.exe_dir;
    }
    enabled_flag_.store(config.enabled, std::memory_order_release);
    if (!config.enabled) {
        disabled_shm_dirty_.store(true, std::memory_order_release);
    } else {
        disabled_shm_dirty_.store(true, std::memory_order_release);
    }
    trigger_probe();
}

void OpenVrGazeSink::set_projection(const GazeProjection& projection) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.projection = projection;
}

OpenVrSinkConfig OpenVrGazeSink::config() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

SinkStats OpenVrGazeSink::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

OpenVrSinkStatus OpenVrGazeSink::status() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    OpenVrSinkStatus out = status_;
    // 禁用态 submit() 走零锁快返，这里仍补读实时探测状态，让界面能看到驱动是否就绪
    if (!out.enabled) {
        out.steamvr_running   = steamvr_running_.load(std::memory_order_acquire);
        out.driver_registered = driver_registered_.load(std::memory_order_acquire);
        if (started_ && shm_ != nullptr && openvr_gaze::shm_header_valid(*shm_)) {
            const std::uint64_t hb = shm_->heartbeat_qpc.load(std::memory_order_acquire);
            out.driver_loaded      = hb != 0 && qpc_elapsed_ms(hb, qpc_now()) <= kDriverHeartbeatMs;
            out.hmd_attached       = out.driver_loaded &&
                                     shm_->hmd_attached.load(std::memory_order_acquire) != 0;
            out.native_gaze        = (out.driver_loaded &&
                                      shm_->native_active.load(std::memory_order_acquire) != 0) ||
                                     (!out.driver_loaded &&
                                      client_native_gaze_.load(std::memory_order_acquire));
            out.driver_submitted   = shm_->submitted_frames.load(std::memory_order_relaxed);
        }
    }
    return out;
}

void OpenVrGazeSink::trigger_probe() noexcept {
    {
        std::lock_guard<std::mutex> lock(probe_mutex_);
        probe_wake_ = true;
    }
    probe_cv_.notify_one();
}

void OpenVrGazeSink::monitor_loop() {
    steamvr::ClientGazeSession client_session;
    bool was_native_gaze = false;
    std::string access_denied_session;
    std::string quit_seen_session;

    while (!stop_monitor_.load(std::memory_order_acquire)) {
        std::filesystem::path exe_dir;
        {
            std::lock_guard<std::mutex> lock(probe_mutex_);
            exe_dir     = exe_dir_copy_;
            probe_wake_ = false;
        }

        const bool enabled = enabled_flag_.load(std::memory_order_acquire);
#ifdef _WIN32
        const ProcessProbe vr_probe = probe_process(L"vrserver.exe");
#else
        const ProcessProbe vr_probe{};
#endif
        const bool steamvr_up = vr_probe.running;
        steamvr_running_.store(steamvr_up, std::memory_order_release);
        if (!steamvr_up) {
            access_denied_session.clear();
            quit_seen_session.clear();
            steamvr_quit_seen_.store(false, std::memory_order_release);
        } else if (!quit_seen_session.empty() && vr_probe.identity != quit_seen_session) {
            quit_seen_session.clear();
            steamvr_quit_seen_.store(false, std::memory_order_release);
        }

        if (!exe_dir.empty()) {
            const bool registered =
                steamvr::eye_driver_registered(steamvr::eye_driver_dir(exe_dir));
            driver_registered_.store(registered, std::memory_order_release);
        }

        const steamvr::ServerConnectGate gate = steamvr::evaluate_server_gate(
            vr_probe.running, vr_probe.access_denied, vr_probe.age_ms);
        const bool session_quitting =
            !quit_seen_session.empty() && vr_probe.identity == quit_seen_session;
        if (!enabled || gate != steamvr::ServerConnectGate::Ready || session_quitting) {
            if (!enabled) {
                steamvr_quit_seen_.store(false, std::memory_order_release);
            }
            client_session.close();
            client_native_gaze_.store(false, std::memory_order_release);
            was_native_gaze = false;
            if (enabled && gate == steamvr::ServerConnectGate::AccessDenied &&
                vr_probe.identity != access_denied_session) {
                FGB_WARN(kTag,
                         "无法访问 vrserver.exe（权限不足：SteamVR 可能以管理员权限运行），"
                         "暂停客户端原生眼追探测以避免干扰 SteamVR");
                access_denied_session = vr_probe.identity;
            }
        } else {
            steamvr::ClientGazeProbe probe;
            client_session.poll(probe);
            if (probe.quit_seen) {
                quit_seen_session = vr_probe.identity;
                steamvr_quit_seen_.store(true, std::memory_order_release);
                client_native_gaze_.store(false, std::memory_order_release);
                was_native_gaze = false;
            }

            bool driver_loaded = false;
            if (shm_ != nullptr && openvr_gaze::shm_header_valid(*shm_)) {
                const std::uint64_t hb = shm_->heartbeat_qpc.load(std::memory_order_acquire);
                driver_loaded =
                    (hb != 0 && qpc_elapsed_ms(hb, qpc_now()) <= kDriverHeartbeatMs);
            }

            // 防止自激振荡：驱动已加载时由 vrserver.exe 内的 !g_in_fgb_call 拦截裁定
            // 是否有原生眼追；不再回退参考只读的 GetEyeTrackedFoveationCenter()，避免
            // 短暂无数据/停发后误读自身残留注视点。仅在驱动未加载时用客户端探测兜底。
            if (driver_loaded) {
                client_native_gaze_.store(false, std::memory_order_release);
            } else {
                client_native_gaze_.store(probe.foveation_active, std::memory_order_release);
            }

            if (probe.has_projection) {
                GazeProjection proj;
                for (int i = 0; i < 2; ++i) {
                    for (int k = 0; k < 4; ++k) {
                        proj.eyes[i].tangent[k] = probe.tangent[i][k];
                    }
                    for (int k = 0; k < 9; ++k) {
                        proj.eyes[i].rotation[k] = probe.rotation[i][k];
                    }
                }
                proj.valid = proj.eyes[0].valid() && proj.eyes[1].valid();
                if (proj.valid) {
                    std::lock_guard<std::mutex> lock(probe_mutex_);
                    probe_projection_ = proj;
                }
            }

            const bool shm_native =
                driver_loaded && shm_ != nullptr &&
                shm_->native_active.load(std::memory_order_acquire) != 0;
            const bool client_native =
                !driver_loaded && client_native_gaze_.load(std::memory_order_acquire);
            const bool now_native = shm_native || client_native;
            if (now_native != was_native_gaze) {
                was_native_gaze = now_native;
                if (now_native) {
                    const bool shm_ok =
                        shm_ != nullptr && openvr_gaze::shm_header_valid(*shm_);
                    const std::uint64_t native_frames =
                        shm_ok ? shm_->native_frames.load(std::memory_order_relaxed) : 0;
                    const std::uint64_t submitted_frames =
                        shm_ok ? shm_->submitted_frames.load(std::memory_order_relaxed) : 0;
                    FGB_INFO(kTag,
                             "检测到 SteamVR 已有注视点数据（来源=%s，driver_loaded=%d，native_frames=%llu，submitted_frames=%llu），自动暂停 OpenVR 输出以避免冲突",
                             shm_native ? "驱动侧原生眼追" : "客户端只读探测",
                             driver_loaded ? 1 : 0,
                             static_cast<unsigned long long>(native_frames),
                             static_cast<unsigned long long>(submitted_frames));
                } else {
                    FGB_INFO(kTag, "SteamVR 原生注视点已停止，恢复 OpenVR 输出资格");
                }
            }
        }

        // 关闭状态下延长后台探测周期（2s），避免闲置时高频枚举进程与读盘；
        // set_config / trigger_probe / stop 会立刻唤醒。
        const auto wait_interval =
            enabled ? std::chrono::milliseconds(250) : std::chrono::milliseconds(2000);
        std::unique_lock<std::mutex> lock(probe_mutex_);
        probe_cv_.wait_for(lock, wait_interval, [this] {
            return stop_monitor_.load(std::memory_order_acquire) || probe_wake_;
        });
    }

    client_session.close();
}

OpenVrNoData OpenVrGazeSink::evaluate_gate(const OpenVrGateInputs& inputs) noexcept {
    if (!inputs.enabled) {
        return OpenVrNoData::Disabled;
    }
    if (!inputs.steamvr_running) {
        return OpenVrNoData::SteamVrNotRunning;
    }
    // 驱动已加载时以驱动侧 !g_in_fgb_call 拦截结果为准，忽略客户端只读探测，避免自激误判。
    if (inputs.driver_native_active ||
        (!inputs.driver_loaded && inputs.client_foveation_native)) {
        return OpenVrNoData::NativeGazePresent;
    }
    if (!inputs.driver_loaded) {
        return inputs.driver_registered ? OpenVrNoData::DriverNotLoaded
                                        : OpenVrNoData::DriverNotRegistered;
    }
    if (!inputs.hmd_attached) {
        return OpenVrNoData::HmdNotAttached;
    }
    return OpenVrNoData::None;
}

bool OpenVrGazeSink::build_payload(const GazeState& gaze, std::uint64_t now_ns,
                                   const OpenVrSinkConfig& config,
                                   openvr_gaze::EngineToDriver& out,
                                   OpenVrNoData& reason) noexcept {
    out    = openvr_gaze::EngineToDriver{};
    reason = OpenVrNoData::NoGaze;

    Vec3 dir{};
    bool have_dir = false;

    if (gaze.valid && finite_vec3(gaze.dir_local)) {
        const float len = length(gaze.dir_local);
        if (len > 1e-6f) {
            if (!fresh(gaze.capture_ts_ns, now_ns)) {
                reason = OpenVrNoData::StaleGaze;
                return false;
            }
            dir      = gaze.dir_local * (1.0f / len);
            have_dir = true;
        }
    }

    if (!have_dir &&
        (gaze.point_viewport || gaze.space == GazeSpace::viewport ||
         gaze.space == GazeSpace::calibrated) &&
        (gaze.left_point_valid || gaze.right_point_valid)) {
        const std::uint64_t left_ts =
            gaze.left_capture_ts_ns != 0 ? gaze.left_capture_ts_ns : gaze.capture_ts_ns;
        const std::uint64_t right_ts =
            gaze.right_capture_ts_ns != 0 ? gaze.right_capture_ts_ns : gaze.capture_ts_ns;
        if ((gaze.left_point_valid && !fresh(left_ts, now_ns)) ||
            (gaze.right_point_valid && !fresh(right_ts, now_ns))) {
            reason = OpenVrNoData::StaleGaze;
            return false;
        }
        if (config.projection.valid) {
            Vec3 sum{0.0f, 0.0f, 0.0f};
            int count = 0;
            Vec3 eye_dir{};
            if (gaze.left_point_valid &&
                unproject_viewport(gaze.left_point_2d, config.projection.eyes[0], eye_dir)) {
                sum = sum + eye_dir;
                ++count;
            }
            if (gaze.right_point_valid &&
                unproject_viewport(gaze.right_point_2d, config.projection.eyes[1], eye_dir)) {
                sum = sum + eye_dir;
                ++count;
            }
            if (count > 0) {
                const float len = length(sum);
                if (std::isfinite(len) && len > 1e-6f) {
                    dir      = sum * (1.0f / len);
                    have_dir = true;
                }
            }
        }
    }

    if (!have_dir) {
        return false;
    }

    const float default_dist =
        (std::isfinite(config.default_vergence_m) && config.default_vergence_m >= 0.2f)
            ? config.default_vergence_m
            : 2.0f;
    const float dist = (std::isfinite(gaze.vergence_m) && gaze.vergence_m >= 0.15f &&
                        gaze.vergence_m <= 100.0f)
                           ? gaze.vergence_m
                           : default_dist;

    out.enabled  = 1;
    out.active   = 1;
    out.valid    = 1;
    out.tracked  = 1;
    out.origin_x = 0.0f;
    out.origin_y = 0.0f;
    out.origin_z = 0.0f;
    out.target_x = dir.x * dist;
    out.target_y = dir.y * dist;
    out.target_z = dir.z * dist;
    reason       = OpenVrNoData::None;
    return true;
}

void OpenVrGazeSink::submit(const FaceFrame& frame, const GazeState& gaze, std::uint64_t now_ns) {
    (void)frame;

    // 默认关闭时的 120 Hz 热路径零锁快返：仅在首次切入关闭态时同步一次 SHM 与状态。
    if (!started_ || !enabled_flag_.load(std::memory_order_acquire)) {
        if (disabled_shm_dirty_.exchange(false, std::memory_order_acq_rel)) {
            write_disabled_shm();
            std::lock_guard<std::mutex> lock(mutex_);
            status_.enabled = config_.enabled;
            status_.active  = false;
            status_.reason  = OpenVrNoData::Disabled;
        }
        return;
    }

    OpenVrSinkConfig cfg;
    std::uint64_t interval_ns = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cfg         = config_;
        interval_ns = interval_ns_;
    }

    if (!cfg.enabled) {
        disabled_shm_dirty_.store(true, std::memory_order_release);
        return;
    }

    if (!throttle_.due(now_ns, interval_ns)) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.suppressed;
        status_.suppressed = stats_.suppressed;
        return;
    }

    const std::uint64_t now_qpc = qpc_now();
    bool driver_loaded          = false;
    bool hmd_attached           = false;
    bool driver_native_active   = false;
    std::uint64_t driver_sent   = 0;
    if (shm_ != nullptr && openvr_gaze::shm_header_valid(*shm_)) {
        const std::uint64_t hb = shm_->heartbeat_qpc.load(std::memory_order_acquire);
        driver_loaded          = (hb != 0 && qpc_elapsed_ms(hb, now_qpc) <= kDriverHeartbeatMs);
        hmd_attached           = shm_->hmd_attached.load(std::memory_order_acquire) != 0;
        driver_native_active   = shm_->native_active.load(std::memory_order_acquire) != 0;
        driver_sent            = shm_->submitted_frames.load(std::memory_order_relaxed);
    }

    OpenVrGateInputs gate{};
    gate.enabled                 = cfg.enabled;
    gate.steamvr_running         = steamvr_running_.load(std::memory_order_acquire);
    gate.driver_registered       = driver_registered_.load(std::memory_order_acquire);
    gate.driver_loaded           = driver_loaded;
    gate.hmd_attached            = hmd_attached;
    gate.driver_native_active    = driver_native_active;
    gate.client_foveation_native = client_native_gaze_.load(std::memory_order_acquire);

    const OpenVrNoData gate_reason = evaluate_gate(gate);
    if (gate_reason != OpenVrNoData::None) {
        write_disabled_shm();
        std::lock_guard<std::mutex> lock(mutex_);
        status_.enabled           = cfg.enabled;
        status_.active            = false;
        status_.steamvr_running   = gate.steamvr_running;
        status_.driver_registered = gate.driver_registered;
        status_.driver_loaded     = gate.driver_loaded;
        status_.hmd_attached      = gate.hmd_attached;
        status_.native_gaze       = gate.driver_native_active ||
                                    (!gate.driver_loaded && gate.client_foveation_native);
        status_.driver_submitted  = driver_sent;
        status_.reason            = gate_reason;
        return;
    }

    if (!cfg.projection.valid) {
        std::lock_guard<std::mutex> lock(probe_mutex_);
        if (probe_projection_.valid) {
            cfg.projection = probe_projection_;
        }
    }

    openvr_gaze::EngineToDriver payload{};
    OpenVrNoData data_reason = OpenVrNoData::NoGaze;
    if (!build_payload(gaze, now_ns, cfg, payload, data_reason)) {
        write_disabled_shm();
        std::lock_guard<std::mutex> lock(mutex_);
        status_.enabled           = cfg.enabled;
        status_.active            = false;
        status_.steamvr_running   = gate.steamvr_running;
        status_.driver_registered = gate.driver_registered;
        status_.driver_loaded     = gate.driver_loaded;
        status_.hmd_attached      = gate.hmd_attached;
        status_.native_gaze       = false;
        status_.driver_submitted  = driver_sent;
        status_.reason            = data_reason;
        return;
    }

    payload.publish_qpc = now_qpc;
    if (shm_ != nullptr) {
        openvr_gaze::write_engine(*shm_, payload);
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.messages;
        stats_.bytes += sizeof(payload);
        status_.enabled           = cfg.enabled;
        status_.active            = true;
        status_.steamvr_running   = gate.steamvr_running;
        status_.driver_registered = gate.driver_registered;
        status_.driver_loaded     = gate.driver_loaded;
        status_.hmd_attached      = gate.hmd_attached;
        status_.native_gaze       = false;
        status_.messages          = stats_.messages;
        status_.driver_submitted  = driver_sent;
        status_.reason            = OpenVrNoData::None;
    } else {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.errors;
        status_.errors = stats_.errors;
        status_.active = false;
        status_.reason = OpenVrNoData::DriverNotLoaded;
    }
}

} // namespace fgb
