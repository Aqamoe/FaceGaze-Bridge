# ADR-0056 · OpenVR / SteamVR 注视点输出与原生冲突避让

- 状态：**已实施**（2026-12-10）
- 日期：2026-12-10
- 关系：延续 [ADR-0020](0020-steamvr-autostart.md)（SteamVR 集成边界）、
  [ADR-0025](0025-output-settings-persistence.md)（输出持久化）、
  [ADR-0042](0042-unified-gaze-pipeline.md)（统一注视管线）
- 影响：`third_party/openvr/openvr_driver.h`、`src/openvr/gaze_shm.hpp`、
  `src/openvr/driver/driver_fgb_eye.cpp`、`src/openvr/driver_reg.*`、
  `src/sinks/openvr_gaze_sink.*`、`src/config/outputs.*`、`src/cli/main.cpp`、
  `src/web/ipc.*`、`ui/`、`packaging/facegazebridge.iss`、`tests/test_openvr_gaze.cpp`

## 问题

用户需要新增一路默认关闭的「OpenVR 注视点输出」：
1. 只有 SteamVR 启动后才输出；
2. 检测 SteamVR 当前是否已经有注视点数据，如果已有则自动避让，避免冲突。

但 OpenVR 客户端库（`openvr_api.dll`，`third_party/openvr/openvr.h`）对注视点**只有只读接口**
（`IVRSystem::GetEyeTrackedFoveationCenter`、`IVRInput::GetEyeTrackingDataRelativeToNow`），
没有任何客户端 API 允许外部应用把注视点写入 SteamVR / OpenVR。

## 决定

1. **采用 SteamVR 服务端驱动插件 + 引擎 `OpenVrGazeSink` 方案**：
   - 配套补齐 Valve 官方同版本（v2.15.6，BSD-3-Clause）`third_party/openvr/openvr_driver.h`。
   - 独立编译 `driver_fgb_eye.dll`（静态 CRT `/MT`，随 `runtime/openvr-driver/` 分发），
     使用纯 C++ vtable 槽位替换拦截 `IVRServerDriverHost::TrackedDeviceAdded`、
     HMD 的 `Activate`/`Deactivate` 以及 `IVRDriverInput::CreateEyeTrackingComponent` /
     `UpdateEyeTrackingComponent`（不引入第三方 hook 库，符合项目规则）。
   - 同时覆盖 OpenVR（`GetEyeTrackedFoveationCenter`、`IVRInput`）与 SteamVR 下的
     OpenXR 运行时（`XR_EXT_eye_gaze_interaction`）。
2. **默认关闭与按需注册**：
   - `outputs.ini [openvr] enabled = false`（默认关闭，90 Hz）。
   - 驱动注册/移除通过 SteamVR 自带 `vrpathreg.exe` 管理（不手改 `openvrpaths.vrpath`）；
     首次开启时自动注册，并明确提示需重启一次 SteamVR 加载驱动。
3. **无阻塞热路径与双层冲突检测（防自激振荡）**：
   - `OpenVrGazeSink` 与 `driver_fgb_eye.dll` 通过本地无锁 seqlock 共享内存
     `Local\FGB_OpenVR_Gaze_v1` 通信；120 Hz 主循环不做任何阻塞性 OpenVR 调用或进程枚举。
   - 后台 500 ms 监控线程检测 `vrserver.exe` 在线状态与 `ClientGazeSession`
     （处理 `VREvent_Quit → AcknowledgeQuit_Exiting()`，避免拖慢 SteamVR 关闭）。
   - **冲突检测**：
     - 驱动侧在 `vrserver.exe` 内通过 `g_in_fgb_call` 区分「自身注入」与「原生 HMD 驱动提交」；
       一旦检测到原生驱动提交 `bValid && bTracked`（1.5 秒内），立即置 `native_active=1` 并停止注入。
     - 引擎侧只在「驱动尚未加载或当前未注入」时才参考 `GetEyeTrackedFoveationCenter` 判定
       外部原生眼追，避免把自身输出误判成原生数据引起开/关振荡。
4. **2D 视口点兜底**：
   - 方向型来源直接发送 `gaze.dir_local * vergence`；仅有视口 2D 点的来源（如 PICO）
     结合 HMD 几何（`geometry.txt` 或 OpenVR `GetProjectionRaw`）反投影成单位方向后输出。

## 代价与限制

- SteamVR 仅在启动 `vrserver.exe` 时加载外部驱动，因此首次注册或移除驱动后需重启一次 SteamVR；
  加载后开关实时生效。
- 驱动插件依赖 `vrserver.exe` 内部接口布局（`IVRServerDriverHost_006`、`IVRDriverInput_004`），
  随 Valve OpenVR SDK 接口版本演进。
