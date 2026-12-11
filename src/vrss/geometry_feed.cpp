#include "vrss/geometry_feed.hpp"

#include "base/log.hpp"
#include "base/process_stats.hpp"
#include "openvr/steamvr_watch.hpp"
#include "vrss/paths.hpp"
#include "vrss/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <utility>

namespace fgb::vrss {
namespace {

constexpr char kTag[] = "gaze-geometry";

// 没有几何时不要一看见 vrserver.exe 就高频撞 OpenVR；失败后按 10s -> 60s 退避。
constexpr std::uint64_t kRetryMs    = 10000;
constexpr std::uint64_t kMaxRetryMs = 60000;
// 已经拿到本轮会话的几何后，只按这个间隔看一眼会话是否结束/重启。
constexpr std::uint64_t kWatchMs    = 3000;

bool same_geometry(const HmdGeometry& a, const HmdGeometry& b) noexcept {
    if (a.vendor != b.vendor || a.product != b.product || a.fingerprint != b.fingerprint) {
        return false;
    }
    for (int eye = 0; eye < 2; ++eye) {
        if (a.eyes[eye].projection != b.eyes[eye].projection ||
            a.eyes[eye].eye_to_head != b.eyes[eye].eye_to_head) {
            return false;
        }
    }
    return true;
}

} // namespace

GeometryFeed::~GeometryFeed() { stop(); }

void GeometryFeed::start(UpdateFn on_update) {
    stop();
    on_update_ = std::move(on_update);
    stop_.store(false, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void GeometryFeed::stop() noexcept {
    stop_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void GeometryFeed::wait_ms(std::uint64_t ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(ms),
                 [this] { return stop_.load(std::memory_order_acquire); });
}

void GeometryFeed::run() {
    const std::filesystem::path fresh  = run_dir() / "gaze-geometry.txt";
    const std::filesystem::path legacy = run_dir() / "geometry.txt";

    HmdGeometry last;
    bool have_last = false;
    const auto deliver = [&](const HmdGeometry& geometry) {
        if (!geometry.valid()) {
            return;
        }
        if (have_last && same_geometry(last, geometry)) {
            return;
        }
        last      = geometry;
        have_last = true;
        if (on_update_) {
            on_update_(geometry);
        }
        FGB_INFO(kTag, "头显几何：%u:%u（%s）", geometry.vendor, geometry.product,
                 geometry.identity_source.c_str());
    };

    // 先发布上次留下的文件：自动导出还没完成时，标定/投影不必干等。
    HmdGeometry cached;
    std::string load_error;
    if (load_geometry(fresh, cached, load_error) || load_geometry(legacy, cached, load_error)) {
        deliver(cached);
    }

    Runtime runtime;
    bool waiting_logged = false;
    std::string last_error;
    // 已经取到几何（或确认权限被拒）的那一轮 SteamVR 会话；会话没换就不再打扰 vrserver.exe。
    std::string exported_session;
    std::string access_denied_session;
    bool have_export = false;
    // 失败退避：SteamVR 在跑但头显没连时，拉开重试间隔。
    std::uint64_t retry_ms = kRetryMs;
    while (!stop_.load(std::memory_order_acquire)) {
        const ProcessProbe probe = probe_process(L"vrserver.exe");
        const steamvr::ServerConnectGate gate =
            steamvr::evaluate_server_gate(probe.running, probe.access_denied, probe.age_ms);
        if (gate == steamvr::ServerConnectGate::NotRunning) {
            if (!waiting_logged) {
                FGB_INFO(kTag, "SteamVR 未运行：头显几何自动检测待命");
                waiting_logged = true;
            }
            // SteamVR 退出了：下次起来就是新一轮会话，几何要重新获取一次。
            have_export = false;
            access_denied_session.clear();
            last_error.clear();
            retry_ms = kRetryMs;
            wait_ms(kWatchMs);
            continue;
        }
        waiting_logged = false;

        if (gate == steamvr::ServerConnectGate::AccessDenied) {
            if (probe.identity != access_denied_session) {
                FGB_WARN(kTag,
                         "无法访问 vrserver.exe（权限不足：SteamVR 可能以管理员权限运行），"
                         "本轮会话跳过自动几何探测以避免干扰 SteamVR");
                access_denied_session = probe.identity;
            }
            wait_ms(kWatchMs);
            continue;
        }

        if (gate == steamvr::ServerConnectGate::WarmingUp) {
            const std::uint64_t remaining =
                steamvr::kSteamVrWarmupMs > probe.age_ms
                    ? (steamvr::kSteamVrWarmupMs - probe.age_ms)
                    : 500;
            wait_ms(std::clamp<std::uint64_t>(remaining, 500, kWatchMs));
            continue;
        }

        const std::string& session = probe.identity;
        if (have_export && session == exported_session) {
            // 同一轮 SteamVR：头显、IPD 都不会变，几何已经拿过了，只等会话结束。
            wait_ms(kWatchMs);
            continue;
        }

        HmdGeometry geometry;
        std::string error;
        // 独立文件：不碰 VRSS 的 geometry.txt，避免与 provider 流程同时写。
        if (runtime.export_geometry_to(fresh, geometry, error, false, true)) {
            last_error.clear();
            retry_ms         = kRetryMs;
            exported_session = session;
            have_export      = true;
            deliver(geometry);
            wait_ms(kWatchMs);
        } else {
            // 同一原因只报一次，别让排障页被同一句话刷满。
            if (error != last_error) {
                FGB_WARN(kTag, "头显几何暂不可用：%s", error.c_str());
                last_error = std::move(error);
            }
            wait_ms(retry_ms);
            retry_ms = retry_ms >= kMaxRetryMs / 2 ? kMaxRetryMs : retry_ms * 2;
        }
    }
}

} // namespace fgb::vrss
