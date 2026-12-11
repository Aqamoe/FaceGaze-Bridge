// 头显几何的自动检测（VR 模式）：起一个后台线程，按需调用几何导出器，
// 把最新结果交给注视管线（引擎 / 标定会话 / 探针）。
//
// 【为什么是后台线程】
// 导出器是独立进程（OpenVR 初始化可能阻塞数百毫秒到数秒），放在 IPC 或 120 Hz
// 引擎线程里会卡住界面与 tick。这里只做"起进程 → 读文件 → 回调"，不碰引擎状态。
//
// 【为什么导出到独立文件】
// VRSS 的 provider 启动流程也写 run/geometry.txt，且写法是"先删后写"。两边同时
// 写同一份文件会让读者看到半份；注视管线只改自己的 gaze-geometry.txt。
//
// 【为什么保留缓存文件】
// 自动导出完成之前（或 SteamVR 刚起步）先用上一次的文件：标定/探针不必干等，
// 等新数据到了再替换。
//
// 【多久导一次】
// 一轮 SteamVR 会话只导一次：会话内头显、IPD 都不会变，重复连接 OpenVR 只是
// 白耗资源并干扰刚启动的 vrserver.exe。会话身份 = vrserver.exe 的 PID + 启动时间，
// 且必须在 vrserver.exe 渡过启动稳定窗、权限可达后才通过进程内共享 OpenVR
// 租约读取；SteamVR 重启后才会重新获取。
#pragma once

#include "vrss/geometry.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

namespace fgb::vrss {

class GeometryFeed {
public:
    // 回调在线程上执行：实现方必须自己保证线程安全（引擎写的是原子投影快照）。
    using UpdateFn = std::function<void(const HmdGeometry& geometry)>;

    GeometryFeed() = default;
    ~GeometryFeed();

    GeometryFeed(const GeometryFeed&) = delete;
    GeometryFeed& operator=(const GeometryFeed&) = delete;

    void start(UpdateFn on_update);
    void stop() noexcept;

private:
    void run();
    void wait_ms(std::uint64_t ms);

    UpdateFn on_update_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    // 只用于让 stop() 立刻打断等待；条件本身由 stop_ 判定。
    std::mutex mutex_;
    std::condition_variable cv_;
};

} // namespace fgb::vrss
