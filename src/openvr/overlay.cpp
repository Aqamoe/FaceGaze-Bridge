#include "openvr/overlay.hpp"

#include "base/log.hpp"
#include "openvr/client_runtime.hpp"
#include "openvr/steamvr.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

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

namespace fgb::overlay {
namespace {

constexpr char kTag[] = "overlay";
constexpr char kOverlayKeyFmt[] = "com.facegazebridge.dot.%u.%u";
std::atomic<unsigned> g_instance{0}; // 标定与探针各开一个实例，key 必须唯一
constexpr char kOverlayNameFmt[] = "FaceGaze Bridge 注视点 %u";

// 圆点纹理：染色后的不透明圆 + alpha 渐变。纯色圆点即使底层把 RGBA 读成 BGRA，
// 也只是 R/B 互换，轮廓与大小不受影响。
constexpr int kTextureSize = 128;

void fill_dot_texture(std::vector<unsigned char>& pixels, const Color& color) {
    pixels.assign(static_cast<std::size_t>(kTextureSize) * kTextureSize * 4, 0);
    const float center = (kTextureSize - 1) * 0.5f;
    const float radius = kTextureSize * 0.42f;
    for (int y = 0; y < kTextureSize; ++y) {
        for (int x = 0; x < kTextureSize; ++x) {
            const float dx   = static_cast<float>(x) - center;
            const float dy   = static_cast<float>(y) - center;
            const float dist = std::sqrt(dx * dx + dy * dy);
            float alpha      = (radius - dist) / 1.5f; // 1.5 px 过渡带
            alpha            = alpha > 1.0f ? 1.0f : (alpha < 0.0f ? 0.0f : alpha);
            const auto index = static_cast<std::size_t>(y * kTextureSize + x) * 4;
            pixels[index + 0] = color.r;
            pixels[index + 1] = color.g;
            pixels[index + 2] = color.b;
            pixels[index + 3] = static_cast<unsigned char>(alpha * 255.0f);
        }
    }
}

} // namespace

struct Dots::Api {
    steamvr::ClientLease lease;
};

Dots::Dots() = default;

Dots::~Dots() { close(); }

bool Dots::open(std::size_t count, const std::vector<Color>& colors, std::string& error) {
#ifdef _WIN32
    error.clear();
    if (count == 0) {
        error = "点数不能为 0";
        return false;
    }
    if (ready() && handles_.size() == count) {
        return true; // 已经开好了（标定与探针可能共用同一批点）
    }
    if (ready()) {
        close(); // 点数变了：重建
    }
    if (api_ == nullptr) {
        api_ = new Api{};
    }
    if (!api_->lease.valid()) {
        const std::filesystem::path runtime = steamvr::find_runtime_dir();
        if (runtime.empty()) {
            error = "没找到 SteamVR 运行库（需要 SteamVR 正在运行）";
            return false;
        }
        int init_error = 0;
        std::string detail;
        if (!steamvr::ClientRuntime::shared().acquire(
                steamvr::dll_path_for(runtime), vr::VRApplication_Background, api_->lease,
                init_error, detail)) {
            error = init_error == 0 ? detail : ("OpenVR 初始化失败：" + detail);
            return false;
        }
    }

    auto lock = api_->lease.lock_api();
    if (!lock) {
        error = "OpenVR 运行时锁定失败";
        return false;
    }

    if (overlay_ == nullptr) {
        int interface_error = 0;
        overlay_ = static_cast<vr::IVROverlay*>(
            lock.get_interface(vr::IVROverlay_Version, interface_error));
        if (overlay_ == nullptr || interface_error != vr::VRInitError_None) {
            error    = "IVROverlay 不可用";
            overlay_ = nullptr;
            lock     = steamvr::ClientRuntime::ApiLock{};
            close();
            return false;
        }
    }

    handles_.assign(count, 0);
    pixels_.assign(count, {});
    const unsigned instance = g_instance.fetch_add(1);
    for (std::size_t i = 0; i < count; ++i) {
        char key[64];
        std::snprintf(key, sizeof(key), kOverlayKeyFmt, instance, static_cast<unsigned>(i));
        char name[64];
        std::snprintf(name, sizeof(name), kOverlayNameFmt, static_cast<unsigned>(i));
        const vr::EVROverlayError created = overlay_->CreateOverlay(key, name, &handles_[i]);
        if (created != vr::VROverlayError_None) {
            FGB_WARN(kTag, "创建 overlay 失败：%s", overlay_->GetOverlayErrorNameFromEnum(created));
            error = "创建 overlay 失败";
            lock  = steamvr::ClientRuntime::ApiLock{};
            close();
            return false;
        }
        overlay_->SetOverlayInputMethod(handles_[i], vr::VROverlayInputMethod_None);
        overlay_->SetOverlayAlpha(handles_[i], 0.85f);

        const Color color = i < colors.size() ? colors[i] : Color{};
        fill_dot_texture(pixels_[i], color);
        const vr::EVROverlayError uploaded =
            overlay_->SetOverlayRaw(handles_[i], pixels_[i].data(),
                                    static_cast<std::uint32_t>(kTextureSize),
                                    static_cast<std::uint32_t>(kTextureSize), 4);
        if (uploaded != vr::VROverlayError_None) {
            FGB_WARN(kTag, "上传 overlay 纹理失败：%s",
                     overlay_->GetOverlayErrorNameFromEnum(uploaded));
            error = "上传 overlay 纹理失败";
            lock  = steamvr::ClientRuntime::ApiLock{};
            close();
            return false;
        }
    }
    FGB_INFO(kTag, "创建了 %d 个圆点 overlay", static_cast<int>(count));
    return true;
#else
    (void)count;
    (void)colors;
    (void)error;
    return false;
#endif
}

void Dots::hide(std::size_t index) noexcept {
#ifdef _WIN32
    if (api_ == nullptr || !api_->lease.valid()) {
        return;
    }
    auto lock = api_->lease.lock_api();
    if (lock && overlay_ != nullptr && index < handles_.size() && handles_[index] != 0) {
        overlay_->HideOverlay(handles_[index]);
    }
#else
    (void)index;
#endif
}

void Dots::hide_all() noexcept {
#ifdef _WIN32
    if (api_ == nullptr || !api_->lease.valid()) {
        return;
    }
    auto lock = api_->lease.lock_api();
    if (!lock || overlay_ == nullptr) {
        return;
    }
    for (const std::uint64_t handle : handles_) {
        if (handle != 0) {
            overlay_->HideOverlay(handle);
        }
    }
#endif
}

void Dots::set_alpha(float alpha) noexcept {
#ifdef _WIN32
    if (api_ == nullptr || !api_->lease.valid()) {
        return;
    }
    auto lock = api_->lease.lock_api();
    if (!lock || overlay_ == nullptr) {
        return;
    }
    const float clamped = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
    for (const std::uint64_t handle : handles_) {
        if (handle != 0) {
            overlay_->SetOverlayAlpha(handle, clamped);
        }
    }
#else
    (void)alpha;
#endif
}

bool Dots::show(std::size_t index, float yaw_deg, float pitch_deg, float radius_deg,
                float distance_m, std::string& error) {
#ifdef _WIN32
    if (api_ == nullptr || !api_->lease.valid()) {
        error = "overlay 未就绪";
        return false;
    }
    auto lock = api_->lease.lock_api();
    if (!lock || !ready() || index >= handles_.size() || handles_[index] == 0) {
        error = "overlay 未就绪";
        return false;
    }
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float yaw_clamped   = std::clamp(yaw_deg, -85.0f, 85.0f);
    const float pitch_clamped = std::clamp(pitch_deg, -85.0f, 85.0f);
    const float yaw           = yaw_clamped * kDegToRad;
    const float pitch         = pitch_clamped * kDegToRad;
    const float cos_yaw       = std::max(0.05f, std::cos(yaw));
    const float dist          = distance_m > 0.1f ? distance_m : 1.5f;

    // 头显坐标系：+x 右、+y 上、-z 前（与 gazeDirLocal 同一套）。
    // pitch_yaw_deg_to_dir 射线与 z=-dist 平面相交时 y = tan(pitch)/cos(yaw)*dist，
    // 漏除 cos(yaw) 会让外圈对角标定点系统性偏低。
    vr::HmdMatrix34_t transform{};
    transform.m[0][0] = 1.0f;
    transform.m[1][1] = 1.0f;
    transform.m[2][2] = 1.0f;
    transform.m[0][3] = std::tan(yaw) * dist;
    transform.m[1][3] = (std::tan(pitch) / cos_yaw) * dist;
    transform.m[2][3] = -dist;

    // 角半径 → 物理宽度：宽度 = 2·d·tan(r)，这样换个距离看起来一样大
    const float radius_rad = radius_deg * 3.14159265358979323846f / 180.0f;
    const float width_m    = 2.0f * dist * std::tan(radius_rad);
    overlay_->SetOverlayWidthInMeters(handles_[index], width_m);

    const vr::EVROverlayError moved = overlay_->SetOverlayTransformTrackedDeviceRelative(
        handles_[index], vr::k_unTrackedDeviceIndex_Hmd, &transform);
    if (moved != vr::VROverlayError_None) {
        error = std::string{"摆放 overlay 失败："} + overlay_->GetOverlayErrorNameFromEnum(moved);
        return false;
    }
    const vr::EVROverlayError shown = overlay_->ShowOverlay(handles_[index]);
    if (shown != vr::VROverlayError_None) {
        error = std::string{"显示 overlay 失败："} + overlay_->GetOverlayErrorNameFromEnum(shown);
        return false;
    }
    error.clear();
    return true;
#else
    (void)index;
    (void)yaw_deg;
    (void)pitch_deg;
    (void)radius_deg;
    (void)distance_m;
    (void)error;
    return false;
#endif
}

void Dots::close() noexcept {
#ifdef _WIN32
    if (api_ != nullptr && api_->lease.valid()) {
        auto lock = api_->lease.lock_api();
        if (lock && overlay_ != nullptr) {
            for (const std::uint64_t handle : handles_) {
                if (handle != 0) {
                    overlay_->HideOverlay(handle);
                    overlay_->DestroyOverlay(handle);
                }
            }
        }
    }
    handles_.clear();
    pixels_.clear();
    overlay_ = nullptr;
    delete api_;
    api_ = nullptr;
#endif
}

} // namespace fgb::overlay
