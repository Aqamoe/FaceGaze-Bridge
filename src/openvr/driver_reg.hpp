// SteamVR 眼追注入驱动（driver_fgb_eye.dll）的注册管理与客户端探针。
//
// 为什么不直接手改 openvrpaths.vrpath：Valve 官方提供 vrpathreg.exe 管理 external_drivers，
// 并发写入不会把 SteamVR 自己的路径文件写坏；这里只读 openvrpaths.vrpath 做存在性判定与
// 旧目录清理，增删一律走 vrpathreg。
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fgb::steamvr {

struct ClientGazeProbe {
    bool steamvr_ready    = false;
    bool foveation_active = false; // IVRSystem::GetEyeTrackedFoveationCenter 返回 true
    bool supports_xr_gaze = false; // HMD Prop_SupportsXrEyeGazeInteraction_Bool == true
    bool has_projection   = false;
    bool quit_seen        = false; // SteamVR 发来了 VREvent_Quit，正在退出
    float tangent[2][4]{};
    float rotation[2][9]{};
};

// 从 openvrpaths.vrpath 解析 "external_drivers" 数组。纯函数，单测覆盖。
std::vector<std::string> parse_external_drivers(std::string_view text);

// 路径是否在 external_drivers 里（大小写/斜杠归一化比较）。纯函数，单测覆盖。
bool is_driver_path_listed(const std::vector<std::string>& paths,
                           const std::filesystem::path& driver_dir);

// 判定某条 external_drivers 记录是否属于 FGB 曾经注册的眼追驱动（换安装目录后用于摘旧）。
bool is_fgb_eye_driver_entry(std::string_view entry);

// 默认驱动目录：<exe_dir>/runtime/openvr-driver
std::filesystem::path eye_driver_dir(const std::filesystem::path& exe_dir);
std::filesystem::path vrpathreg_exe_for(const std::filesystem::path& runtime_dir);

bool eye_driver_registered(const std::filesystem::path& driver_dir);
bool register_eye_driver(const std::filesystem::path& driver_dir, std::string& error);
bool unregister_eye_driver(const std::filesystem::path& driver_dir, std::string& error);

// 持久的 OpenVR 客户端探测会话（跑在 Sink 的后台监控线程里，不进 120 Hz 热路径）。
// 处理 VREvent_Quit → AcknowledgeQuit_Exiting()，避免拖慢用户关闭 SteamVR。
class ClientGazeSession {
public:
    ClientGazeSession();
    ~ClientGazeSession();

    ClientGazeSession(const ClientGazeSession&)            = delete;
    ClientGazeSession& operator=(const ClientGazeSession&) = delete;

    bool poll(ClientGazeProbe& out) noexcept;
    void close() noexcept;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace fgb::steamvr
