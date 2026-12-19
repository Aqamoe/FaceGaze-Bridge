#include "core/process/one_euro.hpp"

#include <cmath>

namespace fgb {
namespace {
constexpr float kPi = 3.14159265358979323846f;
} // namespace

float OneEuroFilter::alpha(float hz, float cutoff) noexcept {
    if (cutoff <= 0.0f || hz <= 0.0f) {
        return 1.0f;
    }
    const float tau = 1.0f / (2.0f * kPi * cutoff);
    const float te  = 1.0f / hz;
    return 1.0f / (1.0f + tau / te);
}

float OneEuroFilter::filter(float x) noexcept {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    // 首个样本直接采用，否则会从 0 缓慢爬上来（表现为开机时所有表情慢慢"长"出来）
    if (!primed_) {
        primed_   = true;
        x_prev_   = x;
        dx_prev_  = 0.0f;
        return x;
    }

    const float dx = (x - x_prev_) * config_.hz;

    const float a_d   = alpha(config_.hz, config_.d_cutoff);
    dx_prev_          = a_d * dx + (1.0f - a_d) * dx_prev_;
    const float cutoff = config_.min_cutoff + config_.beta * std::fabs(dx_prev_);

    const float a      = alpha(config_.hz, cutoff);
    x_prev_            = a * x + (1.0f - a) * x_prev_;
    return x_prev_;
}

FaceFilter::FaceFilter(OneEuroConfig config) : config_(config) { set_config(config); }

void FaceFilter::reset() noexcept {
    for (auto& f : shapes_) {
        f.reset();
    }
    gaze_left_x_.reset();
    gaze_left_y_.reset();
    gaze_right_x_.reset();
    gaze_right_y_.reset();
    openness_left_.reset();
    openness_right_.reset();
    pupil_left_.reset();
    pupil_right_.reset();
}

void FaceFilter::set_config(const OneEuroConfig& config) noexcept {
    config_ = config;
    // live_* 是 process() 里"面板有没有改过"的比较基准，必须跟着配置一起走。
    // 不同步的话：命令行/档案给了 min_cutoff=0.5，原子量还停在构造时的 1.0，
    // 第一帧 process 就判"面板改成了 1.0"并把 0.5 覆盖掉——表现为"存了但重启没生效"。
    live_min_cutoff_.store(config.min_cutoff, std::memory_order_relaxed);
    live_beta_.store(config.beta, std::memory_order_relaxed);
    for (auto& f : shapes_) {
        f.set_config(config);
    }
    gaze_left_x_.set_config(config);
    gaze_left_y_.set_config(config);
    gaze_right_x_.set_config(config);
    gaze_right_y_.set_config(config);
    openness_left_.set_config(config);
    openness_right_.set_config(config);
    pupil_left_.set_config(config);
    pupil_right_.set_config(config);
}

void FaceFilter::set_enabled(bool enabled) noexcept {
    if (!enabled) {
        enabled_.store(false, std::memory_order_release);
        return;
    }
    // 先复位状态再放开开关，避免跨线程调用时 process() 读到复位前的旧历史
    if (!enabled_.load(std::memory_order_acquire)) {
        reset();
        enabled_.store(true, std::memory_order_release);
    }
}

void FaceFilter::set_live_params(float min_cutoff, float beta) noexcept {
    live_min_cutoff_.store(min_cutoff, std::memory_order_relaxed);
    live_beta_.store(beta, std::memory_order_relaxed);
}

void FaceFilter::process(FaceFrame& frame) noexcept {
    if (!enabled_.load(std::memory_order_relaxed)) {
        return;
    }
    // 面板改了滑杆才重建参数，避免每帧写 9 个滤波器
    const float mc = live_min_cutoff_.load(std::memory_order_relaxed);
    const float b  = live_beta_.load(std::memory_order_relaxed);
    if (mc != config_.min_cutoff || b != config_.beta) {
        config_.min_cutoff = mc;
        config_.beta       = b;
        set_config(config_);
    }

    if (frame.has_channel(channel::kExpression)) {
        for (std::size_t i = 0; i < kShapeCount; ++i) {
            if (frame.shapeValid[i] != 0) {
                frame.shapes[i] = shapes_[i].filter(frame.shapes[i]);
            }
        }
    }

    EyeState& l = frame.eyes.left;
    EyeState& r = frame.eyes.right;

    // 眼动角度：眨眼期间冻结，i.e. 既不推进滤波器状态，也不让原始角度透传出去。
    //
    // 为什么：闭眼过程里眼球按 Bell 现象上翻，来源把这段上翻照实报出来。一欧元滤波
    // 一旦吃进这段角速度，会在睁开后用几百毫秒"回味"它——表现就是注视点先往下沉一点
    // 再回到原处，min_cutoff 越小（用户为了稳会往小调）越明显。冻住状态比事后在输出
    // 端补偿要干净：污染根本没进过状态。
    //
    // 顺带的效果：这段时间头像的 eye look 也不动。眼睑是闭着的，眼睛本身看不见，
    // 所以这比"眼睛在闭着的眼皮底下乱窜"更接近真实。
    const auto filter_eye = [this](OneEuroFilter& fx, OneEuroFilter& fy, EyeState& eye) {
        if (!eye.valid || !eye.gazeValid) {
            return;
        }
        const bool blinking = blink_gate_ > 0.0f && eye.opennessValid &&
                              eye.openness < blink_gate_;
        if (blinking && fx.primed() && fy.primed()) {
            eye.gazePitchYawDeg.y = fx.held();
            eye.gazePitchYawDeg.x = fy.held();
            // 方向必须跟着角度走：同一只眼不能有两套值（ADR-0042 P0）
            eye.gazeDirLocal = pitch_yaw_deg_to_dir(eye.gazePitchYawDeg.x, eye.gazePitchYawDeg.y);
            return;
        }
        eye.gazePitchYawDeg.y = fx.filter(eye.gazePitchYawDeg.y);
        eye.gazePitchYawDeg.x = fy.filter(eye.gazePitchYawDeg.x);
        eye.gazeDirLocal      = pitch_yaw_deg_to_dir(eye.gazePitchYawDeg.x, eye.gazePitchYawDeg.y);
    };

    filter_eye(gaze_left_x_, gaze_left_y_, l);
    filter_eye(gaze_right_x_, gaze_right_y_, r);

    if (l.valid && l.opennessValid) {
        l.openness = openness_left_.filter(l.openness);
    }
    if (r.valid && r.opennessValid) {
        r.openness = openness_right_.filter(r.openness);
    }

    if (l.valid && l.pupilValid) {
        l.pupilDiameterMm = pupil_left_.filter(l.pupilDiameterMm);
    }
    if (r.valid && r.pupilValid) {
        r.pupilDiameterMm = pupil_right_.filter(r.pupilDiameterMm);
    }
}

} // namespace fgb
