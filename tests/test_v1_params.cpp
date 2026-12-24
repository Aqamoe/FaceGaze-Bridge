#include "params/avatar_config.hpp"
#include "params/catalog.hpp"
#include "params/v1_params.hpp"
#include "params/v2_params.hpp"

#include "test_framework.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace fgb;
using namespace fgb::params;

namespace {

FaceFrame make_frame() {
    FaceFrame frame;
    frame.eyes.left.openness    = 0.5f;
    frame.eyes.right.openness   = 0.5f;
    frame.eyes.left.valid       = true;
    frame.eyes.right.valid      = true;
    return frame;
}

void set(FaceFrame& f, Shape s, float v) { f.shapes[index_of(s)] = v; }

constexpr std::size_t kV2BaseGroup = 0;
constexpr std::size_t kV2CompositeGroup = 1;
constexpr std::size_t kV1Group = 2;

// 在展开后的扁平目录里找某个逻辑名的下标。
// 必须指定组：v2 的 `JawOpen` 与 v1 的 `JawOpen` 是两条不同记录，
// 靠组区分逻辑名（v2 实际叫 `v2/JawOpen`）。
std::size_t flat_index_of(std::size_t group_index, std::string_view name, ParamKind kind,
                          bool& found) {
    std::size_t slot = 0;
    const auto groups_span = groups();
    for (std::size_t g = 0; g < groups_span.size(); ++g) {
        for (const ParamEntry& e : groups_span[g].entries) {
            if (g == group_index && e.name == name && e.kind == kind) {
                found = true;
                return slot;
            }
            ++slot;
        }
    }
    found = false;
    return 0;
}

float value_of(std::string_view name, const EvalContext& ctx, bool& found) {
    for (const Group& g : groups()) {
        for (const ParamEntry& e : g.entries) {
            if (e.name == name) {
                found = true;
                return e.eval(ctx);
            }
        }
    }
    found = false;
    return 0.0f;
}

} // namespace

// ---------------------------------------------------------------------------
// catalog
// ---------------------------------------------------------------------------

FGB_TEST(catalog_sizes) {
    FGB_CHECK(v2_base().size() == kShapeCount);
    FGB_CHECK(v2_composite().size() == 88); // 8 简化 + 80 合成

    // v1 = 37 SRanipal + 91 合成 + 眼追一族
    FGB_CHECK(v1_all().size() > 150);
    FGB_CHECK(v1_all().size() < 220);
}

FGB_TEST(catalog_fits_sink_budget) {
    std::size_t total = 0;
    for (const Group& g : groups()) {
        total += g.entries.size();
    }
    FGB_CHECK(total <= kMaxParamCount);
    FGB_CHECK(total == v2_base().size() + v2_composite().size() + v1_all().size());
}

FGB_TEST(catalog_logical_names_are_unique) {
    // 重名会让路由把两个参数发到同一个地址，症状是"某个表情乱跳"。
    // 比较的是 name_prefix + name（即头像里看到的逻辑名），v2 的 JawOpen
    // 实际叫 v2/JawOpen，与 v1 的 JawOpen 不冲突。
    std::vector<std::pair<std::string, ParamKind>> seen;
    for (const Group& g : groups()) {
        for (const ParamEntry& e : g.entries) {
            std::string logical{g.name_prefix};
            logical += e.name;
            for (const auto& prev : seen) {
                if (prev.first == logical && prev.second == e.kind) {
                    std::fprintf(stderr, "  重复逻辑名: %s\n", logical.c_str());
                    FGB_CHECK(false);
                }
            }
            seen.emplace_back(std::move(logical), e.kind);
        }
    }
    FGB_CHECK(true);
}

FGB_TEST(catalog_param_regions) {
    auto count_regions = [](std::span<const ParamEntry> entries,
                            std::size_t& eyes, std::size_t& brows, std::size_t& lower) {
        eyes = brows = lower = 0;
        for (const ParamEntry& e : entries) {
            switch (e.region) {
            case ParamRegion::Eye:
                ++eyes;
                break;
            case ParamRegion::Brow:
                ++brows;
                break;
            case ParamRegion::LowerFace:
                ++lower;
                break;
            }
        }
    };

    std::size_t eyes = 0, brows = 0, lower = 0;
    count_regions(v2_base(), eyes, brows, lower);
    FGB_CHECK(eyes == 4);
    FGB_CHECK(brows == 8);
    FGB_CHECK(lower == 76);

    count_regions(v2_composite(), eyes, brows, lower);
    FGB_CHECK(eyes == 22);
    FGB_CHECK(brows == 11);
    FGB_CHECK(lower == 55);

    count_regions(v1_all(), eyes, brows, lower);
    FGB_CHECK(eyes == 32);
    FGB_CHECK(brows == 9);
    FGB_CHECK(lower == 148);

    auto region_of = [](std::span<const ParamEntry> entries, std::string_view name,
                        ParamRegion expected) {
        bool found = false;
        for (const ParamEntry& e : entries) {
            if (e.name == name) {
                found = true;
                FGB_CHECK(e.region == expected);
            }
        }
        FGB_CHECK(found);
    };

    // v2 base 关键边界
    region_of(v2_base(), "EyeSquintLeft", ParamRegion::Eye);
    region_of(v2_base(), "EyeWideLeft", ParamRegion::Eye);
    region_of(v2_base(), "BrowLowererLeft", ParamRegion::Brow);
    region_of(v2_base(), "CheekSquintLeft", ParamRegion::LowerFace);
    region_of(v2_base(), "JawOpen", ParamRegion::LowerFace);

    // v1 legacy 里混入的 20 个鼻/颊/嘴参数必须是 LowerFace，不能被 kLegacyEye 误放行
    for (const std::string_view name : {
             "NoseSneer", "NoseSneerLeft", "NoseSneerRight",
             "CheeksSquint", "CheekSquintLeft", "CheekSquintRight",
             "MouthDimple", "MouthDimpleLeft", "MouthDimpleRight",
             "MouthPress", "MouthPressLeft", "MouthPressRight",
             "MouthStretch", "MouthStretchLeft", "MouthStretchRight",
             "MouthTightener", "MouthTightenerLeft", "MouthTightenerRight",
             "MouthRaiserLower", "MouthRaiserUpper"}) {
        region_of(v1_all(), name, ParamRegion::LowerFace);
    }

    region_of(v1_all(), "EyesSquint", ParamRegion::Eye);
    region_of(v1_all(), "LeftEyeWidenToggle", ParamRegion::Eye);
    region_of(v1_all(), "EyesDilation", ParamRegion::Eye);
    region_of(v1_all(), "BrowsDown", ParamRegion::Brow);
}

// ---------------------------------------------------------------------------
// v1 数学
// ---------------------------------------------------------------------------

FGB_TEST(v1_jawx_is_difference) {
    FaceFrame frame = make_frame();
    set(frame, Shape::JawRight, 0.7f);
    set(frame, Shape::JawLeft, 0.2f);
    const EvalContext ctx{frame};

    bool found = false;
    const float jawx = value_of("JawX", ctx, found);
    FGB_CHECK(found);
    FGB_CHECK(std::fabs(jawx - 0.5f) < 1e-4f);
}

FGB_TEST(v1_eyelid_expanded_is_weighted) {
    FaceFrame frame = make_frame();
    frame.eyes.left.openness = 1.0f;
    set(frame, Shape::EyeWideLeft, 0.0f);
    const EvalContext ctx{frame};

    bool found = false;
    FGB_CHECK(std::fabs(value_of("LeftEyeLidExpanded", ctx, found) - 0.8f) < 1e-4f);

    // 闭眼时 Squeeze 项才有意义：openness 越低，squeeze 越大
    frame.eyes.left.openness = 0.0f;
    set(frame, Shape::EyeSquintLeft, 1.0f);
    const float squeezed = value_of("LeftEyeLidExpandedSqueeze", ctx, found);
    FGB_CHECK(found);
    FGB_CHECK(squeezed < -0.5f);
}

// ADR-0042 P1.6：v1 legacy 的 look 参数与 v2 同一口径——本帧有独立注视通道时读
// GazeState 的逐眼角度，只有眼睛通道（或开关关掉 gaze=nullptr）时退回眼睛通道。
FGB_TEST(v1_eye_gaze_reads_gaze_channel_angles) {
    FaceFrame frame = make_frame();
    frame.eyes.left.gazePitchYawDeg  = {5.0f, 5.0f};
    frame.eyes.right.gazePitchYawDeg = {5.0f, 5.0f};

    GazeState gaze;
    gaze.valid           = true;
    gaze.left_valid      = true;
    gaze.right_valid     = true;
    gaze.dir_space       = GazeDirSpace::calibrated;
    gaze.left_pitch_deg  = 20.0f;
    gaze.left_yaw_deg    = 30.0f;
    gaze.right_pitch_deg = 20.0f;
    gaze.right_yaw_deg   = 30.0f;

    // 只有眼睛通道时，GazeState 是眼睛反算出来的，不能用来驱动眼睛
    // （ADR-0042 P1.6 的 2026-12-05 修正：避免标定 + 稳定化之后眨眼跳变）
    const EvalContext without_channel{frame, 30.0f, &gaze};
    bool found = false;
    FGB_CHECK(std::fabs(value_of("LeftEyeX", without_channel, found) - 5.0f / 30.0f) < 1e-4f);

    frame.add_channel(channel::kGaze);
    const EvalContext with_gaze{frame, 30.0f, &gaze};
    FGB_CHECK(std::fabs(value_of("LeftEyeX", with_gaze, found) - 1.0f) < 1e-4f);
    FGB_CHECK(found);
    FGB_CHECK(std::fabs(value_of("LeftEyeY", with_gaze, found) - 20.0f / 30.0f) < 1e-4f);
    FGB_CHECK(std::fabs(value_of("EyesX", with_gaze, found) - 1.0f) < 1e-4f);
    FGB_CHECK(std::fabs(value_of("EyesY", with_gaze, found) - 20.0f / 30.0f) < 1e-4f);

    // 关掉来源：回到眼睛通道的 5°/5°
    const EvalContext eyes_only{frame, 30.0f};
    FGB_CHECK(std::fabs(value_of("LeftEyeX", eyes_only, found) - 5.0f / 30.0f) < 1e-4f);
}

FGB_TEST(v1_tongue_steps_are_contiguous) {
    FaceFrame frame = make_frame();
    const EvalContext ctx{frame};
    bool found = false;

    // TongueOut = 0.25 → step1 = 0.5, step2 = 0 → TongueSteps = -0.5
    set(frame, Shape::TongueOut, 0.25f);
    FGB_CHECK(std::fabs(value_of("TongueSteps", ctx, found) - (-0.5f)) < 1e-4f);

    // TongueOut = 1.0 → step1 = 1, step2 = 1 → 1 - 1 - 1 = -1
    set(frame, Shape::TongueOut, 1.0f);
    FGB_CHECK(std::fabs(value_of("TongueSteps", ctx, found) - (-1.0f)) < 1e-4f);
}

FGB_TEST(v1_sranipal_table_is_dense) {
    // 37 个名字都必须能查到值，且顺序与枚举一致
    FGB_CHECK(kSRanipalCount == 37);
    FaceFrame frame = make_frame();
    const EvalContext ctx{frame};
    for (std::size_t i = 0; i < kSRanipalCount; ++i) {
        const auto s = static_cast<SRanipalShape>(i);
        FGB_CHECK(!sranipal_name(s).empty());
        const float v = sranipal_value(s, ctx);
        FGB_CHECK(v >= -2.0f && v <= 2.0f);
    }
    FGB_CHECK(sranipal_name(SRanipalShape::JawRight) == "JawRight");
    FGB_CHECK(sranipal_name(SRanipalShape::TongueDownLeftMorph) == "TongueDownLeftMorph");
}

// ---------------------------------------------------------------------------
// 地址匹配
// ---------------------------------------------------------------------------

FGB_TEST(matches_tail_prefers_versioned_segment) {
    // v2 逻辑名匹配 FT/v2/<名>
    FGB_CHECK(ParamRouter::matches_tail("/avatar/parameters/FT/v2/EyeLidLeft", "v2/EyeLidLeft"));
    FGB_CHECK(ParamRouter::matches_tail("/avatar/parameters/v2/EyeLidLeft", "v2/EyeLidLeft"));
    FGB_CHECK(
        ParamRouter::matches_tail("/avatar/parameters/EchoFT/v2/MouthPress", "v2/MouthPress"));

    // legacy 逻辑名绝不能匹配 v2 地址，否则两代会抢同一个地址
    FGB_CHECK(!ParamRouter::matches_tail("/avatar/parameters/FT/v2/EyeLidLeft", "EyeLidLeft"));
    FGB_CHECK(!ParamRouter::matches_tail("/avatar/parameters/v2/EyeLidLeft", "EyeLidLeft"));

    // 裸地址仍是 legacy 的合法目标
    FGB_CHECK(ParamRouter::matches_tail("/avatar/parameters/EyeLidLeft", "EyeLidLeft"));

    // 二进制参数有数字后缀，不该被基名匹配
    FGB_CHECK(!ParamRouter::matches_tail("/avatar/parameters/FT/v2/MouthPress1", "v2/MouthPress"));

    FGB_CHECK(!ParamRouter::matches_tail("", "EyeLidLeft"));
    FGB_CHECK(!ParamRouter::matches_tail("/avatar/parameters/", "EyeLidLeft"));
}

// ---------------------------------------------------------------------------
// 头像配置解析
// ---------------------------------------------------------------------------

FGB_TEST(parse_avatar_json_extracts_input_params) {
    const char* json = R"({
      "id": "avtr_test",
      "name": "测试头像",
      "parameters": [
        { "name": "FT/v2/EyeLidLeft",
          "input": { "address": "/avatar/parameters/FT/v2/EyeLidLeft", "type": "Float" },
          "output": { "address": "/avatar/parameters/FT/v2/EyeLidLeft", "type": "Float" } },
        { "name": "FT/v2/EyeWidenToggle",
          "input": { "address": "/avatar/parameters/FT/v2/EyeWidenToggle", "type": "Bool" },
          "output": { "address": "/avatar/parameters/FT/v2/EyeWidenToggle", "type": "Bool" } },
        { "name": "VRCEmote",
          "input": { "address": "/avatar/parameters/VRCEmote", "type": "Int" } }
      ]
    })";

    AvatarConfig cfg;
    FGB_CHECK(parse_avatar_json(json, cfg));
    FGB_CHECK(cfg.id == "avtr_test");
    FGB_CHECK(cfg.name == "测试头像");

    // Int 不参与：OSC 里我们要么写 float 要么写 bool
    FGB_CHECK(cfg.params.size() == 2);
    FGB_CHECK(cfg.params[0].address == "/avatar/parameters/FT/v2/EyeLidLeft");
    FGB_CHECK(cfg.params[0].kind == ParamKind::Float);
    FGB_CHECK(cfg.params[1].kind == ParamKind::Bool);
}

FGB_TEST(parse_avatar_json_rejects_garbage) {
    AvatarConfig cfg;
    FGB_CHECK(!parse_avatar_json("{}", cfg));
    FGB_CHECK(!parse_avatar_json("not json at all", cfg));
}

FGB_TEST(router_binds_declared_addresses) {
    AvatarConfig cfg;
    cfg.params.push_back({"/avatar/parameters/FT/v2/EyeLidLeft", ParamKind::Float});
    cfg.params.push_back({"/avatar/parameters/JawOpen", ParamKind::Float});

    ParamRouter router;
    router.bind(cfg);
    FGB_CHECK(router.bound_to_avatar());
    FGB_CHECK(router.total() > 0);
    FGB_CHECK(router.matched() == 2);

    bool found = false;
    const std::size_t lid = flat_index_of(kV2CompositeGroup, "EyeLidLeft", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(lid) == "/avatar/parameters/FT/v2/EyeLidLeft");

    // 头像没声明的参数必须留空，否则会往不存在的地址刷包
    const std::size_t smile =
        flat_index_of(kV2CompositeGroup, "MouthSmileLeft", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(smile).empty());

    // legacy 的 JawOpen 只有裸地址才该被绑定；v2 的 JawOpen 对应 FT/v2/JawOpen
    const std::size_t legacy_jaw = flat_index_of(kV1Group, "JawOpen", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(legacy_jaw) == "/avatar/parameters/JawOpen");

    const std::size_t v2_jaw = flat_index_of(kV2BaseGroup, "JawOpen", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(v2_jaw).empty());
}

FGB_TEST(router_fallback_prefix) {
    ParamRouter router;
    router.use_fallback("FT/v2/");
    FGB_CHECK(!router.bound_to_avatar());

    bool found = false;
    const std::size_t lid = flat_index_of(kV2CompositeGroup, "EyeLidLeft", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(lid) == "/avatar/parameters/FT/v2/EyeLidLeft");

    // v1 组回退时不带前缀
    const std::size_t jaw = flat_index_of(kV1Group, "JawOpen", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(jaw) == "/avatar/parameters/JawOpen");
}

// ---------------------------------------------------------------------------
// binary 参数
// ---------------------------------------------------------------------------

FGB_TEST(match_binary_tail_extracts_index) {
    int index = 0;
    FGB_CHECK(ParamRouter::match_binary_tail("/avatar/parameters/FT/v2/JawOpen4", "v2/JawOpen",
                                            index));
    FGB_CHECK(index == 4);

    FGB_CHECK(
        ParamRouter::match_binary_tail("/avatar/parameters/v2/MouthPress16", "v2/MouthPress", index));
    FGB_CHECK(index == 16);

    // 没有数字后缀、或者基名对不上，都不算
    FGB_CHECK(!ParamRouter::match_binary_tail("/avatar/parameters/FT/v2/JawOpen", "v2/JawOpen",
                                              index));
    FGB_CHECK(!ParamRouter::match_binary_tail("/avatar/parameters/FT/v2/JawForward4", "v2/JawOpen",
                                              index));

    // legacy 名不能匹配 v2 的二进制参数（与 matches_tail 同一条规则）
    FGB_CHECK(!ParamRouter::match_binary_tail("/avatar/parameters/FT/v2/JawOpen4", "JawOpen",
                                              index));
}

FGB_TEST(binary_bit_quantizes_by_declared_width) {
    // 3 位 = 8 级。0.5 → 4 → 100b：只有 shift=2 置位
    FGB_CHECK(!binary_bit(0.5f, 0, 3, false));
    FGB_CHECK(!binary_bit(0.5f, 1, 3, false));
    FGB_CHECK(binary_bit(0.5f, 2, 3, false));

    // 0.25 → 2 → 010b
    FGB_CHECK(!binary_bit(0.25f, 0, 3, false));
    FGB_CHECK(binary_bit(0.25f, 1, 3, false));
    FGB_CHECK(!binary_bit(0.25f, 2, 3, false));

    // 0 → 全灭
    for (std::uint8_t s = 0; s < 3; ++s) {
        FGB_CHECK(!binary_bit(0.0f, s, 3, false));
    }
}

FGB_TEST(binary_bit_full_scale_sets_every_bit) {
    // 1.0 不能走量化：8 * 1.0 = 8 会落到第 4 位，而头像只声明了 3 位
    for (std::uint8_t s = 0; s < 3; ++s) {
        FGB_CHECK(binary_bit(1.0f, s, 3, false));
        FGB_CHECK(binary_bit(0.999999f, s, 3, false));
    }
}

FGB_TEST(binary_bit_negative_needs_symbol_param) {
    // 没有 <名>Negative 时负值整位归零，而不是取绝对值
    FGB_CHECK(!binary_bit(-0.5f, 2, 3, false));

    // 有符号位时按绝对值编码，符号单独走 Negative
    FGB_CHECK(binary_bit(-0.5f, 2, 3, true));
}

FGB_TEST(router_builds_binary_targets) {
    AvatarConfig cfg;
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawOpen1", ParamKind::Bool});
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawOpen2", ParamKind::Bool});
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawOpen4", ParamKind::Bool});
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawOpenNegative", ParamKind::Bool});
    // 非 2 的幂，VRCFT 会丢弃
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawOpen3", ParamKind::Bool});

    ParamRouter router;
    router.bind(cfg);
    FGB_CHECK(router.binary_param_count() == 1);

    bool found = false;
    const std::size_t jaw = flat_index_of(kV2BaseGroup, "JawOpen", ParamKind::Float, found);
    FGB_CHECK(found);

    // 该参数应产生 3 个二进制位 + 1 个符号位，没有 float 目标
    std::size_t bits = 0;
    std::size_t neg  = 0;
    std::size_t flat = 0;
    for (const auto& t : router.targets()) {
        if (t.entry == nullptr) {
            ++flat;
            continue;
        }
        if (t.address.find("JawOpen") != std::string::npos) {
            if (t.kind == OutputTarget::Kind::BinaryBit) {
                ++bits;
                FGB_CHECK(t.bit_count == 3);
                FGB_CHECK(t.has_negative);
            } else if (t.kind == OutputTarget::Kind::Negative) {
                ++neg;
            }
        }
    }
    FGB_CHECK(bits == 3);
    FGB_CHECK(neg == 1);

    // 主地址仍为空（头像没声明 float 版本）
    FGB_CHECK(router.address(jaw).empty());
}

// 二进制参数没有主地址，但确实在发：显示层必须按 bound() 判断，
// 否则界面上会把这些参数标成"未绑定"（用户看到的就是"这个参数没有输出"）。
FGB_TEST(router_binary_only_param_counts_as_bound) {
    AvatarConfig cfg;
    cfg.params.push_back({"/avatar/parameters/EchoFT/v2/PupilDilation1", ParamKind::Bool});
    cfg.params.push_back({"/avatar/parameters/EchoFT/v2/PupilDilation2", ParamKind::Bool});
    cfg.params.push_back({"/avatar/parameters/EchoFT/v2/PupilDilation4", ParamKind::Bool});

    ParamRouter router;
    router.bind(cfg);

    bool found = false;
    const std::size_t pupil =
        flat_index_of(kV2CompositeGroup, "PupilDilation", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(pupil).empty()); // 没有主地址
    FGB_CHECK(router.bound(pupil));           // 但确实是绑定的

    const auto targets = router.targets_of(pupil);
    FGB_CHECK(targets.size() == 3);
    for (const auto& t : targets) {
        FGB_CHECK(t.kind == OutputTarget::Kind::BinaryBit);
        FGB_CHECK(t.bit_count == 3);
        FGB_CHECK(t.address.find("PupilDilation") != std::string::npos);
    }

    // 头像没声明的参数既没有目标也不算绑定
    const std::size_t smile =
        flat_index_of(kV2CompositeGroup, "MouthSmileLeft", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(!router.bound(smile));
    FGB_CHECK(router.targets_of(smile).empty());
}

FGB_TEST(router_bound_matches_primary_and_negative) {
    AvatarConfig cfg;
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawX", ParamKind::Float});
    cfg.params.push_back({"/avatar/parameters/FT/v2/JawXNegative", ParamKind::Bool});

    ParamRouter router;
    router.bind(cfg);

    bool found = false;
    const std::size_t jawx = flat_index_of(kV2CompositeGroup, "JawX", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.bound(jawx));

    // 主参数 + 符号位：两条目标，顺序固定（主在前）
    const auto targets = router.targets_of(jawx);
    FGB_CHECK(targets.size() == 2);
    FGB_CHECK(targets[0].kind == OutputTarget::Kind::Float);
    FGB_CHECK(targets[0].address == "/avatar/parameters/FT/v2/JawX");
    FGB_CHECK(targets[0].has_negative);
    FGB_CHECK(targets[1].kind == OutputTarget::Kind::Negative);
    FGB_CHECK(targets[1].address == "/avatar/parameters/FT/v2/JawXNegative");

    // 每个参数的区间必须连续且不重叠：所有 bound() 为真的参数目标数之和 == targets().size()
    std::size_t total = 0;
    std::size_t bound_count = 0;
    for (std::size_t i = 0; i < router.total(); ++i) {
        if (router.bound(i)) {
            total += router.targets_of(i).size();
            ++bound_count;
        }
    }
    FGB_CHECK(total == router.targets().size());
    FGB_CHECK(bound_count == router.param_count());
}

FGB_TEST(router_fallback_marks_every_param_bound) {
    // 没有头像参数表时按固定前缀拼地址，此时全部参数都有目标
    ParamRouter router;
    router.use_fallback("FT/v2/");
    FGB_CHECK(router.param_count() == 0); // 这条路径不算"命中头像"
    for (std::size_t i = 0; i < router.total(); ++i) {
        FGB_CHECK(router.bound(i));
        FGB_CHECK(!router.address(i).empty());
        FGB_CHECK(router.targets_of(i).size() == 1);
    }
}

// ---------------------------------------------------------------------------
// 当前头像识别
// ---------------------------------------------------------------------------

FGB_TEST(parse_avatar_id_from_log_takes_the_last) {
    const char* log =
        "2026.10.29 01:00:00 Debug - [Behaviour] Loading avatar for someone\r\n"
        "2026.10.29 01:00:05 Debug -  Saving Avatar Data:avtr_11111111-1111-1111-1111-111111111111\r\n"
        "2026.10.29 01:05:00 Debug -  Saving Avatar Data:avtr_a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d\r\n";

    std::string id;
    FGB_CHECK(parse_avatar_id_from_log(log, id));
    // 头像换过之后，只有最后一条代表当下
    FGB_CHECK(id == "avtr_a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d");
}

FGB_TEST(parse_avatar_id_from_log_rejects_junk) {
    std::string id;
    FGB_CHECK(!parse_avatar_id_from_log("nothing here", id));
    // 标记后面不是合法 ID（长度不够 / 字符非法）
    FGB_CHECK(!parse_avatar_id_from_log("Saving Avatar Data:avtr_xyz", id));
    FGB_CHECK(!parse_avatar_id_from_log("Saving Avatar Data:local:alice", id));
}

FGB_TEST(v1_and_v2_pupil_dilation_uses_normalized_value) {
    FaceFrame frame = make_frame();
    frame.eyes.left.pupilDiameterMm  = 6.0f;
    frame.eyes.right.pupilDiameterMm = 6.0f;
    frame.eyes.left.pupilDilation    = 0.3f;
    frame.eyes.right.pupilDilation   = 0.5f;
    const EvalContext ctx{frame};

    bool found = false;
    FGB_CHECK(std::fabs(value_of("PupilDilation", ctx, found) - 0.4f) < 1e-5f);
    FGB_CHECK(found);
    FGB_CHECK(std::fabs(value_of("EyesDilation", ctx, found) - 0.4f) < 1e-5f);
    FGB_CHECK(found);
}

FGB_TEST(v1_eye_gaze_respects_custom_full_scale_deg) {
    FaceFrame frame = make_frame();
    frame.eyes.left.gazePitchYawDeg  = {0.0f, 15.0f};
    frame.eyes.right.gazePitchYawDeg = {0.0f, 15.0f};
    const EvalContext ctx{frame, 45.0f};

    bool found = false;
    FGB_CHECK(std::fabs(value_of("LeftEyeX", ctx, found) - (15.0f / 45.0f)) < 1e-5f);
    FGB_CHECK(found);
    FGB_CHECK(std::fabs(value_of("EyesX", ctx, found) - (15.0f / 45.0f)) < 1e-5f);
    FGB_CHECK(found);
}

FGB_TEST(router_fallback_honors_custom_v2_prefix_and_clear_resets_count) {
    ParamRouter router;
    router.use_fallback("Custom/v2/");
    bool found = false;
    const std::size_t v2_jaw = flat_index_of(kV2BaseGroup, "JawOpen", ParamKind::Float, found);
    FGB_CHECK(found);
    FGB_CHECK(router.address(v2_jaw) == "/avatar/parameters/Custom/v2/JawOpen");

    AvatarConfig cfg;
    cfg.params.push_back({"/avatar/parameters/FT/v2/EyeLidLeft", ParamKind::Float});
    router.bind(cfg);
    FGB_CHECK(router.param_count() == 1);
    router.clear();
    FGB_CHECK(router.param_count() == 0);
}
