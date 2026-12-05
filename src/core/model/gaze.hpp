// 合并后的注视状态。头像驱动用不到它，但注视点服务、串流和 UI 都用同一份。
//
// 为什么从 sinks/sink.hpp 挪到这里：GazeEstimator 在 core/process，不能反过来
// 依赖 sinks 层；数据模型放 core/model 才是正确方向。
#pragma once

#include "core/model/frame.hpp"
#include "core/model/math.hpp"

#include <cstdint>

namespace fgb {

// 逐眼 2D 点属于哪个空间。三态而不是布尔：要能区分"模块声明的"和"FGB 自己拟合出来的"，
// 出问题时才回答得了"是模块给错了，还是标定拟合错了"（ADR-0042 §3）。
enum class GazeSpace : std::uint8_t {
    source     = 0, // 来源自己的坐标，不能当屏幕位置用
    viewport   = 1, // 已在该眼视口坐标系：模块声明，或方向经 HMD 几何投影
    calibrated = 2, // 经 GazeProfile 拟合（附 profile_version 与 residual）
};

inline const char* gaze_space_name(GazeSpace space) noexcept {
    switch (space) {
    case GazeSpace::source: return "source";
    case GazeSpace::viewport: return "viewport";
    case GazeSpace::calibrated: return "calibrated";
    }
    return "source";
}

// 方向/角度处在哪个口径。点和方向可以不同源：点型来源没有角度模型，
// 方向型来源在标定后则由校准后的点反投影派生（见 GazeCalibrator）。
enum class GazeDirSpace : std::uint8_t {
    none       = 0, // 没有方向
    source     = 1, // 来源给的方向/眼睛反算，未经注视标定
    calibrated = 2, // 由校准后的视口点反投影得到，与点同一口径
};

inline const char* gaze_dir_space_name(GazeDirSpace space) noexcept {
    switch (space) {
    case GazeDirSpace::none: return "none";
    case GazeDirSpace::source: return "source";
    case GazeDirSpace::calibrated: return "calibrated";
    }
    return "none";
}

struct GazeState {
    bool valid = false;
    Vec3 dir_local{0.0f, 0.0f, -1.0f}; // 合并/渲染方向，HMD 局部单位向量
    float pitch_deg = 0.0f;            // 正 = 向上
    float yaw_deg   = 0.0f;            // 正 = 向右
    float vergence_m = 0.0f;
    float confidence = 0.0f;

    // 逐眼方向：gaze 通道直接给出；回退到 eyes 时由眼追反算。
    bool left_valid = false;
    bool right_valid = false;
    Vec3 left_dir_local{0.0f, 0.0f, -1.0f};
    Vec3 right_dir_local{0.0f, 0.0f, -1.0f};

    // 逐眼角度，与方向同一套约定（pitch 正 = 上，yaw 正 = 右）。
    // 放在引擎里算而不是让每个消费端自己反算：UI/脚本各写一遍公式必然出现符号分歧。
    // 无效的那只眼保持 0；消费端必须先看 left_valid / right_valid。
    float left_pitch_deg  = 0.0f;
    float left_yaw_deg    = 0.0f;
    float right_pitch_deg = 0.0f;
    float right_yaw_deg   = 0.0f;

    // 可选 2D 屏幕点（约定由来源决定，当前只做透传；见 ADR-0030 开放问题）
    // 逐眼有效性单独给：只做 2D 眼追的模块（PICO Connect 私有通道）没有方向，
    // left/right_valid 为假但点有效，UI 和消费端必须能分清这两件事。
    bool point2d_valid     = false; // 兼容：左右眼都有点
    bool left_point_valid  = false;
    bool right_point_valid = false;
    // 点是否在规范空间（该眼显示视口归一化，ADR-0033）；false = 来源原始坐标
    // 【派生字段】由 space 得出，只留作旧消费端的兼容判断，新代码请读 space。
    bool point_viewport    = false;
    // 规范管线产出（ADR-0042）：这条数据处在哪个空间、用哪版档案、残差多少。
    GazeSpace space        = GazeSpace::source;
    // 方向口径与点口径分开报：点已校准而方向没校准时，界面要能说出这件事，
    // 而不是让两个字段看起来同源。
    GazeDirSpace dir_space = GazeDirSpace::none;
    // 本帧的点是"方向经几何投影"出来的（GazeCalibrator 角度分支）。
    // 标定会话靠它区分三种输入：来源空间点、模块声明的视口点、我们投影出来的点。
    // 后两者都已落到视口，但档案分支必须分开记——把模块的视口点按角度分支拟合，
    // 装配时会被判成分支不匹配，标定结果静默失效。
    bool points_projected  = false;
    // 标定前的原始点（只做诊断/饱和判定用；消费端不要拿它当屏幕位置）
    Vec2 raw_left_point_2d{0.0f, 0.0f};
    Vec2 raw_right_point_2d{0.0f, 0.0f};
    bool raw_point_valid   = false;
    // 原始值贴到输入范围边界：传感器已经到极限，再往外看也不会有新数据
    bool saturated         = false;
    // 闭眼期间这一帧的位置是"闭眼前"的保持值（GazeStabilizer）。
    // 给诊断用：点不动时用户能分清"卡住了"和"在眨眼"。
    bool blink_hold        = false;
    std::uint32_t profile_version = 0;  // 0 = 未用档案（模块声明或几何投影）
    float residual         = -1.0f;     // 拟合残差（视口宽比例）；< 0 = 未知
    bool geometry_missing  = false;     // 有方向但没有头显几何，投影不出来
    Vec2 left_point_2d{0.0f, 0.0f};
    Vec2 right_point_2d{0.0f, 0.0f};

    std::uint64_t capture_ts_ns = 0; // 数据捕获时刻；0 = 未知
    SourceId source            = kInvalidSource;
    std::uint32_t source_mask  = 0; // 本帧各通道贡献源的位掩码
    SourceId left_source       = kInvalidSource;
    SourceId right_source      = kInvalidSource;
    std::uint64_t left_capture_ts_ns  = 0;
    std::uint64_t right_capture_ts_ns = 0;

    // 由 GazeEstimator 维护
    bool fixation          = false;
    std::uint64_t ts_ns    = 0; // 这次更新的时刻
    float saccade_vel_deg_s = 0.0f;
    float fixation_ms       = 0.0f;
};

// 头像眼动（v1/v2 look 参数、原生 blob、/tracking/eye/*）用哪套逐眼角度。
//
// 【为什么要有这条函数】
// ADR-0042 P1.6：面捕 look 参数必须和 VRSS 同源，否则圆盘标定跑完之后是
// "VRSS 跟着走、眼球不动"——两条出口各自一套角度，用户没法判断哪边错了。
//
// 【只认独立注视通道，不认眼睛反算出来的注视】
// 2026-12-05 实测：只有眼睛通道的模块（面捕角度）经 `assemble_gaze` 反算出
// `GazeState`，再拿回来喂头像眼动，眨眼时眼球会跳一下——反算 + 标定 + 稳定化
// 这条链上每一段都假设"注视数据够干净"，而眼睛反算的注视并不满足。
// 所以判据是 `frame.has_channel(channel::kGaze)`：**只有模块真的声明了 GAZE、
// 给了注视方向，才走 GazeState**；只有 EYES 的源直接读眼睛通道，中间不绕。
// 这也顺带消灭了一种隐形不一致：眼睛反算时 `GazeState` 的角度本来就是眼睛通道
// 那几个数（`assemble_gaze` 的回退分支），绕过去除了被标定和稳定化二次加工之外
// 没有任何收益。
//
// 【为什么不等 dir_space == calibrated】
// 原生注视通道本身就是权威角度，没有标定档案时它照样比眼睛反算靠谱（那是模块
// 自己的方向估计）；要求"必须先标定"会让新装用户看不到任何变化。
//
// 【为什么跳过 blink_hold】
// 眨眼保持是注视点的策略（见 GazeStabilizer 头注释）：保持期把角度冻在闭眼前的值上，
// 而且冻结值绕过了 OneEuro。头像眼动照抄这份冻结值，就从"眨眼时眼睛不被顶上去"
// 变成"眨眼时眼球被钉住"——那是另一件事，也是 GazeStabilizer 明确不碰眼动参数的原因。
// 保持期回退到眼睛通道，等于这段策略对头像输出仍然不起作用。
//
// 角度单位是度，约定与 dir_to_pitch_yaw_deg 一致：pitch 正 = 向上、yaw 正 = 向右。
inline bool eye_look_uses_gaze(const FaceFrame& frame, const GazeState* gaze,
                               bool right_eye) noexcept {
    if (gaze == nullptr || gaze->blink_hold) {
        return false;
    }
    // 没有独立注视通道 = 这个 GazeState 是眼睛反算出来的，不能拿来回头驱动眼睛
    if (!frame.has_channel(channel::kGaze)) {
        return false;
    }
    return right_eye ? gaze->right_valid : gaze->left_valid;
}

inline Vec2 eye_look_angles_deg(const FaceFrame& frame, const GazeState* gaze,
                                bool right_eye) noexcept {
    if (eye_look_uses_gaze(frame, gaze, right_eye)) {
        return right_eye ? Vec2{gaze->right_pitch_deg, gaze->right_yaw_deg}
                         : Vec2{gaze->left_pitch_deg, gaze->left_yaw_deg};
    }
    return right_eye ? frame.eyes.right.gazePitchYawDeg : frame.eyes.left.gazePitchYawDeg;
}

} // namespace fgb
