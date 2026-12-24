#include "web/ipc.hpp"
#include "web/ipc_internal.hpp"

#include "base/clock.hpp"
#include "base/diagnostics.hpp"
#include "base/json.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "base/version.hpp"
#include "config/osc_map.hpp"
#include "params/catalog.hpp"
#include "params/preview_tap.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>

namespace fgb::web {

using json::JsonWriter;
using namespace detail;

void IpcServer::build_hello(std::string& out) const {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("hello");
    writer.key("protocol").integer(1);
    writer.key("app").str("FaceGazeBridge");
    writer.key("version").str(fgb::version::full());
    writer.key("port").integer(static_cast<long long>(server_.port()));
    writer.obj_end();
}

void IpcServer::build_catalog(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("catalog");

    // 快照一次：引擎线程可能正在因为换头像重绑 router。
    // 用 bound_flags 而不是地址：只声明了 `<名>1/2/4` 的二进制参数没有主地址，
    // 用地址判空会在界面上把 PupilDilation / JawX 这类参数误标成"未绑定"。
    RouterStatus router_status =
        ctx_.sink != nullptr ? ctx_.sink->status() : RouterStatus{};
    if (ctx_.sink == nullptr) {
        parse_output_scope(ctx_.output_scope, router_status.output_scope);
    }
    const std::vector<std::uint8_t> bound_flags =
        ctx_.sink != nullptr ? ctx_.sink->bound_flags() : std::vector<std::uint8_t>{};
    const std::vector<std::string> bound_addrs =
        ctx_.sink != nullptr ? ctx_.sink->bound_addresses() : std::vector<std::string>{};
    std::size_t index = 0;

    writer.key("names").arr_begin();
    for (const params::Group& group : params::groups()) {
        for (const params::ParamEntry& entry : group.entries) {
            std::string name{group.name_prefix};
            name.append(entry.name);
            writer.str(name);
            ++index;
        }
    }
    writer.arr_end();

    index = 0;
    writer.key("sent").arr_begin();
    const auto groups = params::groups();
    for (std::size_t g = 0; g < groups.size(); ++g) {
        const params::Group& group = groups[g];
        const bool allowed         = mode_allows(ctx_.params_mode, is_v2_group(group));
        for (const params::ParamEntry& entry : group.entries) {
            const bool bound = index < bound_flags.size() && bound_flags[index] != 0;
            const bool sent  = router_status.face_native
                                   ? is_native_face_param(g, entry.name)
                                   : (allowed && bound &&
                                      scope_allows_region(router_status.output_scope, entry.region));
            writer.boolean(sent);
            ++index;
        }
    }
    writer.arr_end();

    index = 0;
    writer.key("addresses").arr_begin();
    for (const params::Group& group : params::groups()) {
        for (std::size_t i = 0; i < group.entries.size(); ++i) {
            writer.str(index < bound_addrs.size() ? bound_addrs[index] : std::string{});
            ++index;
        }
    }
    writer.arr_end();

    writer.key("count").integer(static_cast<long long>(index));
    writer.obj_end();
}

void IpcServer::build_metrics(std::string& out) {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();

    const EngineStats stats = ctx_.engine != nullptr ? ctx_.engine->stats() : EngineStats{};

    writer.key("source").str(ctx_.source_name);
    // 当前日志级别：设置页的下拉框要显示"真正在用的那一档"。以前只在用户自己改时
    // 才知道，重启（或 --verbose）之后下拉框和实际级别就对不上了。
    writer.key("log_level").str(level_name(log::level()));
    writer.key("source_ok").boolean(stats.frames_in > 0);
    writer.key("frames_in").integer(static_cast<long long>(stats.frames_in));
    writer.key("ticks").integer(static_cast<long long>(stats.ticks));
    writer.key("late_ticks").integer(static_cast<long long>(stats.late_ticks));
    writer.key("resumes").integer(static_cast<long long>(stats.resumes));
    writer.key("fps").num(last_fps_, 1);
    // 暂停状态必须由引擎说了算：页面自己记一个 bool 会在重连/多窗口时和真实状态打架
    writer.key("paused").boolean(ctx_.engine != nullptr && ctx_.engine->paused());

    // tick 工作时间：看引擎主循环本身有没有被某一路输出拖慢
    const TickStats::Snapshot work =
        ctx_.engine != nullptr ? ctx_.engine->tick_stats() : TickStats::Snapshot{};
    writer.key("tick_work");
    writer.obj_begin();
    writer.key("avg_us").num(work.avg_us, 3);
    writer.key("p50_us").num(work.p50_us, 3);
    writer.key("p95_us").num(work.p95_us, 3);
    writer.key("max_us").num(work.max_us, 3);
    writer.key("samples").integer(static_cast<long long>(work.samples));
    writer.obj_end();

    // 进程资源 1 Hz 采样：状态页要看到长跑里有没有内存/句柄增长
    const auto now = std::chrono::steady_clock::now();
    if (last_process_sample_.time_since_epoch().count() == 0 ||
        now - last_process_sample_ >= std::chrono::seconds(1)) {
        last_process_        = process_sampler_.sample();
        last_process_sample_ = now;
    }
    writer.key("process");
    writer.obj_begin();
    writer.key("cpu_percent").num(last_process_.cpu_percent, 1);
    writer.key("working_set_mb").num(last_process_.working_set_mb, 1);
    writer.key("handles").integer(static_cast<long long>(last_process_.handles));
    writer.obj_end();

    RouterStatus router_status =
        ctx_.sink != nullptr ? ctx_.sink->status() : RouterStatus{};
    if (ctx_.sink == nullptr) {
        parse_output_scope(ctx_.output_scope, router_status.output_scope);
    }
    if (ctx_.sink != nullptr) {
        const SinkStats sink_stats = ctx_.sink->stats();
        writer.key("messages").integer(static_cast<long long>(sink_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(sink_stats.bytes));
    } else {
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.key("avatar_name").str(router_status.avatar_name);
    writer.key("avatar_id").str(router_status.avatar_id);
    writer.key("avatar_source").str(router_status.avatar_source);
    writer.key("bound_to_avatar").boolean(router_status.bound);
    writer.key("param_count").integer(static_cast<long long>(router_status.param_count));
    writer.key("target_count").integer(static_cast<long long>(router_status.target_count));
    writer.key("binary_count").integer(static_cast<long long>(router_status.binary_count));
    writer.key("matched").integer(static_cast<long long>(router_status.matched));

    writer.key("params_mode").str(ctx_.params_mode);
    writer.key("eye_mode").str(ctx_.eye_mode);
    writer.key("eye_angles").str(ctx_.eye_angles);
    writer.key("face_mode").str(ctx_.face_mode);
    writer.key("output_scope").str(ctx_.sink != nullptr ? to_string(router_status.output_scope)
                                                        : ctx_.output_scope);
    // face_mode 是配置，face_native 是"这一帧实际走哪条"，两者在 auto 下可能不同
    writer.key("face_native").boolean(router_status.face_native);
    writer.key("face_native_known").boolean(router_status.face_native_known);
    // 眼动实际走哪条通道 / 角度取自哪儿：界面上"当前使用的是什么"直接读这几个
    writer.key("eye_blob").boolean(router_status.eye_blob);
    writer.key("eye_params").boolean(router_status.eye_params);
    writer.key("eye_endpoints").boolean(router_status.eye_endpoints);
    writer.key("eye_gaze_channel").boolean(router_status.eye_gaze_channel);
    writer.key("eye_angles_from_gaze").boolean(router_status.eye_angles_from_gaze);
    writer.key("clients").integer(static_cast<long long>(server_.ready_count()));

    // 每个模块实例的运行态。多实例时按 display_name 区分（与 --eye-source 用的是同一个名字）
    writer.key("modules").arr_begin();
    for (const RunningModule& module : ctx_.running_modules) {
        writer.obj_begin();
        writer.key("name").str(module.display_name);
        writer.key("module_id").str(module.module_id);
        writer.key("module_name").str(module.module_name);
        writer.key("state").str(module_state(module));

        // 模块自己报的错优先：它比"等待初始化超时"这类描述具体
        ModuleRuntimeStatus status;
        if (module.source != nullptr) {
            const auto runtime = module.source->module_status();
            if (runtime.has_value()) {
                status = *runtime;
            }
        }
        writer.key("error").str(status.error);
        writer.key("restarts").integer(static_cast<long long>(status.restarts));
        writer.key("alive").boolean(status.alive);
        writer.key("capabilities").integer(static_cast<long long>(status.capabilities));
        writer.key("host_process").boolean(module.host_process);
        writer.obj_end();
    }
    writer.arr_end();

    // 第二路输出（VMC）：界面上要能确认"确实发出去了多少"，否则联调只能靠猜
    writer.key("shm_out");
    writer.obj_begin();
    if (ctx_.shm_out != nullptr) {
        const SinkStats shm_stats = ctx_.shm_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("name").str(ctx_.shm_out->mapping_name());
        writer.key("messages").integer(static_cast<long long>(shm_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(shm_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("name").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("vmc_out");
    writer.obj_begin();
    if (ctx_.vmc_out != nullptr) {
        const SinkStats vmc_stats = ctx_.vmc_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("target").str(ctx_.vmc_out->target());
        writer.key("messages").integer(static_cast<long long>(vmc_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(vmc_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("target").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("ws_out");
    writer.obj_begin();
    if (ctx_.ws_out != nullptr) {
        const SinkStats ws_stats = ctx_.ws_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("listening").boolean(ctx_.ws_out->listening());
        writer.key("target").str("ws://127.0.0.1:" + std::to_string(ctx_.ws_out->port()) + "/ws");
        writer.key("clients").integer(static_cast<long long>(ctx_.ws_out->clients()));
        writer.key("messages").integer(static_cast<long long>(ws_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(ws_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("listening").boolean(false);
        writer.key("target").str("");
        writer.key("clients").integer(0);
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("udp_out");
    writer.obj_begin();
    if (ctx_.udp_out != nullptr) {
        const SinkStats udp_stats = ctx_.udp_out->stats();
        writer.key("enabled").boolean(true);
        writer.key("target").str(ctx_.udp_out->target());
        writer.key("messages").integer(static_cast<long long>(udp_stats.messages));
        writer.key("bytes").integer(static_cast<long long>(udp_stats.bytes));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("target").str("");
        writer.key("messages").integer(0);
        writer.key("bytes").integer(0);
    }
    writer.obj_end();

    writer.key("openvr_out");
    writer.obj_begin();
    if (ctx_.openvr_out != nullptr) {
        const OpenVrSinkStatus ovr = ctx_.openvr_out->status();
        writer.key("enabled").boolean(ovr.enabled);
        writer.key("active").boolean(ovr.active);
        writer.key("steamvr_running").boolean(ovr.steamvr_running);
        writer.key("driver_registered").boolean(ovr.driver_registered);
        writer.key("driver_loaded").boolean(ovr.driver_loaded);
        writer.key("hmd_attached").boolean(ovr.hmd_attached);
        writer.key("native_gaze").boolean(ovr.native_gaze);
        writer.key("reason").str(openvr_no_data_code(ovr.reason));
        writer.key("reason_text").str(openvr_no_data_message(ovr.reason));
        writer.key("messages").integer(static_cast<long long>(ovr.messages));
        writer.key("errors").integer(static_cast<long long>(ovr.errors));
        writer.key("suppressed").integer(static_cast<long long>(ovr.suppressed));
        writer.key("driver_submitted").integer(static_cast<long long>(ovr.driver_submitted));
    } else {
        writer.key("enabled").boolean(false);
        writer.key("active").boolean(false);
        writer.key("steamvr_running").boolean(false);
        writer.key("driver_registered").boolean(false);
        writer.key("driver_loaded").boolean(false);
        writer.key("hmd_attached").boolean(false);
        writer.key("native_gaze").boolean(false);
        writer.key("reason").str("disabled");
        writer.key("reason_text").str(openvr_no_data_message(OpenVrNoData::Disabled));
        writer.key("messages").integer(0);
        writer.key("errors").integer(0);
        writer.key("suppressed").integer(0);
        writer.key("driver_submitted").integer(0);
    }
    writer.obj_end();

    // 保存的输出设置（输出页表单用）。与上面的 *_out 是两回事：
    // 上面是"这次实际开了什么"，这里是"下次启动会按什么开"。
    writer.key("outputs");
    writer.obj_begin();
    writer.key("vrchat").str(
        config::format_target(ctx_.outputs.vrchat_host, ctx_.outputs.vrchat_port));
    writer.key("eye_mode").str(ctx_.outputs.eye_mode);
    writer.key("params_mode").str(ctx_.outputs.params_mode);
    writer.key("face_mode").str(ctx_.outputs.face_mode);
    writer.key("output_scope").str(ctx_.outputs.output_scope);
    writer.key("eye_endpoints").str(ctx_.outputs.eye_endpoints);
    writer.key("eye_angles").str(ctx_.outputs.eye_angles);
    writer.key("vrchat_enabled").boolean(ctx_.outputs.vrchat_enabled);
    writer.key("vmc_enabled").boolean(ctx_.outputs.vmc_enabled);
    writer.key("vmc_target").str(
        config::format_target(ctx_.outputs.vmc_host, ctx_.outputs.vmc_port));
    writer.key("shm_enabled").boolean(ctx_.outputs.shm_enabled);
    writer.key("shm_name").str(ctx_.outputs.shm_name);
    writer.key("ws_enabled").boolean(ctx_.outputs.ws_enabled);
    writer.key("ws_port").integer(static_cast<long long>(ctx_.outputs.ws_port));
    writer.key("ws_rate").integer(ctx_.outputs.ws_rate_hz);
    writer.key("ws_all").boolean(ctx_.outputs.ws_all_shapes);
    writer.key("udp_enabled").boolean(ctx_.outputs.udp_enabled);
    writer.key("udp_target").str(
        config::format_target(ctx_.outputs.udp_host, ctx_.outputs.udp_port));
    writer.key("udp_rate").integer(ctx_.outputs.udp_rate_hz);
    writer.key("openvr_enabled").boolean(ctx_.outputs.openvr_enabled);
    writer.key("openvr_rate").integer(ctx_.outputs.openvr_rate_hz);
    writer.obj_end();

    // 每个输入源的贡献：多源合并后，"谁在喂哪一路"必须看得见，
    // 否则用户只会看到"眼睛不动"，然后去怀疑滤波。
    writer.key("sources").arr_begin();
    if (ctx_.engine != nullptr) {
        for (const SourceReport& report : ctx_.engine->source_report()) {
            writer.obj_begin();
            writer.key("name").str(report.name);
            writer.key("frames").integer(static_cast<long long>(report.frames));
            // 每源帧率：界面按模块分开显示，不再只看一个总和
            const auto fps_it = source_fps_.find(report.name);
            writer.key("fps").num(fps_it != source_fps_.end() ? fps_it->second : 0.0, 1);
            writer.key("age_ms").num(static_cast<double>(report.age_ns) / 1'000'000.0);
            writer.key("fresh").boolean(report.fresh);
            writer.key("expression").boolean(report.used_expression);
            writer.key("upper_expression").boolean(report.used_upper_expression);
            writer.key("eyes").boolean(report.used_eyes);
            writer.key("gaze").boolean(report.used_gaze);
            writer.key("head").boolean(report.used_head);
            writer.key("eyes_left").boolean(report.used_eyes_left);
            writer.key("eyes_right").boolean(report.used_eyes_right);
            writer.key("gaze_left").boolean(report.used_gaze_left);
            writer.key("gaze_right").boolean(report.used_gaze_right);
            writer.key("has_expression").boolean(report.provides_expression);
            writer.key("has_upper_expression").boolean(report.provides_upper_expression);
            writer.key("has_eyes").boolean(report.provides_eyes);
            writer.key("has_gaze").boolean(report.provides_gaze);
            writer.key("has_head").boolean(report.provides_head);
            writer.obj_end();
        }
    }
    writer.arr_end();

    writer.key("filter");
    writer.obj_begin();
    if (ctx_.filter != nullptr) {
        writer.key("available").boolean(true);
        writer.key("enabled").boolean(ctx_.filter->enabled());
        writer.key("min_cutoff").num(ctx_.filter->min_cutoff(), 2);
        writer.key("beta").num(ctx_.filter->beta(), 2);
    } else {
        writer.key("available").boolean(false);
        writer.key("enabled").boolean(false);
        writer.key("min_cutoff").num(0.0, 2);
        writer.key("beta").num(0.0, 2);
    }
    writer.obj_end();

    writer.key("gaze_stabilizer");
    writer.obj_begin();
    if (ctx_.engine != nullptr) {
        const GazeStabilizerConfig gs = ctx_.engine->gaze_stabilizer_config();
        writer.key("blink_hold").boolean(gs.blink_hold);
        writer.key("blink_enter").num(gs.blink_enter, 3);
        writer.key("tail_ms").num(gs.tail_ms, 1);
        writer.key("handoff_deg").num(gs.handoff_deg, 2);
    } else {
        writer.key("blink_hold").boolean(ctx_.settings.gaze_blink_hold);
        writer.key("blink_enter").num(ctx_.settings.gaze_blink_enter, 3);
        writer.key("tail_ms").num(ctx_.settings.gaze_blink_tail_ms, 1);
        writer.key("handoff_deg").num(ctx_.settings.gaze_blink_handoff_deg, 2);
    }
    writer.obj_end();

    writer.key("direct_inputs");
    writer.obj_begin();
    writer.key("vmc_enabled").boolean(ctx_.settings.vmc_in_enabled);
    writer.key("vmc_port").integer(ctx_.settings.vmc_in_port);
    writer.key("livelink_enabled").boolean(ctx_.settings.livelink_in_enabled);
    writer.key("livelink_port").integer(ctx_.settings.livelink_in_port);
    writer.key("osc_enabled").boolean(ctx_.settings.osc_in_enabled);
    writer.key("osc_port").integer(ctx_.settings.osc_in_port);
    writer.obj_end();

    writer.key("capture");
    writer.obj_begin();
    if (ctx_.capture_out != nullptr) {
        const CaptureStatus cs = ctx_.capture_out->status();
        writer.key("available").boolean(true);
        writer.key("recording").boolean(cs.recording);
        writer.key("frames").integer(static_cast<long long>(cs.frames));
        writer.key("path").str(cs.path);
    } else {
        writer.key("available").boolean(false);
        writer.key("recording").boolean(false);
        writer.key("frames").integer(0);
        writer.key("path").str("");
    }
    writer.obj_end();

    writer.key("replay");
    writer.obj_begin();
    writer.key("enabled").boolean(ctx_.settings.replay_enabled);
    writer.key("path").str(ctx_.settings.replay_path);
    writer.key("speed").num(ctx_.settings.replay_speed, 2);
    writer.key("loop").boolean(ctx_.settings.replay_loop);
    writer.obj_end();

    writer.obj_end();
}

void IpcServer::build_status(std::string& out) {
    // 状态消息 = {"type":"status"} + 指标
    std::string metrics;
    build_metrics(metrics);
    out.assign(R"({"type":"status",)");
    out.append(metrics, 1, metrics.size() - 1); // 跳过 metrics 自己的 '{'
}

void IpcServer::build_vrss(std::string& out) {
    vrss::WorkflowSnapshot snap;
    if (ctx_.vrss != nullptr) {
        snap = ctx_.vrss->snapshot();
    } else {
        snap.enabled = ctx_.outputs.vrss_enabled;
        snap.state   = ctx_.outputs.vrss_enabled ? "blocked" : "off";
        for (std::size_t i = 0; i < snap.steps.size(); ++i) {
            snap.steps[i].id = static_cast<vrss::StepId>(i);
        }
    }
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("vrss");
    writer.key("enabled").boolean(snap.enabled);
    writer.key("state").str(snap.state);

    writer.key("steps").arr_begin();
    for (const vrss::StepStatus& step : snap.steps) {
        writer.obj_begin();
        writer.key("id").str(vrss_step_id(step.id));
        writer.key("state").str(vrss_step_state(step.state));
        writer.key("detail").str(step.detail);
        writer.obj_end();
    }
    writer.arr_end();

    writer.key("provider");
    writer.obj_begin();
    writer.key("running").boolean(snap.provider.running);
    writer.key("registered").boolean(snap.provider.registered);
    writer.key("fresh").boolean(snap.provider.fresh);
    writer.key("pid").integer(snap.provider.pid);
    writer.key("consumer_count").integer(snap.provider.consumer_count);
    writer.key("sent").integer(static_cast<long long>(snap.provider.sent));
    writer.key("submit_failures").integer(static_cast<long long>(snap.provider.submit_failures));
    writer.key("delivery_state").str(snap.provider.delivery_state);
    writer.key("age_s").num(snap.provider.age_seconds, 2);
    writer.obj_end();

    writer.key("driver");
    writer.obj_begin();
    writer.key("nvidia").boolean(snap.driver.nvidia);
    writer.key("supported").boolean(snap.driver.supported);
    writer.key("experimental").boolean(snap.driver.experimental);
    writer.key("version").str(snap.driver.version);
    writer.key("contract").str(snap.driver.contract);
    writer.key("message").str(snap.driver.message);
    writer.obj_end();

    writer.key("setup");
    writer.obj_begin();
    writer.key("steamvr").boolean(snap.steamvr);
    writer.key("geometry").boolean(snap.geometry);
    writer.key("admin").boolean(snap.admin);
    writer.key("vrchat_running").boolean(snap.vrchat_running);
    writer.obj_end();

    // 无 EDID 头显的持久身份：页面要能看出"到底写没写、要不要重启 Steam"，
    // 否则用户只会看到 consumer 一直是 0。
    writer.key("auto_start").boolean(snap.auto_start);
    writer.key("persist_identity").boolean(snap.persist_identity);
    writer.key("identity");
    writer.obj_begin();
    writer.key("set").boolean(snap.identity.set);
    writer.key("ours").boolean(snap.identity.ours);
    writer.key("vendor").integer(static_cast<long long>(snap.identity.vendor));
    writer.key("product").integer(static_cast<long long>(snap.identity.product));
    writer.key("steam_restart_required").boolean(snap.identity.steam_restart_required);
    writer.key("source").str(snap.identity_source);
    writer.key("error").str(snap.identity.error);
    writer.obj_end();

    writer.key("calibration");
    writer.obj_begin();
    writer.key("port").integer(static_cast<long long>(ctx_.outputs.vrss_port));
    writer.key("rate").integer(ctx_.outputs.vrss_rate_hz);
    writer.key("area").num(ctx_.outputs.vrss_area_percent, 1);
    writer.key("x_gain").num(ctx_.outputs.vrss_x_gain, 3);
    writer.key("y_gain").num(ctx_.outputs.vrss_y_gain, 3);
    writer.key("x_offset").num(ctx_.outputs.vrss_x_offset, 3);
    writer.key("y_offset").num(ctx_.outputs.vrss_y_offset, 3);
    writer.key("stereo_offset").num(ctx_.outputs.vrss_stereo_offset, 3);
    writer.key("y_invert").boolean(ctx_.outputs.vrss_y_invert);
    writer.key("auto_launch_vrchat").boolean(ctx_.outputs.vrss_auto_launch_vrchat);
    writer.key("allow_source_points").boolean(ctx_.outputs.vrss_allow_source_points);
    writer.obj_end();

    // 当前注视点处在哪个空间：标定生效后，页面要把手工微调置灰（两套一起用等于校准两次）
    writer.key("point_space")
        .str(gaze_space_name(ctx_.engine != nullptr ? ctx_.engine->current_gaze().space
                                                    : GazeSpace::source));

    writer.key("sink");
    writer.obj_begin();
    if (ctx_.vrss_out != nullptr) {
        const VrssSinkStatus sink = ctx_.vrss_out->status();
        writer.key("enabled").boolean(sink.enabled);
        writer.key("messages").integer(static_cast<long long>(sink.messages));
        writer.key("errors").integer(static_cast<long long>(sink.errors));
        writer.key("suppressed").integer(static_cast<long long>(sink.suppressed));
        writer.key("no_data").integer(static_cast<long long>(sink.no_data));
        writer.key("reason").str(vrss_no_data_code(sink.reason));
        writer.key("message").str(vrss_no_data_message(sink.reason));
        writer.key("ndc").arr_begin();
        for (float v : sink.ndc) {
            writer.num(v, 3);
        }
        writer.arr_end();
        writer.key("ndc_age_s")
            .num(sink.ndc_ts_ns == 0
                     ? -1.0
                     : static_cast<double>(clock::now_ns() - sink.ndc_ts_ns) / 1e9,
                 2);
    } else {
        writer.key("message").str("VRSS 注视输出没有启动（引擎启动时未启用）");
    }
    writer.obj_end();

    writer.key("last_error").str(snap.last_error.empty() ? snap.provider.last_error : snap.last_error);
    writer.key("area_state").str(snap.area_state);
    writer.key("area_detail").str(snap.area_detail);
    writer.obj_end();
}

void IpcServer::build_gaze_calib(std::string& out) {
    gaze_calib::Status snap;
    if (ctx_.gaze_calib != nullptr) {
        snap = ctx_.gaze_calib->status();
    }
    const GazeProfile profile = ctx_.engine != nullptr ? ctx_.engine->gaze_profile() : GazeProfile{};
    // 引擎是唯一事实来源；但刚标定完、热加载还没走完的那几百毫秒里，
    // 会话自己的结果比"未标定"更接近真相，先拿它兜一下。
    const bool use_session_fallback = !profile.ready() && snap.profile_version != 0;
    const GazeProjection projection =
        ctx_.engine != nullptr ? ctx_.engine->gaze_projection() : GazeProjection{};

    // 当前生效的角度粗调（calibration.ini [eye]）：与档案里记的比对，
    // 决定"标定后被改过"的提示要不要亮。仿射是建在它之上的。
    EyeAngleTrim trim;
    if (ctx_.calib != nullptr) {
        const params::CalibrationProfile coarse = ctx_.calib->profile();
        trim.active   = coarse.has_eye;
        trim.gain_x   = coarse.eye_gain_x;
        trim.gain_y   = coarse.eye_gain_y;
        trim.center_x = coarse.eye_center_x;
        trim.center_y = coarse.eye_center_y;
    }

    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("gaze_calib");
    writer.key("state").str(gaze_calib::state_name(snap.state));
    writer.key("target").integer(static_cast<long long>(snap.target));
    writer.key("target_count").integer(static_cast<long long>(gaze_calib::kTargetCount));
    // 点位范围：wide（外环 32°）/ narrow（外环 20°）。界面顶着一个下拉框，
    // 状态消息里必须带上当前值，否则多标签页/重连后下拉框会显示成默认项。
    writer.key("span").str(gaze_calib::span_name(
        ctx_.gaze_calib != nullptr ? ctx_.gaze_calib->span() : gaze_calib::Span::wide));
    writer.key("done").integer(static_cast<long long>(snap.done));
    writer.key("samples").integer(static_cast<long long>(snap.samples));
    writer.key("needed").integer(static_cast<long long>(snap.needed));
    writer.key("progress").num(static_cast<double>(snap.progress), 3);
    writer.key("message").str(snap.message);
    writer.key("profile_version")
        .integer(static_cast<long long>(use_session_fallback ? snap.profile_version
                                                            : profile.version));
    writer.key("residual").num(static_cast<double>(use_session_fallback ? snap.residual
                                                                       : profile.residual_p95),
                               4);
    writer.key("source_kind").str(gaze_source_kind_name(profile.source_kind));
    writer.key("created_utc").str(profile.created_utc);
    writer.key("hmd_identity").str(profile.hmd_identity);
    writer.key("ready").boolean(profile.ready() || use_session_fallback);
    writer.key("geometry").boolean(projection.valid);
    // match / stale / unknown：unknown 是"旧档案没记指纹"，不是"没问题"
    writer.key("eye_trim").str(trim_state_name(trim_state(profile, trim)));
    // 档案里记的粗调数值：让"过期"可核对——把这里和上面四行滑杆对一眼就知道差在哪。
    // 没有 null 的写法，旧档案用 known=false 表达（数字照写 0，前端不看）。
    writer.key("eye_trim_saved").obj_begin();
    writer.key("known").boolean(profile.have_trim);
    writer.key("active").boolean(profile.trim.active);
    writer.key("gain_x").num(static_cast<double>(profile.trim.gain_x), 3);
    writer.key("gain_y").num(static_cast<double>(profile.trim.gain_y), 3);
    writer.key("center_x").num(static_cast<double>(profile.trim.center_x), 2);
    writer.key("center_y").num(static_cast<double>(profile.trim.center_y), 2);
    writer.obj_end();
    // 当前注视点在哪个空间：用户最想知道的"现在到底有没有可用位置"
    writer.key("point_space")
        .str(ctx_.engine != nullptr ? gaze_space_name(ctx_.engine->current_gaze().space)
                                    : "source");
    // 探针：头显里那两个点是否在显示，以及它自己的一句话（没有可用注视点时会说原因）
    writer.key("probe_active").boolean(ctx_.gaze_probe != nullptr && ctx_.gaze_probe->active());
    writer.key("probe_message")
        .str(ctx_.gaze_probe != nullptr ? ctx_.gaze_probe->message() : std::string{});
    writer.obj_end();
}

void IpcServer::build_gaze(std::string& out) {
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();
    const GazeState gaze  = ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{};

    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("gaze");
    writer.key("ts_ns").integer(static_cast<long long>(gaze.ts_ns));
    writer.key("capture_ts_ns").integer(static_cast<long long>(gaze.capture_ts_ns));
    writer.key("valid").boolean(gaze.valid);
    // 眼原点还没有建模（FaceFrame 只带方向）；先固定 0，别假装有世界坐标
    writer.key("origin_local").arr_begin();
    writer.num(0.0, 3);
    writer.num(0.0, 3);
    writer.num(0.0, 3);
    writer.arr_end();
    writer.key("dir_local").arr_begin();
    writer.num(gaze.dir_local.x, 3);
    writer.num(gaze.dir_local.y, 3);
    writer.num(gaze.dir_local.z, 3);
    writer.arr_end();
    writer.key("left_valid").boolean(gaze.left_valid);
    writer.key("right_valid").boolean(gaze.right_valid);
    writer.key("left_dir_local").arr_begin();
    writer.num(gaze.left_dir_local.x, 3);
    writer.num(gaze.left_dir_local.y, 3);
    writer.num(gaze.left_dir_local.z, 3);
    writer.arr_end();
    writer.key("right_dir_local").arr_begin();
    writer.num(gaze.right_dir_local.x, 3);
    writer.num(gaze.right_dir_local.y, 3);
    writer.num(gaze.right_dir_local.z, 3);
    writer.arr_end();
    // 逐眼角度由引擎算好（与 dir_local 同一约定），客户端不要自己反算
    writer.key("left_pitch_deg").num(gaze.left_pitch_deg, 3);
    writer.key("left_yaw_deg").num(gaze.left_yaw_deg, 3);
    writer.key("right_pitch_deg").num(gaze.right_pitch_deg, 3);
    writer.key("right_yaw_deg").num(gaze.right_yaw_deg, 3);
    writer.key("point2d_valid").boolean(gaze.point2d_valid);
    // 逐眼点有效性：只给 2D 点的源 left/right_valid 为假，这几个字段才是真信号
    writer.key("left_point_valid").boolean(gaze.left_point_valid);
    writer.key("right_point_valid").boolean(gaze.right_point_valid);
    // 点的坐标系（ADR-0042 §3）：viewport = 该眼视口归一化（模块声明或几何投影）；
    // calibrated = 过 FGB 拟合映射；source = 来源原始坐标，只能展示/看趋势
    writer.key("point_space").str(gaze_space_name(gaze.space));
    // 方向的口径单独报：点型来源没有角度模型，点能校准而方向不能，
    // 界面要能说出"方向还是原始的"，而不是让两行看起来同源。
    writer.key("dir_space").str(gaze_dir_space_name(gaze.dir_space));
    // 标定前的原始点 + 饱和标记：来源到不了 [0,1] 时，这是判断"边缘为什么不动"的唯一依据
    writer.key("raw_point_valid").boolean(gaze.raw_point_valid);
    writer.key("raw_left_point").arr_begin();
    writer.num(gaze.raw_left_point_2d.x, 4);
    writer.num(gaze.raw_left_point_2d.y, 4);
    writer.arr_end();
    writer.key("raw_right_point").arr_begin();
    writer.num(gaze.raw_right_point_2d.x, 4);
    writer.num(gaze.raw_right_point_2d.y, 4);
    writer.arr_end();
    writer.key("saturated").boolean(gaze.saturated);
    // 闭眼期间这一帧的位置是保持值：点不动时能分清"卡住"和"在眨眼"
    writer.key("blink_hold").boolean(gaze.blink_hold);
    writer.key("profile_version")
        .integer(static_cast<long long>(gaze.profile_version));
    writer.key("residual").num(static_cast<double>(gaze.residual), 4);
    writer.key("geometry_missing").boolean(gaze.geometry_missing);
    writer.key("left_point_2d").arr_begin();
    writer.num(gaze.left_point_2d.x, 4);
    writer.num(gaze.left_point_2d.y, 4);
    writer.arr_end();
    writer.key("right_point_2d").arr_begin();
    writer.num(gaze.right_point_2d.x, 4);
    writer.num(gaze.right_point_2d.y, 4);
    writer.arr_end();
    writer.key("pitch_deg").num(gaze.pitch_deg, 3);
    writer.key("yaw_deg").num(gaze.yaw_deg, 3);
    writer.key("vergence_distance").num(gaze.vergence_m, 3);
    writer.key("confidence").num(gaze.confidence, 3);
    writer.key("fixation").boolean(gaze.fixation);
    writer.key("fixation_ms").num(gaze.fixation_ms, 1);
    writer.key("saccade_vel_deg_s").num(gaze.saccade_vel_deg_s, 1);

    // 逐通道来源：状态页要显示"注视来自哪个实例、多久前"。源名在合并层的 report 里。
    std::string gaze_source;
    std::uint64_t gaze_age_ms = 0;
    // 没有可用注视时给一个原因：用户分不清"模块根本没给方向"和"给了但断了"。
    // 只按能力位与年龄判，不猜引擎内部为什么没产出。
    std::string nodata_reason   = "none";
    std::uint64_t nodata_age_ms = 0;
    const bool no_gaze_at_all = !gaze.valid && !gaze.left_point_valid && !gaze.right_point_valid;
    if (ctx_.engine != nullptr) {
        constexpr std::uint64_t kGazeFreshMs = 500;
        bool any_capability = false;
        bool any_gaze       = false;
        bool any_fresh_gaze = false;
        for (const SourceReport& report : ctx_.engine->source_report()) {
            if (report.used_gaze) {
                gaze_source = report.name;
                gaze_age_ms = report.age_ns / 1'000'000ULL;
            }
            if (!report.provides_gaze && !report.provides_eyes) {
                continue;
            }
            any_capability = true;
            const std::uint64_t age_ms = report.age_ns / 1'000'000ULL;
            nodata_age_ms              = std::max(nodata_age_ms, age_ms);
            if (report.provides_gaze) {
                any_gaze       = true;
                any_fresh_gaze = any_fresh_gaze || age_ms < kGazeFreshMs;
            }
        }
        if (no_gaze_at_all) {
            if (!any_capability) {
                nodata_reason = "no_source";
            } else if (any_gaze && !any_fresh_gaze) {
                nodata_reason = "stale";
            } else {
                nodata_reason = "no_direction";
            }
        }
    }
    writer.key("source").str(gaze_source);
    writer.key("source_age_ms").integer(static_cast<long long>(gaze_age_ms));
    writer.key("nodata").str(nodata_reason);
    writer.key("nodata_age_ms").integer(static_cast<long long>(nodata_age_ms));
    writer.key("source_id").integer(static_cast<long long>(gaze.source));
    writer.key("source_mask").integer(static_cast<long long>(gaze.source_mask));
    writer.key("left_source").integer(static_cast<long long>(gaze.left_source));
    writer.key("right_source").integer(static_cast<long long>(gaze.right_source));
    writer.key("left_capture_ts_ns")
        .integer(static_cast<long long>(gaze.left_capture_ts_ns));
    writer.key("right_capture_ts_ns")
        .integer(static_cast<long long>(gaze.right_capture_ts_ns));
    if (frame.hasHeadPose) {
        writer.key("head_pose").obj_begin();
        writer.key("q").arr_begin();
        writer.num(frame.headRotLocal.x, 3);
        writer.num(frame.headRotLocal.y, 3);
        writer.num(frame.headRotLocal.z, 3);
        writer.num(frame.headRotLocal.w, 3);
        writer.arr_end();
        writer.key("p").arr_begin();
        writer.num(frame.headPosLocal.x, 3);
        writer.num(frame.headPosLocal.y, 3);
        writer.num(frame.headPosLocal.z, 3);
        writer.arr_end();
        writer.obj_end();
    }
    writer.obj_end();
}

void IpcServer::build_params(std::string& out) {
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();
    // 参数页展示的必须是"真正发出去的值"：眼动角度来源选了 gaze 就得带上规范注视，
    // 否则标定之后页面的数字和 VRChat 实际收到的对不上（ADR-0042 P1.6）。
    const GazeState gaze = ctx_.engine != nullptr ? ctx_.engine->current_gaze() : GazeState{};
    const bool use_gaze  = ctx_.eye_angles != "eyes";
    const params::EvalContext eval{frame, 30.0f, use_gaze ? &gaze : nullptr};

    out.clear();
    out.reserve(params::kMaxParamCount * 8);
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("params");
    writer.key("values").arr_begin();
    for (const params::Group& group : params::groups()) {
        for (const params::ParamEntry& entry : group.entries) {
            writer.num(static_cast<double>(entry.eval(eval)), 3);
        }
    }
    writer.arr_end();
    writer.obj_end();
}

// 校准档案全量。88 个形状一次给全（约 4 KB），页面自己在本地过滤/搜索：
// 按需分页会让"拖动滑杆的下一帧"多一次往返，实时感就没了。

// 校准页的 30 Hz 预览：raw 是校准前的原始值，out 是校准+滤波之后真正发出去的值。
// 两个都给，是为了让用户看清"我这一条 lo/hi 把原始值压到了哪里"，
// 只给一个的话，滑杆调错时页面和 VRChat 里的差别没人能解释。
void IpcServer::build_preview(std::string& out) {
    out.clear();
    params::PreviewFrame raw;
    const bool have_raw = ctx_.preview != nullptr && ctx_.preview->latest(raw);
    const FaceFrame frame = ctx_.engine != nullptr ? ctx_.engine->latest() : FaceFrame::neutral();

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("preview");
    writer.key("seq").integer(static_cast<long long>(have_raw ? raw.sequence : frame.sequence));
    writer.key("raw_valid").boolean(have_raw && raw.valid);

    writer.key("raw").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        writer.num(static_cast<double>(have_raw ? raw.shapes[i] : 0.0f), 4);
    }
    writer.arr_end();

    writer.key("out").arr_begin();
    for (std::size_t i = 0; i < kShapeCount; ++i) {
        writer.num(static_cast<double>(frame.shapes[i]), 4);
    }
    writer.arr_end();

    writer.key("eye").obj_begin();
    writer.key("valid").boolean(have_raw && raw.eyes_valid);
    writer.key("open_l").num(static_cast<double>(have_raw ? raw.openness_l : 1.0f), 3);
    writer.key("open_r").num(static_cast<double>(have_raw ? raw.openness_r : 1.0f), 3);
    writer.key("x").num(static_cast<double>(have_raw ? raw.gaze_x_deg : 0.0f), 2);
    writer.key("y").num(static_cast<double>(have_raw ? raw.gaze_y_deg : 0.0f), 2);
    // 校准后的角度（左右平均 + 逐眼 + 校准睁眼度 + 瞳孔），供校准数值与 3D 预览共用
    writer.key("out_valid").boolean(frame.eyes.any_valid());
    writer.key("out_open_l").num(static_cast<double>(frame.eyes.left.openness), 3);
    writer.key("out_open_r").num(static_cast<double>(frame.eyes.right.openness), 3);
    writer.key("out_lx").num(static_cast<double>(frame.eyes.left.gazePitchYawDeg.y), 2);
    writer.key("out_ly").num(static_cast<double>(frame.eyes.left.gazePitchYawDeg.x), 2);
    writer.key("out_rx").num(static_cast<double>(frame.eyes.right.gazePitchYawDeg.y), 2);
    writer.key("out_ry").num(static_cast<double>(frame.eyes.right.gazePitchYawDeg.x), 2);
    writer.key("pupil_l").num(
        static_cast<double>(frame.eyes.left.pupilValid ? frame.eyes.left.pupilDiameterMm : 0.0f), 2);
    writer.key("pupil_r").num(
        static_cast<double>(frame.eyes.right.pupilValid ? frame.eyes.right.pupilDiameterMm : 0.0f), 2);
    writer.key("pupil_dl").num(
        static_cast<double>(frame.eyes.left.pupilValid ? frame.eyes.left.pupilDilation : 0.0f), 3);
    writer.key("pupil_dr").num(
        static_cast<double>(frame.eyes.right.pupilValid ? frame.eyes.right.pupilDilation : 0.0f), 3);
    writer.key("out_x").num(
        static_cast<double>(0.5f * (frame.eyes.left.gazePitchYawDeg.y +
                                    frame.eyes.right.gazePitchYawDeg.y)), 2);
    writer.key("out_y").num(
        static_cast<double>(0.5f * (frame.eyes.left.gazePitchYawDeg.x +
                                    frame.eyes.right.gazePitchYawDeg.x)), 2);
    writer.obj_end();

    writer.obj_end();
}

// SteamVR 状态是后台线程算出来的：这里只读快照，绝不在主循环里调 OpenVR。
void IpcServer::build_steamvr(std::string& out) const {
    out.clear();
    const steamvr::Status status =
        steamvr_ != nullptr ? steamvr_->snapshot() : steamvr::Status{};

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("steamvr");
    writer.key("available").boolean(steamvr_ != nullptr);
    writer.key("state").str(steamvr::state_name(status.state));
    writer.key("ok").boolean(status.ok);
    writer.key("reason").str(status.reason.empty() ? "not_checked" : status.reason);
    writer.key("detail").str(status.detail);
    writer.key("action").str(status.action.empty() ? "refresh" : status.action);
    writer.key("busy").boolean(steamvr_ != nullptr && steamvr_->busy());
    writer.key("runtime_found").boolean(status.runtime_found);
    writer.key("steamvr_running").boolean(status.steamvr_running);
    writer.key("registered").boolean(status.registered);
    writer.key("autolaunch").boolean(status.autolaunch);
    // 配套开关存在 outputs.ini 里（不是 SteamVR 的状态）：注册项状态由 SteamVR 读回，
    // 这个值只能由我们自己回答，界面据此渲染「SteamVR 退出后自动退出」那一行。
    writer.key("exit_with_steamvr").boolean(ctx_.outputs.steamvr_exit_with_steamvr);
    writer.key("runtime_dir").str(status.runtime_dir);
    writer.key("manifest_path").str(status.manifest_path);
    writer.key("binary_path").str(status.binary_path);
    writer.key("app_key").str(status.app_key);
    writer.obj_end();
}

void IpcServer::build_output_profiles(std::string& out) const {
    out.clear();
    std::vector<config::OutputProfile> profiles;
    std::string error;

    std::string active;
    if (!ctx_.outputs_profiles_dir.empty() &&
        config::list_output_profiles(ctx_.outputs_profiles_dir, profiles, error)) {
        // 不额外记"当前预设"：和保存值逐字段比较，用户手改后自然回到"自定义"
        for (const config::OutputProfile& profile : profiles) {
            config::OutputOptions options;
            std::string name;
            if (config::load_output_profile(profile.path, options, name, error) &&
                options == ctx_.outputs) {
                active = name;
                break;
            }
        }
    }

    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("outputs_profiles");
    writer.key("dir").str(path_to_utf8(ctx_.outputs_profiles_dir));
    writer.key("active").str(active);
    if (!error.empty()) {
        writer.key("error").str(error);
    }
    writer.key("profiles").arr_begin();
    for (const config::OutputProfile& profile : profiles) {
        writer.str(profile.name);
    }
    writer.arr_end();
    writer.obj_end();
}

void IpcServer::broadcast_output_profiles() {
    std::string message;
    build_output_profiles(message);
    server_.broadcast(message);
}

void IpcServer::build_update(std::string& out) const {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("update");
    if (updater_ == nullptr) {
        // 没有用户数据目录（LOCALAPPDATA 缺失）：明确说不可用，别让界面一直转圈
        writer.key("state").str("idle");
        writer.key("ok").boolean(false);
        writer.key("current").str(fgb::version::full());
        writer.key("available").boolean(false);
        writer.key("eligible").boolean(false);
        writer.key("include_beta").boolean(false);
        writer.key("prerelease").boolean(false);
        writer.key("error").str("更新不可用（没有用户数据目录）");
        writer.obj_end();
        return;
    }
    const update::Snapshot snap = updater_->snapshot();
    writer.key("state").str(update::stage_name(snap.stage));
    // ok 保留给老界面（它只看 ok/available）：只有"检查失败"才叫不 ok
    writer.key("ok").boolean(snap.stage != update::Stage::failed);
    writer.key("current").str(snap.current.empty() ? fgb::version::full() : snap.current);
    writer.key("tag").str(snap.tag);
    writer.key("latest").str(snap.latest);
    writer.key("name").str(snap.name);
    writer.key("url").str(snap.page_url);
    writer.key("available").boolean(snap.available);
    writer.key("eligible").boolean(snap.eligible);
    writer.key("skipped").boolean(snap.skipped);
    writer.key("include_beta").boolean(snap.include_beta);
    writer.key("prerelease").boolean(snap.prerelease);
    writer.key("progress").obj_begin();
    writer.key("received").integer(static_cast<long long>(snap.received));
    writer.key("total").integer(static_cast<long long>(snap.total));
    writer.obj_end();
    if (snap.staged.valid) {
        writer.key("staged").obj_begin();
        writer.key("version").str(snap.staged.version);
        writer.key("size").integer(static_cast<long long>(snap.staged.size));
        writer.obj_end();
    }
    if (!snap.error.empty()) {
        writer.key("error").str(snap.error);
    }
    writer.obj_end();
}

void IpcServer::broadcast_update() {
    std::string message;
    build_update(message);
    server_.broadcast(message);
}

void IpcServer::tick_auto_update() {
    if (updater_ == nullptr) {
        return;
    }
    if (!auto_update_kicked_ && ctx_.auto_update &&
        std::chrono::steady_clock::now() >= auto_update_due_) {
        auto_update_kicked_ = true;
        // manual=false：管理器自己按 update.ini 的 next_check_at 与 include_beta 决定是否查、查哪个接口
        updater_->start_check({}, false);
    }
    update::Snapshot snapshot;
    if (updater_->take(snapshot)) {
        broadcast_update();
    }
}

void IpcServer::start_diagnostics_export(const std::filesystem::path& output, bool reveal) {
    if (diag_running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (diag_thread_.joinable()) {
        diag_thread_.join();
    }

    diagnostics::BundleRequest request;
    // 默认路径只生成一次：打包含义是"构建前定名"，否则跨秒时返回路径会和
    // build_bundle 内部再生成的名字差一秒
    request.output  = output.empty() ? diagnostics::default_bundle_path() : output;
    request.exe_dir = ctx_.exe_dir;
    request.version = fgb::version::full();

    diag_thread_ = std::thread([this, request, reveal] {
        std::string error;
        const bool ok = diagnostics::build_bundle(request, error);

        std::string message;
        JsonWriter writer{message};
        writer.obj_begin();
        writer.key("type").str("diagnostics");
        writer.key("ok").boolean(ok);
        writer.key("path").str(ok ? path_to_utf8(request.output) : std::string{});
        if (!error.empty()) {
            writer.key("error").str(error);
        }
        writer.obj_end();

        {
            std::lock_guard<std::mutex> lock(diag_mutex_);
            diag_result_         = std::move(message);
            diag_result_pending_ = true;
            // 只有界面点「导出」才要求弹目录；探针/脚本给了显式路径时不打扰桌面
            if (ok && reveal) {
                diag_reveal_path_    = request.output;
                diag_reveal_pending_ = true;
            }
        }
        diag_running_.store(false, std::memory_order_release);
        if (ok) {
            FGB_INFO(kTag, "诊断包已导出：%s", path_to_utf8(request.output).c_str());
        } else {
            FGB_WARN(kTag, "诊断包导出失败：%s", error.c_str());
        }
    });
}


void IpcServer::build_osc_map(std::string& out) const {
    out.clear();
    config::OscMapOptions map;
    std::string error;
    if (!ctx_.osc_map_path.empty()) {
        (void)config::load_osc_map(ctx_.osc_map_path, map, error);
    }
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("osc_map");
    writer.key("port").integer(map.port);
    writer.key("path").str(path_to_utf8(ctx_.osc_map_path));
    writer.key("error").str(error);
    writer.key("mappings").arr_begin();
    for (const config::OscMapping& m : map.mappings) {
        writer.obj_begin();
        writer.key("address").str(m.address);
        writer.key("target").str(m.target);
        writer.key("scale").num(m.scale, 4);
        writer.key("offset").num(m.offset, 4);
        writer.key("invert").boolean(m.invert);
        writer.obj_end();
    }
    writer.arr_end();
    writer.obj_end();
}

void IpcServer::build_captures(std::string& out) const {
    out.clear();
    JsonWriter writer{out};
    writer.obj_begin();
    writer.key("type").str("captures");
    writer.key("dir").str(path_to_utf8(ctx_.captures_dir));
    writer.key("files").arr_begin();
    if (!ctx_.captures_dir.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(ctx_.captures_dir, ec) && !ec) {
            struct Item {
                std::string name;
                std::string path;
                std::uintmax_t size = 0;
                std::filesystem::file_time_type mtime{};
            };
            std::vector<Item> items;
            for (const auto& entry : std::filesystem::directory_iterator(ctx_.captures_dir, ec)) {
                if (ec) {
                    break;
                }
                std::error_code fec;
                if (!entry.is_regular_file(fec) || fec || entry.path().extension() != ".fgbrec") {
                    continue;
                }
                std::error_code sec, tec;
                items.push_back(Item{
                    path_to_utf8(entry.path().filename()),
                    path_to_utf8(entry.path()),
                    entry.file_size(sec),
                    entry.last_write_time(tec),
                });
            }
            std::sort(items.begin(), items.end(),
                      [](const Item& a, const Item& b) { return a.mtime > b.mtime; });
            for (const Item& item : items) {
                writer.obj_begin();
                writer.key("name").str(item.name);
                writer.key("path").str(item.path);
                writer.key("bytes").integer(static_cast<long long>(item.size));
                writer.obj_end();
            }
        }
    }
    writer.arr_end();
    writer.obj_end();
}

} // namespace fgb::web
