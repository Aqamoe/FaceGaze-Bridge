// SteamVR 服务端眼追注入驱动（driver_fgb_eye.dll）。
//
// 【为什么需要驱动而不是客户端 API】
// OpenVR 客户端库（openvr_api.dll）只有只读的 GetEyeTrackedFoveationCenter /
// GetEyeTrackingDataRelativeToNow，没有写入注视点的接口。要在 SteamVR 里把注视点
// 喂给 OpenVR（foveation center / IVRInput）和 OpenXR（XR_EXT_eye_gaze_interaction），
// 只能在 vrserver.exe 进程内通过 IVRDriverInput 提交到 HMD 的 /eyetracking 组件。
//
// 【如何避免与头显自带眼追冲突】
// 通过 vtable hook 拦截 HMD 的 Activate() 与全局 IVRDriverInput：
//   1. 原 HMD 驱动已经声明 Prop_SupportsXrEyeGazeInteraction_Bool 或创建过
//      /eyetracking 组件时，记录 native_declared；
//   2. 原 HMD 驱动只要在最近 1.5 秒内提交过有效的 VREyeTrackingData_t（bValid && bTracked），
//      native_active 置 1，本驱动立即停止覆盖，绝不抢占原厂眼追；
//   3. 只有原驱动未提供有效注视点且 FGB 共享内存正在活跃喂帧时，才调用
//      UpdateEyeTrackingComponent。
#include "openvr/gaze_shm.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "openvr/openvr_driver.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace {

constexpr char kEyeTrackingPath[] = "/eyetracking";
// 引擎超过 200 ms 没刷新共享内存就停发，避免界面/引擎退出后视线僵在最后一帧
constexpr std::uint64_t kEngineFreshMs = 200;
// 原生 HMD 驱动超过 1500 ms 没再发有效帧才解除"已有原生注视"退让
constexpr std::uint64_t kNativeHoldMs  = 1500;

std::uint64_t qpc_now() noexcept {
    LARGE_INTEGER counter{};
    if (::QueryPerformanceCounter(&counter)) {
        return static_cast<std::uint64_t>(counter.QuadPart);
    }
    return 0;
}

std::uint64_t qpc_freq() noexcept {
    static const std::uint64_t freq = [] {
        LARGE_INTEGER f{};
        if (::QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            return static_cast<std::uint64_t>(f.QuadPart);
        }
        return 10'000'000ull;
    }();
    return freq;
}

std::uint64_t qpc_elapsed_ms(std::uint64_t from, std::uint64_t to) noexcept {
    if (from == 0 || to <= from) {
        return 0;
    }
    return ((to - from) * 1000ull) / qpc_freq();
}

// 轻量 vtable 槽位替换：不引入外部 hook 库（AGENT.md 规则 10）。
bool patch_vtable_slot(void* iface, std::size_t slot, void* replacement, void*& orig_out) noexcept {
    if (iface == nullptr || replacement == nullptr) {
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(iface);
    if (vtable == nullptr) {
        return false;
    }
    if (vtable[slot] == replacement) {
        return true;
    }
    DWORD old_protect = 0;
    if (!::VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    if (orig_out == nullptr) {
        orig_out = vtable[slot];
    }
    vtable[slot] = replacement;
    ::VirtualProtect(&vtable[slot], sizeof(void*), old_protect, &old_protect);
    return true;
}

void restore_vtable_slot(void* iface, std::size_t slot, void* replacement, void* orig) noexcept {
    if (iface == nullptr || orig == nullptr) {
        return;
    }
    void** vtable = *reinterpret_cast<void***>(iface);
    if (vtable == nullptr || vtable[slot] != replacement) {
        return;
    }
    DWORD old_protect = 0;
    if (::VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old_protect)) {
        vtable[slot] = orig;
        ::VirtualProtect(&vtable[slot], sizeof(void*), old_protect, &old_protect);
    }
}

using TrackedDeviceAddedFn = bool (*)(vr::IVRServerDriverHost*, const char*,
                                      vr::ETrackedDeviceClass, vr::ITrackedDeviceServerDriver*);
using ActivateFn           = vr::EVRInitError (*)(vr::ITrackedDeviceServerDriver*, std::uint32_t);
using DeactivateFn         = void (*)(vr::ITrackedDeviceServerDriver*);
using CreateEyeTrackingFn  = vr::EVRInputError (*)(vr::IVRDriverInput*,
                                                   vr::PropertyContainerHandle_t, const char*,
                                                   vr::VRInputComponentHandle_t*);
using UpdateEyeTrackingFn  = vr::EVRInputError (*)(vr::IVRDriverInput*,
                                                   vr::VRInputComponentHandle_t,
                                                   const vr::VREyeTrackingData_t*, double);

// vrserver 全局上下文与被拦截的接口指针（单进程单例）
vr::IVRDriverContext* g_ctx             = nullptr;
vr::IVRServerDriverHost* g_host         = nullptr;
vr::IVRProperties* g_props              = nullptr;
vr::IVRDriverInput* g_driver_input      = nullptr;
vr::IVRDriverLog* g_log                 = nullptr;

vr::ITrackedDeviceServerDriver* g_hmd   = nullptr;
std::atomic<vr::PropertyContainerHandle_t> g_hmd_container{vr::k_ulInvalidPropertyContainer};
std::atomic<vr::VRInputComponentHandle_t> g_fgb_handle{vr::k_ulInvalidInputComponentHandle};
std::atomic<vr::VRInputComponentHandle_t> g_native_handle{vr::k_ulInvalidInputComponentHandle};

TrackedDeviceAddedFn g_orig_tracked_device_added       = nullptr;
ActivateFn g_orig_hmd_activate                         = nullptr;
DeactivateFn g_orig_hmd_deactivate                     = nullptr;
CreateEyeTrackingFn g_orig_create_eye_tracking         = nullptr;
UpdateEyeTrackingFn g_orig_update_eye_tracking         = nullptr;

HANDLE g_shm_mapping                 = nullptr;
fgb::openvr_gaze::OpenVrGazeShm* g_shm = nullptr;
bool g_last_sent_active              = false;

// 卸载同步：Cleanup() 置位后等待在途 hook 返回，避免 UnmapViewOfFile 后 UAF
std::atomic<bool> g_cleaning_up{false};
std::atomic<int> g_in_hook{0};

struct HookGuard {
    HookGuard() noexcept { g_in_hook.fetch_add(1, std::memory_order_acq_rel); }
    ~HookGuard() noexcept { g_in_hook.fetch_sub(1, std::memory_order_acq_rel); }
};

// 区分"我们自己在调原函数"还是"原 HMD 驱动在调"，避免把自己的注入误判成原生数据。
thread_local bool g_in_fgb_call = false;

void log_line(const char* text) noexcept {
    if (g_log != nullptr && text != nullptr) {
        g_log->Log(text);
    }
}

void ensure_shm() noexcept {
    if (g_shm != nullptr) {
        return;
    }
    HANDLE mapping = ::CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(fgb::openvr_gaze::OpenVrGazeShm)),
        fgb::openvr_gaze::kShmNameW);
    if (mapping == nullptr) {
        return;
    }
    void* view = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                 sizeof(fgb::openvr_gaze::OpenVrGazeShm));
    if (view == nullptr) {
        ::CloseHandle(mapping);
        return;
    }
    g_shm_mapping = mapping;
    g_shm         = static_cast<fgb::openvr_gaze::OpenVrGazeShm*>(view);
    fgb::openvr_gaze::init_shm_header(*g_shm);
    g_shm->server_pid.store(::GetCurrentProcessId(), std::memory_order_release);
    g_shm->heartbeat_qpc.store(qpc_now(), std::memory_order_release);
}

void close_shm() noexcept {
    if (g_shm != nullptr) {
        g_shm->hmd_attached.store(0, std::memory_order_release);
        g_shm->fgb_component_ready.store(0, std::memory_order_release);
        g_shm->heartbeat_qpc.store(0, std::memory_order_release);
        g_shm->server_pid.store(0, std::memory_order_release);
        ::UnmapViewOfFile(g_shm);
        g_shm = nullptr;
    }
    if (g_shm_mapping != nullptr) {
        ::CloseHandle(g_shm_mapping);
        g_shm_mapping = nullptr;
    }
}

vr::EVRInputError hook_create_eye_tracking(vr::IVRDriverInput* self,
                                           vr::PropertyContainerHandle_t container,
                                           const char* name,
                                           vr::VRInputComponentHandle_t* out_handle) noexcept {
    HookGuard guard;
    if (g_in_fgb_call || g_cleaning_up.load(std::memory_order_acquire)) {
        return g_orig_create_eye_tracking(self, container, name, out_handle);
    }
    const vr::PropertyContainerHandle_t hmd_container =
        g_hmd_container.load(std::memory_order_acquire);
    const vr::VRInputComponentHandle_t fgb_handle =
        g_fgb_handle.load(std::memory_order_acquire);
    // 如果我们的 shim 已经提前在同一个 HMD 容器上创建了 /eyetracking，原 HMD 驱动
    // 后面再创建同名组件会失败；直接把已有句柄递给它，保持原厂驱动正常工作。
    if (container == hmd_container &&
        fgb_handle != vr::k_ulInvalidInputComponentHandle &&
        name != nullptr && std::strcmp(name, kEyeTrackingPath) == 0) {
        if (out_handle != nullptr) {
            *out_handle = fgb_handle;
        }
        g_native_handle.store(fgb_handle, std::memory_order_release);
        if (!g_cleaning_up.load(std::memory_order_acquire) && g_shm != nullptr) {
            g_shm->native_declared.store(1, std::memory_order_release);
        }
        return vr::VRInputError_None;
    }
    const vr::EVRInputError err = g_orig_create_eye_tracking(self, container, name, out_handle);
    if (err == vr::VRInputError_None && out_handle != nullptr &&
        (container == hmd_container || hmd_container == vr::k_ulInvalidPropertyContainer)) {
        g_native_handle.store(*out_handle, std::memory_order_release);
        if (!g_cleaning_up.load(std::memory_order_acquire) && g_shm != nullptr) {
            g_shm->native_declared.store(1, std::memory_order_release);
        }
        log_line("[fgb_eye] detected native HMD eye tracking component");
    }
    return err;
}

vr::EVRInputError hook_update_eye_tracking(vr::IVRDriverInput* self,
                                           vr::VRInputComponentHandle_t component,
                                           const vr::VREyeTrackingData_t* data,
                                           double time_offset) noexcept {
    HookGuard guard;
    if (!g_in_fgb_call && !g_cleaning_up.load(std::memory_order_acquire) && data != nullptr) {
        if (g_shm != nullptr) {
            g_shm->native_frames.fetch_add(1, std::memory_order_relaxed);
            if (data->bValid && data->bTracked) {
                g_shm->native_last_qpc.store(qpc_now(), std::memory_order_release);
                g_shm->native_active.store(1, std::memory_order_release);
            }
        }
    }
    return g_orig_update_eye_tracking(self, component, data, time_offset);
}

void hook_driver_input() noexcept {
    if (g_ctx == nullptr) {
        return;
    }
    if (g_driver_input == nullptr) {
        vr::EVRInitError err = vr::VRInitError_None;
        g_driver_input = static_cast<vr::IVRDriverInput*>(
            g_ctx->GetGenericInterface(vr::IVRDriverInput_Version, &err));
    }
    if (g_driver_input == nullptr) {
        return;
    }
    void* orig_create = reinterpret_cast<void*>(g_orig_create_eye_tracking);
    if (patch_vtable_slot(g_driver_input, 9,
                          reinterpret_cast<void*>(&hook_create_eye_tracking), orig_create)) {
        g_orig_create_eye_tracking = reinterpret_cast<CreateEyeTrackingFn>(orig_create);
    }
    void* orig_update = reinterpret_cast<void*>(g_orig_update_eye_tracking);
    if (patch_vtable_slot(g_driver_input, 10,
                          reinterpret_cast<void*>(&hook_update_eye_tracking), orig_update)) {
        g_orig_update_eye_tracking = reinterpret_cast<UpdateEyeTrackingFn>(orig_update);
    }
}

void attach_hmd_container(vr::PropertyContainerHandle_t container, const char* via) noexcept {
    if (container == vr::k_ulInvalidPropertyContainer || g_props == nullptr) {
        return;
    }
    g_hmd_container.store(container, std::memory_order_release);
    vr::CVRPropertyHelpers props_helper(g_props);
    vr::ETrackedPropertyError prop_err = vr::TrackedProp_Success;
    const bool native_prop = props_helper.GetBoolProperty(
        container, vr::Prop_SupportsXrEyeGazeInteraction_Bool, &prop_err);
    const bool already_supported =
        (prop_err == vr::TrackedProp_Success && native_prop) ||
        g_native_handle.load(std::memory_order_acquire) != vr::k_ulInvalidInputComponentHandle;

    if (g_shm != nullptr) {
        g_shm->hmd_attached.store(1, std::memory_order_release);
        if (already_supported) {
            g_shm->native_declared.store(1, std::memory_order_release);
        }
    }

    if (g_native_handle.load(std::memory_order_acquire) == vr::k_ulInvalidInputComponentHandle &&
        g_fgb_handle.load(std::memory_order_acquire) == vr::k_ulInvalidInputComponentHandle &&
        g_driver_input != nullptr && g_orig_create_eye_tracking != nullptr) {
        if (!already_supported) {
            const vr::ETrackedPropertyError set_err = props_helper.SetBoolProperty(
                container, vr::Prop_SupportsXrEyeGazeInteraction_Bool, true);
            if (set_err != vr::TrackedProp_Success) {
                char msg[128]{};
                std::snprintf(msg, sizeof(msg),
                              "[fgb_eye] SetBoolProperty(SupportsXrEyeGaze) err=%d",
                              static_cast<int>(set_err));
                log_line(msg);
            }
        }
        vr::VRInputComponentHandle_t created = vr::k_ulInvalidInputComponentHandle;
        g_in_fgb_call = true;
        const vr::EVRInputError comp_err = g_orig_create_eye_tracking(
            g_driver_input, container, kEyeTrackingPath, &created);
        g_in_fgb_call = false;
        if (comp_err == vr::VRInputError_None &&
            created != vr::k_ulInvalidInputComponentHandle) {
            g_fgb_handle.store(created, std::memory_order_release);
            if (g_shm != nullptr) {
                g_shm->fgb_component_ready.store(1, std::memory_order_release);
            }
            char msg[160]{};
            std::snprintf(msg, sizeof(msg),
                          "[fgb_eye] attached /eyetracking via %s (handle=%llu)", via,
                          static_cast<unsigned long long>(created));
            log_line(msg);
        } else {
            g_fgb_handle.store(vr::k_ulInvalidInputComponentHandle, std::memory_order_release);
            char msg[160]{};
            std::snprintf(msg, sizeof(msg),
                          "[fgb_eye] CreateEyeTrackingComponent via %s failed (err=%d)", via,
                          static_cast<int>(comp_err));
            log_line(msg);
        }
    } else if (g_native_handle.load(std::memory_order_acquire) !=
               vr::k_ulInvalidInputComponentHandle) {
        if (g_shm != nullptr) {
            g_shm->fgb_component_ready.store(1, std::memory_order_release);
        }
        log_line("[fgb_eye] native HMD /eyetracking component present; passive standby");
    }
}

// SteamVR 会优先加载并激活 LastKnown.ActualHMDDriver（如 pico/oculus/lighthouse），
// 导致本驱动 Init() 时 HMD 已经完成了 TrackedDeviceAdded + Activate(0)。
// 直接探测 k_unTrackedDeviceIndex_Hmd (0) 的容器并接管，不依赖加载顺序。
void try_attach_existing_hmd(const char* via) noexcept {
    if (g_hmd_container.load(std::memory_order_acquire) != vr::k_ulInvalidPropertyContainer ||
        g_props == nullptr) {
        return;
    }
    const vr::PropertyContainerHandle_t container =
        g_props->TrackedDeviceToPropertyContainer(vr::k_unTrackedDeviceIndex_Hmd);
    if (container == vr::k_ulInvalidPropertyContainer) {
        return;
    }
    vr::CVRPropertyHelpers props_helper(g_props);
    vr::ETrackedPropertyError cls_err = vr::TrackedProp_Success;
    const std::int32_t dev_class =
        props_helper.GetInt32Property(container, vr::Prop_DeviceClass_Int32, &cls_err);
    if (cls_err == vr::TrackedProp_Success && dev_class != vr::TrackedDeviceClass_HMD) {
        return;
    }
    if (cls_err != vr::TrackedProp_Success) {
        // 某些驱动未显式写 DeviceClass 时看型号字符串确认 0 号设备已激活
        char model[128]{};
        vr::ETrackedPropertyError model_err = vr::TrackedProp_Success;
        const std::uint32_t len = props_helper.GetStringProperty(
            container, vr::Prop_ModelNumber_String, model, sizeof(model), &model_err);
        if (model_err != vr::TrackedProp_Success || len <= 1) {
            return;
        }
    }
    attach_hmd_container(container, via);
}

vr::EVRInitError hook_hmd_activate(vr::ITrackedDeviceServerDriver* self,
                                   std::uint32_t object_id) noexcept {
    hook_driver_input();

    const vr::EVRInitError result = g_orig_hmd_activate(self, object_id);
    if (result != vr::VRInitError_None || self != g_hmd) {
        return result;
    }

    if (g_props == nullptr && g_ctx != nullptr) {
        vr::EVRInitError prop_err = vr::VRInitError_None;
        g_props = static_cast<vr::IVRProperties*>(
            g_ctx->GetGenericInterface(vr::IVRProperties_Version, &prop_err));
    }
    if (g_props == nullptr) {
        return result;
    }

    attach_hmd_container(g_props->TrackedDeviceToPropertyContainer(object_id), "Activate");
    return result;
}

void hook_hmd_deactivate(vr::ITrackedDeviceServerDriver* self) noexcept {
    DeactivateFn orig = g_orig_hmd_deactivate;
    if (self == g_hmd) {
        // 失活时先还原 vtable 并清零原函数指针：否则 Cleanup() 会跳过还原导致卸载后跳转悬空，
        // 重连新 HMD 驱动类时也会误调旧类的函数指针。
        restore_vtable_slot(g_hmd, 0, reinterpret_cast<void*>(&hook_hmd_activate),
                            reinterpret_cast<void*>(g_orig_hmd_activate));
        restore_vtable_slot(g_hmd, 1, reinterpret_cast<void*>(&hook_hmd_deactivate),
                            reinterpret_cast<void*>(g_orig_hmd_deactivate));
        g_hmd_container.store(vr::k_ulInvalidPropertyContainer, std::memory_order_release);
        g_fgb_handle.store(vr::k_ulInvalidInputComponentHandle, std::memory_order_release);
        g_native_handle.store(vr::k_ulInvalidInputComponentHandle, std::memory_order_release);
        g_last_sent_active = false;
        if (!g_cleaning_up.load(std::memory_order_acquire) && g_shm != nullptr) {
            g_shm->hmd_attached.store(0, std::memory_order_release);
            g_shm->fgb_component_ready.store(0, std::memory_order_release);
            g_shm->native_active.store(0, std::memory_order_release);
            g_shm->native_declared.store(0, std::memory_order_release);
        }
        g_hmd                 = nullptr;
        g_orig_hmd_activate   = nullptr;
        g_orig_hmd_deactivate = nullptr;
    }
    if (orig != nullptr) {
        orig(self);
    }
}

bool hook_tracked_device_added(vr::IVRServerDriverHost* self, const char* serial,
                               vr::ETrackedDeviceClass device_class,
                               vr::ITrackedDeviceServerDriver* driver) noexcept {
    if (device_class == vr::TrackedDeviceClass_HMD && driver != nullptr && g_hmd == nullptr) {
        g_hmd = driver;
        void* orig_act = reinterpret_cast<void*>(g_orig_hmd_activate);
        if (patch_vtable_slot(driver, 0, reinterpret_cast<void*>(&hook_hmd_activate), orig_act)) {
            g_orig_hmd_activate = reinterpret_cast<ActivateFn>(orig_act);
        }
        void* orig_deact = reinterpret_cast<void*>(g_orig_hmd_deactivate);
        if (patch_vtable_slot(driver, 1, reinterpret_cast<void*>(&hook_hmd_deactivate), orig_deact)) {
            g_orig_hmd_deactivate = reinterpret_cast<DeactivateFn>(orig_deact);
        }
        log_line("[fgb_eye] hooked HMD driver");
    }
    return g_orig_tracked_device_added(self, serial, device_class, driver);
}

class FgbEyeProvider final : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext* pDriverContext) override {
        g_cleaning_up.store(false, std::memory_order_release);
        g_ctx = pDriverContext;
        if (g_ctx == nullptr) {
            return vr::VRInitError_Driver_Failed;
        }
        vr::EVRInitError err = vr::VRInitError_None;
        g_log = static_cast<vr::IVRDriverLog*>(
            g_ctx->GetGenericInterface(vr::IVRDriverLog_Version, &err));
        g_host = static_cast<vr::IVRServerDriverHost*>(
            g_ctx->GetGenericInterface(vr::IVRServerDriverHost_Version, &err));
        g_props = static_cast<vr::IVRProperties*>(
            g_ctx->GetGenericInterface(vr::IVRProperties_Version, &err));
        g_driver_input = static_cast<vr::IVRDriverInput*>(
            g_ctx->GetGenericInterface(vr::IVRDriverInput_Version, &err));

        if (g_host == nullptr) {
            return vr::VRInitError_Init_InterfaceNotFound;
        }

        ensure_shm();
        void* orig_tda = reinterpret_cast<void*>(g_orig_tracked_device_added);
        if (!patch_vtable_slot(g_host, 0, reinterpret_cast<void*>(&hook_tracked_device_added),
                               orig_tda)) {
            log_line("[fgb_eye] failed to hook IVRServerDriverHost::TrackedDeviceAdded");
            return vr::VRInitError_Driver_Failed;
        }
        g_orig_tracked_device_added = reinterpret_cast<TrackedDeviceAddedFn>(orig_tda);
        hook_driver_input();
        try_attach_existing_hmd("Init");
        log_line("[fgb_eye] initialized");
        return vr::VRInitError_None;
    }

    void Cleanup() override {
        g_cleaning_up.store(true, std::memory_order_release);
        if (g_hmd != nullptr) {
            restore_vtable_slot(g_hmd, 0, reinterpret_cast<void*>(&hook_hmd_activate),
                                reinterpret_cast<void*>(g_orig_hmd_activate));
            restore_vtable_slot(g_hmd, 1, reinterpret_cast<void*>(&hook_hmd_deactivate),
                                reinterpret_cast<void*>(g_orig_hmd_deactivate));
        }
        if (g_driver_input != nullptr) {
            restore_vtable_slot(g_driver_input, 9,
                                reinterpret_cast<void*>(&hook_create_eye_tracking),
                                reinterpret_cast<void*>(g_orig_create_eye_tracking));
            restore_vtable_slot(g_driver_input, 10,
                                reinterpret_cast<void*>(&hook_update_eye_tracking),
                                reinterpret_cast<void*>(g_orig_update_eye_tracking));
        }
        if (g_host != nullptr) {
            restore_vtable_slot(g_host, 0, reinterpret_cast<void*>(&hook_tracked_device_added),
                                reinterpret_cast<void*>(g_orig_tracked_device_added));
        }
        // 等待已在钩子里的 HMD 驱动线程退出，再解除共享内存映射（上限 50 ms）
        for (int i = 0; i < 50 && g_in_hook.load(std::memory_order_acquire) > 0; ++i) {
            ::Sleep(1);
        }
        close_shm();
        g_hmd = nullptr;
        g_hmd_container.store(vr::k_ulInvalidPropertyContainer, std::memory_order_release);
        g_fgb_handle.store(vr::k_ulInvalidInputComponentHandle, std::memory_order_release);
        g_native_handle.store(vr::k_ulInvalidInputComponentHandle, std::memory_order_release);
        g_orig_tracked_device_added = nullptr;
        g_orig_hmd_activate         = nullptr;
        g_orig_hmd_deactivate       = nullptr;
        g_orig_create_eye_tracking  = nullptr;
        g_orig_update_eye_tracking  = nullptr;
        g_host                      = nullptr;
        g_props                     = nullptr;
        g_driver_input              = nullptr;
        g_log                       = nullptr;
        g_ctx                       = nullptr;
    }

    const char* const* GetInterfaceVersions() override { return vr::k_InterfaceVersions; }

    void RunFrame() override {
        ensure_shm();
        if (g_shm == nullptr) {
            return;
        }
        const std::uint64_t now = qpc_now();
        g_shm->heartbeat_qpc.store(now, std::memory_order_release);

        if (g_hmd_container.load(std::memory_order_acquire) == vr::k_ulInvalidPropertyContainer) {
            try_attach_existing_hmd("RunFrame");
        }

        if (g_shm->native_active.load(std::memory_order_acquire) != 0) {
            const std::uint64_t last_native =
                g_shm->native_last_qpc.load(std::memory_order_acquire);
            if (qpc_elapsed_ms(last_native, now) > kNativeHoldMs) {
                g_shm->native_active.store(0, std::memory_order_release);
            }
        }

        const vr::VRInputComponentHandle_t fgb_handle =
            g_fgb_handle.load(std::memory_order_acquire);
        const vr::VRInputComponentHandle_t active_handle =
            fgb_handle != vr::k_ulInvalidInputComponentHandle
                ? fgb_handle
                : g_native_handle.load(std::memory_order_acquire);
        if (active_handle == vr::k_ulInvalidInputComponentHandle ||
            g_driver_input == nullptr || g_orig_update_eye_tracking == nullptr) {
            return;
        }

        // 原生眼追正在提供有效数据：彻底退让，不做任何写入
        if (g_shm->native_active.load(std::memory_order_acquire) != 0) {
            g_last_sent_active = false;
            return;
        }

        fgb::openvr_gaze::EngineToDriver payload{};
        const bool read_ok = fgb::openvr_gaze::read_engine(*g_shm, payload);
        const bool fresh =
            read_ok && payload.enabled != 0 && payload.publish_qpc != 0 &&
            qpc_elapsed_ms(payload.publish_qpc, now) <= kEngineFreshMs;

        if (fresh) {
            vr::VREyeTrackingData_t eye{};
            eye.bActive     = payload.active != 0;
            eye.bValid      = payload.valid != 0;
            eye.bTracked    = payload.tracked != 0;
            eye.vGazeOrigin = {payload.origin_x, payload.origin_y, payload.origin_z};
            eye.vGazeTarget = {payload.target_x, payload.target_y, payload.target_z};

            g_in_fgb_call = true;
            const vr::EVRInputError err =
                g_orig_update_eye_tracking(g_driver_input, active_handle, &eye, 0.0);
            g_in_fgb_call = false;
            if (err == vr::VRInputError_None) {
                g_shm->submitted_frames.fetch_add(1, std::memory_order_relaxed);
                g_last_sent_active = eye.bActive;
            }
        } else if (g_last_sent_active &&
                   g_shm->native_declared.load(std::memory_order_acquire) == 0) {
            // 引擎停发或关闭开关时清零一次，防止游戏/OpenXR 层停留在旧射线
            vr::VREyeTrackingData_t empty{};
            empty.bActive  = false;
            empty.bValid   = false;
            empty.bTracked = false;
            g_in_fgb_call = true;
            g_orig_update_eye_tracking(g_driver_input, active_handle, &empty, 0.0);
            g_in_fgb_call      = false;
            g_last_sent_active = false;
        }
    }

    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}
};

FgbEyeProvider g_provider;

} // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* pInterfaceName,
                                                        int* pReturnCode) {
    if (pInterfaceName != nullptr &&
        std::strcmp(pInterfaceName, vr::IServerTrackedDeviceProvider_Version) == 0) {
        if (pReturnCode != nullptr) {
            *pReturnCode = vr::VRInitError_None;
        }
        return &g_provider;
    }
    if (pReturnCode != nullptr) {
        *pReturnCode = vr::VRInitError_Init_InterfaceNotFound;
    }
    return nullptr;
}
