#include "vrss/geometry_feed.hpp"

#include "base/log.hpp"
#include "vrss/paths.hpp"
#include "vrss/runtime.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <utility>

namespace fgb::vrss {
namespace {

constexpr char kTag[] = "gaze-geometry";

// 没有几何时尽快补上（SteamVR 刚起来、头显刚戴上）；已经有几何后就只盯着
// SteamVR 会话有没有换——同一轮 SteamVR 里头显不会变，没必要反复去导。
constexpr std::uint64_t kRetryMs    = 3000;
constexpr std::uint64_t kMaxRetryMs = 15000;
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
    // 已经取到几何的那一轮 SteamVR 会话；会话没换就不再起导出器。
    std::string exported_session;
    bool have_export = false;
    // 失败退避：SteamVR 在跑但头显没连时，别每 3 秒起一次 VR_Init 子进程。
    std::uint64_t retry_ms = kRetryMs;
    while (!stop_.load(std::memory_order_acquire)) {
        if (!runtime.steamvr_running()) {
            if (!waiting_logged) {
                FGB_INFO(kTag, "SteamVR 未运行：头显几何自动检测待命");
                waiting_logged = true;
            }
            // SteamVR 退出了：下次起来就是新一轮会话，几何要重新导一次。
            have_export = false;
            retry_ms    = kRetryMs;
            wait_ms(kRetryMs);
            continue;
        }
        waiting_logged = false;

        const std::string session = runtime.steamvr_session();
        if (have_export && session == exported_session) {
            // 同一轮 SteamVR：头显、IPD 都不会变，几何已经拿过了，只等会话结束。
            wait_ms(kWatchMs);
            continue;
        }

        HmdGeometry geometry;
        std::string error;
        // 独立文件：不碰 VRSS 的 geometry.txt，避免与 provider 流程同时写。
        if (runtime.export_geometry_to(fresh, geometry, error, false)) {
            last_error.clear();
            retry_ms         = kRetryMs;
            exported_session = session;
            have_export      = true;
            deliver(geometry);
            wait_ms(kWatchMs);
        } else {
            // 同一原因只报一次，别让排障页被每 3 秒一条的同一句话刷满。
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
