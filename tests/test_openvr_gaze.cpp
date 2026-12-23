// OpenVR 注视输出、冲突回避门控与驱动路径解析的单测。
#include "openvr/driver_reg.hpp"
#include "openvr/gaze_shm.hpp"
#include "sinks/openvr_gaze_sink.hpp"

#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>

using namespace fgb;

namespace {

bool near_f(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

} // namespace

FGB_TEST(openvr_gaze_shm_seqlock_roundtrip) {
    openvr_gaze::OpenVrGazeShm shm{};
    openvr_gaze::EngineToDriver out{};
    FGB_CHECK(!openvr_gaze::read_engine(shm, out));

    openvr_gaze::EngineToDriver in{};
    in.publish_qpc = 123456789ull;
    in.origin_x    = 0.01f;
    in.origin_y    = 0.02f;
    in.origin_z    = 0.03f;
    in.target_x    = 0.25f;
    in.target_y    = -0.15f;
    in.target_z    = -2.0f;
    in.enabled     = 1;
    in.active      = 1;
    in.valid       = 1;
    in.tracked     = 1;

    openvr_gaze::write_engine(shm, in);
    FGB_CHECK(openvr_gaze::shm_header_valid(shm));
    FGB_CHECK(openvr_gaze::read_engine(shm, out));
    FGB_CHECK(out.publish_qpc == in.publish_qpc);
    FGB_CHECK(near_f(out.target_x, in.target_x));
    FGB_CHECK(near_f(out.target_y, in.target_y));
    FGB_CHECK(near_f(out.target_z, in.target_z));
    FGB_CHECK(out.enabled == 1 && out.active == 1 && out.valid == 1 && out.tracked == 1);
}

FGB_TEST(openvr_gaze_gate_states) {
    OpenVrGateInputs g{};
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::Disabled);

    g.enabled = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::SteamVrNotRunning);

    g.steamvr_running      = true;
    g.driver_native_active = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::NativeGazePresent);

    g.driver_native_active    = false;
    g.client_foveation_native = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::NativeGazePresent);

    g.client_foveation_native = false;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::DriverNotRegistered);

    g.driver_registered = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::DriverNotLoaded);

    g.driver_loaded = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::HmdNotAttached);

    g.hmd_attached = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::None);

    // 驱动已加载时忽略客户端只读 foveation 探测，避免停发/短暂无数据后自激误判
    g.driver_native_active    = false;
    g.client_foveation_native = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::None);

    // 驱动已加载且驱动侧拦截到原生帧时仍然退让
    g.driver_native_active = true;
    FGB_CHECK(OpenVrGazeSink::evaluate_gate(g) == OpenVrNoData::NativeGazePresent);
}

FGB_TEST(openvr_gaze_build_payload_direction_and_stale) {
    OpenVrSinkConfig cfg{};
    cfg.enabled            = true;
    cfg.default_vergence_m = 2.0f;

    GazeState gaze{};
    gaze.valid         = true;
    gaze.dir_local     = Vec3{0.0f, 0.0f, -1.0f};
    gaze.vergence_m    = 3.5f;
    gaze.capture_ts_ns = 1'000'000'000ull;

    openvr_gaze::EngineToDriver payload{};
    OpenVrNoData reason = OpenVrNoData::Disabled;
    FGB_CHECK(OpenVrGazeSink::build_payload(gaze, 1'020'000'000ull, cfg, payload, reason));
    FGB_CHECK(reason == OpenVrNoData::None);
    FGB_CHECK(near_f(payload.origin_x, 0.0f));
    FGB_CHECK(near_f(payload.target_x, 0.0f));
    FGB_CHECK(near_f(payload.target_y, 0.0f));
    FGB_CHECK(near_f(payload.target_z, -3.5f));

    // 无聚散距离时回退默认 2 米
    gaze.vergence_m = 0.0f;
    FGB_CHECK(OpenVrGazeSink::build_payload(gaze, 1'020'000'000ull, cfg, payload, reason));
    FGB_CHECK(near_f(payload.target_z, -2.0f));

    // 超过 100 ms 视为过期
    FGB_CHECK(!OpenVrGazeSink::build_payload(gaze, 1'200'000'000ull, cfg, payload, reason));
    FGB_CHECK(reason == OpenVrNoData::StaleGaze);
}

FGB_TEST(openvr_gaze_build_payload_2d_viewport_fallback) {
    OpenVrSinkConfig cfg{};
    cfg.enabled            = true;
    cfg.default_vergence_m = 2.0f;

    GazeState gaze{};
    gaze.valid             = false;
    gaze.point_viewport    = true;
    gaze.space             = GazeSpace::calibrated;
    gaze.left_point_valid  = true;
    gaze.right_point_valid = true;
    gaze.left_point_2d     = Vec2{0.5f, 0.5f};
    gaze.right_point_2d    = Vec2{0.5f, 0.5f};
    gaze.capture_ts_ns     = 500'000'000ull;

    openvr_gaze::EngineToDriver payload{};
    OpenVrNoData reason = OpenVrNoData::Disabled;
    // 无头显投影时不能编方向
    FGB_CHECK(!OpenVrGazeSink::build_payload(gaze, 510'000'000ull, cfg, payload, reason));
    FGB_CHECK(reason == OpenVrNoData::NoGaze);

    // 注入对称投影后，视口中心 (0.5, 0.5) 反投影为正前方 (0, 0, -2)
    cfg.projection = GazeProjection::symmetric(1.0f, 1.0f);
    FGB_CHECK(OpenVrGazeSink::build_payload(gaze, 510'000'000ull, cfg, payload, reason));
    FGB_CHECK(reason == OpenVrNoData::None);
    FGB_CHECK(near_f(payload.target_x, 0.0f));
    FGB_CHECK(near_f(payload.target_y, 0.0f));
    FGB_CHECK(near_f(payload.target_z, -2.0f));
}

FGB_TEST(openvr_driver_reg_parse_external_drivers) {
    const std::string json = R"({
  "config": [ "C:\\Steam\\config" ],
  "external_drivers": [
    "D:\\Apps\\FaceGazeBridge\\runtime\\openvr-driver",
    "C:/Program Files/OtherDriver"
  ],
  "runtime": [ "C:\\Steam\\steamapps\\common\\SteamVR" ]
})";
    const auto drivers = steamvr::parse_external_drivers(json);
    FGB_CHECK(drivers.size() == 2);
    FGB_CHECK(steamvr::is_driver_path_listed(
        drivers, std::filesystem::path{"d:/apps/facegazebridge/runtime/openvr-driver/"}));
    FGB_CHECK(!steamvr::is_driver_path_listed(
        drivers, std::filesystem::path{"D:/Other/runtime/openvr-driver"}));
    FGB_CHECK(steamvr::is_fgb_eye_driver_entry(drivers[0]));
    FGB_CHECK(!steamvr::is_fgb_eye_driver_entry(drivers[1]));
}

FGB_TEST(openvr_sink_defaults_off_and_ignores_when_disabled) {
    OpenVrSinkConfig cfg{};
    FGB_CHECK(!cfg.enabled);
    FGB_CHECK(cfg.rate_hz == 90);

    OpenVrGazeSink sink(cfg);
    FGB_CHECK(sink.start());

    FaceFrame frame = FaceFrame::neutral();
    GazeState gaze{};
    gaze.valid     = true;
    gaze.dir_local = Vec3{0.0f, 0.0f, -1.0f};
    sink.submit(frame, gaze, 1'000'000'000ull);

    const OpenVrSinkStatus st = sink.status();
    FGB_CHECK(!st.enabled);
    FGB_CHECK(!st.active);
    FGB_CHECK(st.reason == OpenVrNoData::Disabled);
    FGB_CHECK(st.messages == 0);
    sink.stop();
}
