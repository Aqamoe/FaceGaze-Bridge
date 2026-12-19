// 圆盘标定的会话状态机（ADR-0042 §5）。
//
// 谁驱动它：控制面（`ipc->pump`）每帧调一次 `tick`，把最新注视传进来。
// 为什么不起线程：`tick` 要读引擎注视、要动 overlay、还要在结束时热加载档案，
// 三件事都在控制面线程上，起线程只会多出一份需要加锁的共享状态。
//
// 关键约定：**开始前先把当前档案清空**。否则采到的是"已校准后"的值，
// 再拟合一次就是二次校准，残差看着很小但实际是错的。
#pragma once

#include "core/model/gaze.hpp"
#include "core/model/gaze_profile.hpp"
#include "core/model/gaze_projection.hpp"
#include "gaze_calib/collector.hpp"
#include "gaze_calib/plan.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace fgb::overlay {
class Dots;
}

namespace fgb::gaze_calib {

enum class State : std::uint8_t {
    idle = 0,
    running,
    done,
    failed,
};

const char* state_name(State state) noexcept;

struct Status {
    State state          = State::idle;
    std::size_t target   = 0; // 当前目标（0..12）
    std::size_t done     = 0; // 已完成的目标数
    std::size_t samples  = 0; // 当前目标已采样本
    std::size_t needed   = 0; // 当前目标还差多少（0 = 够了）
    float progress       = 0.0f;
    std::uint32_t profile_version = 0;
    float residual       = -1.0f;
    std::string message; // 一行中文状态，UI 直接显示
};

class Session {
public:
    using ApplyFn = std::function<void(const GazeProfile&)>;
    // 采集时生效的角度粗调。拟合结果建在它之上，所以必须一并记进档案，
    // 否则"标定完又调了增益"这件事在运行时无从发现。
    using TrimFn = std::function<EyeAngleTrim()>;
    // 开始标定那一刻再取一次几何：几何是运行期自动检测/热更新的，
    // 只靠控制面周期镜像会在"刚检测到、还没推到会话"的窗口里误报没有几何。
    using ProjectionFn = std::function<GazeProjection()>;

    void configure(std::string profile_path, std::string hmd_identity);
    void set_projection(const GazeProjection& projection) noexcept { projection_ = projection; }
    void set_projection_source(ProjectionFn fn) { projection_source_ = std::move(fn); }
    // 头显身份会随自动检测更新（换头显/串流会话变化），档案记的是"标定时那只头显"。
    void set_hmd_identity(std::string hmd_identity) { hmd_identity_ = std::move(hmd_identity); }
    void set_overlay(overlay::Dots* dots) noexcept { dots_ = dots; }
    void set_apply(ApplyFn fn) { apply_ = std::move(fn); }
    void set_trim_source(TrimFn fn) { trim_source_ = std::move(fn); }
    // 标定范围：wide（外环 32°，覆盖到边缘）/ narrow（外环 20°，只看中间）。
    // 运行中改不会影响这一轮（点位已经摆过、样本也已采过），下次 start 生效。
    void set_span(Span span) noexcept {
        // 运行中改范围会影响正在执行的标定计划，仅在空闲时更新
        if (status_.state != State::running) {
            span_ = span;
        }
    }
    Span span() const noexcept { return span_; }

    // 开始标定：清空档案、打开 overlay、摆第一个点。失败时 error 说明原因。
    bool start(std::string& error);
    // 中止：恢复开始前的档案、隐藏 overlay。
    void cancel() noexcept;

    // 引擎/控制面每帧调用。now_ns 用引擎时钟。
    void tick(std::uint64_t now_ns, const GazeState& gaze) noexcept;

    Status status() const noexcept { return status_; }
    bool active() const noexcept { return status_.state == State::running; }

private:
    void begin_target(std::uint64_t now_ns) noexcept;
    void advance_target(std::uint64_t now_ns) noexcept;
    void finish(std::uint64_t now_ns) noexcept;
    void fail(std::string message) noexcept;
    void place_dot() noexcept;

    std::string profile_path_;
    std::string hmd_identity_;
    GazeProjection projection_{};
    ProjectionFn projection_source_;
    overlay::Dots* dots_ = nullptr;
    ApplyFn apply_;
    TrimFn trim_source_;

    Collector collector_{};
    GazeProfile previous_{}; // 开始前的档案，用于回滚
    GazeProfile result_{};
    GazeSourceKind branch_ = GazeSourceKind::none;
    EyeAngleTrim trim_at_start_{};   // 开始标定那一刻生效的角度粗调
    bool have_trim_at_start_ = false;

    std::uint64_t target_started_ns_ = 0;
    Status status_{};
    bool branch_decided_ = false;
    Span span_           = Span::wide;
};

} // namespace fgb::gaze_calib
