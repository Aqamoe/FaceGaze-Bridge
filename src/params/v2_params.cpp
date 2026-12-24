#include "params/v2_params.hpp"

#include "core/model/math.hpp"

#include <algorithm>
#include <cmath>

namespace fgb::params {
namespace {

// S(X) 取基础形状值，用来让下面的表尽量接近 VRCFT 源码的可读性
#define S(sh) (c.frame.shapes[index_of(Shape::sh)])

constexpr float eye_norm(float deg, float scale) noexcept {
    const float s = scale > 1e-3f ? scale : 30.0f;
    return clamp_sym(deg / s);
}

// VRCFT 的 Gaze.x → X 参数，Gaze.y → Y 参数。
// 角度统一从 EvalContext::eye_look_deg 取（ADR-0042 P1.6）：注视标定生效时读
// GazeState 的规范角度，与 VRSS 同源；没有标定时退回眼睛通道的原始值。
float eye_x(const EvalContext& c, bool right_eye) noexcept {
    return eye_norm(c.eye_look_deg(right_eye).y, c.eye_full_scale_deg);
}
float eye_y(const EvalContext& c, bool right_eye) noexcept {
    return eye_norm(c.eye_look_deg(right_eye).x, c.eye_full_scale_deg);
}

// UnifiedSimpleExpressions —— 8 个简化形状
float brow_up_right(const EvalContext& c) noexcept {
    return S(BrowOuterUpRight) * 0.60f + S(BrowInnerUpRight) * 0.40f;
}
float brow_up_left(const EvalContext& c) noexcept {
    return S(BrowOuterUpLeft) * 0.60f + S(BrowInnerUpLeft) * 0.40f;
}
float brow_down_right(const EvalContext& c) noexcept {
    return S(BrowLowererRight) * 0.75f + S(BrowPinchRight) * 0.25f;
}
float brow_down_left(const EvalContext& c) noexcept {
    return S(BrowLowererLeft) * 0.75f + S(BrowPinchLeft) * 0.25f;
}
float mouth_smile_right(const EvalContext& c) noexcept {
    return S(MouthCornerPullRight) * 0.8f + S(MouthCornerSlantRight) * 0.2f;
}
float mouth_smile_left(const EvalContext& c) noexcept {
    return S(MouthCornerPullLeft) * 0.8f + S(MouthCornerSlantLeft) * 0.2f;
}
// 注意是取最大值而非求和：frown 与 stretch 是同一表情的两种表现，叠加会翻倍
float mouth_sad_right(const EvalContext& c) noexcept {
    return std::max(S(MouthFrownRight), S(MouthStretchRight));
}
float mouth_sad_left(const EvalContext& c) noexcept {
    return std::max(S(MouthFrownLeft), S(MouthStretchLeft));
}

#define P_EYE(param_name, expr) \
    {param_name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::Eye}
#define P_BROW(param_name, expr) \
    {param_name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::Brow}
#define P_LOWER(param_name, expr) \
    {param_name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::LowerFace}

constexpr ParamEntry kComposite[] = {
    // ---- UnifiedSimpleExpressions：8 个简化形状 ----
    // VRCFT 把它们当独立参数输出（v2/<名字>），avatar 里绑得最多的就是这几个。
    // 它们同时也是下面若干合成参数的输入，所以必须单独发一份。
    P_BROW("BrowUpLeft", brow_up_left(c)),
    P_BROW("BrowUpRight", brow_up_right(c)),
    P_BROW("BrowDownLeft", brow_down_left(c)),
    P_BROW("BrowDownRight", brow_down_right(c)),
    P_LOWER("MouthSmileLeft", mouth_smile_left(c)),
    P_LOWER("MouthSmileRight", mouth_smile_right(c)),
    P_LOWER("MouthSadLeft", mouth_sad_left(c)),
    P_LOWER("MouthSadRight", mouth_sad_right(c)),

    // ---- 眼追（Vector2 参数被 VRCFT 展开成 X / Y 两个 float）----
    P_EYE("EyeX", (eye_x(c, false) + eye_x(c, true)) * 0.5f),
    P_EYE("EyeY", (eye_y(c, false) + eye_y(c, true)) * 0.5f),
    P_EYE("EyeLeftX", eye_x(c, false)),
    P_EYE("EyeLeftY", eye_y(c, false)),
    P_EYE("EyeRightX", eye_x(c, true)),
    P_EYE("EyeRightY", eye_y(c, true)),

    // ---- 瞳孔（PupilDilation 是归一化值；毫米值走下方 PupilDiameter*）----
    P_EYE("PupilDilation", (c.frame.eyes.left.pupilDilation + c.frame.eyes.right.pupilDilation) * 0.5f),
    P_EYE("PupilDiameterLeft", c.frame.eyes.left.pupilDiameterMm * 0.1f),
    P_EYE("PupilDiameterRight", c.frame.eyes.right.pupilDiameterMm * 0.1f),
    P_EYE("PupilDiameter",
      (c.frame.eyes.left.pupilDiameterMm + c.frame.eyes.right.pupilDiameterMm) * 0.05f),

    // ---- 睁眼 / 闭眼 / 眼睑 ----
    P_EYE("EyeOpenLeft", c.frame.eyes.left.openness),
    P_EYE("EyeOpenRight", c.frame.eyes.right.openness),
    P_EYE("EyeOpen", (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.5f),
    P_EYE("EyeClosedLeft", 1.0f - c.frame.eyes.left.openness),
    P_EYE("EyeClosedRight", 1.0f - c.frame.eyes.right.openness),
    P_EYE("EyeClosed", 1.0f - (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.5f),
    // EyeLid 混入 EyeWide：睁到极限时眼睑要跟着抬，否则放大表情会被"眼皮不够高"卡住
    P_EYE("EyeLidLeft", c.frame.eyes.left.openness * 0.75f + S(EyeWideLeft) * 0.25f),
    P_EYE("EyeLidRight", c.frame.eyes.right.openness * 0.75f + S(EyeWideRight) * 0.25f),
    P_EYE("EyeLid", (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.5f * 0.75f +
                     (S(EyeWideRight) + S(EyeWideLeft)) * 0.5f * 0.25f),

    // ---- 眼型 ----
    P_EYE("EyeWide", std::max(S(EyeWideLeft), S(EyeWideRight))),
    P_EYE("EyeSquint", std::max(S(EyeSquintLeft), S(EyeSquintRight))),
    P_EYE("EyesSquint", std::max(S(EyeSquintLeft), S(EyeSquintRight))),

    // ---- 眉毛 ----
    P_BROW("BrowUp", (brow_up_right(c) + brow_up_left(c)) * 0.5f),
    P_BROW("BrowDown", (brow_down_right(c) + brow_down_left(c)) * 0.5f),
    P_BROW("BrowInnerUp", (S(BrowInnerUpLeft) + S(BrowInnerUpRight)) * 0.5f),
    P_BROW("BrowOuterUp", (S(BrowOuterUpLeft) + S(BrowOuterUpRight)) * 0.5f),
    // -1 = 生气，+1 = 担忧
    P_BROW("BrowExpressionRight",
      std::min(1.0f, S(BrowInnerUpRight) * 0.5f + S(BrowOuterUpRight) * 0.5f) - brow_down_right(c)),
    P_BROW("BrowExpressionLeft",
      std::min(1.0f, S(BrowInnerUpLeft) * 0.5f + S(BrowOuterUpLeft) * 0.5f) - brow_down_left(c)),
    P_BROW("BrowExpression",
      (std::min(1.0f, (S(BrowInnerUpRight) + S(BrowOuterUpRight)) * 0.5f) - brow_down_right(c) +
       std::min(1.0f, (S(BrowInnerUpLeft) + S(BrowOuterUpLeft)) * 0.5f) - brow_down_left(c)) *
          0.5f),

    // ---- 下颌 ----
    P_LOWER("JawX", S(JawRight) - S(JawLeft)),
    P_LOWER("JawZ", S(JawForward) - S(JawBackward)),

    // ---- 脸颊 ----
    P_LOWER("CheekSquint", (S(CheekSquintLeft) + S(CheekSquintRight)) * 0.5f),
    P_LOWER("CheekPuffSuckLeft", S(CheekPuffLeft) - S(CheekSuckLeft)),
    P_LOWER("CheekPuffSuckRight", S(CheekPuffRight) - S(CheekSuckRight)),
    P_LOWER("CheekPuffSuck",
      (S(CheekPuffRight) + S(CheekPuffLeft)) * 0.5f - (S(CheekSuckRight) + S(CheekSuckLeft)) * 0.5f),
    P_LOWER("CheekSuck", (S(CheekSuckLeft) + S(CheekSuckRight)) * 0.5f),

    // ---- 嘴部横移 ----
    P_LOWER("MouthUpperX", S(MouthUpperRight) - S(MouthUpperLeft)),
    P_LOWER("MouthLowerX", S(MouthLowerRight) - S(MouthLowerLeft)),
    P_LOWER("MouthX", (S(MouthUpperRight) + S(MouthLowerRight)) * 0.5f -
                    (S(MouthUpperLeft) + S(MouthLowerLeft)) * 0.5f),

    // ---- 唇形 ----
    P_LOWER("LipSuckUpper", (S(LipSuckUpperRight) + S(LipSuckUpperLeft)) * 0.5f),
    P_LOWER("LipSuckLower", (S(LipSuckLowerRight) + S(LipSuckLowerLeft)) * 0.5f),
    P_LOWER("LipSuck", (S(LipSuckUpperRight) + S(LipSuckUpperLeft) + S(LipSuckLowerRight) +
                  S(LipSuckLowerLeft)) *
                     0.25f),
    P_LOWER("LipFunnelUpper", (S(LipFunnelUpperRight) + S(LipFunnelUpperLeft)) * 0.5f),
    P_LOWER("LipFunnelLower", (S(LipFunnelLowerRight) + S(LipFunnelLowerLeft)) * 0.5f),
    P_LOWER("LipFunnel", (S(LipFunnelUpperRight) + S(LipFunnelUpperLeft) + S(LipFunnelLowerRight) +
                    S(LipFunnelLowerLeft)) *
                       0.25f),
    P_LOWER("LipPuckerUpper", (S(LipPuckerUpperRight) + S(LipPuckerUpperLeft)) * 0.5f),
    P_LOWER("LipPuckerLower", (S(LipPuckerLowerRight) + S(LipPuckerLowerLeft)) * 0.5f),
    P_LOWER("LipPuckerRight", (S(LipPuckerUpperRight) + S(LipPuckerLowerRight)) * 0.5f),
    P_LOWER("LipPuckerLeft", (S(LipPuckerUpperLeft) + S(LipPuckerLowerLeft)) * 0.5f),
    P_LOWER("LipPucker", (S(LipPuckerUpperRight) + S(LipPuckerUpperLeft) + S(LipPuckerLowerRight) +
                    S(LipPuckerLowerLeft)) *
                       0.25f),

    // 紧凑参数：suck 与 funnel 互斥，差值比单值更能表达"吸"的程度
    P_LOWER("LipSuckFunnelUpper", (S(LipSuckUpperRight) + S(LipSuckUpperLeft)) * 0.5f -
                                (S(LipFunnelUpperRight) + S(LipFunnelUpperLeft)) * 0.5f),
    P_LOWER("LipSuckFunnelLower", (S(LipSuckLowerRight) + S(LipSuckLowerLeft)) * 0.5f -
                                (S(LipFunnelLowerRight) + S(LipFunnelLowerLeft)) * 0.5f),
    P_LOWER("LipSuckFunnelLowerLeft", S(LipSuckLowerLeft) - S(LipFunnelLowerLeft)),
    P_LOWER("LipSuckFunnelLowerRight", S(LipSuckLowerRight) - S(LipFunnelLowerRight)),
    P_LOWER("LipSuckFunnelUpperLeft", S(LipSuckUpperLeft) - S(LipFunnelUpperLeft)),
    P_LOWER("LipSuckFunnelUpperRight", S(LipSuckUpperRight) - S(LipFunnelUpperRight)),

    // ---- 嘴部开合 ----
    P_LOWER("MouthUpperUp", S(MouthUpperUpRight) * 0.5f + S(MouthUpperUpLeft) * 0.5f),
    P_LOWER("MouthLowerDown", S(MouthLowerDownRight) * 0.5f + S(MouthLowerDownLeft) * 0.5f),
    P_LOWER("MouthOpen", S(MouthUpperUpRight) * 0.25f + S(MouthUpperUpLeft) * 0.25f +
                       S(MouthLowerDownRight) * 0.25f + S(MouthLowerDownLeft) * 0.25f),
    P_LOWER("MouthStretch", (S(MouthStretchRight) + S(MouthStretchLeft)) * 0.5f),
    P_LOWER("MouthTightener", (S(MouthTightenerRight) + S(MouthTightenerLeft)) * 0.5f),
    P_LOWER("MouthPress", (S(MouthPressRight) + S(MouthPressLeft)) * 0.5f),
    P_LOWER("MouthDimple", (S(MouthDimpleRight) + S(MouthDimpleLeft)) * 0.5f),
    P_LOWER("NoseSneer", (S(NoseSneerRight) + S(NoseSneerLeft)) * 0.5f),

    P_LOWER("MouthTightenerStretch", (S(MouthTightenerRight) + S(MouthTightenerLeft)) * 0.5f -
                                   (S(MouthStretchRight) + S(MouthStretchLeft)) * 0.5f),
    P_LOWER("MouthTightenerStretchLeft", S(MouthTightenerLeft) - S(MouthStretchLeft)),
    P_LOWER("MouthTightenerStretchRight", S(MouthTightenerRight) - S(MouthStretchRight)),

    // ---- 嘴角方向 ----
    P_LOWER("MouthCornerYLeft", S(MouthCornerSlantLeft) - S(MouthFrownLeft)),
    P_LOWER("MouthCornerYRight", S(MouthCornerSlantRight) - S(MouthFrownRight)),
    P_LOWER("MouthCornerY", (S(MouthCornerSlantLeft) - S(MouthFrownLeft) + S(MouthCornerSlantRight) -
                       S(MouthFrownRight)) *
                          0.5f),

    P_LOWER("SmileFrownRight", mouth_smile_right(c) - S(MouthFrownRight)),
    P_LOWER("SmileFrownLeft", mouth_smile_left(c) - S(MouthFrownLeft)),
    P_LOWER("SmileFrown", mouth_smile_right(c) * 0.5f + mouth_smile_left(c) * 0.5f - S(MouthFrownRight) * 0.5f -
                        S(MouthFrownLeft) * 0.5f),

    P_LOWER("SmileSadRight", mouth_smile_right(c) - mouth_sad_right(c)),
    P_LOWER("SmileSadLeft", mouth_smile_left(c) - mouth_sad_left(c)),
    P_LOWER("SmileSad", (mouth_smile_left(c) + mouth_smile_right(c)) * 0.5f -
                      (mouth_sad_left(c) + mouth_sad_right(c)) * 0.5f),

    // ---- 舌头 ----
    P_LOWER("TongueX", S(TongueRight) - S(TongueLeft)),
    P_LOWER("TongueY", S(TongueUp) - S(TongueDown)),
    P_LOWER("TongueArchY", S(TongueCurlUp) - S(TongueBendDown)),
    P_LOWER("TongueShape", S(TongueFlat) - S(TongueSquish)),
};

#undef P_LOWER
#undef P_BROW
#undef P_EYE
#undef S

} // namespace

std::span<const ParamEntry> composite_params() noexcept {
    return {kComposite, sizeof(kComposite) / sizeof(kComposite[0])};
}

float simple_mouth_smile_left(const EvalContext& c) noexcept { return mouth_smile_left(c); }

float simple_mouth_smile_right(const EvalContext& c) noexcept { return mouth_smile_right(c); }

} // namespace fgb::params
