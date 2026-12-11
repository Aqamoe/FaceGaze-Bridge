// 进程级资源指标：CPU 占用、工作集、句柄数。
//
// 引擎本身是单线程主循环 + 少量后台线程，CPU% 可能低于 100；休眠/唤醒后
// 第一次采样会因为时间跳变而失真，所以第一帧固定返回 0，调用方按"未就绪"处理。
#pragma once

#include <cstdint>
#include <string>

namespace fgb {

struct ProcessStats {
    double cpu_percent   = 0.0;
    double working_set_mb = 0.0;
    std::uint32_t handles = 0;
};

class ProcessSampler {
public:
    ProcessStats sample() noexcept;

private:
    bool has_previous_        = false;
    std::uint64_t last_cpu_ns_  = 0;
    std::uint64_t last_wall_ns_ = 0;
};

// 某个 exe 名字的进程是否在跑（大小写不敏感，按文件名而不是完整路径比对）。
// 只用于"SteamVR 还在不在"这类生命周期判断：进程可能在两次调用之间换掉，
// 所以调用方必须自己决定去抖，不要把一次 false 当成"已经退出"。
bool process_running(const wchar_t* exe_name) noexcept;

// 同名进程的"会话身份"：PID + 进程启动时间，进程重启后必然变化。
// 用来判断"还是不是同一轮会话"（比如 SteamVR 有没有重启过），
// 同一轮会话里重复做只跟会话绑定的事（导出头显几何）就是白花时间。
// 进程不在时返回空串。
std::string process_identity(const wchar_t* exe_name) noexcept;

struct ProcessProbe {
    bool running         = false;
    bool access_denied   = false; // 权限不足/完整性级别更高，跨权限连接大概率被 Windows 拒绝
    std::uint32_t pid    = 0;
    std::uint64_t age_ms = 0;
    std::string identity;
};

// 探测目标进程状态、已运行时长与权限可达性（只读查询，不打扰目标进程）。
ProcessProbe probe_process(const wchar_t* exe_name) noexcept;

} // namespace fgb
