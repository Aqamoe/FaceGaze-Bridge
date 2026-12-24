#include "params/v1_params.hpp"

#include "core/model/math.hpp"
#include "params/v2_params.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace fgb::params {
namespace {

#define S(sh) (c.frame.shapes[index_of(Shape::sh)])

constexpr float kAvg(float a, float b) noexcept { return (a + b) * 0.5f; }

// ---------------------------------------------------------------------------
// SRanipal 唇形（等价于 VRCFT UnifiedSRanMapper.ShapeMap）
// ---------------------------------------------------------------------------

// VRCFT 的 Squeeze：越睁眼越不参与，用来把"眯眼"和"闭眼"区分开
float squeeze(const EyeState& e, float squint) noexcept {
    const float o = std::clamp(e.openness, 0.0f, 1.0f);
    return (1.0f - std::pow(o, 0.15f)) * squint;
}

float sranipal_sad(const EvalContext& c, float stretchSide, float smileSide) noexcept {
    // 原文：max(0, (avg(frownL, frownR) > stretch ? avg : stretch) - smile)
    const float frown = kAvg(S(MouthFrownRight), S(MouthFrownLeft));
    const float base  = frown > stretchSide ? frown : stretchSide;
    return std::max(0.0f, base - smileSide);
}

using SRanipalFn = float (*)(const EvalContext&) noexcept;

float sr_jaw_open(const EvalContext& c) noexcept {
    return std::clamp(S(JawOpen) - S(MouthClosed), 0.0f, 1.0f);
}
float sr_upper_overturn(const EvalContext& c) noexcept {
    return kAvg(S(LipFunnelUpperLeft), S(LipFunnelUpperRight));
}
float sr_lower_overturn(const EvalContext& c) noexcept {
    return kAvg(S(LipFunnelLowerLeft), S(LipFunnelLowerRight));
}
float sr_pout(const EvalContext& c) noexcept {
    return (S(LipPuckerUpperLeft) + S(LipPuckerUpperRight) + S(LipPuckerLowerLeft) +
            S(LipPuckerLowerRight)) *
           0.25f;
}
float sr_smile_right(const EvalContext& c) noexcept {
    return std::max(simple_mouth_smile_right(c), S(MouthDimpleRight));
}
float sr_smile_left(const EvalContext& c) noexcept {
    return std::max(simple_mouth_smile_left(c), S(MouthDimpleLeft));
}
float sr_sad_right(const EvalContext& c) noexcept {
    return sranipal_sad(c, S(MouthStretchRight), sr_smile_right(c));
}
float sr_sad_left(const EvalContext& c) noexcept {
    return sranipal_sad(c, S(MouthStretchLeft), sr_smile_left(c));
}
float sr_cheek_suck(const EvalContext& c) noexcept {
    return kAvg(S(CheekSuckLeft), S(CheekSuckRight));
}
float sr_upper_up_right(const EvalContext& c) noexcept {
    return std::max(0.0f, S(MouthUpperUpRight) +
                               (1.0f - S(LipPuckerUpperRight)) * S(LipFunnelUpperRight));
}
float sr_upper_up_left(const EvalContext& c) noexcept {
    return std::max(0.0f, S(MouthUpperUpLeft) +
                               (1.0f - S(LipPuckerUpperLeft)) * S(LipFunnelUpperLeft));
}
float sr_lower_down_right(const EvalContext& c) noexcept {
    return std::max(0.0f, S(MouthLowerDownRight) +
                               (1.0f - S(LipPuckerLowerRight)) * S(LipFunnelLowerRight));
}
float sr_lower_down_left(const EvalContext& c) noexcept {
    return std::max(0.0f, S(MouthLowerDownLeft) +
                               (1.0f - S(LipPuckerLowerLeft)) * S(LipFunnelLowerLeft));
}
float sr_upper_inside(const EvalContext& c) noexcept {
    return std::max(0.0f, kAvg(S(LipSuckUpperLeft), S(LipSuckUpperRight)));
}
float sr_lower_inside(const EvalContext& c) noexcept {
    return std::max(0.0f, kAvg(S(LipSuckLowerLeft), S(LipSuckLowerRight)));
}
float sr_tongue_step1(const EvalContext& c) noexcept { return std::min(1.0f, S(TongueOut) * 2.0f); }
float sr_tongue_step2(const EvalContext& c) noexcept {
    return std::min(1.0f, std::max(0.0f, S(TongueOut) * 2.0f - 1.0f));
}
float sr_zero(const EvalContext&) noexcept { return 0.0f; }

#define SR(sh) [](const EvalContext& c) noexcept -> float { return S(sh); }

constexpr SRanipalFn kSRanipal[] = {
    // 索引与 SRanipalShape 一一对应，顺序错 = 表情错位
    SR(JawRight),          // 0  JawRight
    SR(JawLeft),           // 1  JawLeft
    SR(JawForward),        // 2  JawForward
    sr_jaw_open,           // 3  JawOpen
    SR(MouthClosed),       // 4  MouthApeShape
    SR(MouthUpperRight),   // 5
    SR(MouthUpperLeft),    // 6
    SR(MouthLowerRight),   // 7
    SR(MouthLowerLeft),    // 8
    sr_upper_overturn,     // 9  MouthUpperOverturn
    sr_lower_overturn,     // 10 MouthLowerOverturn
    sr_pout,               // 11 MouthPout
    sr_smile_right,        // 12
    sr_smile_left,         // 13
    sr_sad_right,          // 14
    sr_sad_left,           // 15
    SR(CheekPuffRight),    // 16
    SR(CheekPuffLeft),     // 17
    sr_cheek_suck,         // 18 CheekSuck
    sr_upper_up_right,     // 19
    sr_upper_up_left,      // 20
    sr_lower_down_right,   // 21
    sr_lower_down_left,    // 22
    sr_upper_inside,       // 23 MouthUpperInside
    sr_lower_inside,       // 24 MouthLowerInside
    SR(MouthRaiserLower),  // 25 MouthLowerOverlay
    sr_tongue_step1,       // 26 TongueLongStep1
    SR(TongueLeft),        // 27
    SR(TongueRight),       // 28
    SR(TongueUp),          // 29
    SR(TongueDown),        // 30
    SR(TongueRoll),        // 31
    sr_tongue_step2,       // 32 TongueLongStep2
    sr_zero,               // 33 TongueUpRightMorph
    sr_zero,               // 34 TongueUpLeftMorph
    sr_zero,               // 35 TongueDownRightMorph
    sr_zero,               // 36 TongueDownLeftMorph
};

static_assert(sizeof(kSRanipal) / sizeof(kSRanipal[0]) == kSRanipalCount,
              "SRanipal 映射表条数与枚举不一致");

constexpr std::string_view kSRanipalNames[kSRanipalCount] = {
    "JawRight",           "JawLeft",           "JawForward",      "JawOpen",
    "MouthApeShape",      "MouthUpperRight",   "MouthUpperLeft",  "MouthLowerRight",
    "MouthLowerLeft",     "MouthUpperOverturn", "MouthLowerOverturn", "MouthPout",
    "MouthSmileRight",    "MouthSmileLeft",    "MouthSadRight",   "MouthSadLeft",
    "CheekPuffRight",     "CheekPuffLeft",     "CheekSuck",       "MouthUpperUpRight",
    "MouthUpperUpLeft",   "MouthLowerDownRight", "MouthLowerDownLeft", "MouthUpperInside",
    "MouthLowerInside",   "MouthLowerOverlay", "TongueLongStep1", "TongueLeft",
    "TongueRight",        "TongueUp",          "TongueDown",      "TongueRoll",
    "TongueLongStep2",    "TongueUpRightMorph", "TongueUpLeftMorph", "TongueDownRightMorph",
    "TongueDownLeftMorph",
};

// ---------------------------------------------------------------------------
// 合成规则（LipShapeMerger.MergedShapes，由脚本生成）
// ---------------------------------------------------------------------------

enum class Blend : std::uint8_t {
    Diff,     // PositiveNegativeShape：            正 - 负
    DiffStep, // PositiveNegativeShape(steps: true)：正 - 负 - 1
    Avg,      // PositiveNegativeAveragedShape：     均值(正) - 均值(负)
    Max,      // PositiveNegativeAveragedShape(max)：最大值(正) - 最大值(负)
};

struct MergeRuleDef {
    std::string_view name;
    Blend blend;
    std::uint8_t posBegin;
    std::uint8_t posCount;
    std::uint8_t negBegin;
    std::uint8_t negCount;
};

#include "params/v1_lip_tables.inc"

float rule_value(const MergeRuleDef& r, const EvalContext& c) noexcept {
    auto at = [&](std::size_t i) { return sranipal_value(static_cast<SRanipalShape>(kMergePool[i]), c); };

    float positive = 0.0f;
    if (r.blend == Blend::Max) {
        positive = -1.0f;
        for (std::size_t i = 0; i < r.posCount; ++i) {
            positive = std::max(positive, at(r.posBegin + i));
        }
        if (r.posCount == 0) {
            positive = 0.0f;
        }
    } else {
        for (std::size_t i = 0; i < r.posCount; ++i) {
            positive += at(r.posBegin + i);
        }
        if (r.blend != Blend::Diff && r.blend != Blend::DiffStep && r.posCount > 0) {
            positive /= static_cast<float>(r.posCount);
        }
    }

    float negative = 0.0f;
    if (r.blend == Blend::Max) {
        negative = -1.0f;
        for (std::size_t i = 0; i < r.negCount; ++i) {
            negative = std::max(negative, at(r.negBegin + i));
        }
        if (r.negCount == 0) {
            negative = 0.0f;
        }
    } else {
        for (std::size_t i = 0; i < r.negCount; ++i) {
            negative += at(r.negBegin + i);
        }
        if (r.blend != Blend::Diff && r.blend != Blend::DiffStep && r.negCount > 0) {
            negative /= static_cast<float>(r.negCount);
        }
    }

    const float diff = positive - negative;
    return r.blend == Blend::DiffStep ? diff - 1.0f : diff;
}

// ---------------------------------------------------------------------------
// 眼追 legacy（EyeTrackingParams.ParameterList 的 float / bool 部分）
// ---------------------------------------------------------------------------

constexpr float kEyeScaleDeg = 30.0f; // 与 v2 一致：30° 视为满量程

// 角度从 EvalContext::eye_look_deg 取：注视标定生效时是 GazeState 的规范角度，
// 否则是眼睛通道的原始值（ADR-0042 P1.6）。满量程取自配置，未配置时回退 30°。
float gaze_x(const EvalContext& c, bool right_eye) noexcept {
    const float scale = c.eye_full_scale_deg > 1e-3f ? c.eye_full_scale_deg : kEyeScaleDeg;
    return clamp_sym(c.eye_look_deg(right_eye).y / scale);
}
float gaze_y(const EvalContext& c, bool right_eye) noexcept {
    const float scale = c.eye_full_scale_deg > 1e-3f ? c.eye_full_scale_deg : kEyeScaleDeg;
    return clamp_sym(c.eye_look_deg(right_eye).x / scale);
}

float lid_expanded(const EvalContext& c, const EyeState& e, Shape wide) noexcept {
    return c.frame.shapes[index_of(wide)] * 0.2f + e.openness * 0.8f;
}
float lid_expanded_squeeze(const EvalContext& c, const EyeState& e, Shape wide,
                           Shape squint) noexcept {
    return lid_expanded(c, e, wide) - squeeze(e, c.frame.shapes[index_of(squint)]);
}

#define P_EYE(name, expr) \
    {name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::Eye}
#define P_BROW(name, expr) \
    {name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::Brow}
#define P_LOWER(name, expr) \
    {name, ParamKind::Float, [](const EvalContext& c) noexcept -> float { return (expr); }, ParamRegion::LowerFace}
#define B_EYE(name, expr) \
    {name, ParamKind::Bool, [](const EvalContext& c) noexcept -> float { return (expr) ? 1.0f : 0.0f; }, ParamRegion::Eye}

constexpr ParamEntry kLegacyEye[] = {
    // ---- 视线（Vector2 在 OSC 里拆成 X / Y 两条 float）----
    P_EYE("EyesX", (gaze_x(c, false) + gaze_x(c, true)) * 0.5f),
    P_EYE("EyesY", (gaze_y(c, false) + gaze_y(c, true)) * 0.5f),
    P_EYE("LeftEyeX", gaze_x(c, false)),
    P_EYE("LeftEyeY", gaze_y(c, false)),
    P_EYE("RightEyeX", gaze_x(c, true)),
    P_EYE("RightEyeY", gaze_y(c, true)),

    // ---- 睁大 / 眯眼 ----
    P_EYE("LeftEyeWiden", S(EyeWideLeft)),
    P_EYE("RightEyeWiden", S(EyeWideRight)),
    P_EYE("EyeWiden", (S(EyeWideLeft) + S(EyeWideRight)) * 0.5f),
    P_EYE("LeftEyeSqueeze", S(EyeSquintLeft)),
    P_EYE("RightEyeSqueeze", S(EyeSquintRight)),
    P_EYE("EyesSqueeze", (S(EyeSquintLeft) + S(EyeSquintRight)) * 0.5f),

    // ---- 瞳孔（EyesDilation 是归一化扩张度；毫米值走 EyesPupilDiameter）----
    P_EYE("EyesDilation", (c.frame.eyes.left.pupilDilation + c.frame.eyes.right.pupilDilation) * 0.5f),
    P_EYE("EyesPupilDiameter",
      (c.frame.eyes.left.pupilDiameterMm + c.frame.eyes.right.pupilDiameterMm) * 0.5f),

    // ---- 眼睑 ----
    P_EYE("LeftEyeLid", c.frame.eyes.left.openness),
    P_EYE("RightEyeLid", c.frame.eyes.right.openness),
    P_EYE("CombinedEyeLid", (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.5f),
    P_EYE("LeftEyeLidExpanded", lid_expanded(c, c.frame.eyes.left, Shape::EyeWideLeft)),
    P_EYE("RightEyeLidExpanded", lid_expanded(c, c.frame.eyes.right, Shape::EyeWideRight)),
    P_EYE("EyeLidExpanded", (S(EyeWideLeft) + S(EyeWideRight)) * 0.1f +
                            (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.4f),
    P_EYE("LeftEyeLidExpandedSqueeze",
      lid_expanded_squeeze(c, c.frame.eyes.left, Shape::EyeWideLeft, Shape::EyeSquintLeft)),
    P_EYE("RightEyeLidExpandedSqueeze",
      lid_expanded_squeeze(c, c.frame.eyes.right, Shape::EyeWideRight, Shape::EyeSquintRight)),
    P_EYE("EyeLidExpandedSqueeze",
      ((S(EyeWideLeft) + S(EyeWideRight)) * 0.2f +
       (c.frame.eyes.left.openness + c.frame.eyes.right.openness) * 0.8f -
       squeeze(c.frame.eyes.left, S(EyeSquintLeft)) -
       squeeze(c.frame.eyes.right, S(EyeSquintRight))) *
          0.5f),

    // ---- 眉毛 ----
    P_BROW("BrowsInnerUp", std::max(S(BrowInnerUpLeft), S(BrowInnerUpRight))),
    P_BROW("BrowInnerUpLeft", S(BrowInnerUpLeft)),
    P_BROW("BrowInnerUpRight", S(BrowInnerUpRight)),
    P_BROW("BrowsOuterUp", std::max(S(BrowOuterUpLeft), S(BrowOuterUpRight))),
    P_BROW("BrowOuterUpLeft", S(BrowOuterUpLeft)),
    P_BROW("BrowOuterUpRight", S(BrowOuterUpRight)),
    P_BROW("BrowsDown", std::max(kAvg(S(BrowPinchLeft), S(BrowLowererLeft)),
                            kAvg(S(BrowPinchRight), S(BrowLowererRight)))),
    P_BROW("BrowDownLeft", kAvg(S(BrowPinchLeft), S(BrowLowererLeft))),
    P_BROW("BrowDownRight", kAvg(S(BrowPinchRight), S(BrowLowererRight))),

    // ---- 鼻 / 颊 / 唇（Quest Pro 时代追加的一批 legacy 名，属下半脸）----
    P_LOWER("NoseSneer", kAvg(S(NoseSneerLeft), S(NoseSneerRight))),
    P_LOWER("NoseSneerLeft", S(NoseSneerLeft)),
    P_LOWER("NoseSneerRight", S(NoseSneerRight)),
    P_LOWER("CheeksSquint", kAvg(S(CheekSquintLeft), S(CheekSquintRight))),
    P_LOWER("CheekSquintLeft", S(CheekSquintLeft)),
    P_LOWER("CheekSquintRight", S(CheekSquintRight)),
    P_LOWER("MouthDimple", kAvg(S(MouthDimpleLeft), S(MouthDimpleRight))),
    P_LOWER("MouthDimpleLeft", S(MouthDimpleLeft)),
    P_LOWER("MouthDimpleRight", S(MouthDimpleRight)),
    P_LOWER("MouthPress", kAvg(S(MouthPressLeft), S(MouthPressRight))),
    P_LOWER("MouthPressLeft", S(MouthPressLeft)),
    P_LOWER("MouthPressRight", S(MouthPressRight)),
    P_LOWER("MouthStretch", kAvg(S(MouthStretchLeft), S(MouthStretchRight))),
    P_LOWER("MouthStretchLeft", S(MouthStretchLeft)),
    P_LOWER("MouthStretchRight", S(MouthStretchRight)),
    P_LOWER("MouthTightener", kAvg(S(MouthTightenerLeft), S(MouthTightenerRight))),
    P_LOWER("MouthTightenerLeft", S(MouthTightenerLeft)),
    P_LOWER("MouthTightenerRight", S(MouthTightenerRight)),
    P_LOWER("MouthRaiserLower", S(MouthRaiserLower)),
    P_LOWER("MouthRaiserUpper", S(MouthRaiserUpper)),
    P_EYE("EyesSquint", kAvg(S(EyeSquintLeft), S(EyeSquintRight))),
    P_EYE("EyeSquintLeft", S(EyeSquintLeft)),
    P_EYE("EyeSquintRight", S(EyeSquintRight)),

    // ---- 布尔开关（老模型用它们区分"睁大"与"眯眼"）----
    B_EYE("LeftEyeWidenToggle", lid_expanded(c, c.frame.eyes.left, Shape::EyeWideLeft) > 0.8f),
    B_EYE("RightEyeWidenToggle", lid_expanded(c, c.frame.eyes.right, Shape::EyeWideRight) > 0.8f),
    B_EYE("EyesWidenToggle",
      (lid_expanded(c, c.frame.eyes.left, Shape::EyeWideLeft) +
       lid_expanded(c, c.frame.eyes.right, Shape::EyeWideRight)) *
              0.5f >
          0.8f),
    B_EYE("LeftEyeSqueezeToggle",
      lid_expanded_squeeze(c, c.frame.eyes.left, Shape::EyeWideLeft, Shape::EyeSquintLeft) < 0.0f),
    B_EYE("RightEyeSqueezeToggle",
      lid_expanded_squeeze(c, c.frame.eyes.right, Shape::EyeWideRight, Shape::EyeSquintRight) < 0.0f),
    B_EYE("EyesSqueezeToggle",
      (lid_expanded_squeeze(c, c.frame.eyes.left, Shape::EyeWideLeft, Shape::EyeSquintLeft) +
       lid_expanded_squeeze(c, c.frame.eyes.right, Shape::EyeWideRight, Shape::EyeSquintRight)) *
              0.5f <
          0.0f),
};

#undef P_LOWER
#undef P_BROW
#undef P_EYE
#undef B_EYE
#undef SR
#undef S

// 每条合成规则需要一个独立的函数指针（不能捕获），用索引展开生成
constexpr std::size_t kMergeRuleCount = sizeof(kMergeRules) / sizeof(kMergeRules[0]);

template <std::size_t I>
float merge_eval(const EvalContext& c) noexcept {
    return rule_value(kMergeRules[I], c);
}

template <std::size_t... I>
constexpr auto make_merge_entries(std::index_sequence<I...>) noexcept {
    return std::array<ParamEntry, sizeof...(I)>{ParamEntry{kMergeRules[I].name, ParamKind::Float,
                                                           &merge_eval<I>,
                                                           ParamRegion::LowerFace}...};
}

constexpr auto kMergeEntries = make_merge_entries(std::make_index_sequence<kMergeRuleCount>{});

// 37 个 SRanipal + 91 条合成 + 眼追，按固定顺序拼成一张表
std::vector<ParamEntry> build_v1_all() {
    std::vector<ParamEntry> out;
    out.reserve(kSRanipalCount + kMergeRuleCount + (sizeof(kLegacyEye) / sizeof(kLegacyEye[0])));

    for (std::size_t i = 0; i < kSRanipalCount; ++i) {
        out.push_back({kSRanipalNames[i], ParamKind::Float, kSRanipal[i], ParamRegion::LowerFace});
    }
    for (const ParamEntry& e : kMergeEntries) {
        out.push_back(e);
    }
    for (const ParamEntry& e : kLegacyEye) {
        out.push_back(e);
    }
    return out;
}

} // namespace

std::string_view sranipal_name(SRanipalShape s) noexcept {
    const auto i = static_cast<std::size_t>(s);
    return i < kSRanipalCount ? kSRanipalNames[i] : std::string_view{};
}

float sranipal_value(SRanipalShape s, const EvalContext& c) noexcept {
    const auto i = static_cast<std::size_t>(s);
    return i < kSRanipalCount ? kSRanipal[i](c) : 0.0f;
}

std::span<const ParamEntry> v1_all() noexcept {
    // 首次调用时构建（约 168 条），之后只读
    static const std::vector<ParamEntry> table = build_v1_all();
    return {table.data(), table.size()};
}

} // namespace fgb::params
