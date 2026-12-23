// 多输入源合并。
//
// 为什么需要它：M1 的合并策略是"谁最后 poll 到就用谁"，对单源没问题，但两个源同时喂
// （硬件眼追模块 + 摄像头表情、或者模块 + VMC）时，后 poll 的那个会把前一个整帧盖掉——
// 表现为"表情正常但眼睛不动"，或者反过来，取决于注册顺序。
//
// 这里把一帧拆成四个通道分别选提供者：
//
//   表情 Expression  88 个形状（含 shapeValid 位）
//   眼追 Eyes        openness / pupil / vergence（整眼）
//   头姿 Head        hasHeadPose + 旋转 + 位置
//   注视 Gaze        独立注视方向 / 逐眼 / 可选 2D 点（不碰 openness）
//
// 选择规则（每一路独立）：
//   1. 显式指定（--eye-source / --gaze-source 之类）且该源新鲜且确实提供该通道 → 用它
//   2. 否则按注册顺序取第一个"新鲜且提供该通道"的源
//   3. 都没有 → 该通道清零（invalid / hasHeadPose=false），让下游看到"没数据"
//      而不是继续用已经冻住的值
//
// "新鲜"阈值逐通道不同：面捕 500 ms、眼睛 250 ms、注视 100 ms、头姿 500 ms。
// 注视点用于 foveation 时 500 ms 已经完全不可用，不能和 30 Hz 面捕共用一条线。
#pragma once

#include "sources/source.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fgb {

// V2 B.2：属性 → 有序源列表。列表为空时回退到 eye_left/right_source 等旧策略。
struct AttributeSourceList {
    std::string attribute;             // left-openness / right-pupil / left-gaze / vergence ...
    std::vector<std::string> sources;  // 注册名，按优先级排列
};

struct MergePolicy {
    // 空串 = 按注册顺序自动选
    std::string expression_source;
    // 上半脸（眼周 EyeSquint/EyeWide + 眉毛 Brow*）独立选源；空 = 自动（优先表情源自身上半脸，
    // 否则回退到当前选中的 eye_left/eye_right 源，再按注册顺序找）。
    std::string upper_expression_source;
    std::string eye_source;
    std::string gaze_source;
    std::string head_source;

    // V2 阶段 A（ADR-0031）：左右眼/左右注视可分别选源；空 = 回退到上面的整通道源。
    std::string eye_left_source;
    std::string eye_right_source;
    std::string gaze_left_source;
    std::string gaze_right_source;

    // 头像眼睛保留 EYE 源的 openness/pupil，方向改用融合后的 Gaze 通道。
    // 默认 false：v1.1 的“头像只看 Eyes、渲染只看 Gaze”行为不变。
    bool avatar_eye_from_gaze = false;

    // 非空时启用逐属性选源；未列出的属性仍回退到左右眼/注视的整通道策略。
    std::vector<AttributeSourceList> attribute_sources;
    // 列表里有多个新鲜源时按置信度加权平均；默认取第一个可用源。
    bool fuse_attributes = false;

    std::uint64_t expression_stale_ns = 500'000'000ULL;
    std::uint64_t eye_stale_ns        = 250'000'000ULL;
    std::uint64_t gaze_stale_ns       = 100'000'000ULL;
    std::uint64_t head_stale_ns       = 500'000'000ULL;
};

// 给界面/日志看的单源状态
struct SourceReport {
    std::string name;
    std::uint64_t frames      = 0;
    std::uint64_t age_ns      = 0;
    bool fresh                = false;
    bool provides_expression       = false;
    bool provides_upper_expression = false;
    bool provides_eyes             = false;
    bool provides_gaze             = false;
    bool provides_head             = false;
    bool used_expression           = false;
    bool used_upper_expression     = false;
    bool used_eyes                 = false;
    bool used_gaze                 = false;
    bool used_head                 = false;
    bool used_eyes_left       = false;
    bool used_eyes_right      = false;
    bool used_gaze_left       = false;
    bool used_gaze_right      = false;
};

class SourceMerger {
public:
    void set_policy(const MergePolicy& policy);
    const MergePolicy& policy() const noexcept { return policy_; }

    // 注册顺序即优先级
    void add(ISource* source);
    // 模块被删除时把源彻底摘掉：留着它会让"输入源/输入帧率"继续显示一个已经不存在的模块
    void remove(ISource* source);
    std::size_t source_count() const noexcept { return slots_.size(); }

    // 拉一遍所有源并合并。**本 tick 有任何新帧**才返回 true（合并结果写入 out）：
    // 引擎据此决定是否发布新快照，避免同一个值被反复 publish。
    bool poll(std::uint64_t now_ns, FaceFrame& out);

    std::uint64_t frames_in() const noexcept { return frames_in_; }
    std::vector<SourceReport> report(std::uint64_t now_ns) const;

private:
    static constexpr std::size_t kMaxSources = 32;

    enum class EyeAttr : std::size_t {
        LeftOpenness = 0,
        LeftPupil,
        LeftGaze,
        RightOpenness,
        RightPupil,
        RightGaze,
        Vergence,
        Count,
    };

    struct IndexList {
        std::array<int, kMaxSources> items{};
        std::size_t count = 0;

        bool empty() const noexcept { return count == 0; }
        void push_unique(int idx) noexcept {
            if (idx < 0 || count >= kMaxSources) {
                return;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (items[i] == idx) {
                    return;
                }
            }
            items[count++] = idx;
        }
    };

    struct Slot {
        ISource* source          = nullptr;
        std::string name_lower;
        FaceFrame last{};
        std::uint64_t updated_ns = 0;
        std::uint64_t frames     = 0;
        bool has_frame           = false;
    };

    // 策略或源列表变化时预计算候选下标表，保证 120 Hz poll() 热路径零堆分配、真 noexcept。
    void rebuild_plan();
    bool fresh(const Slot& slot, std::uint64_t now_ns, std::uint64_t stale_ns) const noexcept;
    bool provides_expression(const Slot& slot) const noexcept;
    bool provides_upper_expression(const Slot& slot) const noexcept;
    bool provides_eyes(const Slot& slot) const noexcept;
    bool provides_gaze(const Slot& slot) const noexcept;
    bool provides_head(const Slot& slot) const noexcept;
    std::uint64_t stale_for(int channel) const noexcept;
    // 返回槽位下标，-1 表示没有可用来源
    int pick(int channel, std::uint64_t now_ns) const noexcept;
    int pick_upper_expression(int expr_idx, int eye_left, int eye_right,
                              std::uint64_t now_ns) const noexcept;
    int pick_for(int channel, const IndexList& explicit_slots,
                 std::uint64_t now_ns) const noexcept;
    int pick_eye_side(bool right, std::uint64_t now_ns) const noexcept;
    int pick_gaze_side(bool right, std::uint64_t now_ns) const noexcept;
    int pick_attribute(EyeAttr attr, int fallback_index,
                       std::uint64_t now_ns) const noexcept;
    bool provides_attribute(const Slot& slot, EyeAttr attr) const noexcept;
    IndexList attribute_candidates(EyeAttr attr, std::uint64_t now_ns) const noexcept;

    MergePolicy policy_;
    std::vector<Slot> slots_;
    IndexList explicit_expr_{};
    IndexList explicit_upper_expr_{};
    IndexList explicit_eye_{};
    IndexList explicit_eye_left_{};
    IndexList explicit_eye_right_{};
    IndexList explicit_gaze_{};
    IndexList explicit_gaze_left_{};
    IndexList explicit_gaze_right_{};
    IndexList explicit_head_{};
    std::array<bool, static_cast<std::size_t>(EyeAttr::Count)> attr_configured_{};
    std::array<IndexList, static_cast<std::size_t>(EyeAttr::Count)> attr_slots_{};
    std::uint64_t frames_in_ = 0;
};

} // namespace fgb
