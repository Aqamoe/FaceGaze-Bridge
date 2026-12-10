// FGB 引擎（OpenVrGazeSink）与 SteamVR 驱动插件（driver_fgb_eye.dll）之间的共享内存契约。
//
// 为什么用共享内存而不是 UDP/命名管道：
//   1. driver_fgb_eye.dll 跑在 vrserver.exe 的主线程 RunFrame() 里，绝不能阻塞或做动态分配；
//   2. 同一份映射同时承载下行（引擎 → 驱动的注视射线）和上行（驱动 → 引擎的原生冲突检测
//      与心跳），两端谁先启动都可以创建/打开，无握手状态机。
#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

namespace fgb::openvr_gaze {

inline constexpr std::uint32_t kShmMagic   = 0x314F4746u; // "FGO1"
inline constexpr std::uint32_t kShmVersion = 1u;
inline constexpr const wchar_t* kShmNameW  = L"Local\\FGB_OpenVR_Gaze_v1";
inline constexpr const char* kShmName      = "Local\\FGB_OpenVR_Gaze_v1";

struct alignas(8) EngineToDriver {
    std::uint64_t publish_qpc = 0; // 发送时刻 QueryPerformanceCounter（跨进程同源）
    float origin_x            = 0.0f;
    float origin_y            = 0.0f;
    float origin_z            = 0.0f;
    float target_x            = 0.0f;
    float target_y            = 0.0f;
    float target_z            = -2.0f;
    std::uint8_t enabled      = 0; // 1 = 输出开关打开且当前允许注入
    std::uint8_t active       = 0; // VREyeTrackingData_t::bActive
    std::uint8_t valid        = 0; // VREyeTrackingData_t::bValid
    std::uint8_t tracked      = 0; // VREyeTrackingData_t::bTracked
    std::uint8_t reserved[4]{};
};

struct OpenVrGazeShm {
    std::atomic<std::uint32_t> magic{0};
    std::atomic<std::uint32_t> version{0};

    // 引擎 → 驱动（seqlock 单写多读）
    alignas(64) std::atomic<std::uint64_t> engine_seq{0};
    EngineToDriver engine_data{};

    // 驱动 → 引擎（每字段独立 atomic，只在 vrserver.exe 内写）
    alignas(64) std::atomic<std::uint64_t> heartbeat_qpc{0};
    std::atomic<std::uint32_t> server_pid{0};
    std::atomic<std::uint8_t> hmd_attached{0};
    std::atomic<std::uint8_t> native_declared{0};     // 原 HMD 驱动声明支持眼追或创建了组件
    std::atomic<std::uint8_t> native_active{0};       // 原 HMD 驱动近期提交过有效注视数据
    std::atomic<std::uint8_t> fgb_component_ready{0}; // shim 已就绪（自身或复用原句柄）
    std::atomic<std::uint64_t> native_frames{0};      // 原生驱动 UpdateEyeTrackingComponent 计数
    std::atomic<std::uint64_t> submitted_frames{0};   // FGB 驱动注入计数
    std::atomic<std::uint64_t> native_last_qpc{0};    // 原生驱动最近一次有效帧 QPC
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "共享内存里的 atomic<uint64_t> 必须无锁，否则跨进程会挂掉");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "共享内存里的 atomic<uint32_t> 必须无锁");

inline void init_shm_header(OpenVrGazeShm& shm) noexcept {
    shm.version.store(kShmVersion, std::memory_order_relaxed);
    shm.magic.store(kShmMagic, std::memory_order_release);
}

inline bool shm_header_valid(const OpenVrGazeShm& shm) noexcept {
    return shm.magic.load(std::memory_order_acquire) == kShmMagic &&
           shm.version.load(std::memory_order_relaxed) == kShmVersion;
}

inline void write_engine(OpenVrGazeShm& shm, const EngineToDriver& payload) noexcept {
    init_shm_header(shm);
    const std::uint64_t s = shm.engine_seq.load(std::memory_order_relaxed);
    shm.engine_seq.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    shm.engine_data = payload;
    std::atomic_thread_fence(std::memory_order_release);
    shm.engine_seq.store(s + 2, std::memory_order_release);
}

inline bool read_engine(const OpenVrGazeShm& shm, EngineToDriver& out) noexcept {
    if (!shm_header_valid(shm)) {
        return false;
    }
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = shm.engine_seq.load(std::memory_order_acquire);
        if (s1 & 1u) {
            std::this_thread::yield();
            continue;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        out = shm.engine_data;
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t s2 = shm.engine_seq.load(std::memory_order_relaxed);
        if (s1 == s2) {
            return true;
        }
    }
    return false;
}

} // namespace fgb::openvr_gaze
