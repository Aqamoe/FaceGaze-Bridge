#include "openvr/client_runtime.hpp"

#include "base/paths.hpp"

#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "openvr/openvr.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace fgb::steamvr {
namespace {

#ifdef _WIN32
struct WinOpenVrModule {
    using InitFn      = std::uint32_t(VR_CALLTYPE*)(vr::EVRInitError*, vr::EVRApplicationType,
                                                     const char*);
    using ShutdownFn  = void(VR_CALLTYPE*)();
    using InterfaceFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);
    using DescribeFn  = const char*(VR_CALLTYPE*)(vr::EVRInitError);
    using SymbolFn    = const char*(VR_CALLTYPE*)(vr::EVRInitError);

    HMODULE handle        = nullptr;
    InitFn init           = nullptr;
    ShutdownFn shutdown   = nullptr;
    InterfaceFn interface = nullptr;
    DescribeFn describe   = nullptr;
    SymbolFn symbol       = nullptr;
};

void* win_load(const std::filesystem::path& dll_path, std::string& error) {
    HMODULE handle = ::LoadLibraryW(dll_path.wstring().c_str());
    if (handle == nullptr) {
        error = "加载失败：" + fgb::paths::to_utf8(dll_path);
        return nullptr;
    }
    auto* mod      = new WinOpenVrModule{};
    mod->handle    = handle;
    mod->init      = reinterpret_cast<WinOpenVrModule::InitFn>(::GetProcAddress(handle, "VR_InitInternal2"));
    mod->shutdown  = reinterpret_cast<WinOpenVrModule::ShutdownFn>(
        ::GetProcAddress(handle, "VR_ShutdownInternal"));
    mod->interface = reinterpret_cast<WinOpenVrModule::InterfaceFn>(
        ::GetProcAddress(handle, "VR_GetGenericInterface"));
    mod->describe  = reinterpret_cast<WinOpenVrModule::DescribeFn>(
        ::GetProcAddress(handle, "VR_GetVRInitErrorAsEnglishDescription"));
    mod->symbol    = reinterpret_cast<WinOpenVrModule::SymbolFn>(
        ::GetProcAddress(handle, "VR_GetVRInitErrorAsSymbol"));
    if (mod->init == nullptr || mod->shutdown == nullptr || mod->interface == nullptr) {
        ::FreeLibrary(handle);
        delete mod;
        error = "openvr_api.dll 缺少必要导出（版本过旧？）";
        return nullptr;
    }
    return mod;
}

void win_unload(void* module) noexcept {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    if (mod == nullptr) {
        return;
    }
    if (mod->handle != nullptr) {
        ::FreeLibrary(mod->handle);
    }
    delete mod;
}

std::uint32_t win_init(void* module, int application_type, int& out_error) {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    vr::EVRInitError err = vr::VRInitError_None;
    const std::uint32_t token = mod->init(&err, static_cast<vr::EVRApplicationType>(application_type), nullptr);
    out_error = static_cast<int>(err);
    return token;
}

void win_shutdown(void* module) noexcept {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    if (mod != nullptr && mod->shutdown != nullptr) {
        mod->shutdown();
    }
}

void* win_interface(void* module, const char* version, int& out_error) {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    vr::EVRInitError err = vr::VRInitError_None;
    void* iface          = mod->interface(version, &err);
    out_error            = static_cast<int>(err);
    return iface;
}

const char* win_describe(void* module, int error) {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    if (mod == nullptr || mod->describe == nullptr) {
        return nullptr;
    }
    return mod->describe(static_cast<vr::EVRInitError>(error));
}

const char* win_symbol(void* module, int error) {
    auto* mod = static_cast<WinOpenVrModule*>(module);
    if (mod == nullptr || mod->symbol == nullptr) {
        return nullptr;
    }
    return mod->symbol(static_cast<vr::EVRInitError>(error));
}

ClientRuntimeOps default_ops() {
    ClientRuntimeOps ops;
    ops.load      = &win_load;
    ops.unload    = &win_unload;
    ops.init      = &win_init;
    ops.shutdown  = &win_shutdown;
    ops.interface = &win_interface;
    ops.describe  = &win_describe;
    ops.symbol    = &win_symbol;
    return ops;
}
#else
void* noop_load(const std::filesystem::path&, std::string& error) {
    error = "当前平台不支持 OpenVR 运行库";
    return nullptr;
}
void noop_unload(void*) noexcept {}
std::uint32_t noop_init(void*, int, int& out_error) {
    out_error = static_cast<int>(vr::VRInitError_Init_NotInitialized);
    return 0;
}
void noop_shutdown(void*) noexcept {}
void* noop_interface(void*, const char*, int& out_error) {
    out_error = static_cast<int>(vr::VRInitError_Init_NotInitialized);
    return nullptr;
}
const char* noop_text(void*, int) { return nullptr; }

ClientRuntimeOps default_ops() {
    ClientRuntimeOps ops;
    ops.load      = &noop_load;
    ops.unload    = &noop_unload;
    ops.init      = &noop_init;
    ops.shutdown  = &noop_shutdown;
    ops.interface = &noop_interface;
    ops.describe  = &noop_text;
    ops.symbol    = &noop_text;
    return ops;
}
#endif

std::string format_error_locked(const ClientRuntimeOps& ops, void* module, int error) {
    std::string out;
    if (ops.symbol != nullptr && module != nullptr) {
        const char* sym = ops.symbol(module, error);
        if (sym != nullptr && *sym != '\0') {
            out = sym;
        }
    }
    if (out.empty() && ops.describe != nullptr && module != nullptr) {
        const char* desc = ops.describe(module, error);
        if (desc != nullptr && *desc != '\0') {
            out = desc;
        }
    }
    if (out.empty()) {
        out = "VR_Init error " + std::to_string(error);
    }
    return out;
}

} // namespace

ClientRuntime::ApiLock::ApiLock(ClientRuntime* runtime, std::uint64_t generation) noexcept
    : runtime_(runtime) {
    if (runtime_ == nullptr) {
        return;
    }
    lock_   = std::unique_lock<std::mutex>(runtime_->mutex_);
    active_ = (runtime_->refcount_ > 0 && runtime_->generation_ == generation &&
               runtime_->module_ != nullptr);
    if (!active_) {
        lock_.unlock();
        runtime_ = nullptr;
    }
}

void* ClientRuntime::ApiLock::get_interface(const char* version, int& out_error) const noexcept {
    if (!active_ || runtime_ == nullptr || runtime_->ops_.interface == nullptr ||
        runtime_->module_ == nullptr) {
        out_error = static_cast<int>(vr::VRInitError_Init_NotInitialized);
        return nullptr;
    }
    out_error = 0;
    return runtime_->ops_.interface(runtime_->module_, version, out_error);
}

std::string ClientRuntime::ApiLock::format_error(int error) const {
    if (!active_ || runtime_ == nullptr) {
        return "VR_Init error " + std::to_string(error);
    }
    return format_error_locked(runtime_->ops_, runtime_->module_, error);
}

ClientRuntime& ClientRuntime::shared() {
    static ClientRuntime instance{default_ops()};
    return instance;
}

ClientRuntime::ClientRuntime(ClientRuntimeOps ops) : ops_(ops) {}

ClientRuntime::~ClientRuntime() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (module_ != nullptr) {
        if (refcount_ > 0 && ops_.shutdown != nullptr) {
            ops_.shutdown(module_);
        }
        if (ops_.unload != nullptr) {
            ops_.unload(module_);
        }
        module_   = nullptr;
        refcount_ = 0;
    }
}

bool ClientRuntime::acquire(const std::filesystem::path& dll_path, int application_type,
                            ClientLease& out, int& out_init_error, std::string& out_detail) {
    out.reset();
    out_init_error = 0;
    out_detail.clear();

    std::lock_guard<std::mutex> lock(mutex_);
    if (refcount_ == 0) {
        if (ops_.load == nullptr || ops_.init == nullptr || ops_.shutdown == nullptr ||
            ops_.interface == nullptr) {
            out_detail = "OpenVR 运行时后端未配置";
            return false;
        }
        std::string load_error;
        void* mod = ops_.load(dll_path, load_error);
        if (mod == nullptr) {
            out_detail = load_error.empty() ? "加载 openvr_api.dll 失败" : load_error;
            return false;
        }

        int err = 0;
        ops_.init(mod, application_type, err);
        if (err != 0) {
            out_init_error = err;
            out_detail     = format_error_locked(ops_, mod, err);
            if (ops_.unload != nullptr) {
                ops_.unload(mod);
            }
            return false;
        }

        module_   = mod;
        refcount_ = 1;
        ++generation_;
    } else {
        ++refcount_;
    }

    out = ClientLease{this, generation_};
    return true;
}

std::size_t ClientRuntime::refcount() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return refcount_;
}

std::uint64_t ClientRuntime::generation() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

void ClientRuntime::release(std::uint64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation != generation_ || refcount_ == 0) {
        return;
    }
    --refcount_;
    if (refcount_ == 0) {
        if (module_ != nullptr) {
            if (ops_.shutdown != nullptr) {
                ops_.shutdown(module_);
            }
            if (ops_.unload != nullptr) {
                ops_.unload(module_);
            }
            module_ = nullptr;
        }
    }
}

ClientLease::ClientLease(ClientRuntime* runtime, std::uint64_t generation) noexcept
    : runtime_(runtime), generation_(generation) {}

ClientLease::~ClientLease() { reset(); }

ClientLease::ClientLease(ClientLease&& other) noexcept
    : runtime_(other.runtime_), generation_(other.generation_) {
    other.runtime_    = nullptr;
    other.generation_ = 0;
}

ClientLease& ClientLease::operator=(ClientLease&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    reset();
    runtime_          = other.runtime_;
    generation_       = other.generation_;
    other.runtime_    = nullptr;
    other.generation_ = 0;
    return *this;
}

ClientRuntime::ApiLock ClientLease::lock_api() const noexcept {
    return ClientRuntime::ApiLock{runtime_, generation_};
}

void ClientLease::reset() noexcept {
    if (runtime_ != nullptr) {
        ClientRuntime* rt       = runtime_;
        const std::uint64_t gen = generation_;
        runtime_                = nullptr;
        generation_             = 0;
        rt->release(gen);
    }
}

} // namespace fgb::steamvr
