#include "core/process/gaze_calibrator.hpp"

#include <algorithm>
#include <cmath>

namespace fgb {
namespace {

bool finite_point(const Vec2& point) noexcept {
    return std::isfinite(point.x) && std::isfinite(point.y);
}

// 把一眼的方向投影成视口点；返回 false 表示这一眼看不出屏幕位置。
bool project_eye(Vec3 dir_local, const EyeProjection& eye, Vec2& out) noexcept {
    float x = 0.0f;
    float y = 0.0f;
    if (!project_dir_to_viewport(dir_local, eye, x, y)) {
        return false;
    }
    out = Vec2{x, y};
    return true;
}

} // namespace

void GazeCalibrator::set_profile(const GazeProfile& profile) noexcept {
    // 字符串元数据与数值热快照分离：热路径 apply() 绝不触碰 mutex 或 std::string。
    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        full_profile_ = profile;
    }
    const std::uint64_t epoch = profile_epoch_.fetch_add(1, std::memory_order_relaxed) + 1;
    HotProfile hot{};
    hot.epoch        = epoch;
    hot.version      = profile.version;
    hot.source_kind  = profile.source_kind;
    hot.eyes         = profile.eyes;
    hot.residual_p95 = profile.residual_p95;
    hot.input_bounds = profile.input_bounds;
    hot.have_bounds  = profile.have_bounds;
    hot.trim         = profile.trim;
    hot.have_trim    = profile.have_trim;
    profile_snapshot_.publish(hot);
}

void GazeCalibrator::set_projection(const GazeProjection& projection) noexcept {
    projection_.store(projection, std::memory_order_release);
}

GazeProfile GazeCalibrator::profile() const noexcept {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    return full_profile_;
}

void GazeCalibrator::apply(GazeState& gaze) noexcept {
    // 稳态版本号未变时零拷贝返回；控制线程正在替换时沿用上一帧，避免抖动。
    const std::uint64_t seq = profile_snapshot_.version();
    if (seq != engine_seq_) {
        HotProfile fresh;
        if (profile_snapshot_.read(fresh)) {
            if (fresh.epoch != engine_epoch_) {
                reset_saturation_state();
                engine_epoch_ = fresh.epoch;
            }
            engine_copy_ = fresh;
            engine_seq_  = seq;
        }
    }
    const HotProfile& profile = engine_copy_;
    // 几何可能在这一帧之前被自动检测线程换掉：整块取一次，后面的判断都用同一份，
    // 避免"检查 valid 时是新的、投影却用旧的"这种同一帧两套几何。
    const GazeProjection projection = projection_.load(std::memory_order_acquire);

    // 本帧的点是不是我们投影出来的：每帧重算，早退路径也不能留着上一帧的值。
    gaze.points_projected = false;

    const bool has_points = gaze.left_point_valid || gaze.right_point_valid;
    const bool has_dirs   = gaze.left_valid || gaze.right_valid;

    // 原始点留档：诊断与饱和判定都要看"标定前的值"，映射之后就看不到边界了
    if (has_points && gaze.space == GazeSpace::source) {
        gaze.raw_left_point_2d  = gaze.left_point_2d;
        gaze.raw_right_point_2d = gaze.right_point_2d;
        gaze.raw_point_valid    = true;
    }

    GazeSourceKind branch = GazeSourceKind::none;
    // 角度分支专用：这只眼的方向是真的投影成功过，还是靠镜像补出来的位置。
    // 反投影只对前者有意义——镜像出来的点跟那只眼的真实方向没有关系。
    bool projected[2] = {false, false};

    if (has_points && gaze.space == GazeSpace::viewport) {
        // 模块已声明该眼视口坐标，无需换算；档案只做小幅校正。
        // 这与"方向经几何投影出来的点"是两条不同的输入：同为视口量纲，
        // 但前者拟合的是模块的显示侧偏差，后者拟合的是角度到屏幕的映射。
        branch = GazeSourceKind::viewport;
    } else if (has_dirs) {
        // 有方向时优先用几何投影：它比"来源空间的点"可信得多。
        if (!projection.valid || !projection.eyes[0].valid() || !projection.eyes[1].valid()) {
            gaze.geometry_missing = true;
            return; // 有方向但没几何：不改任何字段，让消费端自己判"没有位置"
        }
        Vec2 left{};
        Vec2 right{};
        const bool left_ok  = gaze.left_valid && project_eye(gaze.left_dir_local, projection.eyes[0], left);
        const bool right_ok = gaze.right_valid && project_eye(gaze.right_dir_local, projection.eyes[1], right);
        if (!left_ok && !right_ok) {
            gaze.geometry_missing = false;
            return; // 两眼都看不到屏幕（视线在眼后），保持原状
        }
        if (!left_ok) {
            left = right;
        }
        if (!right_ok) {
            right = left;
        }
        projected[0]          = left_ok;
        projected[1]          = right_ok;
        gaze.left_point_2d    = left;
        gaze.right_point_2d   = right;
        gaze.left_point_valid = true;
        gaze.right_point_valid = true;
        gaze.point2d_valid    = true;
        gaze.space            = GazeSpace::viewport;
        // 标定会话据此走角度分支：点的量纲已经是视口，但来源是方向。
        gaze.points_projected = true;
        branch                = GazeSourceKind::angles;
    } else if (has_points) {
        // 只有来源空间的点：等档案来映射。
        branch = GazeSourceKind::points;
    } else {
        return;
    }

    gaze.geometry_missing = false;

    // 档案只对"拟合时用的那条分支"有效。分支不匹配时保持现状——硬套会把点推到画面外。
    if (!profile.ready() || profile.source_kind != branch) {
        return;
    }

    bool applied   = false;
    bool mapped[2] = {false, false};
    for (std::size_t i = 0; i < 2; ++i) {
        Vec2& point = i == 0 ? gaze.left_point_2d : gaze.right_point_2d;
        bool& valid = i == 0 ? gaze.left_point_valid : gaze.right_point_valid;
        const GazeEyeMap& map = profile.eye(i);
        if (!valid || !finite_point(point)) {
            continue;
        }
        if (!map.active) {
            continue; // 该眼没映射：原样透传，不做"半只眼校准"
        }
        float x = 0.0f;
        float y = 0.0f;
        map.apply(point.x, point.y, x, y);
        if (!std::isfinite(x) || !std::isfinite(y)) {
            valid = false; // 映射把点算炸了：这一眼判无效，别发出去
            continue;
        }
        point     = Vec2{x, y};
        mapped[i] = true;
        applied = true;
    }

    if (applied) {
        // source-space 分支若只有单眼有映射，未映射眼仍是原始来源坐标，不得冒充视口校准点
        if (branch == GazeSourceKind::points) {
            if (!mapped[0]) {
                gaze.left_point_valid = false;
            }
            if (!mapped[1]) {
                gaze.right_point_valid = false;
            }
        }
        gaze.space           = GazeSpace::calibrated;
        gaze.profile_version = profile.version;
        gaze.residual        = profile.residual_p95;
        gaze.point_viewport  = true;
    }
    // 兼容字段与 gaze.hpp / gaze_normalizer 保持一致：左右眼都有有效点时才为 true
    gaze.point2d_valid = gaze.left_point_valid && gaze.right_point_valid;

    // 饱和判定："贴住见过的极值" 且 "连续多帧原始值不再变化"。
    //
    // 【极值参照谁】用**本会话观测到的原始值包络**（只扩不缩），首帧由档案的
    // input_bounds 播种。不能直接用档案：那是"标定时看到过哪儿"，13 点圆盘只覆盖
    // 屏幕中间一块（窄范围 ±20° 时只有 x 0.42..0.75），拿它当传感器极限，正常看
    // 一眼边缘就会被判饱和、位置被冻结在那个小框里。
    // 包络会随着用户真正看向哪里一起长；只要曾经看过更远，那里就不再算边界。
    //
    // 【为什么还要"值不变"】到极值不等于到极限：稳定的注视同样停在极值上。真饱和的
    // 特征是**值被钉住**——再看远也没有新数据。所以要求连续 kSaturatedHoldFrames 帧
    // 值不变，才认为传感器到极限并冻结（冻结是为了不让两眼按各自边界越走越开）。
    if (profile.have_bounds && gaze.raw_point_valid && branch == GazeSourceKind::points) {
        if (!have_env_) {
            for (std::size_t eye = 0; eye < 2; ++eye) {
                env_lo_[eye] = Vec2{profile.input_bounds[eye][0], profile.input_bounds[eye][2]};
                env_hi_[eye] = Vec2{profile.input_bounds[eye][1], profile.input_bounds[eye][3]};
            }
            have_env_ = true;
        }
        const auto at_edge = [](float value, float lo, float hi) {
            const float span = hi - lo;
            const float eps  = span > 1e-6f ? std::max(0.004f, span * 0.04f) : 0.004f;
            return value <= lo + eps || value >= hi - eps;
        };
        const auto unchanged = [](const Vec2& now, const Vec2& prev) {
            return std::fabs(now.x - prev.x) <= kStuckEpsilon &&
                   std::fabs(now.y - prev.y) <= kStuckEpsilon;
        };

        const bool left_at  = gaze.left_point_valid &&
                              (at_edge(gaze.raw_left_point_2d.x, env_lo_[0].x, env_hi_[0].x) ||
                               at_edge(gaze.raw_left_point_2d.y, env_lo_[0].y, env_hi_[0].y));
        const bool right_at = gaze.right_point_valid &&
                              (at_edge(gaze.raw_right_point_2d.x, env_lo_[1].x, env_hi_[1].x) ||
                               at_edge(gaze.raw_right_point_2d.y, env_lo_[1].y, env_hi_[1].y));
        // 没有上一帧可比时不能判"不变"：第一帧贴边只是"刚开始看边缘"
        const bool left_stuck =
            left_at && have_prev_raw_ && unchanged(gaze.raw_left_point_2d, prev_left_raw_);
        const bool right_stuck =
            right_at && have_prev_raw_ && unchanged(gaze.raw_right_point_2d, prev_right_raw_);

        left_hold_  = left_stuck ? left_hold_ + 1 : 0;
        right_hold_ = right_stuck ? right_hold_ + 1 : 0;
        prev_left_raw_  = gaze.raw_left_point_2d;
        prev_right_raw_ = gaze.raw_right_point_2d;
        have_prev_raw_  = true;

        // 判完再并入当前样本：先并入的话"当前值"永远等于包络边界，等于没有参照
        if (gaze.left_point_valid) {
            env_lo_[0].x = std::min(env_lo_[0].x, gaze.raw_left_point_2d.x);
            env_lo_[0].y = std::min(env_lo_[0].y, gaze.raw_left_point_2d.y);
            env_hi_[0].x = std::max(env_hi_[0].x, gaze.raw_left_point_2d.x);
            env_hi_[0].y = std::max(env_hi_[0].y, gaze.raw_left_point_2d.y);
        }
        if (gaze.right_point_valid) {
            env_lo_[1].x = std::min(env_lo_[1].x, gaze.raw_right_point_2d.x);
            env_lo_[1].y = std::min(env_lo_[1].y, gaze.raw_right_point_2d.y);
            env_hi_[1].x = std::max(env_hi_[1].x, gaze.raw_right_point_2d.x);
            env_hi_[1].y = std::max(env_hi_[1].y, gaze.raw_right_point_2d.y);
        }

        gaze.saturated = left_hold_ >= kSaturatedHoldFrames ||
                         right_hold_ >= kSaturatedHoldFrames;
        if (gaze.saturated && have_last_) {
            gaze.left_point_2d  = last_left_;
            gaze.right_point_2d = last_right_;
        } else if (gaze.left_point_valid && gaze.right_point_valid) {
            last_left_  = gaze.left_point_2d;
            last_right_ = gaze.right_point_2d;
            have_last_  = true;
        }
    } else {
        // 没有范围信息（旧档案）或不是点型分支：不判饱和，也就不会冻结
        gaze.saturated  = false;
        left_hold_      = 0;
        right_hold_     = 0;
        have_prev_raw_  = false;
    }

    // 角度分支：点已经落到视口里（可能还过了仿射），方向却还停在映射前。
    // 用几何把点反投影回方向，dir / pitch / yaw 与点才描述同一件事——否则读方向的
    // 消费端（SHM/UDP 方向字段、VRSS 的角度路径）拿到未校准值，而读点的拿到校准值，
    // 正是 ADR-0042 P0 为眼睛路径修过的那类"同一只眼两套值"。
    // 点型分支不做：来源没有角度模型，反投影等于拿几何凭空编一个方向。
    if (applied && branch == GazeSourceKind::angles) {
        bool refined[2]     = {false, false};
        Vec3 refined_dir[2] = {gaze.left_dir_local, gaze.right_dir_local};
        for (std::size_t i = 0; i < 2; ++i) {
            // 只反投影"真投影过、且这眼确实被档案改过"的点；镜像补出来的位置不算
            if (!mapped[i] || !projected[i]) {
                continue;
            }
            const bool point_ok = i == 0 ? gaze.left_point_valid : gaze.right_point_valid;
            const Vec2 point    = i == 0 ? gaze.left_point_2d : gaze.right_point_2d;
            Vec3 dir{};
            if (!point_ok || !unproject_viewport(point, projection.eyes[i], dir)) {
                continue;
            }
            refined_dir[i] = dir;
            refined[i]     = true;
        }
        if (refined[0] || refined[1]) {
            if (refined[0]) {
                gaze.left_dir_local = refined_dir[0];
                const Vec2 py       = dir_to_pitch_yaw_deg(refined_dir[0]);
                gaze.left_pitch_deg = py.x;
                gaze.left_yaw_deg   = py.y;
            }
            if (refined[1]) {
                gaze.right_dir_local = refined_dir[1];
                const Vec2 py        = dir_to_pitch_yaw_deg(refined_dir[1]);
                gaze.right_pitch_deg = py.x;
                gaze.right_yaw_deg   = py.y;
            }
            // 合并方向/角度跟着重算：否则逐眼行已经变了、合并行还停在旧方向
            Vec3 sum{0.0f, 0.0f, 0.0f};
            int count = 0;
            if (gaze.left_valid) {
                sum = sum + gaze.left_dir_local;
                ++count;
            }
            if (gaze.right_valid) {
                sum = sum + gaze.right_dir_local;
                ++count;
            }
            if (count > 0) {
                const Vec3 combined = normalize(sum);
                if (std::isfinite(combined.x) && std::isfinite(combined.y) &&
                    std::isfinite(combined.z)) {
                    gaze.dir_local  = combined;
                    const Vec2 py   = dir_to_pitch_yaw_deg(combined);
                    gaze.pitch_deg  = py.x;
                    gaze.yaw_deg    = py.y;
                }
            }
            // 该有方向的眼全换过口径才敢说是"随点校准"；只换了半只眼就老实报源方向
            const bool all = (!gaze.left_valid || refined[0]) &&
                             (!gaze.right_valid || refined[1]);
            gaze.dir_space = all ? GazeDirSpace::calibrated : GazeDirSpace::source;
        }
    }
}

} // namespace fgb
