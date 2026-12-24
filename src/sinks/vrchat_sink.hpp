// VRChat OSC 输出。
//
// 默认走 avatar 参数（含眼追），与 VRCFT 行为一致——这是绝大多数模型唯一认的方式。
// 原生 /tracking/eye/* 是显式可切换的模式，不是默认。
//
// 从 Avatars SDK 3.10.6 / 客户端 2026.4.1 起，VRChat 还有第三条通道：原生面捕
// `/tracking/face/v1`（102 字节 blob，见 sinks/vrchat_face.hpp）。它由头像自己在
// Avatar Descriptor 里声明，**不经过 avatar 参数表**——所以老模型上发它等于白发，
// 而新模型上不发它则完全不表情。两者互斥，默认由 `auto` 按 OSCQuery 的
// `/avatar/avatarfullfacetracking` 自动选。
//
// 参数值不在这里算：catalog 给出逻辑名与取值，地址由 ParamRouter 从头像配置解析。
// Sink 只负责节流、分包、类型标签。
//
// 【地址为什么不能写死】
// VRCFT 文档写 `v2/EyeX`，真实头像里叫 `FT/v2/EyeX`，还有 `EchoFT/v2/...` 这类作者前缀。
// 写死任何一个都只能覆盖一部分头像，所以地址一律取自头像声明的参数表；
// 拿不到配置时才回退到固定前缀（并明确告知）。
#pragma once

#include "net/udp_socket.hpp"
#include "osc/encoder.hpp"
#include "params/avatar_config.hpp"
#include "params/catalog.hpp"
#include "params/oscquery.hpp"
#include "sinks/sink.hpp"
#include "sinks/throttle.hpp"
#include "sinks/vrchat_face.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fgb {

enum class EyeOutputMode {
    parameters, // 眼追写 avatar 参数（默认）
    native,     // 只发 /tracking/eye/*
    both,
};

const char* to_string(EyeOutputMode mode) noexcept;
bool parse_eye_output_mode(std::string_view text, EyeOutputMode& out) noexcept;

// 发哪一代参数：v2（默认）/ v1 legacy / 两者都发
enum class ParamsMode {
    v2,
    v1,
    both,
};

const char* to_string(ParamsMode mode) noexcept;
bool parse_params_mode(std::string_view text, ParamsMode& out) noexcept;

// 表情走哪条通道：原生 102 字节 blob（新模型）还是 avatar 参数（老模型）
enum class FaceOutputMode {
    auto_,      // 按头像是否启用原生面捕自动选（默认）
    native,     // 强制 /tracking/face/v1，不发参数
    parameters, // 强制 avatar 参数，不发 blob
};

const char* to_string(FaceOutputMode mode) noexcept;
bool parse_face_output_mode(std::string_view text, FaceOutputMode& out) noexcept;

// /tracking/eye/* 眼动端点发不发。
//
// 这是 2026-12-05 用户反馈逼出来的开关：原生面捕 blob 的前 14 字节**就是**眼动
// （EyeLook* / EyeClosed* / 瞳孔），VRChat 的文档也写着「眼动地址一次只能发一个」。
// FGB 之前的做法是「走 blob 时照样发 LeftRightPitchYaw」，等于同一份眼动从两条
// 通道同时喂给 VRChat —— 参考实现 VRCFT 只发 blob，不发端点。两条一起驱动会把
// 眼球顶到动画/骨骼极限，表现正是「眼动输出只有 0 和 1、方向基本都贴满」。
//
// 但眼骨旋转（Eye Gaze Mode: Bone Rotation）的头像只能靠端点动眼球，所以留个后门。
enum class EyeEndpointsMode {
    auto_,  // blob 生效时不发端点；否则按 eye_mode 决定（默认）
    always, // 永远发（旧行为，眼骨旋转头像用）
    never,  // 永远不发
};

const char* to_string(EyeEndpointsMode mode) noexcept;
bool parse_eye_endpoints_mode(std::string_view text, EyeEndpointsMode& out) noexcept;

// 眼动角度取自哪条通道（ADR-0042 P1.6）。
//
// gaze：本帧**带独立注视通道**（模块声明 GAZE、给了方向）时用 GazeState 的逐眼角度，
//       圆盘标定生效后与 VRSS 同源；只有 EYES 的源即使选它也不会绕（眼睛反算的注视
//       经标定 + 稳定化再回头驱动眼睛，眨眼看得出跳变，2026-12-05 实测）。
// eyes：只用眼睛通道的原始角度，等价于 P1.6 之前的行为（默认）。
//
// 为什么要留 gaze 这一档：注视通道给的角度是模块自己的方向估计，比"眼睛表情反算"
// 靠谱；用户跑完圆盘标定后也应该让眼球跟着标定走。
// 具体采用与否的判定（有没有注视通道、眨眼保持回退）见 core/model/gaze.hpp。
enum class EyeAngleSource {
    eyes, // 眼睛通道原始角度（默认，安全）
    gaze, // 独立注视通道 + 标定后的规范角度
};

const char* to_string(EyeAngleSource source) noexcept;
bool parse_eye_angle_source(std::string_view text, EyeAngleSource& out) noexcept;

// VRChat OSC 输出区域过滤：配合另一台设备/软件分别驱动上下半脸时，
// 跳过非负责区域的全部 avatar 参数（含首帧、1 Hz 心跳与二进制位域），
// 避免写 0 覆盖对方软件的输出。
enum class OutputScope : std::uint8_t {
    all,        // 全脸（默认）：眼部 + 眉毛 + 下半脸
    upper_face, // 仅上半脸：眼部 + 眉毛，不输出下半脸
    eyes_only,  // 仅眼部：视线 / 眼睑 / 瞳孔 / 睁大 / 眯眼，不输出眉毛与下半脸
    lower_face, // 仅下半脸：不输出眼部、眉毛与 /tracking/eye/*
};

const char* to_string(OutputScope scope) noexcept;
bool parse_output_scope(std::string_view text, OutputScope& out) noexcept;
bool scope_allows_region(OutputScope scope, params::ParamRegion region) noexcept;
bool scope_allows_eyes(OutputScope scope) noexcept;

struct VrchatSinkConfig {
    std::string host       = "127.0.0.1";
    std::uint16_t port     = 9000;
    // 关掉只停 OSC 发送；头像参数发现与路由照常，参数页不会跟着空掉
    bool enabled           = true;
    EyeOutputMode eye_mode = EyeOutputMode::parameters;
    ParamsMode params_mode = ParamsMode::v2;
    FaceOutputMode face_mode = FaceOutputMode::auto_;
    EyeEndpointsMode eye_endpoints = EyeEndpointsMode::auto_;
    EyeAngleSource eye_angles = EyeAngleSource::eyes;
    OutputScope output_scope = OutputScope::all;

    std::uint64_t min_interval_ns = 11'000'000; // ~90 Hz
    std::uint64_t heartbeat_ns    = 1'000'000'000;
    std::size_t max_datagram      = 1200; // 避免 IP 分片
    float shape_epsilon           = 0.008f;
    float gaze_epsilon            = 0.002f;
    float eye_full_scale_deg      = 30.0f;

    // 地址发现
    bool discover_avatar         = true;      // 读 OSCQuery / VRChat 写的头像参数表
    std::string avatar_config;                // 显式指定某个配置文件的路径
    std::string fallback_prefix   = "FT/v2/"; // 无配置时 v2 参数的地址前缀

    // OSCQuery：mDNS 找端点，换头像时轮询 /avatar/change 热重绑
    bool use_oscquery       = true;
    std::string oscquery_url; // 非空则跳过 mDNS，直接用这个基地址（探针/测试）
    int oscquery_timeout_ms = 1000;
    int avatar_poll_ms      = 2000; // <= 0 关闭后台轮询
};

// 控制面只读取这份快照，不碰引擎线程正在用的 router
struct RouterStatus {
    bool bound               = false;
    std::size_t matched      = 0;
    std::size_t param_count  = 0;
    std::size_t target_count = 0;
    std::size_t binary_count = 0;
    std::string avatar_name;
    std::string avatar_id;
    std::string avatar_source; // OSCQuery / 配置文件 / 本地配置 / 固定前缀

    // 表情实际走哪条通道，以及是不是"真的知道"（本机头像 JSON 里没有原生面捕标记）
    bool face_native         = false;
    bool face_native_known   = false;
    OutputScope output_scope = OutputScope::all;

    // 眼动这一帧实际走了哪些通道（可以叠加：参数 + 端点同时发），以及角度到底取自哪儿。
    // 界面要能回答"VRChat 的眼动现在是什么在驱动"，只看配置是不够的：
    // blob 生效时会跳过端点、gaze 选了也可能因为本帧没有注视通道而回退。
    bool eye_blob           = false; // 发了 /tracking/face/v1（前 14 字节就是眼动）
    bool eye_params         = false; // 发了 v1/v2 的 look 参数
    bool eye_endpoints      = false; // 发了 /tracking/eye/*
    bool eye_gaze_channel   = false; // 本帧合并结果里有独立注视通道
    bool eye_angles_from_gaze = false; // 角度本帧确实取自 GazeState（不是"允许"）
};

class VrchatSink final : public ISink {
public:
    explicit VrchatSink(VrchatSinkConfig config);
    ~VrchatSink() override;

    const char* name() const noexcept override { return "vrchat"; }
    bool start() override;
    void stop() noexcept override;
    void submit(const FaceFrame& frame, const GazeState& gaze, std::uint64_t now_ns) override;
    SinkStats stats() const noexcept override { return stats_; }

    // 头像切换后重新解析地址。只置标志，实际重绑在引擎线程下一次 submit 完成。
    void reload_avatar();

    // 运行时开关 OSC 发送（控制面 set_outputs 用）。头像发现不受影响，恢复后下一帧继续发。
    void set_enabled(bool enabled) noexcept;

    // 运行时切换输出区域（控制面 set_outputs / apply_output_profile 用）。
    // 关闭某区域时直接停发且不补写 0；重新开启的区域会在下一帧立即重发。
    void set_output_scope(OutputScope scope) noexcept;

    // 供控制面显示"现在绑的是哪个头像、发了多少参数"
    RouterStatus status() const;
    // 每个逻辑参数是否有落地目标（1/0），顺序同 catalog。
    // 【别再用"主地址是否为空"判断绑定】二进制形式的参数（头像只声明了 `<名>1/2/4`）
    // 没有主地址却在发，用地址判空会把 PupilDilation、JawX 这类参数标成"未发送"。
    std::vector<std::uint8_t> bound_flags() const;
    // 每个逻辑参数当前绑定到的主 OSC 地址（未绑定为空串），顺序同 catalog。
    std::vector<std::string> bound_addresses() const;

private:
    struct PendingAvatar {
        params::AvatarConfig config;
        std::string source;
    };

    void resolve_addresses();
    void apply_pending_avatar();
    void start_watcher();
    void watch_avatars();
    void poll_avatar_once(bool force);
    void poll_avatar_from_log(bool force);
    void publish_avatar(params::AvatarConfig config, std::string source);
    void bind_avatar_locked(const params::AvatarConfig& config, std::string_view source);
    void use_fallback();

    void map_target_groups();
    void emit_params(osc::BundleWriter& writer, const params::EvalContext& ctx,
                     bool force, bool skip_eye_params, OutputScope scope) noexcept;
    void emit_value(osc::BundleWriter& writer, std::size_t slot, std::string_view address,
                    params::ParamKind kind, float value, bool force) noexcept;
    void emit_eye_native(osc::BundleWriter& writer, const FaceFrame& frame,
                         const GazeState* gaze, bool force) noexcept;
    void emit_face_native(osc::BundleWriter& writer, const FaceFrame& frame,
                          const GazeState* gaze, bool force) noexcept;

    // 当前生效的表情通道。要求持有 router_mutex_（读头像标志）或在绑定过程中调用
    bool wants_face_native() const noexcept;
    void flush(osc::BundleWriter& writer) noexcept;
    void reset_dedup() noexcept;

    static constexpr std::size_t kScratchSize = 2048;

    VrchatSinkConfig config_;
    net::UdpSocket socket_;
    std::atomic<bool> enabled_{true};
    std::atomic<OutputScope> output_scope_{OutputScope::all};
    std::atomic<bool> scope_reset_dedup_{false};
    SinkStats stats_{};
    params::ParamRouter router_;
    std::string avatar_name_;
    std::string avatar_id_;
    std::string avatar_source_;

    // router_ 在引擎线程被 submit 读、在头像切换时被重绑；控制面走快照
    mutable std::shared_mutex router_mutex_;

    // 槽位索引 = router 目标列表下标（一个参数可能对应多条目标：float + 若干二进制位）
    std::vector<float> last_values_;
    std::vector<std::uint8_t> sent_;
    std::vector<std::uint8_t> target_group_; // 每条目标属于哪个 catalog 组，用于 v2/v1 过滤
    std::vector<params::ParamRegion> target_region_; // 每条目标所属面部区域，用于 output_scope 过滤

    float last_native_pitch_yaw_[4]{};
    float last_native_closed_ = 0.0f;
    bool native_sent_         = false;
    // auto 模式下「blob 顶替端点」的说明只记一次，别每帧刷屏
    bool eye_endpoints_skip_logged_ = false;
    bool partial_scope_native_skip_logged_ = false;

    // 原生面捕：头像有没有勾 Use All Tracking Keys（由 OSCQuery 给出），以及上一包的负载。
    // 只在 router_mutex_ 保护下读写，submit 走 shared_lock。
    bool avatar_face_native_       = false;
    bool avatar_face_native_known_ = false;
    bool face_native_sent_         = false;
    std::array<std::uint8_t, kNativeFaceBytes> last_face_bytes_{};

    // 眼动实际走了哪条通道 / 角度取自哪儿。引擎线程写、控制面读，所以走原子：
    // 这是纯展示用的遥测，不参与任何判定，丢一帧的准确性无所谓。
    std::atomic<bool> eye_blob_on_{false};
    std::atomic<bool> eye_params_on_{false};
    std::atomic<bool> eye_endpoints_on_{false};
    std::atomic<bool> eye_gaze_channel_{false};
    std::atomic<bool> eye_angles_from_gaze_{false};

    SinkThrottle throttle_;
    std::uint64_t last_heartbeat_ns_ = 0;
    bool started_                    = false;

    // 后台头像 watcher：只做网络/文件 I/O 和发布新配置，不直接碰 router_
    std::thread watcher_;
    std::mutex watcher_mutex_;
    std::condition_variable watcher_wake_;
    std::atomic<bool> watcher_stop_{false};
    std::atomic<bool> reload_requested_{false};

    std::mutex pending_mutex_;
    PendingAvatar pending_;
    std::atomic<std::uint64_t> pending_seq_{0};
    std::uint64_t applied_seq_ = 0;

    // 当前绑定是不是 OSCQuery 来的。watcher 用它判断"同一个头像 ID 也要不要重拉"：
    // 启动时 OSCQuery 失败、先绑了本地 JSON，之后 OSCQuery 恢复时 ID 可能没变。
    std::atomic<bool> bound_via_oscquery_{false};

    std::string oscquery_base_url_;
    std::chrono::steady_clock::time_point next_discovery_{};
    std::string last_seen_avatar_id_;
    bool last_oscquery_full_ft_known_ = false;
    bool last_oscquery_full_ft_       = false;
    bool oscquery_full_ft_supported_  = true;
};

} // namespace fgb
