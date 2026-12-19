// 抓包录制 Sink：把实时引擎帧编码回 424 字节 VRCFT UpdateDataContiguous 负载，
// 写入 FGBREC01 文件（与 ReplaySource 共用同一解码/回放路径）。
//
// 空闲态（默认）在 submit() 顶部做一次 atomic load 即返回，零锁零堆分配。
#pragma once

#include "capture/capture_file.hpp"
#include "sinks/sink.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

namespace fgb {

struct CaptureStatus {
    bool recording      = false;
    std::uint64_t frames = 0;
    std::string path;
};

class CaptureSink final : public ISink {
public:
    CaptureSink() = default;
    ~CaptureSink() override;

    const char* name() const noexcept override { return "capture"; }
    bool start() override { return true; }
    void stop() noexcept override;
    void submit(const FaceFrame& frame, const GazeState& gaze, std::uint64_t now_ns) override;
    SinkStats stats() const noexcept override;

    // 开始录制到指定 .fgbrec 文件；已在录制中会先报错拒绝重入。
    bool start_recording(const std::filesystem::path& path, std::string& error);
    CaptureStatus stop_recording() noexcept;
    CaptureStatus status() const;

    // 把 FaceFrame 编码为 424 字节 body（structSize=420 + 16 眼头 float + 89 表情 float）。
    static void encode_update_body(const FaceFrame& frame, std::byte (&out)[capture::kPayloadSize],
                                   float eye_full_scale_deg = 30.0f) noexcept;

private:
    std::atomic<bool> recording_{false};
    std::atomic<std::uint64_t> frames_{0};
    mutable std::mutex mutex_;
    capture::Writer writer_;
    std::uint64_t start_ns_ = 0;
    std::string path_;
    SinkStats stats_{};
};

} // namespace fgb
