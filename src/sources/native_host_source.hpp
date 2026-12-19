// 跨进程原生模块输入（V2 阶段 C）。
//
// 引擎不再直接 LoadLibrary：fgb-host-native.exe 负责加载模块并写共享内存，
// 本类只负责进程生命周期与 seqlock 读帧。模块崩溃时引擎主循环不受影响。
#pragma once

#include "fgb_native_host_shm.h"
#include "base/log_gate.hpp"
#include "sources/source.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace fgb {

struct NativeHostConfig {
    std::filesystem::path host_exe;
    std::filesystem::path module_dll;
    std::filesystem::path log_path;
    std::string module_id;
    std::string module_name;
    std::string display_name = "native-host";
    std::string shm_name;
    int tick_hz = 100;
    bool auto_restart          = true;
    int max_restarts           = 3;
    std::uint64_t restart_delay_ns = 1'000'000'000ULL;
};

class NativeHostSource final : public ISource {
public:
    explicit NativeHostSource(NativeHostConfig config);
    ~NativeHostSource() override;

    const char* name() const noexcept override { return config_.display_name.c_str(); }
    bool start() override;
    void stop() noexcept override;
    bool poll(FaceFrame& out) override;
    bool restart() override;
    SourceStats stats() const noexcept override;
    std::optional<ModuleRuntimeStatus> module_status() const override;

    std::string last_error() const;
    const std::string& mapping_name() const noexcept { return mapping_name_; }
    std::uint32_t host_pid() const noexcept { return pid_.load(std::memory_order_acquire); }

private:
    bool spawn();
    bool open_block();
    bool wait_ready();
    void close_handles() noexcept;
    bool process_alive() const noexcept;
    void mark_process_exit();
    std::string block_error() const;
    bool read_frame(FaceFrame& out);
    void drain_logs();
    void stop_host() noexcept;
    void schedule_restart();
    void restart_worker();

    void set_last_error(std::string text);

    NativeHostConfig config_;
    std::string mapping_name_;
    mutable std::mutex state_mutex_;
    std::string last_error_;

    void* process_ = nullptr; // HANDLE
    void* job_     = nullptr; // HANDLE
    void* mapping_ = nullptr; // HANDLE
    void* view_    = nullptr; // FgbNativeHostBlockV1*
    std::atomic<std::uint32_t> pid_{0};
    std::atomic<bool> started_{false};
    std::atomic<bool> exited_{false};
    std::uint64_t last_sequence_ = 0;
    std::uint64_t last_heartbeat_ns_ = 0;
    std::uint32_t last_log_sequence_ = 0;
    // 与进程内加载走同一个去重闸门（ADR-0046）：模块在眨眼/掉数据时会把同一句
    // "holding last frame" 每帧刷一遍，宿主这条路径以前是 1:1 直转。
    log::RepetitionGate log_gate_;
    std::atomic<std::uint64_t> frames_{0};
    std::atomic<std::uint32_t> capabilities_{0};
    std::atomic<bool> restarting_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<int> restarts_{0};
    std::thread restart_thread_;
};

} // namespace fgb