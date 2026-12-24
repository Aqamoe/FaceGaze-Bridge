#include "sinks/vrchat_face.hpp"
#include "sinks/vrchat_sink.hpp"

#include "core/model/frame.hpp"
#include "core/model/shape.hpp"
#include "net/tcp_listener.hpp"
#include "net/udp_socket.hpp"
#include "osc/decoder.hpp"

#include "test_framework.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <thread>

using namespace fgb;

FGB_TEST(eye_mode_parsing) {
    EyeOutputMode mode = EyeOutputMode::both;
    FGB_CHECK(parse_eye_output_mode("parameters", mode));
    FGB_CHECK(mode == EyeOutputMode::parameters);
    FGB_CHECK(parse_eye_output_mode("native", mode));
    FGB_CHECK(mode == EyeOutputMode::native);
    FGB_CHECK(parse_eye_output_mode("both", mode));
    FGB_CHECK(mode == EyeOutputMode::both);
    FGB_CHECK(!parse_eye_output_mode("PARAMETERS", mode));
    FGB_CHECK(!parse_eye_output_mode("", mode));

    FGB_CHECK(std::string_view{to_string(EyeOutputMode::parameters)} == "parameters");
}

FGB_TEST(face_mode_parsing) {
    FaceOutputMode mode = FaceOutputMode::parameters;
    FGB_CHECK(parse_face_output_mode("auto", mode));
    FGB_CHECK(mode == FaceOutputMode::auto_);
    FGB_CHECK(parse_face_output_mode("native", mode));
    FGB_CHECK(mode == FaceOutputMode::native);
    FGB_CHECK(parse_face_output_mode("parameters", mode));
    FGB_CHECK(mode == FaceOutputMode::parameters);
    FGB_CHECK(parse_face_output_mode("params", mode));
    FGB_CHECK(mode == FaceOutputMode::parameters);
    FGB_CHECK(!parse_face_output_mode("AUTO", mode));
    FGB_CHECK(!parse_face_output_mode("blob", mode));

    FGB_CHECK(std::string_view{to_string(FaceOutputMode::auto_)} == "auto");
    FGB_CHECK(std::string_view{to_string(FaceOutputMode::native)} == "native");
    FGB_CHECK(std::string_view{to_string(FaceOutputMode::parameters)} == "parameters");
}

FGB_TEST(eye_angle_source_roundtrip) {
    // 开关的文本形式与 outputs.ini / IPC 一致，写错了必须拒绝（不静默退回默认）
    EyeAngleSource source = EyeAngleSource::gaze;
    FGB_CHECK(parse_eye_angle_source("eyes", source));
    FGB_CHECK(source == EyeAngleSource::eyes);
    FGB_CHECK(std::string_view{to_string(source)} == "eyes");

    FGB_CHECK(parse_eye_angle_source("gaze", source));
    FGB_CHECK(source == EyeAngleSource::gaze);
    FGB_CHECK(std::string_view{to_string(source)} == "gaze");

    FGB_CHECK(!parse_eye_angle_source("GAZE", source));
    FGB_CHECK(!parse_eye_angle_source("eye", source));
}

FGB_TEST(native_face_payload_is_zero_for_neutral_frame) {
    // 中性帧 = 睁眼正视、无瞳孔、无表情。整包必须全 0，
    // 否则用户会看到"不说话也在动脸"。
    const FaceFrame frame = FaceFrame::neutral();
    std::array<std::uint8_t, kNativeFaceBytes> bytes{};
    build_native_face_payload(frame, nullptr, 30.0f, bytes);

    bool all_zero = true;
    for (std::uint8_t value : bytes) {
        all_zero = all_zero && value == 0;
    }
    FGB_CHECK(all_zero);
}

FGB_TEST(native_face_payload_layout) {
    FaceFrame frame = FaceFrame::neutral();
    // 眼：右眼向右上，左眼向左下（满量程 30°）
    frame.eyes.right.gazePitchYawDeg = {15.0f, 30.0f};
    frame.eyes.left.gazePitchYawDeg  = {-15.0f, -30.0f};
    frame.eyes.right.openness        = 0.0f;
    frame.eyes.left.openness         = 0.5f;
    frame.eyes.right.pupilValid      = true;
    frame.eyes.right.pupilDilation   = 0.5f;  // 放大
    frame.eyes.left.pupilValid       = true;
    frame.eyes.left.pupilDilation    = -0.25f; // 收缩
    frame.set_shape(Shape::JawOpen, 1.0f);
    frame.set_shape(Shape::TongueOut, 0.5f);

    std::array<std::uint8_t, kNativeFaceBytes> bytes{};
    build_native_face_payload(frame, nullptr, 30.0f, bytes);

    // 0-7：LookOut/In/Up/Down × Right/Left；左右眼的"向外"方向相反
    FGB_CHECK(bytes[0] == 255); // EyeLookOutRight = +yaw
    FGB_CHECK(bytes[1] == 0);   // EyeLookInRight
    FGB_CHECK(bytes[2] == 128); // EyeLookUpRight = +pitch (15/30 = 0.5)
    FGB_CHECK(bytes[3] == 0);   // EyeLookDownRight
    FGB_CHECK(bytes[4] == 255); // EyeLookOutLeft = -yaw
    FGB_CHECK(bytes[5] == 0);   // EyeLookInLeft
    FGB_CHECK(bytes[6] == 0);   // EyeLookUpLeft
    FGB_CHECK(bytes[7] == 128); // EyeLookDownLeft = -pitch

    // 8-9：睁眼度取反
    FGB_CHECK(bytes[8] == 255); // EyeClosedRight
    FGB_CHECK(bytes[9] == 128); // EyeClosedLeft

    // 10-13：瞳孔放大与收缩是互斥的两组字节
    FGB_CHECK(bytes[10] == 128); // EyeDilationRight
    FGB_CHECK(bytes[11] == 0);   // EyeDilationLeft
    FGB_CHECK(bytes[12] == 0);   // EyeConstrictRight
    FGB_CHECK(bytes[13] == 64);  // EyeConstrictLeft

    // 14-101：形状按枚举顺序一一对应，中间不插表
    const auto jaw   = kNativeFaceEyeBytes + index_of(Shape::JawOpen);
    const auto tongue = kNativeFaceEyeBytes + index_of(Shape::TongueOut);
    FGB_CHECK(bytes[jaw] == 255);
    FGB_CHECK(bytes[tongue] == 128);
    FGB_CHECK(bytes[kNativeFaceEyeBytes] == 0);  // EyeSquintRight
    FGB_CHECK(bytes[kNativeFaceBytes - 1] == 0); // NeckFlexLeft
}

// ADR-0042 P1.6（2026-12-05 修正）：blob 里的眼动字节与 v1/v2 参数同一口径——
// **本帧有独立注视通道**时才用 GazeState 的逐眼角度，否则用眼睛通道
// （眼睛反算出来的注视不能回头驱动眼睛，否则眨眼看得出跳变）。
FGB_TEST(native_face_payload_uses_gaze_channel) {
    FaceFrame frame = FaceFrame::neutral(); // 眼睛通道正视，形状全 0

    GazeState gaze;
    gaze.valid           = true;
    gaze.left_valid      = true;
    gaze.right_valid     = true;
    gaze.dir_space       = GazeDirSpace::calibrated;
    gaze.left_pitch_deg  = 15.0f;
    gaze.left_yaw_deg    = 0.0f;
    gaze.right_pitch_deg = 15.0f;
    gaze.right_yaw_deg   = 0.0f;

    // 没有独立注视通道：GazeState 是眼睛反算的，正视帧的眼动字节必须还是 0
    std::array<std::uint8_t, kNativeFaceBytes> no_channel{};
    build_native_face_payload(frame, &gaze, 30.0f, no_channel);
    FGB_CHECK(no_channel[2] == 0);
    FGB_CHECK(no_channel[6] == 0);

    // 有注视通道：blob 的眼动字节跟着规范化角度走
    frame.add_channel(channel::kGaze);
    std::array<std::uint8_t, kNativeFaceBytes> with_gaze{};
    build_native_face_payload(frame, &gaze, 30.0f, with_gaze);
    FGB_CHECK(with_gaze[2] == 128); // EyeLookUpRight = +pitch (15/30)
    FGB_CHECK(with_gaze[6] == 128); // EyeLookUpLeft = +pitch

    // 开关关掉：正视帧的眼动字节回到 0
    std::array<std::uint8_t, kNativeFaceBytes> eyes_only{};
    build_native_face_payload(frame, nullptr, 30.0f, eyes_only);
    FGB_CHECK(eyes_only[2] == 0);
    FGB_CHECK(eyes_only[6] == 0);

    // 眨眼保持期：注视点冻结是策略，不能钉住眼球
    gaze.blink_hold = true;
    std::array<std::uint8_t, kNativeFaceBytes> held{};
    build_native_face_payload(frame, &gaze, 30.0f, held);
    FGB_CHECK(held[2] == 0);
}

FGB_TEST(native_face_payload_pupil_from_diameter) {
    // 只给毫米直径时按 VRCFT 口径：5 mm 中性，10 mm 满放大，0 没有意义
    FaceFrame frame = FaceFrame::neutral();
    frame.eyes.right.pupilValid      = false;
    frame.eyes.right.pupilDiameterMm = 10.0f;
    frame.eyes.left.pupilValid       = false;
    frame.eyes.left.pupilDiameterMm  = 2.5f;

    std::array<std::uint8_t, kNativeFaceBytes> bytes{};
    build_native_face_payload(frame, nullptr, 30.0f, bytes);

    FGB_CHECK(bytes[10] == 255); // EyeDilationRight
    FGB_CHECK(bytes[12] == 0);   // EyeConstrictRight
    FGB_CHECK(bytes[11] == 0);   // EyeDilationLeft
    FGB_CHECK(bytes[13] == 128); // EyeConstrictLeft (2.5/5-1 = -0.5)
}

namespace {

// 起一个回环接收端，给 sink 一个真实出口；返回端口 0 表示失败
std::uint16_t open_receiver(net::UdpSocket& socket) {
    if (!socket.open_receiver(0)) {
        return 0;
    }
    socket.set_nonblocking(true);
    return socket.local_port();
}

// UDP 是异步的：等一小会儿再判定"没收到"，避免在 CI 上偶发失败
int recv_datagram(net::UdpSocket& socket, std::span<std::byte> buffer) {
    std::string from_ip;
    std::uint16_t from_port = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int received = socket.recv_from(buffer, from_ip, from_port);
        if (received > 0) {
            return received;
        }
        if (received < 0) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return 0;
}

VrchatSinkConfig loopback_config(std::uint16_t port) {
    VrchatSinkConfig cfg;
    cfg.host             = "127.0.0.1";
    cfg.port             = port;
    cfg.discover_avatar  = false;
    cfg.use_oscquery     = false;
    cfg.avatar_poll_ms   = 0;
    return cfg;
}

} // namespace

FGB_TEST(vrchat_sink_sends_native_face_blob) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    VrchatSinkConfig cfg = loopback_config(port);
    cfg.face_mode        = FaceOutputMode::native;
    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    frame.set_shape(Shape::JawOpen, 1.0f);
    GazeState gaze;
    sink.submit(frame, gaze, 1'000'000'000ULL);
    sink.stop();

    std::byte buffer[2048];
    const int received = recv_datagram(receiver, buffer);
    FGB_CHECK(received > 0);
    if (received <= 0) {
        return;
    }

    bool seen_face = false;
    bool seen_jaw  = false;
    const std::size_t count = osc::for_each_message(
        std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
        [&](const osc::MessageView& msg) {
            if (msg.address() == kAddrNativeFace) {
                seen_face = true;
                std::span<const std::byte> blob;
                FGB_CHECK(msg.get_blob(0, blob));
                FGB_CHECK(blob.size() == kNativeFaceBytes);
                if (blob.size() == kNativeFaceBytes) {
                    const std::size_t jaw = kNativeFaceEyeBytes + index_of(Shape::JawOpen);
                    seen_jaw = static_cast<std::uint8_t>(blob[jaw]) == 255;
                }
            }
            // 原生面捕模式下不应再往 avatar 参数里写表情
            FGB_CHECK(msg.address().rfind("/avatar/parameters/", 0) != 0);
        });
    FGB_CHECK(count > 0);
    FGB_CHECK(seen_face);
    FGB_CHECK(seen_jaw);
}

// blob 的前 14 字节就是眼动，再发 /tracking/eye/* 等于同一份数据喂两条通道。
// 真机反馈的「眼动只有 0/1、方向都贴满」就出在这种双驱动上，所以 auto 必须只留一条。
FGB_TEST(vrchat_sink_blob_suppresses_eye_endpoints_by_default) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    VrchatSinkConfig cfg = loopback_config(port);
    cfg.face_mode        = FaceOutputMode::native;
    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    frame.eyes.left.gazePitchYawDeg  = {10.0f, 12.0f};
    frame.eyes.right.gazePitchYawDeg = {10.0f, 12.0f};
    GazeState gaze;
    sink.submit(frame, gaze, 1'000'000'000ULL);
    sink.stop();

    std::byte buffer[2048];
    const int received = recv_datagram(receiver, buffer);
    FGB_CHECK(received > 0);
    if (received <= 0) {
        return;
    }

    bool seen_face = false;
    bool seen_eye  = false;
    osc::for_each_message(std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
                          [&](const osc::MessageView& msg) {
                              if (msg.address() == kAddrNativeFace) {
                                  seen_face = true;
                              }
                              if (msg.address().rfind("/tracking/eye/", 0) == 0) {
                                  seen_eye = true;
                              }
                          });
    FGB_CHECK(seen_face);
    FGB_CHECK(!seen_eye);
}

// 眼骨旋转头像只能靠端点动眼球：显式 on 时要把旧行为还回来
FGB_TEST(vrchat_sink_eye_endpoints_on_restores_old_behaviour) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    VrchatSinkConfig cfg = loopback_config(port);
    cfg.face_mode        = FaceOutputMode::native;
    cfg.eye_endpoints    = EyeEndpointsMode::always;
    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    frame.eyes.left.gazePitchYawDeg  = {10.0f, 12.0f};
    frame.eyes.right.gazePitchYawDeg = {10.0f, 12.0f};
    GazeState gaze;
    sink.submit(frame, gaze, 1'000'000'000ULL);
    sink.stop();

    std::byte buffer[2048];
    const int received = recv_datagram(receiver, buffer);
    FGB_CHECK(received > 0);
    if (received <= 0) {
        return;
    }

    bool seen_face = false;
    bool seen_eye  = false;
    osc::for_each_message(std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
                          [&](const osc::MessageView& msg) {
                              if (msg.address() == kAddrNativeFace) {
                                  seen_face = true;
                              }
                              if (msg.address().rfind("/tracking/eye/", 0) == 0) {
                                  seen_eye = true;
                              }
                          });
    FGB_CHECK(seen_face);
    FGB_CHECK(seen_eye);
}

FGB_TEST(vrchat_sink_auto_falls_back_to_params_without_avatar_info) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    // 没有头像参数表时 full_face_tracking 是"不知道"，auto 必须按老模型处理
    VrchatSink sink{loopback_config(port)};
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    frame.set_shape(Shape::JawOpen, 1.0f);
    GazeState gaze;
    sink.submit(frame, gaze, 1'000'000'000ULL);
    sink.stop();

    FGB_CHECK(!sink.status().face_native);
    FGB_CHECK(!sink.status().face_native_known);

    std::byte buffer[2048];
    const int received = recv_datagram(receiver, buffer);
    FGB_CHECK(received > 0);
    if (received <= 0) {
        return;
    }

    bool seen_face = false;
    bool seen_param = false;
    osc::for_each_message(std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
                          [&](const osc::MessageView& msg) {
                              if (msg.address() == kAddrNativeFace) {
                                  seen_face = true;
                              }
                              if (msg.address().rfind("/avatar/parameters/", 0) == 0) {
                                  seen_param = true;
                              }
                          });
    FGB_CHECK(!seen_face);
    FGB_CHECK(seen_param);
}

// 输出页要能回答"眼动现在是什么在驱动"：状态里的遥测必须反映**这一帧实际用了什么**，
// 而不是配置里允许什么（blob 会顶掉端点、gaze 可能因为本帧没有注视通道而回退）。
FGB_TEST(vrchat_sink_reports_eye_channels) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    FaceFrame frame = FaceFrame::neutral();
    frame.eyes.left.valid   = true;
    frame.eyes.right.valid  = true;
    frame.eyes.left.openness = 1.0f;
    frame.eyes.right.openness = 1.0f;
    frame.eyes.left.gazePitchYawDeg  = {5.0f, 0.0f};
    frame.eyes.right.gazePitchYawDeg = {5.0f, 0.0f};

    // 只有眼睛通道：即使选了 gaze，也只能走眼睛通道
    {
        VrchatSinkConfig cfg = loopback_config(port);
        cfg.eye_mode         = EyeOutputMode::both;
        cfg.eye_endpoints    = EyeEndpointsMode::always;
        cfg.eye_angles       = EyeAngleSource::gaze;
        VrchatSink sink{cfg};
        FGB_CHECK(sink.start());
        GazeState gaze; // 引擎会算出一份反算注视，但本帧没有注视通道
        sink.submit(frame, gaze, 1'000'000'000ULL);
        const RouterStatus status = sink.status();
        sink.stop();

        FGB_CHECK(!status.eye_blob);
        FGB_CHECK(status.eye_params);
        FGB_CHECK(status.eye_endpoints);
        FGB_CHECK(!status.eye_gaze_channel);
        FGB_CHECK(!status.eye_angles_from_gaze);
    }

    // 有独立注视通道 + 选 gaze：上报"角度来自注视"
    {
        FaceFrame with_gaze_channel = frame;
        with_gaze_channel.add_channel(channel::kGaze);

        GazeState gaze;
        gaze.valid           = true;
        gaze.left_valid      = true;
        gaze.right_valid     = true;
        gaze.dir_space       = GazeDirSpace::calibrated;
        gaze.left_pitch_deg  = 20.0f;
        gaze.right_pitch_deg = 20.0f;

        VrchatSinkConfig cfg = loopback_config(port);
        cfg.eye_mode         = EyeOutputMode::parameters;
        cfg.eye_angles       = EyeAngleSource::gaze;
        VrchatSink sink{cfg};
        FGB_CHECK(sink.start());
        sink.submit(with_gaze_channel, gaze, 1'000'000'000ULL);
        const RouterStatus status = sink.status();
        sink.stop();

        FGB_CHECK(status.eye_params);
        FGB_CHECK(status.eye_gaze_channel);
        FGB_CHECK(status.eye_angles_from_gaze);
    }
}

// 同一头像 ID 下，avatarfullfacetracking 从 false 晚一拍翻成 true（加载/Build&Test 重载）时，
// auto 模式下后台 watcher 必须能察觉并切到 /tracking/face/v1，不能被第一次快照锁死。
FGB_TEST(vrchat_sink_auto_tracks_full_face_tracking_flip_on_same_avatar) {
    net::UdpSocket receiver;
    const std::uint16_t udp_port = open_receiver(receiver);
    FGB_CHECK(udp_port != 0);
    if (udp_port == 0) {
        return;
    }

    net::TcpListener server;
    std::string listen_error;
    FGB_CHECK(server.listen(0, listen_error));
    if (!server.is_open()) {
        return;
    }
    const std::uint16_t http_port = server.port();

    std::atomic<bool> stop_server{false};
    std::atomic<bool> native_ready{false};

    std::thread http_thread([&]() {
        const auto send_json = [](std::intptr_t conn, const std::string& body) {
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            net::TcpListener::send_all(conn, resp.data(), resp.size());
        };
        while (!stop_server.load(std::memory_order_acquire)) {
            const std::intptr_t conn = server.accept(25);
            if (conn < 0) {
                continue;
            }
            char req[1024];
            const int n = net::TcpListener::recv_request(conn, req, sizeof(req));
            if (n > 0) {
                const std::string_view req_view{req, static_cast<std::size_t>(n)};
                const bool is_true = native_ready.load(std::memory_order_acquire);
                const std::string ft_val = is_true ? "true" : "false";
                if (req_view.find("GET /avatar/change ") != std::string_view::npos) {
                    send_json(conn, R"({"FULL_PATH":"/avatar/change","ACCESS":3,"TYPE":"s","VALUE":["avtr_same_id"]})");
                } else if (req_view.find("GET /avatar/avatarfullfacetracking ") !=
                           std::string_view::npos) {
                    send_json(conn,
                              std::string{R"({"FULL_PATH":"/avatar/avatarfullfacetracking","ACCESS":1,"TYPE":"T","VALUE":[)"} +
                                  ft_val + "]}");
                } else {
                    send_json(
                        conn,
                        std::string{R"({"FULL_PATH":"/","ACCESS":0,"CONTENTS":{"avatar":{"FULL_PATH":"/avatar","ACCESS":0,"CONTENTS":{)"
                                    R"("change":{"FULL_PATH":"/avatar/change","ACCESS":3,"TYPE":"s","VALUE":["avtr_same_id"]},)"
                                    R"("name":{"FULL_PATH":"/avatar/name","ACCESS":1,"TYPE":"s","VALUE":["TestNative"]},)"
                                    R"("avatarfullfacetracking":{"FULL_PATH":"/avatar/avatarfullfacetracking","ACCESS":1,"TYPE":"T","VALUE":[)"} +
                            ft_val +
                            R"(]},"parameters":{"FULL_PATH":"/avatar/parameters","ACCESS":0,"CONTENTS":{"FT":{"FULL_PATH":"/avatar/parameters/FT","ACCESS":0,"CONTENTS":{"v2":{"FULL_PATH":"/avatar/parameters/FT/v2","ACCESS":0,"CONTENTS":{)"
                            R"("EyeLeftX":{"FULL_PATH":"/avatar/parameters/FT/v2/EyeLeftX","ACCESS":3,"TYPE":"f","VALUE":[0.0]},)"
                            R"("EyeLeftY":{"FULL_PATH":"/avatar/parameters/FT/v2/EyeLeftY","ACCESS":3,"TYPE":"f","VALUE":[0.0]},)"
                            R"("EyeRightX":{"FULL_PATH":"/avatar/parameters/FT/v2/EyeRightX","ACCESS":3,"TYPE":"f","VALUE":[0.0]},)"
                            R"("EyeRightY":{"FULL_PATH":"/avatar/parameters/FT/v2/EyeRightY","ACCESS":3,"TYPE":"f","VALUE":[0.0]})"
                            R"(}}}}}}}}}})");
                }
            }
            net::TcpListener::close_conn(conn);
        }
    });

    VrchatSinkConfig cfg;
    cfg.host            = "127.0.0.1";
    cfg.port            = udp_port;
    cfg.discover_avatar = true;
    cfg.use_oscquery    = true;
    cfg.oscquery_url    = "http://127.0.0.1:" + std::to_string(http_port) + "/";
    cfg.avatar_poll_ms  = 40;
    cfg.min_interval_ns = 0;

    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());
    FGB_CHECK(sink.status().face_native_known);
    FGB_CHECK(!sink.status().face_native);
    FGB_CHECK(sink.status().param_count == 4);

    // 同一头像 ID 下把服务端 avatarfullfacetracking 翻成 true
    native_ready.store(true, std::memory_order_release);

    FaceFrame frame = FaceFrame::neutral();
    frame.set_shape(Shape::JawOpen, 1.0f);
    GazeState gaze;
    std::uint64_t now_ns = 1'000'000'000ULL;
    bool flipped         = false;
    for (int i = 0; i < 60; ++i) {
        sink.submit(frame, gaze, now_ns);
        now_ns += 20'000'000ULL;
        if (sink.status().face_native) {
            flipped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    FGB_CHECK(flipped);
    // 切到原生后再发一帧，确认确实发出 102 字节 /tracking/face/v1 blob
    sink.submit(frame, gaze, now_ns + 2'000'000'000ULL);
    sink.stop();

    stop_server.store(true, std::memory_order_release);
    http_thread.join();
    server.close();

    bool seen_face_blob = false;
    std::byte buffer[2048];
    for (int i = 0; i < 20; ++i) {
        std::string from_ip;
        std::uint16_t from_port = 0;
        const int received      = receiver.recv_from(buffer, from_ip, from_port);
        if (received <= 0) {
            break;
        }
        osc::for_each_message(
            std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
            [&](const osc::MessageView& msg) {
                if (msg.address() == kAddrNativeFace) {
                    std::span<const std::byte> blob;
                    if (msg.get_blob(0, blob) && blob.size() == kNativeFaceBytes) {
                        seen_face_blob = true;
                    }
                }
            });
    }
    FGB_CHECK(seen_face_blob);
}

FGB_TEST(vrchat_sink_native_eye_mode_keeps_non_eye_expression_params) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    VrchatSinkConfig cfg = loopback_config(port);
    cfg.face_mode        = FaceOutputMode::parameters;
    cfg.eye_mode         = EyeOutputMode::native;
    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    frame.set_shape(Shape::JawOpen, 0.75f);
    frame.eyes.left.valid           = true;
    frame.eyes.left.openness        = 0.2f;
    frame.eyes.left.gazePitchYawDeg = {10.0f, 12.0f};
    frame.eyes.right.valid          = true;
    frame.eyes.right.openness       = 0.2f;
    frame.eyes.right.gazePitchYawDeg = {10.0f, 12.0f};
    frame.add_channel(channel::kExpression);
    frame.add_channel(channel::kEyes);
    GazeState gaze;
    sink.submit(frame, gaze, 1'000'000'000ULL);
    sink.stop();

    std::byte buffer[4096];
    bool seen_native_eye = false;
    bool seen_jaw_open   = false;
    bool seen_eye_param  = false;
    for (int round = 0; round < 20; ++round) {
        std::string from_ip;
        std::uint16_t from_port = 0;
        const int received      = receiver.recv_from(buffer, from_ip, from_port);
        if (received <= 0) {
            if (round > 0 && seen_native_eye && seen_jaw_open) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        osc::for_each_message(
            std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
            [&](const osc::MessageView& msg) {
                const std::string_view addr = msg.address();
                if (addr.rfind("/tracking/eye/", 0) == 0) {
                    seen_native_eye = true;
                } else if (addr == "/avatar/parameters/FT/v2/JawOpen") {
                    seen_jaw_open = true;
                } else if (addr == "/avatar/parameters/FT/v2/EyeLeftX" ||
                           addr == "/avatar/parameters/LeftEyeX" ||
                           addr == "/avatar/parameters/FT/v2/EyeLidLeft") {
                    seen_eye_param = true;
                }
            });
    }
    FGB_CHECK(seen_native_eye);
    FGB_CHECK(seen_jaw_open);
    FGB_CHECK(!seen_eye_param);
}

namespace {

struct TempAvatarFile {
    std::filesystem::path path;
    explicit TempAvatarFile(std::string_view json_text) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("fgb-vrchat-avatar-" + std::to_string(stamp) + ".json");
        std::ofstream out{path, std::ios::binary};
        out << json_text;
    }
    ~TempAvatarFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

std::set<std::string> drain_osc_addresses(net::UdpSocket& receiver, int max_idle_rounds = 15) {
    std::set<std::string> addresses;
    std::byte buffer[4096];
    int idle = 0;
    while (idle < max_idle_rounds) {
        std::string from_ip;
        std::uint16_t from_port = 0;
        const int received      = receiver.recv_from(buffer, from_ip, from_port);
        if (received <= 0) {
            ++idle;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        idle = 0;
        osc::for_each_message(
            std::span<const std::byte>{buffer, static_cast<std::size_t>(received)},
            [&](const osc::MessageView& msg) {
                addresses.emplace(msg.address());
            });
    }
    return addresses;
}

FaceFrame make_full_active_frame(float jaw_open = 0.75f) {
    FaceFrame frame = FaceFrame::neutral();
    frame.eyes.left.valid            = true;
    frame.eyes.left.openness         = 0.3f;
    frame.eyes.left.gazePitchYawDeg  = {10.0f, 12.0f};
    frame.eyes.right.valid           = true;
    frame.eyes.right.openness        = 0.3f;
    frame.eyes.right.gazePitchYawDeg = {10.0f, 12.0f};
    frame.set_shape(Shape::EyeWideLeft, 0.4f);
    frame.set_shape(Shape::BrowInnerUpLeft, 0.5f);
    frame.set_shape(Shape::BrowOuterUpLeft, 0.5f);
    frame.set_shape(Shape::BrowLowererLeft, 0.6f);
    frame.set_shape(Shape::BrowLowererRight, 0.6f);
    frame.set_shape(Shape::JawOpen, jaw_open);
    frame.set_shape(Shape::JawRight, 0.8f);
    frame.set_shape(Shape::NoseSneerLeft, 0.5f);
    frame.set_shape(Shape::NoseSneerRight, 0.5f);
    frame.set_shape(Shape::MouthPressLeft, 0.5f);
    frame.set_shape(Shape::MouthPressRight, 0.5f);
    frame.add_channel(channel::kExpression);
    frame.add_channel(channel::kEyes);
    return frame;
}

constexpr std::string_view kScopedAvatarJson = R"({
  "id": "avtr_scope_test",
  "name": "ScopeTest",
  "parameters": [
    {"name": "FT/v2/EyeLeftX",     "input": {"address": "/avatar/parameters/FT/v2/EyeLeftX",     "type": "Float"}},
    {"name": "FT/v2/EyeLidLeft",   "input": {"address": "/avatar/parameters/FT/v2/EyeLidLeft",   "type": "Float"}},
    {"name": "FT/v2/EyeWideLeft",  "input": {"address": "/avatar/parameters/FT/v2/EyeWideLeft",  "type": "Float"}},
    {"name": "FT/v2/BrowUpLeft",   "input": {"address": "/avatar/parameters/FT/v2/BrowUpLeft",   "type": "Float"}},
    {"name": "FT/v2/JawOpen",      "input": {"address": "/avatar/parameters/FT/v2/JawOpen",      "type": "Float"}},
    {"name": "FT/v2/JawX1",        "input": {"address": "/avatar/parameters/FT/v2/JawX1",        "type": "Bool"}},
    {"name": "FT/v2/JawX2",        "input": {"address": "/avatar/parameters/FT/v2/JawX2",        "type": "Bool"}},
    {"name": "FT/v2/JawXNegative", "input": {"address": "/avatar/parameters/FT/v2/JawXNegative", "type": "Bool"}},
    {"name": "LeftEyeLid",         "input": {"address": "/avatar/parameters/LeftEyeLid",         "type": "Float"}},
    {"name": "BrowsDown",          "input": {"address": "/avatar/parameters/BrowsDown",          "type": "Float"}},
    {"name": "NoseSneer",          "input": {"address": "/avatar/parameters/NoseSneer",          "type": "Float"}},
    {"name": "MouthPress",         "input": {"address": "/avatar/parameters/MouthPress",         "type": "Float"}}
  ]
})";

} // namespace

FGB_TEST(output_scope_parsing) {
    OutputScope scope = OutputScope::lower_face;
    FGB_CHECK(parse_output_scope("all", scope));
    FGB_CHECK(scope == OutputScope::all);
    FGB_CHECK(std::string_view{to_string(scope)} == "all");

    FGB_CHECK(parse_output_scope("upper_face", scope));
    FGB_CHECK(scope == OutputScope::upper_face);
    FGB_CHECK(std::string_view{to_string(scope)} == "upper_face");

    FGB_CHECK(parse_output_scope("eyes_only", scope));
    FGB_CHECK(scope == OutputScope::eyes_only);
    FGB_CHECK(std::string_view{to_string(scope)} == "eyes_only");

    FGB_CHECK(parse_output_scope("lower_face", scope));
    FGB_CHECK(scope == OutputScope::lower_face);
    FGB_CHECK(std::string_view{to_string(scope)} == "lower_face");

    FGB_CHECK(!parse_output_scope("", scope));
    FGB_CHECK(!parse_output_scope("UPPER_FACE", scope));
    FGB_CHECK(!parse_output_scope("eye", scope));
}

FGB_TEST(vrchat_sink_output_scope_filters_params_and_heartbeat) {
    TempAvatarFile avatar{kScopedAvatarJson};
    const FaceFrame frame = make_full_active_frame();
    const GazeState gaze;

    auto run_case = [&](OutputScope scope, EyeOutputMode eye_mode,
                        EyeEndpointsMode eye_endpoints) -> std::pair<std::set<std::string>, RouterStatus> {
        net::UdpSocket receiver;
        const std::uint16_t port = open_receiver(receiver);
        FGB_CHECK(port != 0);

        VrchatSinkConfig cfg = loopback_config(port);
        cfg.discover_avatar  = true;
        cfg.avatar_config    = avatar.path.string();
        cfg.params_mode      = ParamsMode::both;
        cfg.eye_mode         = eye_mode;
        cfg.eye_endpoints    = eye_endpoints;
        cfg.output_scope     = scope;
        cfg.min_interval_ns  = 0;

        VrchatSink sink{cfg};
        FGB_CHECK(sink.start());
        // 首帧 + 两次 1 Hz 心跳，确保心跳也不会把被屏蔽区域发成 0
        sink.submit(frame, gaze, 1'000'000'000ULL);
        sink.submit(frame, gaze, 2'100'000'000ULL);
        sink.submit(frame, gaze, 3'200'000'000ULL);
        const RouterStatus status = sink.status();
        sink.stop();
        return {drain_osc_addresses(receiver), status};
    };

    // upper_face：眼部 + 眉毛，零下半脸（含 float 与 binary 位/符号位、v1 混入项）
    {
        const auto [addrs, st] = run_case(OutputScope::upper_face, EyeOutputMode::parameters,
                                          EyeEndpointsMode::auto_);
        FGB_CHECK(st.output_scope == OutputScope::upper_face);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLidLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeWideLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/BrowUpLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/LeftEyeLid") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/BrowsDown") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawX1") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawX2") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawXNegative") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/NoseSneer") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/MouthPress") == 0);
    }

    // eyes_only：仅眼部，不含眉毛与下半脸
    {
        const auto [addrs, st] = run_case(OutputScope::eyes_only, EyeOutputMode::parameters,
                                          EyeEndpointsMode::auto_);
        FGB_CHECK(st.output_scope == OutputScope::eyes_only);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLidLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeWideLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/LeftEyeLid") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/BrowUpLeft") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/BrowsDown") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawX1") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/NoseSneer") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/MouthPress") == 0);
    }

    // eyes_only + eye_mode=native：/tracking/eye/* + EyeWideLeft，无 EyeLeftX/EyeLidLeft/Brow/Jaw
    {
        const auto [addrs, st] = run_case(OutputScope::eyes_only, EyeOutputMode::native,
                                          EyeEndpointsMode::auto_);
        FGB_CHECK(st.eye_endpoints);
        FGB_CHECK(!st.eye_params);
        FGB_CHECK(addrs.count("/tracking/eye/LeftRightPitchYaw") == 1);
        FGB_CHECK(addrs.count("/tracking/eye/EyesClosedAmount") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeWideLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLidLeft") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/BrowUpLeft") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);
    }

    // lower_face + eye_endpoints=always：仅下半脸，不发眼/眉参数也不发 /tracking/eye/*
    {
        const auto [addrs, st] = run_case(OutputScope::lower_face, EyeOutputMode::both,
                                          EyeEndpointsMode::always);
        FGB_CHECK(!st.eye_params);
        FGB_CHECK(!st.eye_endpoints);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawX1") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawX2") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawXNegative") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/NoseSneer") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/MouthPress") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLidLeft") == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/BrowUpLeft") == 0);
        FGB_CHECK(addrs.count("/tracking/eye/LeftRightPitchYaw") == 0);
        FGB_CHECK(addrs.count("/tracking/eye/EyesClosedAmount") == 0);
    }
}

FGB_TEST(vrchat_sink_partial_scope_suppresses_native_face_blob) {
    // 1. 强制 native + upper_face：仍不发 /tracking/face/v1，改发上半脸参数
    {
        net::UdpSocket receiver;
        const std::uint16_t port = open_receiver(receiver);
        FGB_CHECK(port != 0);

        VrchatSinkConfig cfg = loopback_config(port);
        cfg.face_mode        = FaceOutputMode::native;
        cfg.output_scope     = OutputScope::upper_face;
        cfg.min_interval_ns  = 0;

        VrchatSink sink{cfg};
        FGB_CHECK(sink.start());
        sink.submit(make_full_active_frame(), GazeState{}, 1'000'000'000ULL);
        const RouterStatus status = sink.status();
        sink.stop();

        FGB_CHECK(!status.face_native);
        const auto addrs = drain_osc_addresses(receiver);
        FGB_CHECK(addrs.count(kAddrNativeFace) == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/BrowUpLeft") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);
    }

    // 2. auto + OSCQuery 报告 avatarfullfacetracking=true + eyes_only：也不发 blob
    {
        net::UdpSocket receiver;
        const std::uint16_t udp_port = open_receiver(receiver);
        FGB_CHECK(udp_port != 0);

        net::TcpListener server;
        std::string listen_error;
        FGB_CHECK(server.listen(0, listen_error));
        const std::uint16_t http_port = server.port();

        std::atomic<bool> stop_server{false};
        std::thread http_thread([&]() {
            const auto send_json = [](std::intptr_t conn, const std::string& body) {
                const std::string resp =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                net::TcpListener::send_all(conn, resp.data(), resp.size());
            };
            while (!stop_server.load(std::memory_order_acquire)) {
                const std::intptr_t conn = server.accept(25);
                if (conn < 0) {
                    continue;
                }
                char req[1024];
                if (net::TcpListener::recv_request(conn, req, sizeof(req)) > 0) {
                    send_json(
                        conn,
                        R"({"FULL_PATH":"/","ACCESS":0,"CONTENTS":{"avatar":{"FULL_PATH":"/avatar","ACCESS":0,"CONTENTS":{)"
                        R"("change":{"FULL_PATH":"/avatar/change","ACCESS":3,"TYPE":"s","VALUE":["avtr_native_scoped"]},)"
                        R"("name":{"FULL_PATH":"/avatar/name","ACCESS":1,"TYPE":"s","VALUE":["NativeScoped"]},)"
                        R"("avatarfullfacetracking":{"FULL_PATH":"/avatar/avatarfullfacetracking","ACCESS":1,"TYPE":"T","VALUE":[true]},)"
                        R"("parameters":{"FULL_PATH":"/avatar/parameters","ACCESS":0,"CONTENTS":{"FT":{"FULL_PATH":"/avatar/parameters/FT","ACCESS":0,"CONTENTS":{"v2":{"FULL_PATH":"/avatar/parameters/FT/v2","ACCESS":0,"CONTENTS":{)"
                        R"("EyeLeftX":{"FULL_PATH":"/avatar/parameters/FT/v2/EyeLeftX","ACCESS":3,"TYPE":"f","VALUE":[0.0]},)"
                        R"("JawOpen":{"FULL_PATH":"/avatar/parameters/FT/v2/JawOpen","ACCESS":3,"TYPE":"f","VALUE":[0.0]})"
                        R"(}}}}}}}}}})");
                }
                net::TcpListener::close_conn(conn);
            }
        });

        VrchatSinkConfig cfg;
        cfg.host            = "127.0.0.1";
        cfg.port            = udp_port;
        cfg.discover_avatar = true;
        cfg.use_oscquery    = true;
        cfg.oscquery_url    = "http://127.0.0.1:" + std::to_string(http_port) + "/";
        cfg.avatar_poll_ms  = 0;
        cfg.face_mode       = FaceOutputMode::auto_;
        cfg.output_scope    = OutputScope::eyes_only;
        cfg.min_interval_ns = 0;

        VrchatSink sink{cfg};
        FGB_CHECK(sink.start());
        sink.submit(make_full_active_frame(), GazeState{}, 1'000'000'000ULL);
        const RouterStatus status = sink.status();
        sink.stop();

        stop_server.store(true, std::memory_order_release);
        http_thread.join();
        server.close();

        FGB_CHECK(status.face_native_known);
        FGB_CHECK(!status.face_native);
        const auto addrs = drain_osc_addresses(receiver);
        FGB_CHECK(addrs.count(kAddrNativeFace) == 0);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 1);
        FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);
    }
}

FGB_TEST(vrchat_sink_hot_switch_output_scope) {
    net::UdpSocket receiver;
    const std::uint16_t port = open_receiver(receiver);
    FGB_CHECK(port != 0);
    if (port == 0) {
        return;
    }

    TempAvatarFile avatar{kScopedAvatarJson};
    VrchatSinkConfig cfg = loopback_config(port);
    cfg.discover_avatar  = true;
    cfg.avatar_config    = avatar.path.string();
    cfg.params_mode      = ParamsMode::v2;
    cfg.output_scope     = OutputScope::all;
    cfg.min_interval_ns  = 0;

    VrchatSink sink{cfg};
    FGB_CHECK(sink.start());

    // 1. all 模式下能收到 JawOpen
    sink.submit(make_full_active_frame(0.7f), GazeState{}, 1'000'000'000ULL);
    auto addrs = drain_osc_addresses(receiver);
    FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 1);

    // 2. 热切到 eyes_only：不发 JawOpen（也不补写 0），心跳同样不发
    sink.set_output_scope(OutputScope::eyes_only);
    sink.submit(make_full_active_frame(0.1f), GazeState{}, 1'100'000'000ULL);
    sink.submit(make_full_active_frame(0.9f), GazeState{}, 2'200'000'000ULL);
    addrs = drain_osc_addresses(receiver);
    FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/EyeLeftX") == 1);
    FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 0);

    // 3. 热切回 all：不用等 1 秒心跳，下一帧立即恢复发送 JawOpen
    sink.set_output_scope(OutputScope::all);
    sink.submit(make_full_active_frame(0.9f), GazeState{}, 2'250'000'000ULL);
    addrs = drain_osc_addresses(receiver);
    FGB_CHECK(addrs.count("/avatar/parameters/FT/v2/JawOpen") == 1);

    sink.stop();
}
