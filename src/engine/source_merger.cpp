#include "engine/source_merger.hpp"

#include <algorithm>
#include <cctype>

namespace fgb {
namespace {

enum Channel : int {
    kExpression = 0,
    kEyes       = 1,
    kHead       = 2,
    kGaze       = 3,
};

std::string lower(std::string_view text) {
    std::string out{text};
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

} // namespace

void SourceMerger::set_policy(const MergePolicy& policy) {
    policy_ = policy;
    rebuild_plan();
}

void SourceMerger::add(ISource* source) {
    if (source == nullptr) {
        return;
    }
    Slot slot;
    slot.source     = source;
    slot.name_lower = lower(source->name());
    slots_.push_back(std::move(slot));
    rebuild_plan();
}

void SourceMerger::remove(ISource* source) {
    slots_.erase(std::remove_if(slots_.begin(), slots_.end(),
                                [source](const Slot& slot) { return slot.source == source; }),
                 slots_.end());
    // 策略里留下的旧名字不用清：pick() 找不到就按"没指定"回落到注册顺序，
    // 用户下次把同名实例加回来时策略仍然有效。
    rebuild_plan();
}

void SourceMerger::rebuild_plan() {
    const auto collect_name = [this](std::string_view wanted_raw) {
        IndexList out{};
        if (wanted_raw.empty()) {
            return out;
        }
        const std::string wanted = lower(wanted_raw);
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].source != nullptr && slots_[i].name_lower == wanted) {
                out.push_unique(static_cast<int>(i));
            }
        }
        return out;
    };

    explicit_expr_       = collect_name(policy_.expression_source);
    explicit_upper_expr_ = collect_name(policy_.upper_expression_source);
    explicit_eye_        = collect_name(policy_.eye_source);
    explicit_eye_left_ =
        collect_name(policy_.eye_left_source.empty() ? policy_.eye_source : policy_.eye_left_source);
    explicit_eye_right_ = collect_name(
        policy_.eye_right_source.empty() ? policy_.eye_source : policy_.eye_right_source);
    explicit_gaze_ = collect_name(policy_.gaze_source);
    explicit_gaze_left_ = collect_name(
        policy_.gaze_left_source.empty() ? policy_.gaze_source : policy_.gaze_left_source);
    explicit_gaze_right_ = collect_name(
        policy_.gaze_right_source.empty() ? policy_.gaze_source : policy_.gaze_right_source);
    explicit_head_ = collect_name(policy_.head_source);

    attr_configured_.fill(false);
    attr_slots_.fill(IndexList{});
    static constexpr std::array<std::string_view, static_cast<std::size_t>(EyeAttr::Count)>
        kAttrNames = {
            "left-openness",  "left-pupil", "left-gaze",
            "right-openness", "right-pupil", "right-gaze",
            "vergence",
        };
    for (std::size_t a = 0; a < kAttrNames.size(); ++a) {
        for (const AttributeSourceList& entry : policy_.attribute_sources) {
            if (lower(entry.attribute) != kAttrNames[a]) {
                continue;
            }
            // 空来源列表视作未显式配置，仍保留回退到 fallback_index 的语义
            if (entry.sources.empty()) {
                break;
            }
            attr_configured_[a] = true;
            for (const std::string& wanted_name : entry.sources) {
                const std::string wanted = lower(wanted_name);
                for (std::size_t i = 0; i < slots_.size(); ++i) {
                    if (slots_[i].source != nullptr && slots_[i].name_lower == wanted) {
                        attr_slots_[a].push_unique(static_cast<int>(i));
                    }
                }
            }
            break;
        }
    }
}

bool SourceMerger::fresh(const Slot& slot, std::uint64_t now_ns,                         std::uint64_t stale_ns) const noexcept {
    if (!slot.has_frame) {
        return false;
    }
    return now_ns >= slot.updated_ns && (now_ns - slot.updated_ns) <= stale_ns;
}

std::uint64_t SourceMerger::stale_for(int channel) const noexcept {
    switch (channel) {
    case kExpression:
        return policy_.expression_stale_ns;
    case kEyes:
        return policy_.eye_stale_ns;
    case kGaze:
        return policy_.gaze_stale_ns;
    default:
        return policy_.head_stale_ns;
    }
}

// 只认源自己声明的通道位：neutral() 里眼睛也是 valid，靠值猜会误判（见 frame.hpp）
bool SourceMerger::provides_expression(const Slot& slot) const noexcept {
    return slot.last.has_channel(channel::kExpression);
}

bool SourceMerger::provides_upper_expression(const Slot& slot) const noexcept {
    if (!slot.has_frame) {
        return false;
    }
    for (std::size_t i = 0; i < kUpperFaceShapeCount; ++i) {
        if (slot.last.shapeValid[i] != 0) {
            return true;
        }
    }
    return false;
}

bool SourceMerger::provides_eyes(const Slot& slot) const noexcept {
    return slot.last.has_channel(channel::kEyes);
}

bool SourceMerger::provides_gaze(const Slot& slot) const noexcept {
    return slot.last.has_channel(channel::kGaze);
}

bool SourceMerger::provides_head(const Slot& slot) const noexcept {
    return slot.last.has_channel(channel::kHead);
}

int SourceMerger::pick(int channel, std::uint64_t now_ns) const noexcept {
    switch (channel) {
    case kExpression:
        return pick_for(channel, explicit_expr_, now_ns);
    case kEyes:
        return pick_for(channel, explicit_eye_, now_ns);
    case kGaze:
        return pick_for(channel, explicit_gaze_, now_ns);
    case kHead:
        return pick_for(channel, explicit_head_, now_ns);
    default:
        return -1;
    }
}

int SourceMerger::pick_for(int channel, const IndexList& explicit_slots,
                           std::uint64_t now_ns) const noexcept {
    auto provides = [this, channel](const Slot& slot) {
        switch (channel) {
        case kExpression:
            return provides_expression(slot);
        case kEyes:
            return provides_eyes(slot);
        case kGaze:
            return provides_gaze(slot);
        default:
            return provides_head(slot);
        }
    };
    const std::uint64_t stale_ns = stale_for(channel);

    for (std::size_t k = 0; k < explicit_slots.count; ++k) {
        const int idx = explicit_slots.items[k];
        if (idx < 0 || static_cast<std::size_t>(idx) >= slots_.size()) {
            continue;
        }
        const Slot& slot = slots_[static_cast<std::size_t>(idx)];
        if (slot.source != nullptr && fresh(slot, now_ns, stale_ns) && provides(slot)) {
            return idx;
        }
    }

    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const Slot& slot = slots_[i];
        if (slot.source == nullptr) {
            continue;
        }
        if (fresh(slot, now_ns, stale_ns) && provides(slot)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int SourceMerger::pick_upper_expression(int expr_idx, int eye_left, int eye_right,
                                        std::uint64_t now_ns) const noexcept {
    const std::uint64_t stale_ns = policy_.expression_stale_ns;

    // 1. 显式指定优先：即使下脸源把 shapes[0..11] 填成 0 且 shapeValid=1，也能干净覆盖上半脸
    for (std::size_t k = 0; k < explicit_upper_expr_.count; ++k) {
        const int idx = explicit_upper_expr_.items[k];
        if (idx < 0 || static_cast<std::size_t>(idx) >= slots_.size()) {
            continue;
        }
        const Slot& slot = slots_[static_cast<std::size_t>(idx)];
        if (slot.source != nullptr && fresh(slot, now_ns, stale_ns) &&
            provides_upper_expression(slot)) {
            return idx;
        }
    }

    // 2. 自动模式下，若表情源自身带有效上半脸则继续用表情源（兼容 VMC+VRCFT 等现有组合）
    if (expr_idx >= 0 && static_cast<std::size_t>(expr_idx) < slots_.size() &&
        provides_upper_expression(slots_[static_cast<std::size_t>(expr_idx)])) {
        return expr_idx;
    }

    // 3. 表情源没有上半脸时，优先从当前选中的眼追源补齐
    for (const int idx : {eye_left, eye_right}) {
        if (idx >= 0 && static_cast<std::size_t>(idx) < slots_.size()) {
            const Slot& slot = slots_[static_cast<std::size_t>(idx)];
            if (slot.source != nullptr && fresh(slot, now_ns, stale_ns) &&
                provides_upper_expression(slot)) {
                return idx;
            }
        }
    }

    // 4. 再按注册顺序回退到第一个新鲜且提供上半脸形状的源
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const Slot& slot = slots_[i];
        if (slot.source == nullptr) {
            continue;
        }
        if (fresh(slot, now_ns, stale_ns) && provides_upper_expression(slot)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int SourceMerger::pick_eye_side(bool right, std::uint64_t now_ns) const noexcept {
    return pick_for(kEyes, right ? explicit_eye_right_ : explicit_eye_left_, now_ns);
}

int SourceMerger::pick_gaze_side(bool right, std::uint64_t now_ns) const noexcept {
    return pick_for(kGaze, right ? explicit_gaze_right_ : explicit_gaze_left_, now_ns);
}

bool SourceMerger::provides_attribute(const Slot& slot, EyeAttr attr) const noexcept {
    switch (attr) {
    case EyeAttr::LeftOpenness:
        return slot.last.eyes.left.valid && slot.last.eyes.left.opennessValid;
    case EyeAttr::LeftPupil:
        return slot.last.eyes.left.valid && slot.last.eyes.left.pupilValid;
    case EyeAttr::LeftGaze:
        return slot.last.eyes.left.valid && slot.last.eyes.left.gazeValid;
    case EyeAttr::RightOpenness:
        return slot.last.eyes.right.valid && slot.last.eyes.right.opennessValid;
    case EyeAttr::RightPupil:
        return slot.last.eyes.right.valid && slot.last.eyes.right.pupilValid;
    case EyeAttr::RightGaze:
        return slot.last.eyes.right.valid && slot.last.eyes.right.gazeValid;
    case EyeAttr::Vergence:
        return slot.last.eyes.hasVergence;
    default:
        return false;
    }
}

SourceMerger::IndexList SourceMerger::attribute_candidates(
    EyeAttr attr, std::uint64_t now_ns) const noexcept {
    IndexList out{};
    const std::size_t a = static_cast<std::size_t>(attr);
    if (a >= attr_slots_.size() || !attr_configured_[a]) {
        return out;
    }
    const IndexList& configured  = attr_slots_[a];
    const std::uint64_t stale_ns = stale_for(kEyes);
    for (std::size_t k = 0; k < configured.count; ++k) {
        const int idx = configured.items[k];
        if (idx < 0 || static_cast<std::size_t>(idx) >= slots_.size()) {
            continue;
        }
        const Slot& slot = slots_[static_cast<std::size_t>(idx)];
        if (slot.source == nullptr || !fresh(slot, now_ns, stale_ns) ||
            !provides_attribute(slot, attr)) {
            continue;
        }
        out.push_unique(idx);
    }
    return out;
}

int SourceMerger::pick_attribute(EyeAttr attr, int fallback_index,
                                 std::uint64_t now_ns) const noexcept {
    const std::size_t a = static_cast<std::size_t>(attr);
    if (a >= attr_configured_.size() || !attr_configured_[a]) {
        return fallback_index;
    }
    const IndexList candidates = attribute_candidates(attr, now_ns);
    return candidates.empty() ? -1 : candidates.items[0];
}

bool SourceMerger::poll(std::uint64_t now_ns, FaceFrame& out) {
    bool got_new = false;
    for (Slot& slot : slots_) {
        if (slot.source == nullptr) {
            continue;
        }
        FaceFrame frame;
        if (!slot.source->poll(frame)) {
            continue;
        }
        frame.sanitize();
        slot.last       = frame;
        slot.updated_ns = now_ns;
        slot.has_frame  = true;
        ++slot.frames;
        ++frames_in_;
        got_new = true;
    }

    if (!got_new) {
        return false;
    }

    const int expr       = pick(kExpression, now_ns);
    const int eye_left   = pick_eye_side(false, now_ns);
    const int eye_right  = pick_eye_side(true, now_ns);
    const int gaze_left  = pick_gaze_side(false, now_ns);
    const int gaze_right = pick_gaze_side(true, now_ns);
    const int head       = pick(kHead, now_ns);
    const int upper_expr = pick_upper_expression(expr, eye_left, eye_right, now_ns);
    const int eyes       = eye_left >= 0 ? eye_left : eye_right;
    const int gaze       = gaze_left >= 0 ? gaze_left : gaze_right;

    // 以"提供表情的源"为基底：它通常字段最全（含时间戳、置信度）
    const int base = expr >= 0 ? expr
                               : (upper_expr >= 0 ? upper_expr
                                                  : (eyes >= 0 ? eyes : (gaze >= 0 ? gaze : head)));
    FaceFrame merged = base >= 0 ? slots_[static_cast<std::size_t>(base)].last
                                 : FaceFrame::neutral();

    std::uint32_t bits = 0;
    auto mark          = [&bits](int index) {
        if (index >= 0 && index < 32) {
            bits |= (1u << index);
        }
    };

    // 逐通道记录"谁供的、什么时候捕获的"。gaze 允许带自己的捕获时间，
    // 它通常比整帧时间戳更接近设备出数据的时刻。
    auto capture_ts_of = [this](int index, int channel) -> std::uint64_t {
        if (index < 0) {
            return 0;
        }
        const FaceFrame& frame = slots_[static_cast<std::size_t>(index)].last;
        if (channel == kGaze && frame.gaze.captureTsNs != 0) {
            return frame.gaze.captureTsNs;
        }
        // v2 模块按属性/通道给了时间戳时保留它；v1 帧没有就回到整帧时间戳。
        const auto& stamp = frame.channelStamps[static_cast<std::size_t>(channel)];
        return stamp.captureTsNs != 0 ? stamp.captureTsNs : frame.captureTsNs;
    };

    // 通道声明也跟着通道走：清掉某一路时，channels 位必须一起清，
    // 否则下游（以及下一级合并）会以为这一帧还带着它
    merged.channels = 0;
    merged.channelStamps.fill(ChannelStamp{});

    merged.shapes.fill(0.0f);
    merged.shapeValid.fill(0);
    if (expr >= 0 || upper_expr >= 0) {
        SourceId expr_source  = kInvalidSource;
        std::uint64_t expr_ts = 0;
        if (expr >= 0) {
            mark(expr);
            const FaceFrame& src = slots_[static_cast<std::size_t>(expr)].last;
            for (std::size_t i = kUpperFaceShapeCount; i < kShapeCount; ++i) {
                merged.shapes[i]     = src.shapes[i];
                merged.shapeValid[i] = src.shapeValid[i];
            }
            expr_ts     = std::max(expr_ts, capture_ts_of(expr, kExpression));
            expr_source = static_cast<SourceId>(expr + 1);
        }
        if (upper_expr >= 0) {
            mark(upper_expr);
            const FaceFrame& src = slots_[static_cast<std::size_t>(upper_expr)].last;
            for (std::size_t i = 0; i < kUpperFaceShapeCount; ++i) {
                merged.shapes[i]     = src.shapes[i];
                merged.shapeValid[i] = src.shapeValid[i];
            }
            expr_ts                     = std::max(expr_ts, capture_ts_of(upper_expr, kExpression));
            const SourceId upper_source = static_cast<SourceId>(upper_expr + 1);
            if (expr_source == kInvalidSource) {
                expr_source = upper_source;
            } else if (expr_source != upper_source) {
                expr_source = kInvalidSource; // 上下半脸来自不同源：混合来源
            }
        }
        ChannelStamp& expr_stamp = merged.channelStamps[channel::index(channel::kExpression)];
        expr_stamp.source        = expr_source;
        expr_stamp.captureTsNs   = expr_ts;
        merged.add_channel(channel::kExpression);
    } else {
        merged.clear_channel(channel::kExpression);
    }

    merged.eyes = EyePair{};
    const auto slot_ts = [this](int index) -> std::uint64_t {
        if (index < 0) {
            return 0;
        }
        const FaceFrame& frame = slots_[static_cast<std::size_t>(index)].last;
        const auto& stamp = frame.channelStamps[channel::index(channel::kEyes)];
        return stamp.captureTsNs != 0 ? stamp.captureTsNs : frame.captureTsNs;
    };
    const auto stamp_eye = [](EyeState& eye, int index, std::uint64_t ts) {
        if (index < 0 || !eye.valid) {
            return;
        }
        const SourceId source = static_cast<SourceId>(index + 1);
        eye.opennessSource    = source;
        eye.pupilSource       = source;
        eye.gazeSource        = source;
        if (eye.opennessTsNs == 0) {
            eye.opennessTsNs = ts;
        }
        if (eye.pupilTsNs == 0) {
            eye.pupilTsNs = ts;
        }
        if (eye.gazeTsNs == 0) {
            eye.gazeTsNs = ts;
        }
    };
    const bool attribute_mode = !policy_.attribute_sources.empty();
    if (!attribute_mode) {
        if (eye_left >= 0) {
            mark(eye_left);
            merged.eyes.left = slots_[static_cast<std::size_t>(eye_left)].last.eyes.left;
            stamp_eye(merged.eyes.left, eye_left, slot_ts(eye_left));
        }
        if (eye_right >= 0) {
            mark(eye_right);
            merged.eyes.right = slots_[static_cast<std::size_t>(eye_right)].last.eyes.right;
            stamp_eye(merged.eyes.right, eye_right, slot_ts(eye_right));
        }
        if (eye_left >= 0 && slots_[static_cast<std::size_t>(eye_left)].last.eyes.hasVergence) {
            merged.eyes.hasVergence = true;
            merged.eyes.vergenceDistanceM =
                slots_[static_cast<std::size_t>(eye_left)].last.eyes.vergenceDistanceM;
            merged.eyes.vergenceSource = static_cast<SourceId>(eye_left + 1);
            merged.eyes.vergenceTsNs   = slot_ts(eye_left);
        } else if (eye_right >= 0 &&
                   slots_[static_cast<std::size_t>(eye_right)].last.eyes.hasVergence) {
            merged.eyes.hasVergence = true;
            merged.eyes.vergenceDistanceM =
                slots_[static_cast<std::size_t>(eye_right)].last.eyes.vergenceDistanceM;
            merged.eyes.vergenceSource = static_cast<SourceId>(eye_right + 1);
            merged.eyes.vergenceTsNs   = slot_ts(eye_right);
        }
    } else {
        // B.2：属性级选源。每个字段独立走“属性 → 有序源列表”；未配置的属性
        // 回退到该眼的整眼源。
        const auto source_eye = [this](int index, bool right) -> const EyeState& {
            const FaceFrame& frame = slots_[static_cast<std::size_t>(index)].last;
            return right ? frame.eyes.right : frame.eyes.left;
        };
        const auto merge_side = [&](bool right, int fallback) {
            EyeState& out = right ? merged.eyes.right : merged.eyes.left;
            out           = EyeState{};
            out.opennessValid = false;
            out.pupilValid    = false;
            out.gazeValid     = false;

            const auto candidates_for = [&](EyeAttr attr, int fb) -> IndexList {
                const std::size_t a = static_cast<std::size_t>(attr);
                if (policy_.fuse_attributes && a < attr_configured_.size() &&
                    attr_configured_[a]) {
                    return attribute_candidates(attr, now_ns);
                }
                IndexList single{};
                single.push_unique(pick_attribute(attr, fb, now_ns));
                return single;
            };

            const IndexList open_candidates =
                candidates_for(right ? EyeAttr::RightOpenness : EyeAttr::LeftOpenness, fallback);
            if (!open_candidates.empty()) {
                if (policy_.fuse_attributes && open_candidates.count > 1) {
                    float sum = 0.0f;
                    float weights = 0.0f;
                    float conf_sum = 0.0f;
                    std::uint64_t ts = 0;
                    for (std::size_t k = 0; k < open_candidates.count; ++k) {
                        const int index     = open_candidates.items[k];
                        const EyeState& src = source_eye(index, right);
                        if (!src.valid || !src.opennessValid) {
                            continue;
                        }
                        const float weight = std::max(0.001f, src.opennessConf);
                        sum += src.openness * weight;
                        weights += weight;
                        conf_sum += src.opennessConf;
                        ts = std::max(ts, src.opennessTsNs != 0 ? src.opennessTsNs
                                                                : slot_ts(index));
                        mark(index);
                    }
                    if (weights > 0.0f) {
                        out.openness       = clamp01(sum / weights);
                        out.opennessConf   = clamp01(conf_sum /
                                                     static_cast<float>(open_candidates.count));
                        out.opennessTsNs   = ts;
                        out.opennessSource = kInvalidSource;
                        out.opennessValid  = true;
                    }
                } else {
                    const int index     = open_candidates.items[0];
                    const EyeState& src = source_eye(index, right);
                    if (src.valid && src.opennessValid) {
                        out.openness       = src.openness;
                        out.opennessConf   = src.opennessConf;
                        out.opennessTsNs   = src.opennessTsNs != 0 ? src.opennessTsNs
                                                                   : slot_ts(index);
                        out.opennessSource = static_cast<SourceId>(index + 1);
                        out.opennessValid  = true;
                        mark(index);
                    }
                }
            }

            const IndexList pupil_candidates =
                candidates_for(right ? EyeAttr::RightPupil : EyeAttr::LeftPupil, fallback);
            if (!pupil_candidates.empty()) {
                if (policy_.fuse_attributes && pupil_candidates.count > 1) {
                    float diameter = 0.0f;
                    float dilation = 0.0f;
                    int count      = 0;
                    std::uint64_t ts = 0;
                    for (std::size_t k = 0; k < pupil_candidates.count; ++k) {
                        const int index     = pupil_candidates.items[k];
                        const EyeState& src = source_eye(index, right);
                        if (!src.valid || !src.pupilValid) {
                            continue;
                        }
                        diameter += src.pupilDiameterMm;
                        dilation += src.pupilDilation;
                        ++count;
                        ts = std::max(ts, src.pupilTsNs != 0 ? src.pupilTsNs : slot_ts(index));
                        mark(index);
                    }
                    if (count > 0) {
                        out.pupilDiameterMm = diameter / static_cast<float>(count);
                        out.pupilDilation   = clamp_sym(dilation / static_cast<float>(count));
                        out.pupilTsNs       = ts;
                        out.pupilSource     = kInvalidSource;
                        out.pupilValid      = true;
                    }
                } else {
                    const int index     = pupil_candidates.items[0];
                    const EyeState& src = source_eye(index, right);
                    if (src.valid && src.pupilValid) {
                        out.pupilDiameterMm = src.pupilDiameterMm;
                        out.pupilDilation   = src.pupilDilation;
                        out.pupilTsNs       = src.pupilTsNs != 0 ? src.pupilTsNs
                                                                 : slot_ts(index);
                        out.pupilSource     = static_cast<SourceId>(index + 1);
                        out.pupilValid      = true;
                        mark(index);
                    }
                }
            }

            const IndexList gaze_candidates =
                candidates_for(right ? EyeAttr::RightGaze : EyeAttr::LeftGaze, fallback);
            if (!gaze_candidates.empty()) {
                if (policy_.fuse_attributes && gaze_candidates.count > 1) {
                    Vec3 dir{0.0f, 0.0f, 0.0f};
                    float weights    = 0.0f;
                    float conf_sum   = 0.0f;
                    int count        = 0;
                    std::uint64_t ts = 0;
                    for (std::size_t k = 0; k < gaze_candidates.count; ++k) {
                        const int index     = gaze_candidates.items[k];
                        const EyeState& src = source_eye(index, right);
                        if (!src.valid || !src.gazeValid) {
                            continue;
                        }
                        const float weight = std::max(0.001f, src.gazeConf);
                        dir = dir + src.gazeDirLocal * weight;
                        weights += weight;
                        conf_sum += src.gazeConf;
                        ++count;
                        ts = std::max(ts, src.gazeTsNs != 0 ? src.gazeTsNs : slot_ts(index));
                        mark(index);
                    }
                    if (weights > 0.0f && count > 0) {
                        out.gazeDirLocal    = normalize(dir);
                        out.gazePitchYawDeg = dir_to_pitch_yaw_deg(out.gazeDirLocal);
                        out.gazeConf        = clamp01(conf_sum / static_cast<float>(count));
                        out.gazeTsNs        = ts;
                        out.gazeSource      = kInvalidSource;
                        out.gazeValid       = true;
                    }
                } else {
                    const int index     = gaze_candidates.items[0];
                    const EyeState& src = source_eye(index, right);
                    if (src.valid && src.gazeValid) {
                        out.gazeDirLocal    = src.gazeDirLocal;
                        out.gazePitchYawDeg = src.gazePitchYawDeg;
                        out.gazeConf        = src.gazeConf;
                        out.gazeTsNs        = src.gazeTsNs != 0 ? src.gazeTsNs : slot_ts(index);
                        out.gazeSource      = static_cast<SourceId>(index + 1);
                        out.gazeValid       = true;
                        mark(index);
                    }
                }
            }
            out.valid = out.opennessValid || out.pupilValid || out.gazeValid;
        };
        merge_side(false, eye_left);
        merge_side(true, eye_right);

        const int verg_fallback = eye_left >= 0 ? eye_left : eye_right;
        const int verg_idx      = pick_attribute(EyeAttr::Vergence, verg_fallback, now_ns);
        if (verg_idx >= 0 &&
            slots_[static_cast<std::size_t>(verg_idx)].last.eyes.hasVergence) {
            const EyePair& src = slots_[static_cast<std::size_t>(verg_idx)].last.eyes;
            merged.eyes.hasVergence       = true;
            merged.eyes.vergenceDistanceM = src.vergenceDistanceM;
            merged.eyes.vergenceTsNs =
                src.vergenceTsNs != 0 ? src.vergenceTsNs : slot_ts(verg_idx);
            merged.eyes.vergenceSource = static_cast<SourceId>(verg_idx + 1);
            mark(verg_idx);
        }
    }

    if (merged.eyes.any_valid()) {
        ChannelStamp& entry = merged.channelStamps[channel::index(channel::kEyes)];
        if (!attribute_mode) {
            entry.source = (eye_left >= 0 && eye_left == eye_right)
                               ? static_cast<SourceId>(eye_left + 1)
                               : kInvalidSource;
            entry.captureTsNs = std::max(slot_ts(eye_left), slot_ts(eye_right));
        } else {
            SourceId unique = kInvalidSource;
            bool mixed      = false;
            const auto consider = [&unique, &mixed](SourceId value) {
                if (value == kInvalidSource) {
                    return;
                }
                if (unique == kInvalidSource) {
                    unique = value;
                } else if (unique != value) {
                    mixed = true;
                }
            };
            consider(merged.eyes.left.opennessSource);
            consider(merged.eyes.left.pupilSource);
            consider(merged.eyes.left.gazeSource);
            consider(merged.eyes.right.opennessSource);
            consider(merged.eyes.right.pupilSource);
            consider(merged.eyes.right.gazeSource);
            consider(merged.eyes.vergenceSource);
            entry.source = mixed ? kInvalidSource : unique;
            entry.captureTsNs = std::max(
                {merged.eyes.left.opennessTsNs, merged.eyes.left.pupilTsNs,
                 merged.eyes.left.gazeTsNs, merged.eyes.right.opennessTsNs,
                 merged.eyes.right.pupilTsNs, merged.eyes.right.gazeTsNs,
                 merged.eyes.vergenceTsNs});
        }
        merged.add_channel(channel::kEyes);
    } else {
        merged.clear_channel(channel::kEyes);
    }

    merged.gaze = GazePair{};
    const auto stamp_gaze = [this](GazeSample& sample, int index) {
        // 只给 2D 点的样本 valid 为假，但它照样有数据、也照样需要来源溯源
        if (index < 0 || (!sample.valid && !sample.pointValid)) {
            return;
        }
        const FaceFrame& frame = slots_[static_cast<std::size_t>(index)].last;
        sample.source          = static_cast<SourceId>(index + 1);
        if (sample.confidence <= 0.0f) {
            sample.confidence = frame.gaze.confidence;
        }
        if (sample.captureTsNs == 0) {
            sample.captureTsNs =
                frame.gaze.captureTsNs != 0 ? frame.gaze.captureTsNs : frame.captureTsNs;
        }
    };
    if (gaze_left >= 0) {
        mark(gaze_left);
        merged.gaze.left = slots_[static_cast<std::size_t>(gaze_left)].last.gaze.left;
        stamp_gaze(merged.gaze.left, gaze_left);
    }
    if (gaze_right >= 0) {
        mark(gaze_right);
        merged.gaze.right = slots_[static_cast<std::size_t>(gaze_right)].last.gaze.right;
        stamp_gaze(merged.gaze.right, gaze_right);
    }

    const bool same_gaze_source = gaze_left >= 0 && gaze_left == gaze_right;
    if (same_gaze_source) {
        const GazePair& source_gaze = slots_[static_cast<std::size_t>(gaze_left)].last.gaze;
        merged.gaze.combinedValid   = source_gaze.combinedValid;
        merged.gaze.combinedDirLocal = source_gaze.combinedDirLocal;
    }
    if (!merged.gaze.combinedValid) {
        if (merged.gaze.left.valid && merged.gaze.right.valid) {
            merged.gaze.combinedDirLocal =
                normalize(merged.gaze.left.dirLocal + merged.gaze.right.dirLocal);
            merged.gaze.combinedValid = true;
        } else if (merged.gaze.left.valid) {
            merged.gaze.combinedDirLocal = merged.gaze.left.dirLocal;
            merged.gaze.combinedValid    = true;
        } else if (merged.gaze.right.valid) {
            merged.gaze.combinedDirLocal = merged.gaze.right.dirLocal;
            merged.gaze.combinedValid    = true;
        }
    }
    merged.gaze.pointsValid = merged.gaze.left.pointValid && merged.gaze.right.pointValid;
    // 坐标空间取"两边都承认"的那一个：左右眼来自不同源时，只要有一边是原始坐标，
    // 合并结果就不能声称是视口坐标（ADR-0033）。
    {
        const auto viewport_of = [this](int index) {
            return index >= 0 && slots_[static_cast<std::size_t>(index)].last.gaze.pointViewport;
        };
        if (gaze_left >= 0 && gaze_right >= 0) {
            merged.gaze.pointViewport = viewport_of(gaze_left) && viewport_of(gaze_right);
        } else if (gaze_left >= 0) {
            merged.gaze.pointViewport = viewport_of(gaze_left);
        } else if (gaze_right >= 0) {
            merged.gaze.pointViewport = viewport_of(gaze_right);
        }
    }
    if (merged.gaze.left.valid && merged.gaze.right.valid) {
        merged.gaze.confidence = 0.5f * (merged.gaze.left.confidence + merged.gaze.right.confidence);
    } else if (merged.gaze.left.valid) {
        merged.gaze.confidence = merged.gaze.left.confidence;
    } else {
        merged.gaze.confidence = merged.gaze.right.confidence;
    }
    merged.gaze.captureTsNs = std::max(
        {merged.gaze.left.captureTsNs, merged.gaze.right.captureTsNs,
         same_gaze_source ? slots_[static_cast<std::size_t>(gaze_left)].last.gaze.captureTsNs : 0});
    if (merged.gaze.any_valid()) {
        ChannelStamp& entry = merged.channelStamps[channel::index(channel::kGaze)];
        entry.source        = same_gaze_source ? static_cast<SourceId>(gaze_left + 1)
                                               : kInvalidSource;
        entry.captureTsNs   = merged.gaze.captureTsNs;
        merged.add_channel(channel::kGaze);
    } else {
        merged.clear_channel(channel::kGaze);
    }

    // V2 阶段 A：显式开启时，头像眼睛保留 EYE 源的 openness/pupil，方向改用 Gaze 通道。
    // 默认关闭，所以“完整 A + 注视 B”的 v1.1 行为（头像眼睛仍看 A）不变。
    if (policy_.avatar_eye_from_gaze && merged.has_channel(channel::kGaze)) {
        const ChannelStamp& gaze_stamp = merged.channelStamps[channel::index(channel::kGaze)];
        const auto apply_gaze = [&merged](EyeState& eye, bool valid, Vec3 dir,
                                          float confidence, SourceId source,
                                          std::uint64_t ts) {
            if (!eye.valid || !valid) {
                return;
            }
            eye.gazeDirLocal    = dir;
            eye.gazePitchYawDeg = dir_to_pitch_yaw_deg(dir);
            eye.gazeConf        = confidence;
            eye.gazeValid       = true;
            eye.gazeSource      = source;
            eye.gazeTsNs        = ts;
            if (eye.opennessSource != source) {
                merged.channelStamps[channel::index(channel::kEyes)].source = kInvalidSource;
            }
        };
        apply_gaze(merged.eyes.left, merged.gaze.left.valid, merged.gaze.left.dirLocal,
                   merged.gaze.left.confidence, merged.gaze.left.source,
                   merged.gaze.left.captureTsNs);
        apply_gaze(merged.eyes.right, merged.gaze.right.valid, merged.gaze.right.dirLocal,
                   merged.gaze.right.confidence, merged.gaze.right.source,
                   merged.gaze.right.captureTsNs);
        if (!merged.gaze.left.valid && !merged.gaze.right.valid && merged.gaze.combinedValid) {
            apply_gaze(merged.eyes.left, true, merged.gaze.combinedDirLocal,
                       merged.gaze.confidence, gaze_stamp.source, merged.gaze.captureTsNs);
            apply_gaze(merged.eyes.right, true, merged.gaze.combinedDirLocal,
                       merged.gaze.confidence, gaze_stamp.source, merged.gaze.captureTsNs);
        }
        ChannelStamp& eyes_stamp = merged.channelStamps[channel::index(channel::kEyes)];
        eyes_stamp.captureTsNs =
            std::max(eyes_stamp.captureTsNs, merged.gaze.captureTsNs);
    }

    if (head >= 0) {
        mark(head);
        merged.hasHeadPose  = slots_[static_cast<std::size_t>(head)].last.hasHeadPose;
        merged.headRotLocal = slots_[static_cast<std::size_t>(head)].last.headRotLocal;
        merged.headPosLocal = slots_[static_cast<std::size_t>(head)].last.headPosLocal;
        merged.add_channel(channel::kHead);
    } else {
        merged.hasHeadPose  = false;
        merged.headRotLocal = Quat{};
        merged.headPosLocal = Vec3{};
        merged.clear_channel(channel::kHead);
    }

    auto stamp = [&merged, &capture_ts_of](int index, std::uint8_t mask, int channel) {
        ChannelStamp& entry      = merged.channelStamps[channel::index(mask)];
        entry.source             = index >= 0 ? static_cast<SourceId>(index + 1) : kInvalidSource;
        entry.captureTsNs        = capture_ts_of(index, channel);
    };
    // expression/eyes/gaze 的通道级时间戳和来源已按分片/左右侧处理完毕，这里只补 head。
    stamp(head, channel::kHead, kHead);

    std::uint64_t capture_ts = 0;
    for (const ChannelStamp& entry : merged.channelStamps) {
        capture_ts = std::max(capture_ts, entry.captureTsNs);
    }
    merged.captureTsNs         = capture_ts;
    merged.contributingSources = bits;
    merged.source              = base >= 0 ? static_cast<SourceId>(base + 1) : kInvalidSource;

    out = merged;
    return true;
}

std::vector<SourceReport> SourceMerger::report(std::uint64_t now_ns) const {
    const int expr       = pick(kExpression, now_ns);
    const int eyes       = pick(kEyes, now_ns);
    const int gaze       = pick(kGaze, now_ns);
    const int head       = pick(kHead, now_ns);
    const int eye_left   = pick_eye_side(false, now_ns);
    const int eye_right  = pick_eye_side(true, now_ns);
    const int gaze_left  = pick_gaze_side(false, now_ns);
    const int gaze_right = pick_gaze_side(true, now_ns);
    const int upper_expr = pick_upper_expression(expr, eye_left, eye_right, now_ns);

    std::vector<SourceReport> out;
    out.reserve(slots_.size());
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const Slot& slot = slots_[i];
        SourceReport report;
        report.name      = slot.source != nullptr ? slot.source->name() : "";
        report.frames    = slot.frames;
        report.age_ns    = slot.has_frame && now_ns >= slot.updated_ns ? now_ns - slot.updated_ns : 0;
        // fresh 是"该源当前能不能用"，取最宽松的面捕阈值；逐通道的新鲜度由 used_* 体现。
        report.fresh                     = fresh(slot, now_ns, policy_.expression_stale_ns);
        report.provides_expression       = slot.has_frame && provides_expression(slot);
        report.provides_upper_expression = slot.has_frame && provides_upper_expression(slot);
        report.provides_eyes             = slot.has_frame && provides_eyes(slot);
        report.provides_gaze             = slot.has_frame && provides_gaze(slot);
        report.provides_head             = slot.has_frame && provides_head(slot);
        report.used_expression           = expr == static_cast<int>(i);
        report.used_upper_expression     = upper_expr == static_cast<int>(i);
        report.used_eyes                 = eyes == static_cast<int>(i);
        report.used_gaze                 = gaze == static_cast<int>(i);
        report.used_head                 = head == static_cast<int>(i);
        report.used_eyes_left            = eye_left == static_cast<int>(i);
        report.used_eyes_right           = eye_right == static_cast<int>(i);
        report.used_gaze_left            = gaze_left == static_cast<int>(i);
        report.used_gaze_right           = gaze_right == static_cast<int>(i);
        out.push_back(std::move(report));
    }
    return out;
}

} // namespace fgb
