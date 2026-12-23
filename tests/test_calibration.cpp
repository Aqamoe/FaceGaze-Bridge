#include "capture/capture_file.hpp"
#include "config/ini.hpp"
#include "core/process/one_euro.hpp"
#include "params/calibration.hpp"
#include "params/preview_tap.hpp"
#include "vrcft/update_data.hpp"

#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

using namespace fgb;
using namespace fgb::params;

namespace {

void put_f32(std::byte* p, float v) { std::memcpy(p, &v, sizeof(v)); }
void put_i32(std::byte* p, std::int32_t v) { std::memcpy(p, &v, sizeof(v)); }

std::string temp_path(const char* name) {
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / "fgb-tests";
    std::filesystem::create_directories(dir, ec);
    return (dir / name).string();
}

// 一条只填了 JawOpen 的 ReplyUpdate body
std::array<std::byte, capture::kPayloadSize> body_with_jaw(float jaw) {
    std::array<std::byte, capture::kPayloadSize> body{};
    put_i32(body.data(), static_cast<std::int32_t>(vrcft::kUpdateStructSize));
    std::byte* fields = body.data() + 4;
    // 眼球四组：填充有效值，避免整帧被判为"无数据"
    put_f32(fields + 4 * 4, 3.0f);  // left_pupil_mm
    put_f32(fields + 4 * 5, 1.0f);  // left_openness
    put_f32(fields + 4 * 8, 3.0f);  // right_pupil_mm
    put_f32(fields + 4 * 9, 1.0f);  // right_openness
    put_f32(fields + 4 * 16 + 4 * index_of(Shape::JawOpen), jaw);
    return body;
}

void write_capture(const std::string& path, float jaw_value, int frames) {
    capture::Writer writer;
    writer.open(path);
    const auto body = body_with_jaw(jaw_value);
    for (int i = 0; i < frames; ++i) {
        writer.write(static_cast<std::uint64_t>(i) * 10'000'000ULL, body.data(), body.size());
    }
    writer.close();
}

} // namespace

// ---------------------------------------------------------------------------
// One Euro
// ---------------------------------------------------------------------------

FGB_TEST(one_euro_first_sample_passes_through) {
    // 首个样本必须直接采用，否则开机时所有表情会从 0 慢慢"长"出来
    OneEuroFilter filter;
    FGB_CHECK(std::fabs(filter.filter(0.8f) - 0.8f) < 1e-6f);
}

FGB_TEST(one_euro_smooths_a_step) {
    OneEuroFilter filter;
    filter.filter(0.0f);
    // 阶跃之后第一拍不该直接到 1.0
    const float first = filter.filter(1.0f);
    FGB_CHECK(first > 0.0f);
    FGB_CHECK(first < 1.0f);

    // 保持住之后要收敛到 1.0
    float last = first;
    for (int i = 0; i < 200; ++i) {
        last = filter.filter(1.0f);
    }
    FGB_CHECK(std::fabs(last - 1.0f) < 1e-3f);
}

FGB_TEST(one_euro_rejects_nan) {
    OneEuroFilter filter;
    FGB_CHECK(filter.filter(std::nanf("")) == 0.0f);
}

FGB_TEST(face_filter_applies_to_shapes_and_eyes) {
    FaceFilter filter;
    FaceFrame frame;
    frame.add_channel(channel::kExpression);
    frame.set_shape(Shape::JawOpen, 1.0f);
    frame.eyes.left.valid    = true;
    frame.eyes.left.openness = 0.0f;

    filter.process(frame); // 首帧透传
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 1.0f) < 1e-6f);

    frame.set_shape(Shape::JawOpen, 0.0f);
    frame.eyes.left.openness = 1.0f;
    filter.process(frame);
    // 有平滑，就不会一步到位
    FGB_CHECK(frame.shapes[index_of(Shape::JawOpen)] > 0.0f);
    FGB_CHECK(frame.eyes.left.openness < 1.0f);
}

// ---------------------------------------------------------------------------
// 校准
// ---------------------------------------------------------------------------

FGB_TEST(calibration_applier_remaps_range) {
    CalibrationProfile profile;
    profile.shapes[index_of(Shape::JawOpen)].lo     = 0.2f;
    profile.shapes[index_of(Shape::JawOpen)].hi     = 0.6f;
    profile.shapes[index_of(Shape::JawOpen)].active = true;

    CalibrationApplier applier{profile};
    FaceFrame frame;

    frame.shapes[index_of(Shape::JawOpen)] = 0.2f;
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.0f) < 1e-5f);

    frame.shapes[index_of(Shape::JawOpen)] = 0.4f;
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.5f) < 1e-5f);

    frame.shapes[index_of(Shape::JawOpen)] = 0.9f; // 超出上限要夹住
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 1.0f) < 1e-5f);
}

FGB_TEST(calibration_leaves_uncalibrated_shapes_alone) {
    CalibrationApplier applier{CalibrationProfile{}};
    FaceFrame frame;
    frame.shapes[index_of(Shape::MouthCornerPullLeft)] = 0.37f;
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::MouthCornerPullLeft)] - 0.37f) < 1e-6f);
}

FGB_TEST(calibration_profile_roundtrip) {
    CalibrationProfile profile;
    profile.shapes[index_of(Shape::JawOpen)].lo     = 0.05f;
    profile.shapes[index_of(Shape::JawOpen)].hi     = 0.87f;
    profile.shapes[index_of(Shape::JawOpen)].active = true;
    profile.has_eye        = true;
    profile.eye_gain_y     = 1.3f;
    profile.eye_center_x   = 1.5f;

    const std::string path = temp_path("unit_calib.ini");
    FGB_CHECK(save_profile(path, profile));

    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK(loaded.active_shape_count() == 1);
    FGB_CHECK(std::fabs(loaded.shapes[index_of(Shape::JawOpen)].lo - 0.05f) < 1e-3f);
    FGB_CHECK(std::fabs(loaded.shapes[index_of(Shape::JawOpen)].hi - 0.87f) < 1e-3f);
    FGB_CHECK(loaded.has_eye);
    FGB_CHECK(std::fabs(loaded.eye_gain_y - 1.3f) < 1e-3f);
    FGB_CHECK(std::fabs(loaded.eye_center_x - 1.5f) < 1e-3f);
}

FGB_TEST(calibration_derive_from_two_captures) {
    const std::string neutral = temp_path("unit_neutral.fgbrec");
    const std::string express = temp_path("unit_express.fgbrec");
    write_capture(neutral, 0.10f, 20); // 放松时 JawOpen 稳定在 0.1
    write_capture(express, 0.90f, 20); // 夸张时到 0.9

    CalibrationProfile profile;
    std::string error;
    FGB_CHECK(derive_profile(neutral, express, profile, error));
    FGB_CHECK(error.empty());

    const ShapeRange& jaw = profile.shapes[index_of(Shape::JawOpen)];
    FGB_CHECK(jaw.active);
    FGB_CHECK(std::fabs(jaw.lo - 0.10f) < 1e-3f);
    FGB_CHECK(std::fabs(jaw.hi - 0.90f) < 1e-3f);
}

FGB_TEST(calibration_derive_skips_static_shapes) {
    // 两次录制里 MouthSmileLeft 都是 0，跨度不足，不该参与映射
    const std::string neutral = temp_path("unit_flat_a.fgbrec");
    const std::string express = temp_path("unit_flat_b.fgbrec");
    write_capture(neutral, 0.5f, 10);
    write_capture(express, 0.5f, 10);

    CalibrationProfile profile;
    std::string error;
    FGB_CHECK(derive_profile(neutral, express, profile, error));
    // JawOpen 两次一样 → 全部不激活
    FGB_CHECK(profile.active_shape_count() == 0);
}

FGB_TEST(calibration_derive_reports_missing_file) {
    CalibrationProfile profile;
    std::string error;
    FGB_CHECK(!derive_profile(temp_path("nope.fgbrec"), temp_path("nope2.fgbrec"), profile, error));
    FGB_CHECK(!error.empty());
}

// ---------------------------------------------------------------------------
// 校准预览取样（ADR-0021 P1）
// ---------------------------------------------------------------------------

FGB_TEST(preview_tap_is_off_until_enabled) {
    PreviewTap tap;
    FaceFrame frame;
    frame.sequence                                  = 42;
    frame.shapes[index_of(Shape::JawOpen)]          = 0.42f;

    // 校准页没开时不该取样：引擎热路径每次 tick 都跑，白拷一份没有意义
    tap.process(frame);
    PreviewFrame snapshot;
    const bool read_ok = tap.latest(snapshot);
    FGB_CHECK(!read_ok || !snapshot.valid);

    tap.set_enabled(true);
    tap.process(frame);
    FGB_CHECK(tap.latest(snapshot));
    FGB_CHECK(snapshot.valid);
    FGB_CHECK(snapshot.sequence == 42);
    FGB_CHECK(std::fabs(snapshot.shapes[index_of(Shape::JawOpen)] - 0.42f) < 1e-6f);
}

FGB_TEST(preview_tap_sees_value_before_calibration) {
    // 校准把 0.20..0.60 拉到 0..1，取样器必须仍看到原始 0.40
    CalibrationProfile profile;
    auto& range                                = profile.shapes[index_of(Shape::JawOpen)];
    range.lo                                   = 0.2f;
    range.hi                                   = 0.6f;
    range.active                               = true;

    PreviewTap tap;
    tap.set_enabled(true);
    CalibrationApplier applier{profile};

    FaceFrame frame;
    frame.shapes[index_of(Shape::JawOpen)] = 0.40f;
    // 顺序与引擎一致：先取样，再校准
    tap.process(frame);
    applier.process(frame);

    PreviewFrame snapshot;
    FGB_CHECK(tap.latest(snapshot));
    FGB_CHECK(std::fabs(snapshot.shapes[index_of(Shape::JawOpen)] - 0.40f) < 1e-6f);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.50f) < 1e-5f);
}

FGB_TEST(calibration_hot_swap_takes_effect_next_frame) {
    CalibrationApplier applier;
    FaceFrame frame;
    frame.shapes[index_of(Shape::JawOpen)] = 0.5f;
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.5f) < 1e-6f); // 默认透传

    // 界面拖滑杆：控制线程 set_profile，下一帧就生效（不重启引擎）
    CalibrationProfile profile;
    auto& range   = profile.shapes[index_of(Shape::JawOpen)];
    range.lo      = 0.5f;
    range.hi      = 1.0f;
    range.active  = true;
    applier.set_profile(profile);

    frame.shapes[index_of(Shape::JawOpen)] = 0.75f;
    applier.process(frame);
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.5f) < 1e-5f);
    FGB_CHECK(std::fabs(applier.profile().shapes[index_of(Shape::JawOpen)].hi - 1.0f) < 1e-6f);
}

FGB_TEST(calibration_profile_equality_ignores_inactive_numbers) {
    CalibrationProfile a;
    CalibrationProfile b;
    // 未激活的形状数值不参与比较：取消勾选后再改数值不算"有改动"
    a.shapes[index_of(Shape::JawOpen)].lo = 0.1f;
    FGB_CHECK(a == b);

    b.shapes[index_of(Shape::JawOpen)].active = true;
    FGB_CHECK(a != b);
}

FGB_TEST(calibration_atomic_save_keeps_previous_as_backup) {
    const std::string path = temp_path("atomic_calib.ini");
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + ".bak", ec);

    CalibrationProfile first;
    first.shapes[index_of(Shape::JawOpen)].lo     = 0.10f;
    first.shapes[index_of(Shape::JawOpen)].hi     = 0.90f;
    first.shapes[index_of(Shape::JawOpen)].active = true;

    std::string error;
    FGB_CHECK(save_profile_atomic(path, first, error));
    FGB_CHECK(error.empty());
    FGB_CHECK(std::filesystem::exists(path));

    CalibrationProfile second = first;
    second.shapes[index_of(Shape::JawOpen)].hi = 0.70f;
    FGB_CHECK(save_profile_atomic(path, second, error));

    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK(std::fabs(loaded.shapes[index_of(Shape::JawOpen)].hi - 0.70f) < 1e-3f);

    // 改错了要能拿回上一版：.bak 是第二道保险（第一道是「重新加载」）
    CalibrationProfile backup;
    FGB_CHECK(load_profile(path + ".bak", backup));
    FGB_CHECK(std::fabs(backup.shapes[index_of(Shape::JawOpen)].hi - 0.90f) < 1e-3f);

    // 临时文件不能留在磁盘上
    FGB_CHECK(!std::filesystem::exists(path + ".tmp"));
}

FGB_TEST(calibration_atomic_save_can_skip_backup_rotation) {
    // 自动保存（ADR-0055）每次都轮转 .bak 的话，"上一次手动保存前的样子"会被
    // "一秒前的自己"冲掉；rotate_backup=false 时必须保留原来那份 .bak。
    const std::string path = temp_path("auto_calib.ini");
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + ".bak", ec);

    CalibrationProfile manual;
    manual.shapes[index_of(Shape::JawOpen)].lo     = 0.10f;
    manual.shapes[index_of(Shape::JawOpen)].hi     = 0.90f;
    manual.shapes[index_of(Shape::JawOpen)].active = true;

    std::string error;
    FGB_CHECK(save_profile_atomic(path, manual, error));
    // 手动保存一次，制造出"上一版"
    CalibrationProfile saved = manual;
    saved.shapes[index_of(Shape::JawOpen)].hi = 0.80f;
    FGB_CHECK(save_profile_atomic(path, saved, error));

    CalibrationProfile autosaved = manual;
    autosaved.shapes[index_of(Shape::JawOpen)].hi = 0.60f;
    FGB_CHECK(save_profile_atomic(path, autosaved, error, {}, /*rotate_backup=*/false));

    // 正式档案是最新的那份
    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK(std::fabs(loaded.shapes[index_of(Shape::JawOpen)].hi - 0.60f) < 1e-3f);
    // .bak 还是手动保存前那次（0.90），没被自动保存覆盖成 0.80
    CalibrationProfile backup;
    FGB_CHECK(load_profile(path + ".bak", backup));
    FGB_CHECK(std::fabs(backup.shapes[index_of(Shape::JawOpen)].hi - 0.90f) < 1e-3f);
}

// ---------------------------------------------------------------------------
// 命名存档
// ---------------------------------------------------------------------------

FGB_TEST(calibration_archive_roundtrip_lists_and_overwrites) {
    const std::filesystem::path dir = temp_path("archive-dir");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    CalibrationProfile stored;
    stored.shapes[index_of(Shape::JawOpen)].lo     = 0.12f;
    stored.shapes[index_of(Shape::JawOpen)].hi     = 0.88f;
    stored.shapes[index_of(Shape::JawOpen)].active = true;
    stored.eyelid_gain                             = 1.4f;
    stored.has_eye                                 = true;
    stored.eye_gain_x                              = 1.6f;

    // 中文名：Windows 上路径必须按 UTF-8 转宽字符，否则这里会抛 std::filesystem_error
    const std::string name = "夜间 直播";
    std::string error;
    FGB_CHECK(save_calibration_archive(dir, name, stored, error));
    FGB_CHECK(error.empty());

    std::vector<CalibrationArchive> archives;
    FGB_CHECK(list_calibration_archives(dir, archives, error));
    FGB_CHECK(archives.size() == 1);
    if (archives.size() == 1) {
        FGB_CHECK(archives[0].name == name);
        CalibrationProfile loaded;
        std::string loaded_name;
        FGB_CHECK(load_calibration_archive(archives[0].path, loaded, loaded_name, error));
        FGB_CHECK(loaded_name == name);
        FGB_CHECK(loaded == stored);
    }

    // 同名覆盖：列表不新增，内容换成新的一套，旧内容进 .bak
    CalibrationProfile updated = stored;
    updated.shapes[index_of(Shape::JawOpen)].hi = 0.70f;
    FGB_CHECK(save_calibration_archive(dir, name, updated, error));
    FGB_CHECK(list_calibration_archives(dir, archives, error));
    FGB_CHECK(archives.size() == 1);
    if (archives.size() == 1) {
        CalibrationProfile loaded;
        std::string loaded_name;
        FGB_CHECK(load_calibration_archive(archives[0].path, loaded, loaded_name, error));
        FGB_CHECK_NEAR(loaded.shapes[index_of(Shape::JawOpen)].hi, 0.70f, 1e-3f);
        // 不能用 path::string()：CI runner 的 ANSI 代码页表示不了中文文件名，会抛
        // filesystem_error（ADR-0027）。路径拼接一律留在 path 类型上。
        std::filesystem::path backup = archives[0].path;
        backup += ".bak";
        FGB_CHECK(std::filesystem::exists(backup));
    }

    FGB_CHECK(delete_calibration_archive(dir, name, error));
    FGB_CHECK(list_calibration_archives(dir, archives, error));
    FGB_CHECK(archives.empty());
}

FGB_TEST(calibration_default_slot_sits_next_to_the_startup_profile) {
    // 「默认存档」自己的文件与启动镜像同目录、同主名加 -default（ADR-0054）：
    // 应用/新建命名存档只覆盖镜像，默认存档的调校靠这份文件活下来
    const std::filesystem::path base = temp_path("default-slot");
    const std::filesystem::path slot = calibration_default_slot_path(base / "calibration.ini");
    FGB_CHECK(slot != base / "calibration.ini");
    // 不能拿 path::string() 拼期望值：CI 的 ANSI 代码页表示不了中文路径（ADR-0027）
    FGB_CHECK(slot.parent_path() == base);
    FGB_CHECK(slot.filename() == std::filesystem::path{"calibration-default.ini"});

    // --calibration 指到别处时槽位跟着走，不会写回用户的 %LOCALAPPDATA%
    const std::filesystem::path custom =
        calibration_default_slot_path(base / "夜间 直播.ini");
    FGB_CHECK(custom.parent_path() == base);
    FGB_CHECK(custom.filename() == std::filesystem::path{"夜间 直播-default.ini"});

    // 没有启动档案（极简测试环境）时没有槽位可算
    FGB_CHECK(calibration_default_slot_path({}).empty());
}

FGB_TEST(calibration_archive_rejects_bad_name_and_skips_broken_files) {
    const std::filesystem::path dir = temp_path("archive-bad-name");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    std::string error;
    FGB_CHECK(!save_calibration_archive(dir, "a/b", CalibrationProfile{}, error));
    FGB_CHECK(!error.empty());

    // 手改坏的文件不该让整个存档列表消失，也不该被当成一份可用存档
    {
        std::FILE* file = std::fopen((dir / "broken.ini").string().c_str(), "wb");
        if (file != nullptr) {
            std::fputs("[eye\nactive = maybe\n", file);
            std::fclose(file);
        }
    }
    std::vector<CalibrationArchive> archives;
    FGB_CHECK(list_calibration_archives(dir, archives, error) || !error.empty());
    FGB_CHECK(archives.empty());

    // 没存过档的目录不是错误
    std::filesystem::remove_all(dir, ec);
    FGB_CHECK(list_calibration_archives(dir, archives, error));
    FGB_CHECK(error.empty());
    FGB_CHECK(archives.empty());
}

// ---------------------------------------------------------------------------
// 导入 / 导出（ADR-0050）
// ---------------------------------------------------------------------------

FGB_TEST(calibration_import_roundtrips_an_exported_file) {
    const std::filesystem::path file = temp_path("exported-calib.ini");
    std::error_code ec;
    std::filesystem::remove(file, ec);
    std::filesystem::remove(std::filesystem::path{file}.concat(".bak"), ec);

    CalibrationProfile original;
    original.shapes[index_of(Shape::JawOpen)].lo     = 0.18f;
    original.shapes[index_of(Shape::JawOpen)].hi     = 0.82f;
    original.shapes[index_of(Shape::JawOpen)].active = true;
    original.shapes[index_of(Shape::MouthCornerPullLeft)].active = false;
    original.eyelid_gain                                    = 1.35f;
    original.has_eye                                        = true;
    original.eye_gain_x                                     = 1.2f;
    // 自定义曲线也要过一遍：导出文件是给人看/给人转发的，丢了曲线就成了另一个效果
    original.shapes[index_of(Shape::JawOpen)].curve         = kCurveCustomBase;
    original.custom_curves[0].count                         = 4;
    original.custom_curves[0].points[0]                     = {0.0f, 0.0f};
    original.custom_curves[0].points[1]                     = {0.25f, 0.1f};
    original.custom_curves[0].points[2]                     = {0.75f, 0.9f};
    original.custom_curves[0].points[3]                     = {1.0f, 1.0f};

    std::string error;
    FGB_CHECK(save_profile_atomic(file, original, error, "探针 导出"));
    FGB_CHECK(error.empty());

    CalibrationProfile imported;
    FGB_CHECK(import_profile_file(file, imported, error));
    FGB_CHECK(error.empty());
    FGB_CHECK(imported == original);
}

FGB_TEST(calibration_import_rejects_files_that_are_not_profiles) {
    std::string error;

    CalibrationProfile out;
    FGB_CHECK(!import_profile_file(temp_path("no-such-file.ini"), out, error));
    FGB_CHECK(!error.empty());

    // 空文件：导入一个空文件等于悄悄把校准清空，必须拒绝
    const std::filesystem::path empty = temp_path("empty-calib.ini");
    { std::FILE* file = std::fopen(empty.string().c_str(), "wb"); FGB_CHECK(file != nullptr); if (file) std::fclose(file); }
    error.clear();
    FGB_CHECK(!import_profile_file(empty, out, error));
    FGB_CHECK(!error.empty());

    // 别的 json / ini 也不能被当成校准：读不懂就失败，不能"零个形状也算成功"
    const std::filesystem::path other = temp_path("not-calib.ini");
    {
        std::FILE* file = std::fopen(other.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("[outputs]\nport = 9000\n", file);
            std::fclose(file);
        }
    }
    error.clear();
    FGB_CHECK(!import_profile_file(other, out, error));
    FGB_CHECK(!error.empty());
}

// ---------------------------------------------------------------------------
// 眼睑增益（ADR-0038）
// ---------------------------------------------------------------------------

FGB_TEST(calibration_eyelid_gain_scales_openness) {
    CalibrationProfile profile;
    profile.eyelid_gain = 1.375f;

    CalibrationApplier applier{profile};
    FaceFrame frame;
    frame.eyes.left.openness  = 0.72f;
    frame.eyes.right.openness = 0.40f;
    applier.process(frame);

    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.99f, 1e-3f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 0.55f, 1e-3f);

    // 零点必须不动：闭眼乘任何增益都还是闭眼，换成加偏移就会留一条缝
    frame.eyes.left.openness  = 0.0f;
    frame.eyes.right.openness = 0.0f;
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.0f, 1e-6f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 0.0f, 1e-6f);

    // 超过 1 要夹住，不能把 openness 塞到 1.24 去污染下游
    frame.eyes.left.openness  = 0.90f;
    frame.eyes.right.openness = 0.90f;
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 1.0f, 1e-6f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 1.0f, 1e-6f);
}

FGB_TEST(calibration_eyelid_gain_default_is_passthrough) {
    CalibrationProfile profile; // eyelid_gain 默认 1.0
    CalibrationApplier applier{profile};
    FaceFrame frame;
    frame.eyes.left.openness = 0.63f;
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.63f, 1e-6f);
}

FGB_TEST(calibration_eyelid_lo_removes_closed_offset) {
    // 实测硬件在闭眼时报 0.10 而不是 0：只乘增益消不掉，必须先扣基线
    CalibrationProfile profile;
    profile.eyelid_lo   = 0.10f;
    profile.eyelid_gain = 1.44f;

    CalibrationApplier applier{profile};
    FaceFrame frame;

    frame.eyes.left.openness  = 0.10f;
    frame.eyes.right.openness = 0.08f; // 比基线还低也不能翻成负数
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.0f, 1e-5f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 0.0f, 1e-5f);

    // 正常睁眼 0.72 → (0.72-0.10)/0.90 × 1.44 = 0.992
    frame.eyes.left.openness = 0.72f;
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.992f, 2e-3f);

    // 只扣基线、不放大（gain 留在 1.0）也要是对的：用户可能分两步调
    profile.eyelid_gain      = 1.0f;
    CalibrationApplier bare{profile};
    frame.eyes.left.openness = 0.72f;
    bare.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.6889f, 2e-3f);
}

FGB_TEST(calibration_eyelid_sep_restores_the_wink_difference) {
    // 实测模块在 wink 时把 0.76/0.10 压成 0.48/0.30，差异只剩 27%
    CalibrationProfile profile;
    profile.eyelid_sep = 3.7f;

    CalibrationApplier applier{profile};
    FaceFrame frame;
    frame.eyes.left.openness  = 0.48f;
    frame.eyes.right.openness = 0.30f;
    applier.process(frame);

    // mid = 0.39, half = 0.09 × 3.7 = 0.333
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.723f, 2e-3f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 0.057f, 2e-3f);
}

FGB_TEST(calibration_eyelid_sep_leaves_symmetric_input_alone) {
    // 正常睁眼、普通眯眼都是左右对称的，分离系数必须完全不碰它们
    CalibrationProfile profile;
    profile.eyelid_sep = 4.0f;

    CalibrationApplier applier{profile};
    FaceFrame frame;
    frame.eyes.left.openness  = 0.70f;
    frame.eyes.right.openness = 0.70f;
    applier.process(frame);
    FGB_CHECK_NEAR(frame.eyes.left.openness, 0.70f, 1e-6f);
    FGB_CHECK_NEAR(frame.eyes.right.openness, 0.70f, 1e-6f);
}

FGB_TEST(calibration_eyelid_gain_roundtrips_and_marks_dirty) {
    const std::string path = temp_path("eyelid_gain.ini");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    CalibrationProfile profile;
    profile.eyelid_gain = 1.37f;
    profile.eyelid_lo   = 0.10f;
    profile.eyelid_sep  = 3.7f;
    FGB_CHECK(save_profile(path, profile));

    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK_NEAR(loaded.eyelid_gain, 1.37f, 1e-3f);
    FGB_CHECK_NEAR(loaded.eyelid_lo, 0.10f, 1e-3f);
    FGB_CHECK_NEAR(loaded.eyelid_sep, 3.7f, 1e-2f);

    // 只改眼睑增益也要能触发"未保存"提示
    loaded.eyelid_gain = 1.2f;
    FGB_CHECK(loaded != profile);

    // 手改档案写成离谱的值要被夹住，否则所有眼睛永远闭着
    {
        std::FILE* file = std::fopen(path.c_str(), "wb");
        FGB_CHECK(file != nullptr);
        std::fputs("[eye]\neyelid_gain = 40.0\n", file);
        std::fclose(file);
    }
    CalibrationProfile clamped;
    FGB_CHECK(load_profile(path, clamped));
    FGB_CHECK(clamped.eyelid_gain <= 4.0f);
}

// ---------------------------------------------------------------------------
// 映射曲线（ADR-0037）
// ---------------------------------------------------------------------------

FGB_TEST(curve_presets_hit_both_ends_and_stay_monotonic) {
    // 端点必须固定在 0 和 1：否则会出现"最高只到 0.8"这种没法解释的状态
    for (std::uint8_t id = 0; id < static_cast<std::uint8_t>(CurveKind::count); ++id) {
        FGB_CHECK_NEAR(apply_curve(nullptr, 0, id, 0.5f, 0.0f), 0.0f, 1e-5f);
        FGB_CHECK_NEAR(apply_curve(nullptr, 0, id, 0.5f, 1.0f), 1.0f, 1e-5f);

        // 单调不减：曲线一旦让表情反向，VRM 里的脸就会抽
        float prev = -1.0f;
        for (int i = 0; i <= 40; ++i) {
            const float t = static_cast<float>(i) / 40.0f;
            const float v = apply_curve(nullptr, 0, id, 0.5f, t);
            FGB_CHECK(v >= 0.0f);
            FGB_CHECK(v <= 1.0f);
            FGB_CHECK(v >= prev - 1e-5f);
            prev = v;
        }
    }
}

FGB_TEST(curve_ease_in_holds_back_small_motion) {
    // 缓入压住小动作、缓出放大轻动作：这是两条最容易用错的曲线，得钉住方向
    const auto ease_in  = static_cast<std::uint8_t>(CurveKind::ease_in);
    const auto ease_out = static_cast<std::uint8_t>(CurveKind::ease_out);
    const float linear  = apply_curve(nullptr, 0, 0, 0.5f, 0.3f);
    FGB_CHECK(apply_curve(nullptr, 0, ease_in, 0.5f, 0.3f) < linear);
    FGB_CHECK(apply_curve(nullptr, 0, ease_out, 0.5f, 0.3f) > linear);
}

FGB_TEST(curve_step_uses_a_narrow_band_not_a_hard_jump) {
    const auto step = static_cast<std::uint8_t>(CurveKind::step);
    FGB_CHECK_NEAR(apply_curve(nullptr, 0, step, 0.5f, 0.40f), 0.0f, 1e-5f);
    FGB_CHECK_NEAR(apply_curve(nullptr, 0, step, 0.5f, 0.60f), 1.0f, 1e-5f);
    const float mid = apply_curve(nullptr, 0, step, 0.5f, 0.5f);
    FGB_CHECK(mid > 0.0f);
    FGB_CHECK(mid < 1.0f);
}

FGB_TEST(curve_custom_is_smooth_monotone_and_passes_through_points) {
    CurveShape curve;
    curve.count    = 3;
    curve.points[0] = CurvePoint{0.0f, 0.0f};
    curve.points[1] = CurvePoint{0.5f, 0.9f};
    curve.points[2] = CurvePoint{1.0f, 1.0f};

    const auto id = static_cast<std::uint8_t>(kCurveCustomBase);

    // 穿过控制点：这是"拖到哪儿就是哪儿"的全部承诺
    FGB_CHECK_NEAR(apply_curve(&curve, 1, id, 0.5f, 0.5f), 0.9f, 2e-3f);
    FGB_CHECK_NEAR(apply_curve(&curve, 1, id, 0.5f, 0.0f), 0.0f, 1e-5f);
    FGB_CHECK_NEAR(apply_curve(&curve, 1, id, 0.5f, 1.0f), 1.0f, 1e-5f);

    // 单调、不过冲：面捕输出一旦局部反向，脸就会抽
    float prev = -1.0f;
    for (int i = 0; i <= 64; ++i) {
        const float v = apply_curve(&curve, 1, id, 0.5f, static_cast<float>(i) / 64.0f);
        FGB_CHECK(v >= prev - 1e-5f);
        FGB_CHECK(v >= -1e-5f);
        FGB_CHECK(v <= 1.0f + 1e-5f);
        prev = v;
    }

    // 控制点两侧的斜率必须连续——折线在这里会从 1.8 直接掉到 0.2，
    // 那正是"一段一段"的来源，也是这条曲线不做折线的原因
    const float h = 1e-3f;
    const float left  = (apply_curve(&curve, 1, id, 0.5f, 0.5f) -
                         apply_curve(&curve, 1, id, 0.5f, 0.5f - h)) / h;
    const float right = (apply_curve(&curve, 1, id, 0.5f, 0.5f + h) -
                         apply_curve(&curve, 1, id, 0.5f, 0.5f)) / h;
    FGB_CHECK(std::fabs(left - right) < 0.05f);

    // 指向不存在的槽：退回线性，而不是把这个形状吞成 0
    FGB_CHECK_NEAR(
        apply_curve(&curve, 1, static_cast<std::uint8_t>(kCurveCustomBase + 3), 0.5f, 0.4f), 0.4f,
        1e-5f);
}

FGB_TEST(curve_sanitize_anchors_ends_and_sorts_points) {
    CurveShape curve;
    curve.count    = 3;
    curve.points[0] = CurvePoint{0.8f, 0.2f}; // 乱序
    curve.points[1] = CurvePoint{0.1f, 0.7f};
    curve.points[2] = CurvePoint{0.4f, 1.6f}; // 越界

    sanitize_curve(curve);
    FGB_CHECK(curve.count >= 2);
    FGB_CHECK_NEAR(curve.points[0].x, 0.0f, 1e-5f);
    FGB_CHECK_NEAR(curve.points[0].y, 0.0f, 1e-5f);
    FGB_CHECK_NEAR(curve.points[curve.count - 1].x, 1.0f, 1e-5f);
    FGB_CHECK_NEAR(curve.points[curve.count - 1].y, 1.0f, 1e-5f);
    for (std::size_t i = 1; i < curve.count; ++i) {
        FGB_CHECK(curve.points[i].x > curve.points[i - 1].x);
        FGB_CHECK(curve.points[i].y >= 0.0f);
        FGB_CHECK(curve.points[i].y <= 1.0f);
    }
}

FGB_TEST(curve_profile_roundtrip_keeps_curves_and_custom_points) {
    const std::string path = temp_path("curve_calib.ini");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    CalibrationProfile profile;
    auto& jaw = profile.shapes[index_of(Shape::JawOpen)];
    jaw.lo     = 0.1f;
    jaw.hi     = 0.9f;
    jaw.active = true;
    jaw.curve  = static_cast<std::uint8_t>(CurveKind::smooth);

    auto& smile = profile.shapes[index_of(Shape::MouthCornerPullLeft)];
    smile.lo     = 0.05f;
    smile.hi     = 0.85f;
    smile.active = true;
    smile.curve  = static_cast<std::uint8_t>(kCurveCustomBase + 1);

    CurveShape custom;
    custom.count    = 3;
    custom.points[0] = CurvePoint{0.0f, 0.0f};
    custom.points[1] = CurvePoint{0.3f, 0.55f};
    custom.points[2] = CurvePoint{1.0f, 1.0f};
    profile.custom_curves[1] = custom;

    FGB_CHECK(save_profile(path, profile));

    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK(loaded.shapes[index_of(Shape::JawOpen)].curve ==
              static_cast<std::uint8_t>(CurveKind::smooth));
    FGB_CHECK(loaded.shapes[index_of(Shape::MouthCornerPullLeft)].curve ==
              static_cast<std::uint8_t>(kCurveCustomBase + 1));
    FGB_CHECK(loaded.custom_curves[1].count == 3);
    FGB_CHECK_NEAR(loaded.custom_curves[1].points[1].y, 0.55f, 1e-3f);

    // 曲线本身也要参与"有未保存改动"的判定：漏了它，拖完曲线点界面仍显示已保存
    CalibrationProfile touched = loaded;
    touched.custom_curves[1].points[1].y += 0.1f;
    FGB_CHECK(touched != loaded);
}

FGB_TEST(curve_legacy_profile_without_curve_column_loads_as_linear) {
    // 旧档案只有 lo hi 两段；新增的曲线字段缺省必须是线性，否则升级即改手感
    const std::string path = temp_path("legacy_calib.ini");
    {
        std::FILE* file = std::fopen(path.c_str(), "wb");
        FGB_CHECK(file != nullptr);
        std::fputs("[shapes]\nJawOpen = 0.2000 0.8000\n", file);
        std::fclose(file);
    }

    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    const ShapeRange& jaw = loaded.shapes[index_of(Shape::JawOpen)];
    FGB_CHECK(jaw.active);
    FGB_CHECK_NEAR(jaw.lo, 0.2f, 1e-4f);
    FGB_CHECK_NEAR(jaw.hi, 0.8f, 1e-4f);
    FGB_CHECK(jaw.curve == static_cast<std::uint8_t>(CurveKind::linear));
}


// 校准只改角度、不改方向，是历史 bug：面捕 look 参数读角度（已校准），
// VRSS 与方向字段读 gazeDirLocal（还是原始值）——同一只眼睛两套值。
// 方向必须由校准后的角度派生（ADR-0042 P0）。
FGB_TEST(calibration_keeps_gaze_direction_in_sync_with_angles) {
    FaceFrame frame            = FaceFrame::neutral();
    frame.eyes.left.gazeValid  = true;
    frame.eyes.right.gazeValid = true;
    for (EyeState* eye : {&frame.eyes.left, &frame.eyes.right}) {
        eye->gazePitchYawDeg = {5.0f, 10.0f};
        eye->gazeDirLocal    = pitch_yaw_deg_to_dir(5.0f, 10.0f);
    }

    CalibrationProfile profile;
    profile.has_eye      = true;
    profile.eye_gain_x   = 2.0f;
    profile.eye_gain_y   = 2.0f;
    profile.eye_center_x = 2.0f; // yaw 中心
    profile.eye_center_y = 1.0f; // pitch 中心

    CalibrationApplier applier(profile);
    applier.process(frame);

    const float expect_yaw   = (10.0f - 2.0f) * 2.0f;
    const float expect_pitch = (5.0f - 1.0f) * 2.0f;
    FGB_CHECK_NEAR(frame.eyes.left.gazePitchYawDeg.y, expect_yaw, 1e-3f);
    FGB_CHECK_NEAR(frame.eyes.left.gazePitchYawDeg.x, expect_pitch, 1e-3f);

    // 角度 → 方向 → 角度 必须是同一个值，否则两套消费端会打架
    const Vec2 back = dir_to_pitch_yaw_deg(frame.eyes.left.gazeDirLocal);
    FGB_CHECK_NEAR(back.y, expect_yaw, 1e-3f);
    FGB_CHECK_NEAR(back.x, expect_pitch, 1e-3f);
}

FGB_TEST(calibration_without_eye_block_leaves_direction_alone) {
    FaceFrame frame            = FaceFrame::neutral();
    frame.eyes.left.gazeValid  = true;
    frame.eyes.left.gazePitchYawDeg = {5.0f, 10.0f};
    frame.eyes.left.gazeDirLocal    = pitch_yaw_deg_to_dir(5.0f, 10.0f);
    const Vec3 before               = frame.eyes.left.gazeDirLocal;

    CalibrationProfile profile; // has_eye == false
    CalibrationApplier applier(profile);
    applier.process(frame);

    FGB_CHECK_NEAR(frame.eyes.left.gazeDirLocal.x, before.x, 1e-6f);
    FGB_CHECK_NEAR(frame.eyes.left.gazeDirLocal.y, before.y, 1e-6f);
    FGB_CHECK_NEAR(frame.eyes.left.gazeDirLocal.z, before.z, 1e-6f);
}

// 启动时给的参数（命令行 / settings.ini）必须活过第一帧。
//
// 曾经踩过：set_config() 只写了 config_，没同步 live_min_cutoff_/live_beta_，
// 第一帧 process() 判"面板把参数改成了默认值"，反而把启动参数覆盖掉——
// 表现就是"设置里明明存了，重启后仍显示 1.0"。
FGB_TEST(face_filter_keeps_configured_params_across_process) {
    OneEuroConfig config;
    config.min_cutoff = 0.7f;
    config.beta       = 0.9f;

    FaceFilter filter(config);
    FGB_CHECK(std::fabs(filter.min_cutoff() - 0.7f) < 1e-6f);
    FGB_CHECK(std::fabs(filter.beta() - 0.9f) < 1e-6f);

    FaceFrame frame;
    frame.shapes[index_of(Shape::JawOpen)] = 0.5f;
    filter.process(frame);

    // 跑过一帧之后仍然是启动时那一组
    FGB_CHECK(std::fabs(filter.min_cutoff() - 0.7f) < 1e-6f);
    FGB_CHECK(std::fabs(filter.beta() - 0.9f) < 1e-6f);
}

// 面板改滑杆仍然要生效：set_live_params 之后 config 要跟着走（不能被 set_config 反向吞回去）
FGB_TEST(face_filter_live_params_apply) {
    FaceFilter filter;
    filter.set_live_params(2.5f, 1.2f);
    FaceFrame frame;
    filter.process(frame);
    FGB_CHECK(std::fabs(filter.min_cutoff() - 2.5f) < 1e-6f);
    FGB_CHECK(std::fabs(filter.beta() - 1.2f) < 1e-6f);

    // 再跑一帧也不会自己跳回去
    filter.process(frame);
    FGB_CHECK(std::fabs(filter.min_cutoff() - 2.5f) < 1e-6f);
}

FGB_TEST(calibration_linkages_default_off_and_roundtrip) {
    CalibrationProfile profile;
    for (const LinkageSpec& spec : linkage_specs()) {
        FGB_CHECK(!(profile.*(spec.member)));
    }

    FaceFrame frame = FaceFrame::neutral();
    frame.shapes[index_of(Shape::CheekPuffLeft)] = 0.9f;
    frame.shapes[index_of(Shape::JawOpen)]        = 0.7f;
    CalibrationApplier off_applier(profile);
    off_applier.process(frame);
    FGB_CHECK_NEAR(frame.shapes[index_of(Shape::JawOpen)], 0.7f, 1e-6f);

    CalibrationProfile modified = profile;
    modified.link_puff_no_jaw_open = true;
    modified.link_blink_no_wide    = true;
    modified.link_open_to_wide     = true;
    FGB_CHECK(modified != profile);

    const std::string path = temp_path("unit_calib_linkages.ini");
    FGB_CHECK(save_profile(path, modified));
    CalibrationProfile loaded;
    FGB_CHECK(load_profile(path, loaded));
    FGB_CHECK(loaded == modified);
    FGB_CHECK(loaded.link_puff_no_jaw_open);
    FGB_CHECK(loaded.link_blink_no_wide);
    FGB_CHECK(loaded.link_open_to_wide);
    FGB_CHECK(!loaded.link_press_no_jaw_open);
    FGB_CHECK(!loaded.link_jaw_open_no_closed);
    FGB_CHECK(!loaded.link_pucker_no_smile);
    FGB_CHECK(!loaded.link_tongue_open_jaw);
}

FGB_TEST(calibration_linkages_suppress_and_couple_as_expected) {
    // 1. 鼓腮抑制张嘴与露齿
    {
        CalibrationProfile profile;
        profile.link_puff_no_jaw_open = true;
        CalibrationApplier applier(profile);

        FaceFrame frame = FaceFrame::neutral();
        frame.shapes[index_of(Shape::CheekPuffLeft)]     = 0.8f;
        frame.shapes[index_of(Shape::JawOpen)]           = 0.6f;
        frame.shapes[index_of(Shape::MouthUpperUpLeft)]  = 0.5f;
        frame.shapes[index_of(Shape::MouthLowerDownLeft)] = 0.4f;
        applier.process(frame);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::JawOpen)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::MouthUpperUpLeft)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::MouthLowerDownLeft)], 0.0f, 1e-5f);
    }

    // 2. 闭嘴/抿嘴抑制张嘴 与 张嘴抑制闭嘴 双向占优不互杀
    {
        CalibrationProfile profile;
        profile.link_press_no_jaw_open  = true;
        profile.link_jaw_open_no_closed = true;
        CalibrationApplier applier(profile);

        FaceFrame pressing = FaceFrame::neutral();
        pressing.shapes[index_of(Shape::MouthClosed)] = 0.8f;
        pressing.shapes[index_of(Shape::JawOpen)]     = 0.3f;
        applier.process(pressing);
        FGB_CHECK_NEAR(pressing.shapes[index_of(Shape::MouthClosed)], 0.8f, 1e-5f);
        FGB_CHECK_NEAR(pressing.shapes[index_of(Shape::JawOpen)], 0.0f, 1e-5f);

        FaceFrame talking = FaceFrame::neutral();
        talking.shapes[index_of(Shape::JawOpen)]        = 0.8f;
        talking.shapes[index_of(Shape::MouthClosed)]    = 0.3f;
        talking.shapes[index_of(Shape::MouthPressLeft)] = 0.25f;
        applier.process(talking);
        FGB_CHECK_NEAR(talking.shapes[index_of(Shape::JawOpen)], 0.8f, 1e-5f);
        FGB_CHECK_NEAR(talking.shapes[index_of(Shape::MouthClosed)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(talking.shapes[index_of(Shape::MouthPressLeft)], 0.0f, 1e-5f);
    }

    // 3. 嘟嘴抑制微笑拉伸 + 伸舌联动张嘴 + 闭眼抑制睁大眼
    {
        CalibrationProfile profile;
        profile.link_pucker_no_smile = true;
        profile.link_tongue_open_jaw = true;
        profile.link_blink_no_wide   = true;
        CalibrationApplier applier(profile);

        FaceFrame frame = FaceFrame::neutral();
        frame.shapes[index_of(Shape::LipPuckerUpperLeft)] = 0.7f;
        frame.shapes[index_of(Shape::MouthCornerPullLeft)] = 0.6f;
        frame.shapes[index_of(Shape::MouthStretchRight)]   = 0.5f;
        frame.shapes[index_of(Shape::TongueOut)]           = 0.8f;
        frame.shapes[index_of(Shape::JawOpen)]             = 0.1f;
        frame.eyes.left.valid                              = true;
        frame.eyes.left.openness                           = 0.0f;
        frame.eyes.right.valid                             = true;
        frame.eyes.right.openness                          = 0.9f;
        frame.shapes[index_of(Shape::EyeWideLeft)]         = 0.6f;
        frame.shapes[index_of(Shape::EyeWideRight)]        = 0.6f;
        applier.process(frame);

        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::MouthCornerPullLeft)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::MouthStretchRight)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::JawOpen)], 0.36f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::EyeWideLeft)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(frame.shapes[index_of(Shape::EyeWideRight)], 0.6f, 1e-5f);
    }

    // 4. 睁眼联动睁大眼（open_to_wide）：openness <= 0.75 不动，> 0.75 补足，且与 blink_no_wide 互不干扰
    {
        CalibrationProfile profile;
        profile.link_blink_no_wide = true;
        profile.link_open_to_wide  = true;
        CalibrationApplier applier(profile);

        FaceFrame low = FaceFrame::neutral();
        low.eyes.left.valid     = true;
        low.eyes.left.openness  = 0.75f;
        low.eyes.right.valid    = true;
        low.eyes.right.openness = 0.0f;
        low.shapes[index_of(Shape::EyeWideRight)] = 0.5f;
        applier.process(low);
        FGB_CHECK_NEAR(low.shapes[index_of(Shape::EyeWideLeft)], 0.0f, 1e-5f);
        FGB_CHECK_NEAR(low.shapes[index_of(Shape::EyeWideRight)], 0.0f, 1e-5f);

        FaceFrame mid = FaceFrame::neutral();
        mid.eyes.left.valid     = true;
        mid.eyes.left.openness  = 0.875f;
        mid.eyes.right.valid    = true;
        mid.eyes.right.openness = 1.0f;
        applier.process(mid);
        FGB_CHECK(mid.has_channel(channel::kExpression));
        FGB_CHECK(mid.shapeValid[index_of(Shape::EyeWideLeft)] == 1);
        FGB_CHECK(mid.shapeValid[index_of(Shape::EyeWideRight)] == 1);
        FGB_CHECK_NEAR(mid.shapes[index_of(Shape::EyeWideLeft)], 0.5f, 1e-5f);
        FGB_CHECK_NEAR(mid.shapes[index_of(Shape::EyeWideRight)], 1.0f, 1e-5f);
        // 验证 v2/EyeLid = openness * 0.75 + EyeWide * 0.25 达到满量程 1.0
        const float lid_r = mid.eyes.right.openness * 0.75f +
                            mid.shapes[index_of(Shape::EyeWideRight)] * 0.25f;
        FGB_CHECK_NEAR(lid_r, 1.0f, 1e-5f);

        // 已有更高的真实 EyeWide 时保留原值，不被压低
        FaceFrame real_wide = FaceFrame::neutral();
        real_wide.eyes.left.valid    = true;
        real_wide.eyes.left.openness = 0.80f; // derived = 0.2
        real_wide.set_shape(Shape::EyeWideLeft, 0.9f);
        applier.process(real_wide);
        FGB_CHECK_NEAR(real_wide.shapes[index_of(Shape::EyeWideLeft)], 0.9f, 1e-5f);
    }
}

FGB_TEST(ini_parse_float_and_sanitize_curve_reject_nan) {
    FGB_CHECK_NEAR(config::parse_float("nan", 0.5f), 0.5f, 1e-6f);
    FGB_CHECK_NEAR(config::parse_float("inf", 0.5f), 0.5f, 1e-6f);
    FGB_CHECK_NEAR(config::parse_float("-inf", 0.5f), 0.5f, 1e-6f);
    FGB_CHECK_NEAR(config::parse_float("0.25", 0.5f), 0.25f, 1e-6f);

    CurveShape curve;
    curve.count     = 4;
    curve.points[0] = {0.0f, 0.0f};
    curve.points[1] = {std::nanf(""), std::nanf("")};
    curve.points[2] = {std::numeric_limits<float>::infinity(), 0.7f};
    curve.points[3] = {1.0f, 1.0f};
    sanitize_curve(curve);
    FGB_CHECK(curve.count >= 2 && curve.count <= kMaxCurvePoints);
    for (std::size_t i = 0; i < curve.count; ++i) {
        FGB_CHECK(std::isfinite(curve.points[i].x));
        FGB_CHECK(std::isfinite(curve.points[i].y));
        FGB_CHECK(curve.points[i].x >= 0.0f && curve.points[i].x <= 1.0f);
        FGB_CHECK(curve.points[i].y >= 0.0f && curve.points[i].y <= 1.0f);
    }
    FGB_CHECK_NEAR(curve.points[0].x, 0.0f, 1e-6f);
    FGB_CHECK_NEAR(curve.points[curve.count - 1].x, 1.0f, 1e-6f);
}
