#include "capture/capture_file.hpp"
#include "sinks/capture_sink.hpp"
#include "sources/replay_source.hpp"
#include "vrcft/update_data.hpp"

#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

using namespace fgb;
using namespace fgb::vrcft;

namespace {

void put_f32(std::byte* p, float v) { std::memcpy(p, &v, sizeof(v)); }
void put_i32(std::byte* p, std::int32_t v) { std::memcpy(p, &v, sizeof(v)); }

// 构造一条 ReplyUpdate body：structSize + 16 个眼/头 float + 89 个形状 float
std::array<std::byte, capture::kPayloadSize> make_body(float jaw_open, float left_openness) {
    std::array<std::byte, capture::kPayloadSize> body{};
    put_i32(body.data(), static_cast<std::int32_t>(kUpdateStructSize));

    std::byte* fields = body.data() + 4;
    // 布局见 update_data.hpp：4 个 dilation + 左眼 4 项 + 右眼 4 项 + 头 4 项
    put_f32(fields + 4 * 2, 0.0f);            // left_gaze_x
    put_f32(fields + 4 * 3, 0.0f);            // left_gaze_y
    put_f32(fields + 4 * 4, 3.0f);            // left_pupil_mm
    put_f32(fields + 4 * 5, left_openness);   // left_openness
    put_f32(fields + 4 * 6, 0.0f);            // right_gaze_x
    put_f32(fields + 4 * 7, 0.0f);            // right_gaze_y
    put_f32(fields + 4 * 8, 3.0f);            // right_pupil_mm
    put_f32(fields + 4 * 9, left_openness);   // right_openness

    // JawOpen 在形状数组里的下标
    const std::size_t jaw_idx = 4 * 16 + 4 * index_of(Shape::JawOpen);
    put_f32(fields + jaw_idx, jaw_open);
    return body;
}

// 用系统临时目录：仓库里的 .workbuddy 不进版本库，CI 上根本不存在
std::string temp_path(const char* name) {
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / "fgb-tests";
    std::filesystem::create_directories(dir, ec);
    return (dir / name).string();
}

} // namespace

FGB_TEST(capture_roundtrip) {
    const std::string path = temp_path("unit_capture.fgbrec");
    const auto body        = make_body(0.5f, 0.75f);

    {
        capture::Writer writer;
        FGB_CHECK(writer.open(path));
        if (!writer.is_open()) {
            return; // 打不开就别往下走，否则断言会连锁失败
        }
        FGB_CHECK(writer.write(0, body.data(), body.size()));
        FGB_CHECK(writer.write(10'000'000ULL, body.data(), body.size()));
        FGB_CHECK(writer.frames() == 2);
    }

    capture::Reader reader;
    FGB_CHECK(reader.open(path));
    if (!reader.is_open()) {
        return;
    }
    FGB_CHECK(reader.estimated_frames() == 2);

    FGB_CHECK(reader.next());
    FGB_CHECK(reader.timestamp_ns() == 0);
    FGB_CHECK(reader.payload_size() == capture::kPayloadSize);
    // 原样字节：连 structSize 都要一模一样
    FGB_CHECK(std::memcmp(reader.payload(), body.data(), body.size()) == 0);

    FGB_CHECK(reader.next());
    FGB_CHECK(reader.timestamp_ns() == 10'000'000ULL);

    FGB_CHECK(!reader.next()); // 正常结束，不算错误
}

FGB_TEST(capture_rejects_foreign_file) {
    const std::string path = temp_path("unit_bad.fgbrec");
    std::FILE* f           = std::fopen(path.c_str(), "wb");
    FGB_CHECK(f != nullptr);
    std::fputs("not a capture file at all", f);
    std::fclose(f);

    capture::Reader reader;
    FGB_CHECK(!reader.open(path));
    FGB_CHECK(!reader.error().empty());
}

FGB_TEST(capture_reads_payload_as_update_data) {
    const std::string path = temp_path("unit_decode.fgbrec");
    const auto body        = make_body(0.6f, 0.4f);
    {
        capture::Writer writer;
        FGB_CHECK(writer.open(path));
        FGB_CHECK(writer.write(0, body.data(), body.size()));
    }

    capture::Reader reader;
    FGB_CHECK(reader.open(path));
    if (!reader.is_open() || !reader.next()) {
        return;
    }

    UpdateData data{};
    FGB_CHECK(decode_update(
        std::span<const std::byte>{reader.payload(), reader.payload_size()}, data));
    FGB_CHECK(std::fabs(data.shapes[index_of(Shape::JawOpen)] - 0.6f) < 1e-6f);
    FGB_CHECK(std::fabs(data.left_openness - 0.4f) < 1e-6f);
    FGB_CHECK(data.has_any_valid());
}

FGB_TEST(replay_source_feeds_frames) {
    const std::string path = temp_path("unit_replay.fgbrec");
    const auto body        = make_body(0.7f, 0.5f);
    {
        capture::Writer writer;
        FGB_CHECK(writer.open(path));
        for (int i = 0; i < 3; ++i) {
            FGB_CHECK(writer.write(static_cast<std::uint64_t>(i) * 10'000'000ULL, body.data(),
                                   body.size()));
        }
    }

    ReplayConfig cfg;
    cfg.path  = path;
    cfg.speed = 0.0f; // 不限速：一 tick 把到期的全喂完

    ReplaySource source{cfg};
    FGB_CHECK(source.start());

    FaceFrame frame;
    // 第一次 poll 就该拿到帧（首帧时间戳为 0，立即到期）
    FGB_CHECK(source.poll(frame));
    FGB_CHECK(std::fabs(frame.shapes[index_of(Shape::JawOpen)] - 0.7f) < 1e-6f);
    FGB_CHECK(std::fabs(frame.eyes.left.openness - 0.5f) < 1e-6f);
    FGB_CHECK(source.stats().frames >= 1);

    source.stop();
}

FGB_TEST(replay_source_reports_missing_file) {
    ReplayConfig cfg;
    cfg.path = temp_path("does_not_exist.fgbrec");
    ReplaySource source{cfg};
    FGB_CHECK(!source.start());

    FaceFrame frame;
    FGB_CHECK(!source.poll(frame));
}

FGB_TEST(replay_source_speed_zero_with_loop_does_not_hang) {
    const std::string path = temp_path("unit_replay_loop_speed0.fgbrec");
    const auto body        = make_body(0.6f, 0.4f);
    {
        capture::Writer writer;
        FGB_CHECK(writer.open(path));
        for (int i = 0; i < 3; ++i) {
            FGB_CHECK(writer.write(static_cast<std::uint64_t>(i) * 10'000'000ULL, body.data(),
                                   body.size()));
        }
    }

    ReplayConfig cfg;
    cfg.path  = path;
    cfg.speed = 0.0f;
    cfg.loop  = true;

    ReplaySource source{cfg};
    FGB_CHECK(source.start());

    FaceFrame frame;
    for (int round = 0; round < 3; ++round) {
        FGB_CHECK(source.poll(frame));
    }
    // speed <= 0 为单帧步进语义：每次 poll() 最多消费 1 帧
    FGB_CHECK(source.stats().packets == 3);
    // 第 4 次 poll() 必须正常回绕到第 1 帧而不挂死
    FGB_CHECK(source.poll(frame));
    FGB_CHECK(source.stats().packets == 4);
    source.stop();
}

FGB_TEST(capture_sink_roundtrips_through_replay_source) {
    const std::string path = temp_path("unit_capture_sink_roundtrip.fgbrec");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    FaceFrame in;
    in.channels = channel::kExpression | channel::kEyes;
    const std::size_t jaw_idx = static_cast<std::size_t>(Shape::JawOpen);
    in.shapes[jaw_idx]        = 0.65f;
    in.shapeValid[jaw_idx]    = 1;

    in.eyes.left.valid           = true;
    in.eyes.left.opennessValid   = true;
    in.eyes.left.openness        = 0.4f;
    in.eyes.left.gazeValid       = true;
    in.eyes.left.gazePitchYawDeg = {6.0f, -9.0f};
    in.eyes.left.pupilValid      = true;
    in.eyes.left.pupilDiameterMm = 3.5f;

    in.eyes.right = in.eyes.left;

    CaptureSink sink;
    std::string error;
    FGB_CHECK(sink.start_recording(path, error));
    GazeState gaze;
    sink.submit(in, gaze, 1'000'000'000ULL);
    sink.submit(in, gaze, 1'016'666'667ULL);
    const CaptureStatus cs = sink.stop_recording();
    FGB_CHECK(!cs.recording);
    FGB_CHECK(cs.frames == 2);

    ReplayConfig cfg;
    cfg.path  = path;
    cfg.speed = 0.0f;
    cfg.loop  = false;
    ReplaySource source{cfg};
    FGB_CHECK(source.start());

    FaceFrame out;
    FGB_CHECK(source.poll(out));
    FGB_CHECK(std::fabs(out.shapes[jaw_idx] - 0.65f) < 1e-3f);
    FGB_CHECK(std::fabs(out.eyes.left.openness - 0.4f) < 1e-3f);
    FGB_CHECK(std::fabs(out.eyes.left.gazePitchYawDeg.x - 6.0f) < 1e-3f);
    FGB_CHECK(std::fabs(out.eyes.left.gazePitchYawDeg.y - (-9.0f)) < 1e-3f);
    source.stop();

    std::filesystem::remove(path, ec);
}
