// 输出设置的持久化。
//
// 界面能改的东西必须能跨重启保留，否则用户每次启动都得重新填一遍。这里只存
// "输出目标/模式/开关"，不碰输入源与模块选择（后者在 modules.ini）。
//
// 单独一个 outputs.ini，而不是塞进 modules.ini：模块注册表会整份重写自己的状态，
// 两拨代码共用一个文件迟早互相覆盖。
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fgb::config {

struct OutputOptions {
    std::string vrchat_host = "127.0.0.1";
    std::uint16_t vrchat_port = 9000;
    // 默认开启：绝大多数用户只给 VRChat 用。关掉只停 OSC 发送，头像参数发现照旧
    bool vrchat_enabled       = true;
    std::string eye_mode      = "parameters"; // parameters | native | both
    std::string params_mode   = "v2";         // v2 | v1 | both
    // 表情通道：auto（按头像是否启用原生面捕自动选）/ native / parameters
    std::string face_mode     = "auto";
    // VRChat OSC 输出区域：all / upper_face / eyes_only / lower_face
    std::string output_scope  = "all";
    // /tracking/eye/* 眼动端点：auto（blob 生效时不发）/ on（永远发）/ off（永远不发）
    std::string eye_endpoints = "auto";
    // 眼动角度来源：eyes（默认，只用眼睛通道）/ gaze（有独立注视通道时走 GazeState）
    std::string eye_angles    = "eyes";

    bool vmc_enabled         = false;
    std::string vmc_host     = "127.0.0.1";
    std::uint16_t vmc_port   = 39539;

    bool shm_enabled  = false;
    std::string shm_name = "default";

    bool ws_enabled    = false;
    std::uint16_t ws_port = 9101;
    int ws_rate_hz     = 30; // 0 = 每 tick
    bool ws_all_shapes = false;

    bool udp_enabled       = false;
    std::string udp_host   = "127.0.0.1";
    std::uint16_t udp_port = 9102;
    int udp_rate_hz        = 0; // 0 = 每 tick

    // NVIDIA VRSS（可变速率超采样/注视点抗锯齿）。provider 是独立进程，
    // 这里只存 FGB 侧的输出与微调参数；端口固定回环。
    bool vrss_enabled          = false;
    std::uint16_t vrss_port    = 5556;
    int vrss_rate_hz           = 90;
    // 默认增益 0.5 不是随手取的：实测 NVIDIA 的 normalized location 里 1 等于
    // 一个完整视口宽（而不是半个），FGB 的 NDC 换算按半宽算，所以正好差 2 倍。
    // 这套值在真机上验证过：注视点校准完成后直接就能用，不需要手工微调；
    // 用户觉得幅度不对时再往 1.0/2.0 方向调。
    float vrss_x_gain          = 0.5f;
    float vrss_y_gain          = 0.5f;
    // 中心偏移（归一化单位，内部 NDC）：正 x = 右、正 y = 上。
    // 和增益一起构成一次仿射校正：ndc = point * gain + offset。
    float vrss_x_offset        = 0.0f;
    float vrss_y_offset        = 0.0f;
    // 双眼对称补偿：正值内收（左眼右移、右眼左移），抵消驱动侧的双眼视差。
    float vrss_stereo_offset   = 0.0f;
    // Y 轴方向由代码统一处理（驱动 +Y 向下，发之前翻一次），所以默认不需要这个开关。
    // 只有区域真的上下颠倒时（换驱动/换来源）才打开，等于取消内部那次翻转。
    bool vrss_y_invert         = false;
    // 中央超采样区域，写入 NVIDIA 的 VRChat profile（1..50，常用 10..15）。
    float vrss_area_percent    = 10.0f;
    bool vrss_auto_launch_vrchat = false;
    // 跟随 SteamVR 自动注册：FGB 随 SteamVR 启动后自己跑完流程（会弹一次 UAC），
    // 之后用户直接用 Steam 启动游戏即可。
    bool vrss_auto_start       = false;
    // 无 EDID 头显（PICO/串流）把 provider 的 HMD 身份写成用户级环境变量，
    // 让 Steam 正常启动的游戏也能对上。真 EDID 头显会自动清掉。
    bool vrss_persist_identity = true;
    // 实验：允许把"来源空间"的原始逐眼 2D 点按两眼中点喂给 VRSS。
    // 默认关：ADR-0033 说这类点不是屏幕位置，必须真机四方向确认后才算可用。
    bool vrss_allow_source_points = false;

    // OpenVR / SteamVR 注视点输出（默认关）。只有 SteamVR 运行且原生无注视数据时才输出。
    bool openvr_enabled = false;
    int openvr_rate_hz  = 90;

    // SteamVR 退出后连 FGB 一起退出：随 SteamVR 启动的另一半。
    // 默认关（用户手动双击启动 FGB 时，不该因为关掉 SteamVR 就被带走）；
    // 界面把「随 SteamVR 启动 FGB」从关打到开时会同步打开它，用户可以单独关掉，
    // 下次再把那个开关从关打到开时会重新同步（见 ADR-0047）。
    bool steamvr_exit_with_steamvr = false;

    bool operator==(const OutputOptions&) const = default;
};

std::filesystem::path default_outputs_path();

// host:port（仅 IPv4/主机名；端口 1..65535）
bool parse_target(std::string_view text, std::string& host, std::uint16_t& port) noexcept;
std::string format_target(std::string_view host, std::uint16_t port);

bool validate_outputs(const OutputOptions& options, std::string& error);

// 文件不存在/读失败/校验失败时返回 false；out 会回到默认值，调用方不要应用半份配置。
bool load_outputs(const std::filesystem::path& path, OutputOptions& out, std::string& error);

// 先写 .tmp，旧文件留 .bak，再原子替换。
bool save_outputs(const std::filesystem::path& path, const OutputOptions& options,
                  std::string& error);

// ---- 命名输出预设（roadmap 4.8）----
//
// 每个预设一个 ini，放在独立的目录里；文件内容与 outputs.ini 相同，外加
// `[profile] name=`（文件名会被清洗，展示名以文件内为准）。
// 单独放目录而不是往 outputs.ini 里塞多节：清单/删除/备份都简单，
// 坏掉一个预设也不会影响当前正在用的那份。

struct OutputProfile {
    std::string name;
    std::filesystem::path path;
};

std::filesystem::path default_profiles_dir();

// Windows 上 path(std::string) 按 ANSI 代码页解释，中文预设名会抛 std::filesystem_error。
// 凡是来自用户文本/UTF-8 文件的路径段都走这里。
std::filesystem::path path_from_utf8(std::string_view text);

// 名称要能当文件名，也要能显示：拒绝路径分隔符、控制字符、首尾空白、`.`/`..`
bool validate_profile_name(std::string_view name, std::string& error);

// 目录不存在时返回 true + 空列表（还没建过预设不是错误）
bool list_output_profiles(const std::filesystem::path& dir, std::vector<OutputProfile>& out,
                          std::string& error);
bool load_output_profile(const std::filesystem::path& file, OutputOptions& out, std::string& name,
                         std::string& error);
// 同名覆盖；没有同名就新建。原子写入，不碰 outputs.ini。
bool save_output_profile(const std::filesystem::path& dir, std::string_view name,
                         const OutputOptions& options, std::string& error);
bool delete_output_profile(const std::filesystem::path& dir, std::string_view name,
                           std::string& error);

} // namespace fgb::config
