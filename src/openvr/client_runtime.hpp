// 进程内共享的 OpenVR 客户端（openvr_api.dll / vrclient_x64.dll）生命周期管理。
//
// OpenVR 的 VR_InitInternal2 / VR_ShutdownInternal 作用域是整个进程，不自带引用计数：
// 任一模块（例如 Settings 页探测自启动状态、VRSS 流程）在释放临时会话时调用
// VR_ShutdownInternal()，都会瞬间销毁同进程内仍在运行的客户端句柄（例如
// OpenVrGazeSink 的 ClientGazeSession、注视标定 Overlay），导致下一次调用直接
// 触发 vrclient_x64 空指针异常（0xc0000005）。
//
// 所有需要调用 OpenVR 客户端接口的模块统一通过 ClientLease 持有引用计数租约，
// 并在 ApiLock 互斥保护下调用接口：只有最后一个租约归零时才真正执行 Shutdown + FreeLibrary。
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

namespace fgb::steamvr {

struct ClientRuntimeOps {
    using LoadFn      = void* (*)(const std::filesystem::path& dll_path, std::string& error);
    using UnloadFn    = void (*)(void* module) noexcept;
    using InitFn      = std::uint32_t (*)(void* module, int application_type, int& out_error);
    using ShutdownFn  = void (*)(void* module) noexcept;
    using InterfaceFn = void* (*)(void* module, const char* version, int& out_error);
    using DescribeFn  = const char* (*)(void* module, int error);
    using SymbolFn    = const char* (*)(void* module, int error);

    LoadFn load           = nullptr;
    UnloadFn unload       = nullptr;
    InitFn init           = nullptr;
    ShutdownFn shutdown   = nullptr;
    InterfaceFn interface = nullptr;
    DescribeFn describe   = nullptr;
    SymbolFn symbol       = nullptr;
};

class ClientLease;

class ClientRuntime {
public:
    class ApiLock {
    public:
        ApiLock() noexcept = default;
        ApiLock(ClientRuntime* runtime, std::uint64_t generation) noexcept;

        ApiLock(ApiLock&&) noexcept            = default;
        ApiLock& operator=(ApiLock&&) noexcept = default;
        ApiLock(const ApiLock&)                = delete;
        ApiLock& operator=(const ApiLock&)     = delete;

        explicit operator bool() const noexcept { return active_; }

        void* get_interface(const char* version, int& out_error) const noexcept;
        std::string format_error(int error) const;

    private:
        ClientRuntime* runtime_ = nullptr;
        std::unique_lock<std::mutex> lock_;
        bool active_ = false;
    };

    static ClientRuntime& shared();

    explicit ClientRuntime(ClientRuntimeOps ops);
    ~ClientRuntime();

    ClientRuntime(const ClientRuntime&)            = delete;
    ClientRuntime& operator=(const ClientRuntime&) = delete;

    // 申请一份 OpenVR 运行时租约：
    // - refcount 0 -> 1：加载 openvr_api.dll 并调用 VR_InitInternal2；
    // - refcount >= 1：直接复用现有会话并递增引用计数。
    bool acquire(const std::filesystem::path& dll_path, int application_type, ClientLease& out,
                 int& out_init_error, std::string& out_detail);

    std::size_t refcount() const noexcept;
    std::uint64_t generation() const noexcept;

private:
    friend class ClientLease;
    friend class ApiLock;

    void release(std::uint64_t generation) noexcept;

    ClientRuntimeOps ops_;
    mutable std::mutex mutex_;
    void* module_             = nullptr;
    std::size_t refcount_     = 0;
    std::uint64_t generation_ = 0;
};

class ClientLease {
public:
    ClientLease() noexcept = default;
    ~ClientLease();

    ClientLease(ClientLease&& other) noexcept;
    ClientLease& operator=(ClientLease&& other) noexcept;
    ClientLease(const ClientLease&)            = delete;
    ClientLease& operator=(const ClientLease&) = delete;

    bool valid() const noexcept { return runtime_ != nullptr; }
    std::uint64_t generation() const noexcept { return generation_; }

    // 持锁期间禁止调用 reset()，也不要在同一线程里再次 acquire() 或 lock_api()。
    ClientRuntime::ApiLock lock_api() const noexcept;
    void reset() noexcept;

private:
    friend class ClientRuntime;

    ClientLease(ClientRuntime* runtime, std::uint64_t generation) noexcept;

    ClientRuntime* runtime_   = nullptr;
    std::uint64_t generation_ = 0;
};

} // namespace fgb::steamvr
