# 15 · 全栈代码审计、问题清单与分批优化方案（v2）

- 状态：**进行中（Batch 1、Batch 2、Batch 3A 已完成，正在推进 Batch 3B）**
- 审计基线：HEAD `723e0a8`（已同步云端 `origin/main` `8b4c311` / tag `v1.4.6`，工作区干净）
- 关联文档：[10-security-review.md](10-security-review.md)、[11-regression-2026-10-30.md](11-regression-2026-10-30.md)、[14-audit-and-optimization-plan.md](14-audit-and-optimization-plan.md)

> **基线同步说明**：同步云端 `origin/main` 后，提交 `8b4c311`（`fix(params): decode avatar discovery paths as UTF-8`）已经修复了 `src/params/avatar_config.cpp` 中本地 VRChat 头像发现在中文 Windows 用户名下的 UTF-8/ACP 解码回归，并补齐了回归单测 `avatar_discovery_paths_accept_utf8`。本文不再将其列为待修项，仅保留该文件中其余未修的 `use_fallback` 前缀、`clear()` 与解析边界问题（纳入 Batch 2）。

---

## 0. 目标与分批策略

本次审查覆盖 **C++ 核心引擎与管线、输入输出源、OpenVR/VRSS、控制面 IPC/网络/自动更新、Win32 WebView2 托盘外壳、打包脚本、前端 JS/WebGL2/i18n 与 UI/UX 功能完整度**。按风险等级与收益分为三批推进：

| 批次 | 定位 | 核心目标 |
|---|---|---|
| **Batch 1** | 安全与稳定性止血（P0 + 校准丢数据） | 消除 UAF/崩溃/RCE 安全链、协议损坏、纯表情 VRCFT 模块失灵、120 Hz 热路径 UB 与堆分配、中文用户名崩溃、校准自动保存三处漏斗 |
| **Batch 2** | 管线准确性、并发加固与前端核心 BUG | 修正 VMC 眨眼、VRChat `native` 模式丢表情、合并器置信度/有效位、四元数与投影数学、SHM 内存序、`vrss::Workflow` 线程模型、更新与打包问题、前端键盘/曲线/库刷新/WebGL2/i18n 缺陷 |
| **Batch 3** | UI 布局外观打磨与高价值功能补全 | 修复 CSS 溢出与层叠、提升对比度与 Token 一致性、浅色/跟随系统主题、全局暂停与新手引导、校准分栏与实时 `raw` 刻度、日志搜索复制、补齐直连输入/录制回放/模块目录等桌面端能力 |

---

## 1. Batch 1 · 安全与稳定性止血（P0 + 校准丢数据）

| 编号 | 级别 | 位置与问题 | 修复方案 |
|---|---|---|---|
| **B1-1** | P0 | `src/web/ipc.cpp`（`install_update`）、`src/net/ws_server.cpp`：`on_text` 回调内重入 `server_.poll(0)`，可能导致 `clients_` 扩容/擦除引发外层 `Client&` Use-After-Free | 移除回调内 `server_.poll(0)` 与 `sleep_for(250ms)`，改为设置 `pending_update_exit_` 与 `update_exit_deadline_`，在主循环 `IpcServer::pump()` 自然刷出后置位退出标记 |
| **B1-2** | P0 | `src/net/ws_codec.*`、`src/net/ws_server.*`、`src/web/ipc.cpp`、`src/web/ipc_http.cpp`、`src/net/update_check.*`、`src/net/update_manager.cpp`：无 Host/Origin 校验的 WS + 任意 `check_updates` URL + `asset->name` 路径穿越 + `start_install()` 未复验 SHA-256，可串联本机 RCE；`WsServer::ready_count()` 未排除死连接且 `poll()` 空闲早退漏调 `sweep()`；更新状态机存在旧 `staged` 错配、跳过版本重启复现、覆盖旧包泄漏与并发安装竞态 | 控制面默认开启 `require_same_origin`（校验回环 Host/Origin）；`/api/quit` 与 `/api/restart` 仅允许 `POST` 并拒绝跨站 `Origin`/`Sec-Fetch-Site`；`check_updates.url` 仅放行回环测试地址；更新/下载 URL 白名单限制 HTTPS + GitHub 官方域（或测试回环）；`is_safe_asset_name` 拒绝路径穿越；`start_install()` 复验 SHA-256 并拦截 `busy()`；修复旧 `staged` 清理与跳过状态恢复；修复 `WsServer::ready_count()`/`sweep()` 泄漏 |
| **B1-3** | P0 | `src/sinks/vmc_sink.cpp:187`：头姿 OSC 写入 7 个 float，但 type tag 写成 `",sffffff"`（仅 6 个 `f`） | 修正为 `",sfffffff"`，补齐单测验证 |
| **B1-4** | P0 | `src/vrcft/update_data.hpp` / `.cpp`：`apply_to_frame` 仅返回 `wrote_eye`，丢弃所有纯表情 VRCFT 模块；`wrote_eye` 左右眼共用导致左眼有效时污染右眼 `valid = true`；未显式赋值 `opennessValid`/`gazeValid`/`pupilValid`/`pupilDilation`；`is_invalid` 未过滤 `NaN`/`Inf` | 返回 `wrote_any`（涵盖眼/头姿/表情）；逐眼独立置位有效位并按 `min_dilation`/`max_dilation` 计算 `pupilDilation`；`is_invalid` 增加 `!std::isfinite(v)` |
| **B1-5** | P0 | `src/sources/vrcft_source.cpp`、`src/vrcft/module_host.cpp`：重试耗尽后 `thread_` 未 join 再调 `start()` 触发 `std::terminate()`；`run_session()` 异常退出未杀子进程导致孤儿 `ModuleProcess.exe`；`ModuleHost::kill()` 未终止 Job 对象，`alive()` 依赖 `STILL_ACTIVE` 易误判 | `start()` 前 join 残留线程并关闭旧 socket；`run_session()` 用 RAII 守卫确保退出必杀子进程；`ModuleHost::kill()` 调用 `TerminateJobObject`；`alive()` 改用 `WaitForSingleObject(..., 0) == WAIT_TIMEOUT` |
| **B1-6** | P0 | `src/core/cont/seqlock.hpp`、`src/core/process/gaze_calibrator.*`：`SeqLock<ProfileSnapshot>` 持有含 `std::string` 的 `GazeProfile`（跨线程 UB），且 `apply()` 在 120 Hz `noexcept` 热路径每帧无条件拷贝触发堆分配 | `SeqLock<T>` 增加 `static_assert(std::is_trivially_copyable_v<T>)`；`GazeCalibrator` 拆分纯数值 `HotProfile`（进 `SeqLock`）与 `meta_mutex_` 保护的完整档案 `full_profile_`；`apply()` 先比对 `hot_snapshot_.version()`，无变更零拷贝 |
| **B1-7** | P1 | `src/vrss/runtime.cpp`、`src/config/{outputs,settings,osc_map}.cpp`、`src/cli/main.cpp`、`src/net/update_manager.cpp`、`src/base/diagnostics.cpp`：残留 ACP `.string()` 传给 UTF-8 `to_wide`、`.bak` 拼接走 ACP、`update_manager.cpp:587,700` 未用 `to_utf8`/`error_code`、`diagnostics.cpp` 扫错目录和前缀导致未收集 `logs\native-host-*.log` | 统一使用 `fgb::paths::to_utf8` / `from_utf8` / `ec_to_utf8` 及原生路径 `+= L".bak"`；`diagnostics.cpp` 扫描 `local / "logs"` 收集 `native-host-*.log(.1)`（保留 `fgb-host-*.log` 兜底）并补齐 `error_code` |
| **B1-8** | P0 | `src/openvr/driver/driver_fgb_eye.cpp`：`hook_hmd_deactivate` 置空 `g_hmd` 但未还原 vtable 与清 `g_orig_hmd_*`，卸载后 `vrserver.exe` 跳入悬空代码；换连 HMD 错调旧函数指针；`Cleanup()` `UnmapViewOfFile` 未等待在途钩子 | `hook_hmd_deactivate` 还原 vtable 槽并清空原函数指针；句柄改 `std::atomic`；增加 `g_cleaning_up` 与 `g_in_hook` 引用计数等待在途钩子退出后再 `close_shm()` |
| **B1-9** | P1 | `ui/app.js`、`ui/app_calibration.js`、`ui/app_core.js`、`src/ui/main.cpp`：关窗 `beforeunload` 先关 WS 掐断自动保存；防抖定时器未在保存/切档/关闭浮层前 flush 导致串档或 `slot: -1`；重载命名/默认存档失败回滚错乱；托盘「退出」直接关 Job 强杀引擎跳过 `flush_calibration()` | `beforeunload` 先发 `autosave_calibration()` 不提前关闭连接；新增 `flush_pending_cal_edits()` 并在保存/自动保存/导出/关浮层前调用，切档/重建时安全清理定时器；修复 `reload_calibration` 失败回滚；外壳退出前先发 `POST /api/quit` 并等待最多 2.5 s |
| **B1-10** | P1 | `src/ui/main.cpp:1309`、`src/cli/main.cpp:1567`：`on_engine_exit()` 未区分首次启动失败与运行中崩溃，导致 VMC 回退提示成死代码；`cmd_run` 中 `ipc` 声明早于 `vrss_workflow`/`calib_dots`/`gaze_session`/`gaze_probe`，析构顺序相反造成悬空指针 | 外壳新增 `engine_ready_once` 标记（`/healthz` 成功或导航成功置位），崩溃重启仅在就绪后触发；`cmd_run` 将 `ipc` 移到上述对象之后声明 |

---

## 2. Batch 2 · 追踪管线准确性、并发加固与前端核心 BUG 修复

### 2.1 引擎管线、数学与输出
- **`VmcSource` 眨眼丢失**（`src/sources/vmc_source.cpp:117-155`）：`handle_apply()` 补齐 `channel::kEyes`。
- **`VrchatSink` `native` 眼动模式丢失表情**（`src/sinks/vrchat_sink.cpp:831-877`）：`eye_mode == EyeOutputMode::native` 时仅将眼动切到 `/tracking/eye/*`，保留非眼动表情参数发送。
- **`SourceMerger` 属性模式缺陷**（`src/engine/source_merger.cpp:89-93, 250-258, 501-530`）：`out.valid` 补齐 `|| out.gazeValid`；置信度改按 `count` 求均值（修复恒为 `1.0`）；空候选列表不阻塞 `fallback_index`。
- **`GazeCalibrator` 与 `GazeNormalizer`**（`src/core/process/gaze_calibrator.cpp:107-158`、`gaze_normalizer.cpp:44-49`）：投影与 NaN 清理同步更新 `gaze.point2d_valid`；单眼映射时不再把未映射眼误标为 `calibrated`；方向过期后同步清零 `gaze.valid`。
- **投影与坐标数学**：
  - `src/core/model/gaze_projection.hpp:73-85`：核对并统一非对称垂直 FOV 投影公式（`src/sinks/vrss_gaze_sink.cpp:166` 与 OpenVR `GetProjectionRaw`（`t < 0` 上、`b > 0` 下）一致，`gaze_projection.hpp:73, 85` 用 `(p[3] - ny)` 颠倒了非对称上下边界，应改为 `(-p[2] - ny)`）。
  - `src/openvr/overlay.cpp:232-234`：13 点标定圆点 Y 坐标补齐 `/ std::cos(yaw)`，避免外圈对角点系统性偏低。
  - `src/sources/vmc_source.cpp:109`、`src/sinks/vmc_sink.cpp:178`、`src/vrcft/update_data.cpp:42`：Unity LH ↔ OpenXR RH 四元数换算改为 `(-qx, -qy, +qz, +qw)`。
- **参数缩放与路由**：
  - `src/params/v2_params.cpp:81`、`src/params/v1_params.cpp:222-265`：`PupilDilation`/`EyesDilation` 改为归一化 `pupilDilation`；`v1_params` 读取 `c.eye_full_scale_deg`。
  - `src/params/avatar_config.cpp:132-149, 434-457`：`ParamRouter::use_fallback` 使用 `v2_prefix`；`clear()` 重置 `param_count_ = 0`；加固 `parse_avatar_json`。
- **滤波、回放与 NaN/Inf 防护**：
  - `src/core/process/one_euro.cpp:104-154`：补齐 `eye.valid` 与 `kExpression`/`shapeValid` 检查，并修正 `set_enabled(true)` 先重置后开启。
  - `src/sources/replay_source.cpp:89-137`：`speed <= 0` 模式下每次 `poll()` 最多推进 1 帧，且对 `due_ns()` 浮点转换做有限性与上界保护。
  - `src/core/model/math.hpp`、`frame.cpp`、`src/config/ini.cpp`、`src/params/calibration.cpp`、`src/base/json_value.cpp`、`src/base/json.cpp`：拦截 `NaN`/`Inf` 穿透与 `std::sort` 严格弱序 UB。
- **`PreviewTap` 序列号与引擎杂项**：`src/engine/engine.cpp:427-431` 调整 `sequence` 赋值顺序；`Engine::start()` 失败回滚；`SpscRing::size_approx()` 防下溢；`GazeStabilizer` 开眼迟滞；`gaze_calib::Session` 运行中禁改 `span_` 与初始边界 `±Inf`。

### 2.2 并发、宿主、模块仓与打包
- **SHM seqlock 写读顺序**（`src/native_host/host_main.cpp:181-182`、`src/sinks/shm_sink.cpp:192-193`、`src/sources/native_host_source.cpp:378-391`）：`active.store(slot, release)` 必须在 `sequence.fetch_add(1, release)` 之前；读端拷贝后加 `acquire/acq_rel` 屏障。
- **`vrss::Workflow` 与 `identity.cpp`**（`src/vrss/workflow.cpp`、`runtime.cpp`、`identity.cpp:304-323`）：收敛 4 线程为单一串行工作队列并包 `try/catch`；无 FGB 标记文件时不删除用户自定义 `TEST_VENDOR_ID`/`TEST_PRODUCT_ID`。
- **`NativeHostSource` / `NativeModuleSource` / `OpenVrGazeSink`**：补齐并发锁保护、PID 区分共享内存名、跨进程错误/日志序列复验；`OpenVrGazeSink` 锁外禁写 SHM、禁用时仍同步驱动状态、防重复 `start()`。
- **模块库/仓与打包**：`ModuleLibrary`/`NativeLibrary` 在下载与重试中检查 `stop_`；`ModuleRegistry` 校验 `DllFileName` 目录逃逸与 `extract_zip` 规范化前缀；`set_module("")` 不被 `after_module_change()` 撤销；`packaging/release.ps1` 修复 `-Publish -SkipRuntime` 与 Beta `--prerelease`；`packaging/facegazebridge.iss` 补齐 `ModuleProcess.exe` 终止、等待外壳彻底退出与 `driver_fgb_eye.dll` `restartreplace`。

### 2.3 前端 JS、WebGL2 与多语言 BUG
- **键盘与弹窗**：`ui/app_modules.js:177-192`（`toggle_expanded` 对 `keydown` 同样放行交互子控件）；`ui/app.js:657-668`（弹窗 `Enter` 避开 `#modal-cancel` 与 IME `isComposing`）；`ask_prompt` 被覆盖时返回 `null`。
- **校准页**：`ui/app_calibration.js` 曲线编辑器坐标扣除 `CC_PAD = 14`、重点击「自定义」不重置控制点、8 槽满时给出提示不静默覆盖、列表重建时关闭浮层；双滑块 `Home`/`End` 方向修正与键盘自动勾选启用；`ui/shapes.json` 中 `NeckFlexRight`/`NeckFlexLeft` 补 `"mirror": false`；修复 `#cal-eyelid-capture` 双眼采样与旧 `|| fallback`。
- **状态同步与库列表**：`#o-vrchat-on` 补禁 `#o-face-mode`/`#o-eye-endpoints`/`#o-eye-angles`；`render_sources()` 签名包含源名与语言；`reset_vrss_gain()` 不再无确认重启引擎；`set_vrss` 失败清理 `pending_vrss_restart`；`save_output_profile` 选中新建预设；VRCFT 模块库缓存键补语言与安装态；原生模块库避免 5 Hz 重建 DOM；`render_update()` 边界与 Beta 初始态修复。
- **WebGL2 (`ui/face.js`)**：补齐 `webglcontextlost`/`webglcontextrestored`、Shader `deleteShader` 与 `dispose()`、`ResizeObserver` 代替每帧 `resize()`、静止/隐藏时停止满帧重绘。
- **i18n (`ui/i18n.js`)**：补齐缺失键 `calibration.dot.state.failed`（三语）；去除重复键 `modules.current`；修正日语 7 条 VRSS 文案中混入的中文「身份」；修正与自动保存/7 步 VRSS/`#v-calib-note` 位置不符的过时文案；`apply_l10n()` 刷新 `render_gaze_calib()` 与曲线浮层；去除前端硬编码中文。

---

## 3. Batch 3 · UI 布局/视觉外观打磨与高价值功能补齐

### 3.1 CSS 布局与桌面外壳打磨
- 修复 `.out-row select` 与 `@supports (appearance: base-select)` 层叠顺序（`ui/style.css:521` vs `1145`）。
- 修复校准页 `.cal-head` 在 `1121px–1405px` 宽度下溢出卡片右边框（`.cal-name` 改为弹性收缩）。
- 修复 `<= 1000px` 窄侧栏隐藏 `#link-text`；日志页 `.logs` 改 Flex 布局消除双滚动条；设置页 `.grid-2` 改 `align-items: start` 且 SteamVR 开关纵向排布；统一 `z-index` 层级（popover 60 / modal 70 / banner 80 / toast 90）；曲线浮层随滚动关闭。
- Win32 外壳：处理 `WM_DPICHANGED` 与 `WM_MOVE` `NotifyParentWindowPositionChanged()`；记住窗口尺寸/位置/最大化状态；`--tray` 单实例不误弹窗口；加载屏与错误弹窗三语化。

### 3.2 视觉质感、无障碍与 UX 减负
- WCAG AA 对比度提亮（`--dim-2`、`btn.primary` 渐变、弱化态不再整卡叠 `opacity`）；收敛硬编码 Hex/圆角/字号到 `:root` Token；新增「浅色 / 跟随系统」主题。
- 顶栏增加全局「已暂停」徽章与一键恢复按钮；状态页管线卡片改为真实反映激活链路；修正 VRSS/模块库侧栏图标；VRSS 补 `.num-field` 步进器与高级调优折叠区。
- 零模块时状态页增加 3 步新手引导卡；校准页拆「眼动与标定 / 表情形状」子页签，轨道增加实时 `raw` 刻度线，补单行重置与阶梯曲线阈值滑杆；输出页突出主操作「保存并重启」并标注实时生效项。
- 补齐一键复制按钮（Avatar ID 完整值、端点、路径、日志）；日志页增加搜索/标签过滤/上滑暂停滚动/打开 `engine.log`；补齐弹窗 Focus Trap、`:focus-visible`、`aria-label` 与桌面快捷键（`Ctrl+F`/`Ctrl+S`/`Ctrl+P`）。

### 3.3 高价值桌面功能补全
- 界面暴露直连输入（VMC / ARKit LiveLink / 通用 OSC 及 `osc_map.ini` 表格编辑器）、抓包录制与回放、注视 `blink_hold` 参数调节、头像参数匹配检查器。
- 模块卡片增加「打开此模块目录」与 `config.ini` 快捷入口，支持拖放 `.zip` 安装。
- 托盘菜单增加「暂停/继续追踪」与「打开日志」；诊断包补充 `settings.ini`/`update.ini`/`gaze.ini`/`osc_map.ini`/`calibration-profiles/*.ini`。

---

## 4. 分批验收状态

| 批次 | 状态 | 备注 |
|---|---|---|
| **Batch 1** | **已完成** | Debug + Release 零告警（`/WX`），`fgb-tests.exe` 双配置全绿（`423 个用例，0 个失败用例，0 处断言失败`；Release 五路扇出 14.7 µs），`node --check ui/*.js`、`probe_update.py`、`probe_calibration_profiles.py` 全部通过 |
| **Batch 2** | **已完成** | Batch 2A：Debug + Release 零告警（`/WX`），`fgb-tests.exe` 双配置全绿（`436 个用例，0 个失败用例，0 处断言失败`；Release 五路扇出 13.0 µs），`packaging/{release.ps1,facegazebridge.iss}` UTF-8 BOM 保留。Batch 2B：`node --check ui/*.js`、`shapes.json`（88 形状，`NeckFlex*` `mirror: false`）、`i18n.js`（零重复/三语齐平/日语无中文「身份」）、`probe_update.py`、`probe_calibration_profiles.py`、`probe_calibration_ui.py`（59 行/118 滑块）全部通过 |
| **Batch 3** | **已完成** | Batch 3A：CSS 布局/对比度/Light-System 主题/z-index、导航与新手引导/全局暂停/动态管线/校准子页签与实时 `raw` 刻度/VRSS 折叠与步进器/日志筛选复制/Focus Trap 与快捷键、Win32 DPI/位置记忆/静默 `--tray`/托盘暂停与开日志、`/api/pause`、诊断包补全。Batch 3B：新增 `CaptureSink`（零分配空闲快返，424B `FGBREC01` 编码）、眨眼注视保持调节卡、头像参数匹配检查器（3 模式筛选 + OSC 绑定地址）、模块目录/`config.ini` 快捷按钮与拖放 `.zip` 分片安装、直连网络输入（VMC/LiveLink/OSC）与 `osc_map.ini` 表格编辑器、抓包录制与回放界面、3 项新单测。Debug + Release 零告警（`/WX`），`fgb-tests.exe` 双配置全绿（`439 个用例，0 个失败用例，0 处断言失败`；Debug 五路扇出 26.0 µs / Release 13.1 µs），`node --check ui/*.js`（7/7 OK）、`i18n.js`（817 键零重复/三语齐平/HTML 零缺键）、`probe_calibration_ui.py`、`probe_update.py`、`probe_calibration_profiles.py` 全部通过 |
