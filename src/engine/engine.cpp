#include "engine/engine.hpp"

#include "base/clock.hpp"
#include "base/log.hpp"
#include "vrss/geometry.hpp"
#include "vrss/geometry_feed.hpp"
#include "vrss/paths.hpp"
#include "vrss/runtime.hpp"

#include <cmath>
#include <utility>

namespace fgb {
namespace {
constexpr char kTag[] = "engine";
}

Engine::Engine(EngineConfig config) : config_(config) {
    if (config_.tick_hz < 1) {
        config_.tick_hz = 120;
    }
    last_frame_ = FaceFrame::neutral();
    snapshot_.publish(last_frame_);
}

Engine::~Engine() { stop(); }

void Engine::add_source(std::unique_ptr<ISource> source) {
    if (!source) {
        return;
    }
    // 注册顺序即合并优先级：先加的先被选中
    merger_.add(source.get());
    sources_.push_back(std::move(source));
}

void Engine::add_sink(std::unique_ptr<ISink> sink) {
    if (sink) {
        sinks_.push_back(std::move(sink));
    }
}

void Engine::add_processor(std::unique_ptr<IFaceProcessor> processor) {
    if (processor) {
        processors_.push_back(std::move(processor));
    }
}

bool Engine::restart_source(std::string_view name, std::string& error) {
    error.clear();
    for (auto& source : sources_) {
        if (source == nullptr || name != source->name()) {
            continue;
        }
        if (!source->restart()) {
            error = "该输入源不支持重启或重启失败";
            return false;
        }
        FGB_INFO(kTag, "输入源 '%s' 已重启", source->name());
        return true;
    }
    error = "找不到输入源";
    return false;
}

bool Engine::stop_source(std::string_view name, std::string& error) {
    error.clear();
    for (auto& source : sources_) {
        if (source == nullptr || name != source->name()) {
            continue;
        }
        source->stop();
        FGB_INFO(kTag, "输入源 '%s' 已停止", source->name());
        return true;
    }
    error = "找不到输入源";
    return false;
}

bool Engine::start_source(std::string_view name, std::string& error) {
    error.clear();
    for (auto& source : sources_) {
        if (source == nullptr || name != source->name()) {
            continue;
        }
        if (!source->start()) {
            error = "输入源启动失败";
            if (const auto status = source->module_status(); status.has_value() &&
                                                             !status->error.empty()) {
                error += "：" + status->error;
            }
            return false;
        }
        FGB_INFO(kTag, "输入源 '%s' 已启动", source->name());
        return true;
    }
    error = "找不到输入源";
    return false;
}

bool Engine::remove_source(std::string_view name, std::string& error) {
    error.clear();
    for (auto it = sources_.begin(); it != sources_.end(); ++it) {
        ISource* source = it->get();
        if (source == nullptr || name != source->name()) {
            continue;
        }
        // 先停（关宿主进程 / FreeLibrary），再脱离合并器，最后析构：
        // 析构里也会 stop()，但先显式停能保证文件立刻解锁，删除模块不会撞占用。
        source->stop();
        merger_.remove(source);
        sources_.erase(it);
        FGB_INFO(kTag, "输入源 '%s' 已移除", std::string(name).c_str());
        return true;
    }
    error = "找不到输入源";
    return false;
}

bool Engine::start() {
    // 输入源起不来不能带走引擎。模块是第三方代码，最常见的失败就是端口/共享内存被占
    // （同一模块被加了两个实例，或者别的接收端还开着）。以前这里直接 return false，
    // main 跟着退出，于是界面（由引擎提供）一起消失——用户连"哪一路坏了"都看不到，
    // 更没法从界面把多出来的实例删掉。失败的源留在列表里：状态页照样显示它，
    // 「启动实例」还能在原因排除后原地重来。
    for (auto& source : sources_) {
        if (source->start()) {
            continue;
        }
        // 模块给的失败原因（ABI 不兼容、缺 DLL、端口被占）必须进日志，
        // 否则命令行用户只能看到"启动失败"，诊断要回界面翻模块卡片。
        const auto status = source->module_status();
        if (status.has_value() && !status->error.empty()) {
            FGB_ERROR(kTag, "source '%s' 启动失败：%s（其余输入继续运行）", source->name(),
                      status->error.c_str());
        } else {
            FGB_ERROR(kTag, "source '%s' 启动失败（其余输入继续运行）", source->name());
        }
    }
    for (std::size_t i = 0; i < sinks_.size(); ++i) {
        if (!sinks_[i]->start()) {
            FGB_ERROR(kTag, "sink '%s' 启动失败", sinks_[i]->name());
            for (std::size_t j = i; j > 0; --j) {
                sinks_[j - 1]->stop();
            }
            for (auto& source : sources_) {
                source->stop();
            }
            return false;
        }
    }
    gaze_estimator_.reset();

    // 先把磁盘上已缓存的几何兜底加载进来：即使后台自动探测按需关闭，
    // 已有缓存也能直接服务，不碰 SteamVR。
    if (!gaze_projection().valid) {
        vrss::HmdGeometry cached;
        std::string load_error;
        if (vrss::load_geometry(vrss::run_dir() / "gaze-geometry.txt", cached, load_error) ||
            vrss::load_geometry(vrss::run_dir() / "geometry.txt", cached, load_error)) {
            apply_hmd_geometry(cached);
        }
    }

    // VR 模式自动检测头显几何：仅在有消费方需要时后台探测。
    if (config_.auto_hmd_geometry) {
        start_geometry_feed();
    }

    started_ = true;
    FGB_INFO(kTag, "引擎启动，tick %d Hz，%zu 个输入，%zu 个输出", config_.tick_hz, sources_.size(),
             sinks_.size());
    return true;
}

void Engine::apply_hmd_geometry(const vrss::HmdGeometry& geometry) {
    const GazeProjection projection = vrss::to_gaze_projection(geometry);
    if (!projection.valid) {
        return;
    }
    set_gaze_projection(projection);
    const std::string identity = vrss::hmd_identity_string(geometry);
    {
        std::lock_guard<std::mutex> lock(geometry_mutex_);
        gaze_identity_ = identity;
    }
    FGB_INFO(kTag, "注视管线已更新几何：%s", identity.c_str());
}

void Engine::start_geometry_feed() {
    if (geometry_feed_ != nullptr) {
        return;
    }
    geometry_feed_ = std::make_unique<vrss::GeometryFeed>();
    geometry_feed_->start([this](const vrss::HmdGeometry& geometry) {
        apply_hmd_geometry(geometry);
    });
}

void Engine::set_auto_hmd_geometry(bool enabled) {
    config_.auto_hmd_geometry = enabled;
    if (!started_) {
        return;
    }
    if (enabled) {
        start_geometry_feed();
    } else if (geometry_feed_ != nullptr) {
        geometry_feed_->stop();
        geometry_feed_.reset();
    }
}

bool Engine::refresh_hmd_geometry(std::string* error) {
    vrss::Runtime runtime;
    vrss::HmdGeometry geometry;
    std::string local_error;
    if (!runtime.export_geometry_to(vrss::run_dir() / "gaze-geometry.txt", geometry, local_error,
                                    false, false)) {
        if (error != nullptr) {
            *error = std::move(local_error);
        }
        return false;
    }
    apply_hmd_geometry(geometry);
    return gaze_projection().valid;
}

std::string Engine::gaze_identity() const {
    std::lock_guard<std::mutex> lock(geometry_mutex_);
    return gaze_identity_;
}

void Engine::stop() noexcept {
    if (!started_) {
        return;
    }
    // 先停几何检测线程：它会在回调里写投影，不能晚于引擎状态销毁。
    if (geometry_feed_ != nullptr) {
        geometry_feed_->stop();
        geometry_feed_.reset();
    }
    // 先停输出，避免收到半帧；再停输入
    for (auto& sink : sinks_) {
        sink->stop();
    }
    for (auto& source : sources_) {
        source->stop();
    }
    started_ = false;
    FGB_INFO(kTag, "引擎停止，共 %llu tick", static_cast<unsigned long long>(stats_.ticks));
}

GazeState Engine::compute_gaze(const FaceFrame& frame, std::uint64_t now_ns) {
    GazeState gaze = assemble_gaze(frame);
    // 顺序固定：先统一结构/有效性，再统一口径（视口点），最后才做稳定化。
    // 平滑与 fixation 在估计器里，它们吃的是已经落到视口坐标的数据（ADR-0042 §1 不变量）。
    normalizer_.apply(gaze, now_ns);
    calibrator_.apply(gaze);
    // 眨眼保持放在最后一段：闭眼时眼动向量被 Bell 现象顶上去，会把点顶得上下跳
    // （GazeStabilizer 头注释里有完整动机）。放在标定之后，阈值才是"视口比例/角度"。
    stabilizer_.apply(gaze, frame, now_ns);
    // 兼容字段跟着 space 走：老 sink 还在读 point_viewport，两处不一致就会出现
    // "标定说能用、消费端说不能用"。等 P1b 把 sink 全切到 space 之后可以删掉。
    gaze.point_viewport = gaze.space != GazeSpace::source;
    return gaze;
}

GazeState Engine::assemble_gaze(const FaceFrame& frame) const noexcept {
    GazeState gaze;

    // 渲染注视优先用独立 gaze 通道；没有时才回退到眼睛反算。
    // 头像输出不走这里（VrchatSink 只读 eyes），所以 B 的注视不会接管 A 的眼睛。
    if (frame.has_channel(channel::kGaze) && frame.gaze.any_valid()) {
        const GazePair& g         = frame.gaze;
        const ChannelStamp& stamp = frame.channelStamps[channel::index(channel::kGaze)];
        gaze.left_valid        = g.left.valid;
        gaze.right_valid       = g.right.valid;
        gaze.left_dir_local    = g.left.dirLocal;
        gaze.right_dir_local   = g.right.dirLocal;
        // 点的有效性与方向无关：只给 2D 点的源也算"有数据"，但 valid 只表示有方向
        gaze.left_point_valid  = g.left.pointValid;
        gaze.right_point_valid = g.right.pointValid;
        gaze.point2d_valid     = g.pointsValid;
        gaze.point_viewport    = g.pointViewport;
        gaze.left_point_2d     = g.left.point2d;
        gaze.right_point_2d    = g.right.point2d;
        gaze.confidence        = g.confidence;
        gaze.capture_ts_ns     = g.captureTsNs != 0 ? g.captureTsNs : stamp.captureTsNs;
        if (gaze.capture_ts_ns == 0) {
            gaze.capture_ts_ns = frame.captureTsNs;
        }
        gaze.source      = stamp.source;
        gaze.source_mask = frame.contributingSources;
        gaze.left_source  = g.left.source;
        gaze.right_source = g.right.source;
        gaze.left_capture_ts_ns =
            g.left.captureTsNs != 0 ? g.left.captureTsNs : gaze.capture_ts_ns;
        gaze.right_capture_ts_ns =
            g.right.captureTsNs != 0 ? g.right.captureTsNs : gaze.capture_ts_ns;

        // 只有 2D 点、没有方向：不拿默认的 -Z 冒充视线。
        // valid 在文档里就是"有可用的合并方向"，这里必须为假，否则
        // GazeEstimator 会把恒定的 -Z 当成"一直在注视"，第三方也会拿到假方向。
        if (!g.left.valid && !g.right.valid && !g.combinedValid) {
            return gaze;
        }
        gaze.valid = true;
        // 方向来自来源本身；标定阶段可能把它换成"由校准后的点反投影"（GazeCalibrator）
        gaze.dir_space = GazeDirSpace::source;

        if (g.combinedValid) {
            gaze.dir_local = g.combinedDirLocal;
        } else if (g.left.valid && g.right.valid) {
            gaze.dir_local = normalize(g.left.dirLocal + g.right.dirLocal);
        } else {
            gaze.dir_local = g.left.valid ? g.left.dirLocal : g.right.dirLocal;
        }
        if (!std::isfinite(gaze.dir_local.x) || !std::isfinite(gaze.dir_local.y) ||
            !std::isfinite(gaze.dir_local.z)) {
            gaze.dir_local = Vec3{0.0f, 0.0f, -1.0f};
            gaze.valid     = false;
            return gaze;
        }
        gaze.dir_local = normalize(gaze.dir_local);
        const Vec2 pitch_yaw = dir_to_pitch_yaw_deg(gaze.dir_local);
        gaze.pitch_deg       = pitch_yaw.x;
        gaze.yaw_deg         = pitch_yaw.y;
        // 逐眼角度从各自方向反算：gaze 通道没有缓存角度，合并角度也是同一个函数出来的，
        // 放在这里算，界面和脚本就不必各自实现一遍（符号约定只守一处）。
        const Vec2 left_py   = dir_to_pitch_yaw_deg(gaze.left_dir_local);
        const Vec2 right_py  = dir_to_pitch_yaw_deg(gaze.right_dir_local);
        gaze.left_pitch_deg  = left_py.x;
        gaze.left_yaw_deg    = left_py.y;
        gaze.right_pitch_deg = right_py.x;
        gaze.right_yaw_deg   = right_py.y;

        if (frame.eyes.hasVergence) {
            gaze.vergence_m = frame.eyes.vergenceDistanceM;
        }
        return gaze;
    }

    const EyeState& l = frame.eyes.left;
    const EyeState& r = frame.eyes.right;
    const bool l_gaze = l.valid && l.gazeValid;
    const bool r_gaze = r.valid && r.gazeValid;

    if (!l_gaze && !r_gaze) {
        return gaze;
    }

    const ChannelStamp& stamp = frame.channelStamps[channel::index(channel::kEyes)];
    gaze.valid                = true;
    gaze.dir_space            = GazeDirSpace::source; // 眼睛反算，未随注视标定
    gaze.left_valid           = l_gaze;
    gaze.right_valid          = r_gaze;
    // 方向与角度必须同源：角度是校准后的（CalibrationApplier 改的就是它），
    // 直接搬 gazeDirLocal 会让"读角度的消费端已校准、读方向的还没校准"。
    // 来源在合并时已经由方向推过一次角度，所以这里反向推回去不丢信息。
    gaze.left_dir_local =
        l_gaze ? pitch_yaw_deg_to_dir(l.gazePitchYawDeg.x, l.gazePitchYawDeg.y) : l.gazeDirLocal;
    gaze.right_dir_local =
        r_gaze ? pitch_yaw_deg_to_dir(r.gazePitchYawDeg.x, r.gazePitchYawDeg.y) : r.gazeDirLocal;
    gaze.capture_ts_ns        = stamp.captureTsNs != 0 ? stamp.captureTsNs : frame.captureTsNs;
    gaze.source               = stamp.source;
    gaze.source_mask          = frame.contributingSources;
    gaze.left_source          = l.gazeSource;
    gaze.right_source         = r.gazeSource;
    gaze.left_capture_ts_ns   = l.gazeTsNs != 0 ? l.gazeTsNs : gaze.capture_ts_ns;
    gaze.right_capture_ts_ns  = r.gazeTsNs != 0 ? r.gazeTsNs : gaze.capture_ts_ns;

    // 逐眼角度读来源缓存的 gazePitchYawDeg：下面的合并角度也是平均它，
    // 显示与合并同源，不会出现"两眼都是 10°、合并却是 0°"这种自相矛盾。
    if (l_gaze) {
        gaze.left_pitch_deg = l.gazePitchYawDeg.x;
        gaze.left_yaw_deg   = l.gazePitchYawDeg.y;
    }
    if (r_gaze) {
        gaze.right_pitch_deg = r.gazePitchYawDeg.x;
        gaze.right_yaw_deg   = r.gazePitchYawDeg.y;
    }

    if (l_gaze && r_gaze) {
        gaze.pitch_deg = 0.5f * (l.gazePitchYawDeg.x + r.gazePitchYawDeg.x);
        gaze.yaw_deg   = 0.5f * (l.gazePitchYawDeg.y + r.gazePitchYawDeg.y);
        // 用上面派生过的逐眼方向合成，别再用原始的 gazeDirLocal
        gaze.dir_local = normalize(gaze.left_dir_local + gaze.right_dir_local);
        gaze.confidence = 0.5f * (l.gazeConf + r.gazeConf);
    } else {
        const EyeState& use = l_gaze ? l : r;
        gaze.pitch_deg      = use.gazePitchYawDeg.x;
        gaze.yaw_deg        = use.gazePitchYawDeg.y;
        gaze.dir_local      = l_gaze ? gaze.left_dir_local : gaze.right_dir_local;
        gaze.confidence     = use.gazeConf;
    }

    if (frame.eyes.hasVergence) {
        gaze.vergence_m = frame.eyes.vergenceDistanceM;
    }
    return gaze;
}

void Engine::tick_once(std::uint64_t now_ns) {
    const std::uint64_t previous = last_tick_ns_;
    last_tick_ns_                 = now_ns;
    // 休眠/调试打断后，上一帧的速度、注视状态和耗时窗口都失去意义，
    // 不清掉会出现"刚唤醒就判成扫视"或 p95 被一次几小时的停顿拉爆。
    if (previous != 0 && now_ns > previous + 1'000'000'000ULL) {
        ++stats_.resumes;
        gaze_estimator_.reset();
        stabilizer_.reset();
        tick_stats_.reset();
        FGB_WARN(kTag, "检测到 %.1f 秒停顿（休眠/调试），已复位注视与耗时统计",
                 static_cast<double>(now_ns - previous) / 1'000'000'000.0);
    }

    const std::uint64_t work_start = clock::now_ns();

    // 暂停：仍然 poll 一次，只是把结果丢掉。模块型输入有自己的超时判定，长时间不被
    // poll 会被当成宿主失联而自行停掉，恢复时就得重建整条链路；不发布也不扇出，
    // 下游看到的就停在最后一份，等于"输出中断"，但界面和控制面完全不受影响。
    if (paused_.load(std::memory_order_acquire)) {
        FaceFrame discarded;
        (void)merger_.poll(now_ns, discarded);
        ++stats_.ticks;
        return;
    }

    // 先合并，再后处理，最后发布。
    // 顺序不能反：两个源频率不同时，"每个源各处理一遍"等于把滤波跑了两遍，
    // 参数会显得又慢又迟钝，而且很难看出是这里的锅。
    FaceFrame merged;
    if (merger_.poll(now_ns, merged)) {
        // 先赋序列号再跑处理器，确保 PreviewTap 记录到的序列号在原生源上也正常递增
        merged.publishTsNs = now_ns;
        merged.sequence    = ++sequence_;
        for (auto& processor : processors_) {
            processor->process(merged);
        }
        last_frame_ = merged;
        snapshot_.publish(last_frame_);
        last_gaze_ = compute_gaze(last_frame_, now_ns);
        gaze_estimator_.update(last_frame_, last_gaze_, now_ns);
    }

    for (auto& sink : sinks_) {
        sink->submit(last_frame_, last_gaze_, now_ns);
    }

    tick_stats_.record(clock::now_ns() - work_start);
    ++stats_.ticks;
}

void Engine::run(const std::atomic<bool>& should_stop) {
    const std::uint64_t period = 1'000'000'000ULL / static_cast<std::uint64_t>(config_.tick_hz);
    std::uint64_t next         = clock::now_ns() + period;

    while (!should_stop.load(std::memory_order_acquire)) {
        const std::uint64_t now = clock::now_ns();
        tick_once(now);

        clock::sleep_until_ns(next);
        next += period;

        const std::uint64_t after = clock::now_ns();
        if (next < after) {
            // 落后超过一个周期：跳帧重新对齐，避免误差累积
            next = after + period;
            ++stats_.late_ticks;
        }
    }
}

FaceFrame Engine::latest() const {
    FaceFrame frame;
    if (!snapshot_.read(frame)) {
        return last_frame_;
    }
    return frame;
}

GazeState Engine::current_gaze() const { return last_gaze_; }

} // namespace fgb
