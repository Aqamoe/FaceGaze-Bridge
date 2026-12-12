// OpenVR / SteamVR 注视点输出 Sink：把规范化注视射线喂给 SteamVR 眼追驱动。
//
// 为什么不直接在 submit() 里调 OpenVR：
//   1. OpenVR 客户端库没有写入注视点的接口，必须经共享内存交给 vrserver.exe 内的
//      driver_fgb_eye.dll；
//   2. 探测 SteamVR 进程与原生注视点可能阻塞数十到数百毫秒，放在后台监控线程里
//      每 500 ms 采样一次，120 Hz 热路径只读原子标志并写 seqlock 共享内存。
#pragma once

#include "core/model/gaze.hpp"
#include "core/model/gaze_projection.hpp"
#include "openvr/gaze_shm.hpp"
#include "sinks/sink.hpp"
#include "sinks/throttle.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <thread>

namespace fgb {

struct OpenVrSinkConfig {
    bool enabled              = false;
    int rate_hz               = 90; // 1..120
    float default_vergence_m  = 2.0f;
    std::filesystem::path exe_dir;
    GazeProjection projection{};
};

enum class OpenVrNoData : std::uint8_t {
    None = 0,
    Disabled,
    SteamVrNotRunning,
    DriverNotRegistered,
    DriverNotLoaded,
    HmdNotAttached,
    NativeGazePresent,
    NoGaze,
    StaleGaze,
};

const char* openvr_no_data_code(OpenVrNoData reason) noexcept;
const char* openvr_no_data_message(OpenVrNoData reason) noexcept;

struct OpenVrGateInputs {
    bool enabled                 = false;
    bool steamvr_running         = false;
    bool driver_registered       = false;
    bool driver_loaded           = false;
    bool hmd_attached            = false;
    bool driver_native_active    = false;
    bool client_foveation_native = false;
};

struct OpenVrSinkStatus {
    bool enabled            = false;
    bool active             = false;
    bool steamvr_running    = false;
    bool driver_registered  = false;
    bool driver_loaded      = false;
    bool hmd_attached       = false;
    bool native_gaze        = false;
    OpenVrNoData reason     = OpenVrNoData::Disabled;
    std::uint64_t messages         = 0;
    std::uint64_t errors           = 0;
    std::uint64_t suppressed       = 0;
    std::uint64_t driver_submitted = 0;
};

class OpenVrGazeSink final : public ISink {
public:
    explicit OpenVrGazeSink(OpenVrSinkConfig config);
    ~OpenVrGazeSink() override;

    const char* name() const noexcept override { return "openvr"; }
    bool start() override;
    void stop() noexcept override;
    void submit(const FaceFrame& frame, const GazeState& gaze, std::uint64_t now_ns) override;
    SinkStats stats() const noexcept override;

    OpenVrSinkStatus status() const noexcept;
    OpenVrSinkConfig config() const noexcept;
    void set_config(const OpenVrSinkConfig& config) noexcept;
    void set_projection(const GazeProjection& projection) noexcept;
    // 在界面点击「重新检测/注册驱动」后立刻唤醒后台监控线程刷新一次。
    void trigger_probe() noexcept;
    bool steamvr_quit_seen() const noexcept {
        return steamvr_quit_seen_.load(std::memory_order_acquire);
    }

    // 供单测：把门控输入映射成可观测状态。
    static OpenVrNoData evaluate_gate(const OpenVrGateInputs& inputs) noexcept;
    // 供单测：把 GazeState 换算成 OpenVR 射线载荷。返回 false 表示当前无可用注视数据。
    static bool build_payload(const GazeState& gaze, std::uint64_t now_ns,
                              const OpenVrSinkConfig& config,
                              openvr_gaze::EngineToDriver& out,
                              OpenVrNoData& reason) noexcept;

private:
    bool open_shm() noexcept;
    void close_shm() noexcept;
    void write_disabled_shm() noexcept;
    void monitor_loop();

    mutable std::mutex mutex_;
    OpenVrSinkConfig config_;
    SinkThrottle throttle_;
    SinkStats stats_{};
    OpenVrSinkStatus status_{};
    std::uint64_t interval_ns_ = 0;
    bool started_              = false;

    void* shm_mapping_                  = nullptr;
    openvr_gaze::OpenVrGazeShm* shm_    = nullptr;

    std::atomic<bool> stop_monitor_{false};
    std::atomic<bool> enabled_flag_{false};
    std::atomic<bool> disabled_shm_dirty_{true};
    std::atomic<bool> submitting_flag_{false};
    std::atomic<bool> steamvr_running_{false};
    std::atomic<bool> steamvr_quit_seen_{false};
    std::atomic<bool> driver_registered_{false};
    std::atomic<bool> client_native_gaze_{false};
    std::mutex probe_mutex_;
    std::condition_variable probe_cv_;
    bool probe_wake_ = false;
    std::filesystem::path exe_dir_copy_;
    GazeProjection probe_projection_{};
    std::thread monitor_thread_;
};

} // namespace fgb
