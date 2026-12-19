#include "sinks/capture_sink.hpp"

#include "base/paths.hpp"
#include "core/model/math.hpp"
#include "vrcft/update_data.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace fgb {
namespace {

constexpr float kInvalidFloat = std::bit_cast<float>(0x4F800000u);

void write_i32(std::byte* p, std::int32_t value) noexcept {
    const auto u = static_cast<std::uint32_t>(value);
    p[0]         = static_cast<std::byte>(u & 0xFFu);
    p[1]         = static_cast<std::byte>((u >> 8) & 0xFFu);
    p[2]         = static_cast<std::byte>((u >> 16) & 0xFFu);
    p[3]         = static_cast<std::byte>((u >> 24) & 0xFFu);
}

void write_f32(std::byte* p, float value) noexcept {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    p[0]                     = static_cast<std::byte>(bits & 0xFFu);
    p[1]                     = static_cast<std::byte>((bits >> 8) & 0xFFu);
    p[2]                     = static_cast<std::byte>((bits >> 16) & 0xFFu);
    p[3]                     = static_cast<std::byte>((bits >> 24) & 0xFFu);
}

// 与 update_data.cpp 的 euler_deg_to_quat 互逆：先从 OpenXR 右手系共轭回 Unity 左手系。
void quat_to_unity_euler_deg(const Quat& rh, float& yaw_deg, float& pitch_deg,
                             float& roll_deg) noexcept {
    const float x = -rh.x;
    const float y = -rh.y;
    const float z = rh.z;
    const float w = rh.w;

    // Unity Y * X * Z 欧拉分解
    const float sp = std::clamp(2.0f * (w * x - y * z), -1.0f, 1.0f);
    pitch_deg      = std::asin(sp) * kRadToDeg;
    yaw_deg        = std::atan2(2.0f * (w * y + x * z), 1.0f - 2.0f * (x * x + y * y)) * kRadToDeg;
    roll_deg       = std::atan2(2.0f * (w * z + x * y), 1.0f - 2.0f * (x * x + z * z)) * kRadToDeg;
}

} // namespace

CaptureSink::~CaptureSink() { stop(); }

void CaptureSink::stop() noexcept { (void)stop_recording(); }

void CaptureSink::encode_update_body(const FaceFrame& frame,
                                     std::byte (&out)[capture::kPayloadSize],
                                     float eye_full_scale_deg) noexcept {
    static_assert(capture::kPayloadSize == 4 + vrcft::kUpdateStructSize,
                  "FGBREC01 payload size must equal structSize + UpdateDataContiguous");
    write_i32(out, static_cast<std::int32_t>(vrcft::kUpdateStructSize));

    std::byte* p       = out + 4;
    const float scale  = eye_full_scale_deg > 1e-3f ? eye_full_scale_deg : 30.0f;
    const bool any_pup = (frame.eyes.left.valid && frame.eyes.left.pupilValid &&
                          frame.eyes.left.pupilDiameterMm > 0.0f) ||
                         (frame.eyes.right.valid && frame.eyes.right.pupilValid &&
                          frame.eyes.right.pupilDiameterMm > 0.0f);

    write_f32(p + 0, any_pup ? 10.0f : kInvalidFloat);
    write_f32(p + 4, any_pup ? 0.0f : kInvalidFloat);

    auto write_eye = [&](std::size_t base, const EyeState& eye) noexcept {
        if (eye.valid && eye.gazeValid) {
            write_f32(p + base + 0, clamp_sym(eye.gazePitchYawDeg.y / scale));
            write_f32(p + base + 4, clamp_sym(eye.gazePitchYawDeg.x / scale));
        } else {
            write_f32(p + base + 0, kInvalidFloat);
            write_f32(p + base + 4, kInvalidFloat);
        }
        if (eye.valid && eye.pupilValid && eye.pupilDiameterMm > 0.0f) {
            write_f32(p + base + 8, eye.pupilDiameterMm);
        } else {
            write_f32(p + base + 8, kInvalidFloat);
        }
        if (eye.valid && eye.opennessValid) {
            write_f32(p + base + 12, clamp01(eye.openness));
        } else {
            write_f32(p + base + 12, kInvalidFloat);
        }
    };
    write_eye(8, frame.eyes.left);
    write_eye(24, frame.eyes.right);

    if (frame.hasHeadPose) {
        float yaw = 0.0f, pitch = 0.0f, roll = 0.0f;
        quat_to_unity_euler_deg(frame.headRotLocal, yaw, pitch, roll);
        write_f32(p + 40, yaw);
        write_f32(p + 44, pitch);
        write_f32(p + 48, roll);
        write_f32(p + 52, frame.headPosLocal.x);
        write_f32(p + 56, frame.headPosLocal.y);
        write_f32(p + 60, -frame.headPosLocal.z);
    } else {
        for (std::size_t i = 0; i < 6; ++i) {
            write_f32(p + 40 + i * 4, kInvalidFloat);
        }
    }

    const bool has_expr = frame.has_channel(channel::kExpression);
    for (std::size_t i = 0; i < vrcft::kExpressionCount; ++i) {
        if (has_expr && i < kShapeCount && frame.shapeValid[i] != 0) {
            write_f32(p + 64 + i * 4, clamp01(frame.shapes[i]));
        } else {
            write_f32(p + 64 + i * 4, kInvalidFloat);
        }
    }
}

bool CaptureSink::start_recording(const std::filesystem::path& path, std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_.load(std::memory_order_acquire)) {
        error = "已经在录制中";
        return false;
    }
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    if (!writer_.open(path)) {
        error = "无法创建录制文件：" + paths::to_utf8(path);
        return false;
    }
    start_ns_ = 0;
    path_     = paths::to_utf8(path);
    frames_.store(0, std::memory_order_relaxed);
    recording_.store(true, std::memory_order_release);
    return true;
}

CaptureStatus CaptureSink::stop_recording() noexcept {
    CaptureStatus out;
    std::lock_guard<std::mutex> lock(mutex_);
    out.frames = frames_.load(std::memory_order_relaxed);
    out.path   = path_;
    recording_.store(false, std::memory_order_release);
    writer_.close();
    out.recording = false;
    return out;
}

CaptureStatus CaptureSink::status() const {
    CaptureStatus out;
    std::lock_guard<std::mutex> lock(mutex_);
    out.recording = recording_.load(std::memory_order_acquire);
    out.frames    = frames_.load(std::memory_order_relaxed);
    out.path      = path_;
    return out;
}

SinkStats CaptureSink::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void CaptureSink::submit(const FaceFrame& frame, const GazeState& /*gaze*/, std::uint64_t now_ns) {
    // 默认未录制时零锁零分配快返
    if (!recording_.load(std::memory_order_acquire)) {
        return;
    }
    std::byte body[capture::kPayloadSize]{};
    encode_update_body(frame, body);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!writer_.is_open()) {
        return;
    }
    if (start_ns_ == 0) {
        start_ns_ = now_ns;
    }
    const std::uint64_t rel_ns = now_ns >= start_ns_ ? (now_ns - start_ns_) : 0;
    if (writer_.write(rel_ns, body, sizeof(body))) {
        frames_.fetch_add(1, std::memory_order_relaxed);
        ++stats_.messages;
        stats_.bytes += sizeof(body);
    } else {
        ++stats_.errors;
    }
}

} // namespace fgb
