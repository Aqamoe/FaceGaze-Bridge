# 14 · 全仓代码审计、问题清单与优化方案

- 状态：**已完成（Phase 1 / Phase 2 / Phase 3 全部实施并通过 Debug + Release 全量单测）**
- 验收结果：本地 Debug / Release 构建零告警（`FGB_WARNINGS_AS_ERRORS=ON`），`fgb-tests.exe` 双配置全绿（`413 个用例，0 个失败用例，0 处断言失败；Release 五路扇出平均每帧 16.8 µs：VRChat 6.5 / VMC 4.8 / SHM 0.0 / WS 1.7 / UDP 3.7`）
- 审计基线：本地 Debug 构建 `fgb-tests.exe` 实测通过（`399 个用例，0 个失败用例，0 处断言失败；五路扇出平均每帧 33.3 µs：VRChat 18.3 / VMC 7.8 / SHM 0.2 / WS 1.0 / UDP 6.1`）
- 关联文档：[01-architecture.md](01-architecture.md)、[04-engineering.md](04-engineering.md)、[10-security-review.md](10-security-review.md)、[11-regression-2026-10-30.md](11-regression-2026-10-30.md)、[12-vrss-integration-plan.md](12-vrss-integration-plan.md)、[13-gaze-pipeline-plan.md](13-gaze-pipeline-plan.md)

---

## 0. 目标与分级定义

本次对核心引擎、数据处理管线、输入源/宿主进程、输出扇出、OpenVR 驱动、Web/IPC 控制面、Win32 托盘宿主、前端界面、配置/路径/编解码基础库以及打包脚本进行了代码级审计。按影响面与紧急程度分为三级：

| 级别 | 含义 | 处理原则 |
|---|---|---|
| **P0** | 导致数据失真、跨线程竞态/UB、界面主流程不可用或进程死循环的确定性缺陷 | 优先止血，必须先修复并补齐回归单测 |
| **P1** | 特定边界输入、非 ASCII 中文路径、协议异常、重连恢复或构建参数下的缺陷 | 纳入版本加固，逐项闭环并覆盖边界测试 |
| **P2** | 热路径堆分配、主线程阻塞、重复系统调用、代码/解析器重复及可维护性债 | 分阶段解耦、压降延迟与消除维护分叉 |

---

## 1. 已确认 BUG 清单与修复方案

### 1.1 [P0] `EyeState` 默认有效位为 `true` 且跨源/跨进程宿主未显式清零，导致假信号与错误合源

- **涉及位置**：
  - [src/core/model/frame.hpp](../src/core/model/frame.hpp#L35-L37)（`EyeState::opennessValid = true`、`pupilValid = true`、`gazeValid = true`）
  - [src/sources/osc_source.cpp](../src/sources/osc_source.cpp#L198-L216)（`OscSource::publish`）
  - [src/sources/livelink_source.cpp](../src/sources/livelink_source.cpp#L134-L156)（`parse_livelink_frame`）
  - [src/sources/vmc_source.cpp](../src/sources/vmc_source.cpp#L119-L130)（`VmcSource::handle_blend_value`）
  - [sdk/fgb_native_host_shm.h](../sdk/fgb_native_host_shm.h#L55-L67)（`FgbNativeHostEyeV1`）
  - [src/native_host/host_main.cpp](../src/native_host/host_main.cpp#L98-L112) & [src/sources/native_host_source.cpp](../src/sources/native_host_source.cpp#L61-L74)（`copy_eye`）
- **根因与影响**：
  1. `EyeState` 默认构造把 `opennessValid`、`pupilValid`、`gazeValid` 全部置为 `true`。
  2. `OscSource::publish` 置 `state.valid = true`，却只在 `lid_seen[eye]` 为真时写 `openness`、在 `gaze_seen[eye]` 为真时写注视方向，从未写回 `opennessValid = lid_seen[eye]`、`gazeValid = gaze_seen[eye]`、`pupilValid = false`。一个仅发送睁闭眼的 OSC 配置会向 `Engine::assemble_gaze` 送入 `gazeValid = true` 的伪造 `(0, 0, -1)` 视线，并向 `SourceMerger::provides_attribute` 宣称具备 `pupilValid = true`（`0 mm`）瞳孔数据。
  3. `parse_livelink_frame` 未复位 `pupilValid = false`，且在 `count <= 4`（仅表情无眼球通道）时未将 `gazeValid` / `opennessValid` 置 `false`；`VmcSource::handle_blend_value` 置 `valid = true` 后同样未将 `pupilValid` / `gazeValid` 置 `false`。
  4. 跨进程共享内存结构 `FgbNativeHostEyeV1` 仅传输 `valid` 与 `gaze_valid`，未包含 `openness_valid` 和 `pupil_valid`；`native_host_source.cpp::copy_eye` 读取时直接使用 `EyeState` 默认值 `true`，导致独立宿主进程运行“纯眼动”或“纯开合度”原生模块时属性有效位失真。
- **修复方案**：
  1. 在所有非全量源（`OscSource::publish`、`parse_livelink_frame`、`VmcSource::handle_blend_value`）中按实际观测到的字段显式赋值 `opennessValid`、`pupilValid`、`gazeValid`（默认缺省一律为 `false`）。
  2. 同步排查所有构造 `EyeState` 的内部辅助路径：保留结构体兼容语义或将默认 `EyeState` 细分字段收敛为按真实写入置位（建议审计全仓引用 `EyeState` 的构造点后统一收口，避免破坏现有显式构造默认全真的单测）。
  3. 扩展跨进程宿主 SHM 协议 `sdk/fgb_native_host_shm.h`：在 `FgbNativeHostFrameV1` / `FgbNativeHostBlockV1` 协议版本升级到 `FGB_HOST_SHM_VERSION = 2`（或在 `FgbNativeHostEyeV1` 新增 `openness_valid`、`pupil_valid` 并按文件头约束递增 `FGB_HOST_SHM_VERSION` 拒绝旧布局）；同步更新 `host_main.cpp` 与 `native_host_source.cpp` 的 `copy_eye`，并按 ADR-0048 规则检查/同步 `sdk/fgb_sdk_version.h`。
- **验收标准**：新增单测验证“仅开合度 OSC 帧不污染 `gazeValid`/`pupilValid`”“LiveLink `count <= 4` 不宣称具备 `gazeValid`/`pupilValid`”“`fgb-host-native` 透传 `opennessValid=false`、`pupilValid=false` 且版本不匹配时安全拒绝”。

---

### 1.2 [P0] `FaceFilter::process` 开启滤波且非眨眼时未同步更新 `gazeDirLocal`

- **涉及位置**：[src/core/process/one_euro.cpp](../src/core/process/one_euro.cpp#L123-L141)
- **根因与影响**：
  1. 在 `blinking && fx.primed() && fy.primed()` 分支中，代码冻结角度后重新执行了 `eye.gazeDirLocal = pitch_yaw_deg_to_dir(eye.gazePitchYawDeg.x, eye.gazePitchYawDeg.y);`；但在非眨眼分支（L130-131）对 `eye.gazePitchYawDeg.y` 与 `eye.gazePitchYawDeg.x` 滤波后，**遗漏了重算 `eye.gazeDirLocal`**。
  2. 结果：启用 One-Euro 滤波时，同一眼部的 `gazePitchYawDeg` 是滤波后平滑值，而 `gazeDirLocal` 仍是未滤波原始向量，直接违背“角度与方向向量同源”约束，并导致下游读取 `gazeDirLocal` 的模块（如 `Engine::assemble_gaze` / 标定投影分支）绕过滤波或产生姿态跳变。
  3. 附带缺陷：`FaceFilter::process` 在 L137-141 对 `openness` 和 `pupilDiameterMm` 滤波前未检查 `opennessValid` / `pupilValid`（也没有在无效眼部 `valid == false` 时跳过）；此外滤波器内部 `dx` 使用固定 `config_.hz`（默认 120 Hz）而非基于输入帧 `now_ns` 差值，当实际来源帧率为 30/60 Hz 时截止频率与导数估计会整体偏移；独立注视通道 `frame.gaze` 也未接入滤波。
- **修复方案**：
  1. 在非眨眼分支更新完 `gazePitchYawDeg` 后立即重算 `eye.gazeDirLocal = pitch_yaw_deg_to_dir(eye.gazePitchYawDeg.x, eye.gazePitchYawDeg.y)`（当且仅当 `eye.valid && eye.gazeValid`）。
  2. 为 `openness`、`pupilDiameterMm` 滤波增加 `eye.valid && eye.opennessValid`、`eye.valid && eye.pupilValid` 前置条件；源断开或有效位恢复时注意重置对应通道状态避免毛刺。
  3. 改造 `OneEuroChannel` 以真实 `dt`（从 `now_ns` 推导并钳制到合理范围如 `[1ms, 100ms]`）计算导数与自适应 `alpha`，不再写死 `config_.hz`。
  4. 评估并统一 `frame.gaze` 独立注视通道是否经 `FaceFilter` 平滑（或在启用滤波且消费 `frame.gaze` 时提供一致的向量平滑通道）。
- **验收标准**：新增单测断言非眨眼平滑前后 `pitch_yaw_deg_to_dir(gazePitchYawDeg) == gazeDirLocal`（浮点容差内），以及无效属性不驱动滤波器状态污染后续有效帧。

---

### 1.3 [P0] `GazeCalibrator::set_profile` 直接覆盖 `engine_copy_`，导致切换标定档案后未重置饱和状态

- **涉及位置**：[src/core/process/gaze_calibrator.cpp](../src/core/process/gaze_calibrator.cpp#L26-L29)、[L45-L53](../src/core/process/gaze_calibrator.cpp#L45-L53)
- **根因与影响**：
  1. `GazeCalibrator::apply` 通过比较 `if (fresh.version != engine_copy_.version)` 判断档案是否切换，以调用 `reset_saturation_state()` 清空旧档案残留的饱和历史（`last_left_`、`last_right_`、连续钉住帧计数与运行期包络）。
  2. 然而 `GazeCalibrator::set_profile` 除了执行 `profile_snapshot_.publish(profile)` 外，直接执行了 `engine_copy_ = profile;`。由于两者都在控制/引擎线程侧被调用（例如 `gaze_session->set_apply` 或 `gaze_calib_clear`），下一次进入 `apply()` 时 `fresh.version == engine_copy_.version` 恒成立，`reset_saturation_state()` **永远不会被触发**；同时若发生跨线程调用 `set_profile()`，直接写 `engine_copy_` 还会与 `apply()` 构成数据竞争。
- **修复方案**：
  1. 从 `GazeCalibrator::set_profile` 移除 `engine_copy_ = profile;`，仅发布到无锁快照 `profile_snapshot_.publish(profile)`（同时确保每次 `set_profile` 传入递增的 `version`，或由 `GazeCalibrator` 内部原子生成单调版本号）。
  2. 由 `apply()` 独占维护 `engine_copy_`，在 `profile_snapshot_.read(fresh)` 发现版本号变化时更新 `engine_copy_ = fresh` 并调用 `reset_saturation_state()`。
- **验收标准**：新增单测验证先触发某档案饱和冻结后调用 `set_profile()` 切换到新档案，下一帧立即解除旧档案冻结状态并按新档案边界重新累计。

---

### 1.4 [P0] `VrcftSource` 跨线程读写未加锁 `std::string` 存在数据竞争（及 `NativeSource` 线程边界防护不足）

- **涉及位置**：
  - [src/sources/vrcft_source.hpp](../src/sources/vrcft_source.hpp#L66-L68)、[L113-L114](../src/sources/vrcft_source.hpp#L113-L114)
  - [src/sources/vrcft_source.cpp](../src/sources/vrcft_source.cpp#L83)、[L257](../src/sources/vrcft_source.cpp#L257)
  - [src/sources/native_source.cpp](../src/sources/native_source.cpp#L76-L140)、[L580-L588](../src/sources/native_source.cpp#L580-L588)
- **根因与影响**：
  1. `VrcftSource` 的后台线程 `run_loop()` / `run_session()` / `log_event()` 直接写 `module_error_` 和 `last_error_`，而引擎/IPC 线程每 100 ms 通过 `VrcftSource::module_status()` 无锁读取 `module_error()` 与 `last_error()` 并拷贝构造返回值。由于 `std::string` 非原子且发生堆内存重分配/释放，在 Windows MSVC 下极易引发堆损坏或 UAF 崩溃。
  2. `NativeSource` 中 `last_error_`、`log_gate_`、`report_gate_`、`slot_`、`pending_` 等状态假设仅由 `update()` 线程回调 `host_log` / `host_report` / `host_acquire` / `host_commit`；一旦第三方原生模块在其内部自建工作线程触发宿主机回调，同样发生竞态。
- **修复方案**：
  1. 在 `VrcftSource` 中引入专用轻量互斥锁（例如 `mutable std::mutex status_mutex_;`）保护 `last_error_` 与 `module_error_` 的全部读写，`module_status()` 与访问器拷贝在锁内完成；同时审查 `VrcftSource` 其他状态字段是否均通过原子变量传递。
  2. 在 `NativeSource` 中明确 `host_log` / `host_report` 线程安全（加轻量互斥锁保护 `last_error_` 与日志节流门限），并评估是否用原子或双槽无锁队列/互斥保护 `host_acquire` / `host_commit`，避免第三方异步模块回调引发 UB，并在 SDK 注释中明确回调线程契约。
- **验收标准**：编写多线程并发压力单测，高频交替更新 `VrcftSource` 错误信息并并发调用 `module_status()` 持续数千次无异常或撕裂。

---

### 1.5 [P0] Win32 托盘菜单“启动引擎”按钮在引擎停止时被错误置灰

- **涉及位置**：[src/ui/main.cpp](../src/ui/main.cpp#L472-L478)
- **根因与影响**：
  1. `show_tray_menu` 中计算菜单项状态：
     ```cpp
     UINT engine_flags = MF_STRING;
     if (!g_host.engine_alive) {
         engine_flags = MF_STRING | (g_host.engine_alive ? 0 : MF_GRAYED);
     }
     ::AppendMenuW(menu, engine_flags, kMenuEngine,
                   g_host.engine_alive ? text.stop : text.start);
     ```
  2. 当 `!g_host.engine_alive` 时，`kMenuEngine` 显示“启动引擎”，但 `engine_flags` 恰恰被赋为 `MF_STRING | MF_GRAYED` 置灰不可点击；而 `handle_tray_command`（L432-438）明明已实现引擎未存活时走 `spawn_engine(...)` 启动分支。导致托盘用户一旦停止引擎就无法通过托盘重新启动。
- **修复方案**：直接保持 `engine_flags = MF_STRING;`（无论引擎启停，主动作项“停止引擎 / 启动引擎”本身始终可操作；仅在“重启动作 `kMenuRestart`”或引擎正处于过渡状态时按需置灰）。同步检查 `kMenuRestart` 的启用条件是否符合预期。
- **验收标准**：在窗口宿主界面停止引擎或手动结束子进程后弹出托盘菜单，确认“启动引擎”处于可点击状态，点击后能够拉起 `fgb-cli.exe` 并恢复连接。

---

### 1.6 [P0] `ReplaySource` 在 `--replay-speed 0` + `--replay-loop` 下无限死循环，且 `payload_` 长度传递有误

- **涉及位置**：[src/sources/replay_source.cpp](../src/sources/replay_source.cpp#L53)、[L72](../src/sources/replay_source.cpp#L72)、[L80-L86](../src/sources/replay_source.cpp#L80-L86)、[L98-L123](../src/sources/replay_source.cpp#L98-L123)
- **根因与影响**：
  1. `due_ns()` 在 `config_.speed <= 0.0f` 时返回 `0`。`poll()` 中 `while (have_next_)` 对无符号时间执行 `elapsed < due_ns()`（即 `< 0`，恒为 `false`），消费帧后调用 `load_next()`；当同时启用 `--replay-loop` 时，`load_next()` 到 EOF 会重新打开回放文件并返回 `true`，导致引擎在第一轮 `poll()` 中陷入无限 `while (have_next_)` 死循环，CPU 跑满且整个引擎完全卡死。
  2. `payload_` 初始化为固定 `capture::kPayloadSize` 字节，读取帧时仅在 `n > payload_.size()` 时扩容而不缩容也不传递实际帧长度 `n` 给 `decode_update`，导致短帧尾部携带旧缓冲区残留字节。
- **修复方案**：
  1. 对 `poll()` 的单次调用增加**按轮次退出保护**（如“speed <= 0 模式下每轮最多吐出 1 帧”或遇到文件回绕 EOF 时 `break` 交由下一帧 tick 再继续读取，同时在 `ReplaySource::start` / `config` 对 `speed < 0` 语义明确为单帧步进或合法倍速钳制）。
  2. 在 `ReplaySource` 中显式记录每帧有效字节数 `payload_len_`，传给 `decode_update` 时使用 `payload_len_` 而非 `payload_.size()`。
- **验收标准**：新增单测验证 `--replay-speed 0 --replay-loop` 组合连续调用 `poll()` 不会死循环且每次推进一帧，并在变长回放帧间验证无尾部脏数据残留。

---

### 1.7 [P1] `WsServer` HTTP 缓冲未消费、未校验 `close_after_send`、`FD_SETSIZE` 限制与 WebSocket 分片漏洞

- **涉及位置**：[src/net/ws_server.cpp](../src/net/ws_server.cpp#L272-L317)、[L355-L370](../src/net/ws_server.cpp#L355-L370)、[L403-L427](../src/net/ws_server.cpp#L403-L427)
- **根因与影响**：
  1. **HTTP 重复触发与缓冲未清理**：`WsServer::process` 处理 HTTP 请求设置 `close_after_send = true; send_raw(...)` 后，既没有在循环顶部检查 `if (client.close_after_send) return;`，也没有从 `client.in` 擦除 `head.head_bytes`。当返回大体积响应（例如 `head_v2.fgbface` 等静态资源）触发 `WSAEWOULDBLOCK` 保留连接继续写完时，后续可读或再次 `process()` 会对 `client.in` 中未删除的同一份 HTTP 请求重复解析、重复入队完整响应。
  2. **`FD_SETSIZE` 静默丢连接 / UB**：`WsServer::poll` 直接使用 `select()` + `FD_SET` 且未校验客户端数量与 `FD_SETSIZE`（Windows 上默认 64），超过 64 个并发连接后新增套接字被静默忽略（跨平台构建甚至存在缓冲区越界风险）。
  3. **WebSocket 分片状态判断不严**：仅依靠 `!client.fragments.empty()` 判断是否处于分片中，导致第一帧为空负载分片（`fin=false, payload=""`）后可再发普通帧，或未经起始帧直接发送 `kOpContinuation` 被错误放行。
- **修复方案**：
  1. 处理完 HTTP 请求后立即执行 `client.in.erase(0, head.head_bytes);`，并在 `process()` 循环顶部检查 `if (client.close_after_send) return;`。
  2. 为 `Client` 显式增加 `bool in_fragment = false;` 与起始操作码标记，严格校验 `kOpContinuation` 必须跟在 `in_fragment == true` 之后，且分片中不允许再出现新的非续传数据帧（控制帧除外）。
  3. Windows 侧将 `WsServer::poll` 从 `select()` 迁移至 `WSAPoll`（或先在 `accept()` 上限显式拦截并用动态数组管理 `pollfd`），消除 64 套接字上限问题。
- **验收标准**：新增 `WsServer` 单元测试覆盖：(a) 模拟分片写出/大响应延迟关闭时仅发送一次 HTTP 响应；(b) 空首片分片与孤立 `kOpContinuation` 返回协议错误码；(c) 超出 `FD_SETSIZE` 上限（或 `WSAPoll` 多连接）场景。

---

### 1.8 [P1] `JsonWriter::num` 未拦截 `NaN`/`Inf`、`base/json.cpp` 与 `json_value` / `oscquery` 解析边界错误

- **涉及位置**：
  - [src/base/json.cpp](../src/base/json.cpp#L12-L33)、[L148-L155](../src/base/json.cpp#L148-L155)、[L227-L231](../src/base/json.cpp#L227-L231)
  - [src/base/json_value.cpp](../src/base/json_value.cpp#L146-L154)
  - [src/params/oscquery.cpp](../src/params/oscquery.cpp#L196-L217)
- **根因与影响**：
  1. `JsonWriter::num` 直接使用 `std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value)`：若上游传感器/滤波器意外输出 `NaN` 或 `Inf`，会写出 `"nan"` / `"inf"` 非法 JSON 字面量，直接使前端 WebSocket `JSON.parse()` 报错断流；且大浮点数超过 63 字符会被静默截断。
  2. `find_value_after` 基于朴素字符串查找 `text.find("\"key\"")` + `find(':')`，在字符串字面量或深层嵌套对象包含同名键片段（如 `"message":"\"type\":\"quit\""`）时会产生误命中；`field_string_array` 未正确反转义 `\n`/`\r`/`\t`。
  3. `json_value.cpp` 对未配对 UTF-16 高代理项 `\uD800`..`\uDBFF` 直接落入 `append_utf8`，生成非法 UTF-8 字节序列（`0xED 0xA0..`）。
  4. `oscquery.cpp` 的 `Parser::parse_int` 会将孤立 `"+"` 或 `"-"` 解析为 `0`，且 `value = value * 10 + (c - '0')` 存在有符号整数溢出（UB）。
- **修复方案**：
  1. `JsonWriter::num` 首行增加 `if (!std::isfinite(value)) value = 0.0;`（或显式写 `null` 并按调用方协议统一，建议指标流场景统一写 `0` / 统计类可写 `null`，并在溢出 63 字节时使用自适应 `snprintf` 长度）。
  2. IPC/命令层与 `oscquery.cpp` 弃用子串查找与自写整数解析，统一迁移至 `base/json_value.hpp` 完整解析树（详见第 3.1 节）。
  3. `json_value.cpp` 对孤立高/低 UTF-16 代理项拒绝或替换为 `U+FFFD`，禁止输出非法代理码点 UTF-8；`parse_int` 检查至少存在一位数字并用 `int64_t` / 边界前判溢出。
- **验收标准**：新增 JSON/OSCQuery 单测覆盖 `NaN`/`Inf` 序列化、嵌套字符串含假键值对干扰、孤立 `\uD800` 转义与溢出整数输入。

---

### 1.9 [P1] 共享内存 `ShmSink` / `fgb-host-native` 写前缺少 Release 栅栏及 `SeqLock::read` 弱内存序对称性问题

- **涉及位置**：
  - [src/sinks/shm_sink.cpp](../src/sinks/shm_sink.cpp#L103)
  - [src/native_host/host_main.cpp](../src/native_host/host_main.cpp#L129)
  - [src/core/cont/seqlock.hpp](../src/core/cont/seqlock.hpp#L41-L42)
  - [src/openvr/gaze_shm.hpp](../src/openvr/gaze_shm.hpp#L92-L93)
- **根因与影响**：
  1. `ShmSink::submit` 与 `host_main.cpp` 在写共享内存载荷前执行 `sequence.fetch_add(1, std::memory_order_relaxed)`。按 C++ 内存模型，若无 `release` 语义或随后的写屏障，编译器/弱内存序架构可将有效负载写入重排到奇数序列号递增之前，造成读者拿到半截帧却未重试。
  2. `SeqLock::read` 与 `gaze_shm.hpp` 读取结尾为 `std::atomic_thread_fence(std::memory_order_acquire); s2 = seq_.load(std::memory_order_relaxed);`——acquire fence 只阻止 fence 之后的读/写重排到 fence 之前，**无法保证 fence 之前对非原子负载 `out = data_` 的读取不被重排到 `s2` 原子读之后**（x86-64 硬件强 load-load 序掩盖了硬件重排，但编译器优化及 ARM64 等弱内存序平台并不安全）。
- **修复方案**：
  1. 写端递增为奇数采用 `fetch_add(1, std::memory_order_acq_rel)`（或 `relaxed` 后紧跟 `std::atomic_thread_fence(std::memory_order_release)`），写完载荷后再 `fetch_add(1, std::memory_order_release)` 变为偶数。
  2. 读端在拷贝非原子载荷后使用 `std::atomic_thread_fence(std::memory_order_acq_rel)`（或针对非原子负载的跨平台安全写法：载荷内或校验前保证编译器与硬件 Load-Load 屏障，标准 C++11/20 无数据竞争惯用写法是在读取结束后使用 `atomic_thread_fence(memory_order_acquire)` 无效、应配合 `std::atomic_signal_fence` / `acq_rel` fence 或直接采用单字节/字段原子或对序列号使用 `seq_cst` 配合编译器屏障；注意在单写者共享内存进程间通信中，应明确对比 C++ 抽象机原子规则与 Windows MSVC `_ReadBarrier` / `seq_cst` 实现并保持 `seqlock.hpp` 与 `gaze_shm.hpp` 一致）。
- **验收标准**：`seqlock` 与共享内存高频并发读写压力测试通过（无撕裂帧），并审查汇编确保读写序在 MSVC 优化开启（Release `/O2`）下不被重排。

---

### 1.10 [P1] 中文/非 ASCII Windows 路径与系统错误码（ACP/GBK）混入 UTF-8 JSON/日志

- **涉及位置**：
  - [src/cli/main.cpp](../src/cli/main.cpp#L484)、[L661](../src/cli/main.cpp#L661)、[L676](../src/cli/main.cpp#L676)、[L678](../src/cli/main.cpp#L678)、[L687](../src/cli/main.cpp#L687)、[L692](../src/cli/main.cpp#L692)、[L729](../src/cli/main.cpp#L729)、[L1425](../src/cli/main.cpp#L1425)、[L1455](../src/cli/main.cpp#L1455)、[L1537](../src/cli/main.cpp#L1537)
  - [src/params/calibration.cpp](../src/params/calibration.cpp#L744)、[L875](../src/params/calibration.cpp#L875)、[L916](../src/params/calibration.cpp#L916)、[L981](../src/params/calibration.cpp#L981)
  - [src/sources/native_source.cpp](../src/sources/native_source.cpp#L418) & [src/sources/native_host_source.cpp](../src/sources/native_host_source.cpp#L170-L174)
  - [src/vrcft/module_registry.cpp](../src/vrcft/module_registry.cpp#L187)
  - [src/base/diagnostics.cpp](../src/base/diagnostics.cpp#L34-L40)、[L194](../src/base/diagnostics.cpp#L194)、[L257](../src/base/diagnostics.cpp#L257)
  - [src/net/update_manager.cpp](../src/net/update_manager.cpp#L238) & [src/base/crash.cpp](../src/base/crash.cpp#L72-L75)、[L140](../src/base/crash.cpp#L140)
  - [src/web/ipc.cpp](../src/web/ipc.cpp#L4186)（`serve_static` 使用 `root / relative`）
  - [src/config/ini.cpp](../src/config/ini.cpp#L37)（未剥离 UTF-8 BOM；`IniWriter` 未过滤键/段名中的 `\r`/`\n`）
- **根因与影响**：
  1. `cli/main.cpp` 在 `--outputs`、`--calibration`、`--record`、`--replay`、`--module-exe`、`--module-dll`、`--osc-map` 等多处将窄字符串直接构造为 `std::filesystem::path`（被 MSVC 视作本地代码页 ACP），而另一些位置又用 `fgb::paths::from_native` / `to_utf8`，在中文用户名或含汉字目录中路径定位或回显报错直接乱码甚至找不到文件。
  2. 多处直接将 `std::error_code::message()`（中文 Windows 下为 GBK）和 `path.string()`（ACP）拼接进发往 WebSocket 前端的 UTF-8 JSON 字符串，前端显示 `\uFFFD` 乱码或解析异常。
  3. `update_manager.cpp` / `crash.cpp` / `diagnostics.cpp` 使用 `std::getenv("LOCALAPPDATA")` 获取用户目录，当用户名含非 ASCII 字符时直接受损；`crash.cpp` 对 exe 路径做窄字符替换还会把中文路径变成 `'?'`。
  4. `ini_load` 未跳过 UTF-8 BOM `\xEF\xBB\xBF`（用记事本或部分 PowerShell 命令保存配置后首个 `[section]` 失效）；`IniWriter` 未对 `\r`/`\n` 做注入防护。
- **修复方案**：
  1. 强制约定全仓所有 `std::filesystem::path <-> std::string` 转换一律经过 `fgb::paths::from_utf8` / `fgb::paths::to_utf8` / `fgb::paths::from_native`（Windows 命令行 `wmain` / `GetCommandLineW` 直转 UTF-8 最稳妥），彻底清理裸 `.string()` 与裸 `path(str)`。
  2. 为 `std::error_code`（及 Win32 `GetLastError`）提供统一的 UTF-8 格式化辅助 `fgb::win::ec_to_utf8(ec)`，内部通过 ACP→UTF-16→UTF-8 或 `FormatMessageW` 统一产出合法 UTF-8。
  3. 将环境变量读取统一收敛为 `_wgetenv`（或 `SHGetKnownFolderPath`）转 UTF-8 / `path`。
  4. `ini_load` 入口剥离可选 UTF-8 BOM；`IniWriter` 过滤或转义键/段名中的 `\r`/`\n`。
- **验收标准**：在包含中文与空格的临时目录下执行配置读写、标定档案保存、模块图标解析、诊断打包及 CLI 参数测试全部通过，UI 报错消息无 `\uFFFD`。

---

### 1.11 [P1] 其他具体逻辑与边界缺陷汇总

| 编号 | 位置与符号 | 缺陷描述 | 修复建议 |
|---|---|---|---|
| **B11-1** | [src/openvr/driver/driver_fgb_eye.cpp](../src/openvr/driver/driver_fgb_eye.cpp#L386-L418) (`hook_hmd_deactivate`) | `Deactivate` 重置了 `g_hmd_container`、`g_fgb_handle`、`g_native_handle`，但**未将 `g_hmd` 置 `nullptr`**；若 SteamVR 重连并创建新的 `ITrackedDeviceServerDriver*` 实例，`hook_tracked_device_added` 因 `g_hmd != nullptr` 会跳过重新挂载。 | 在 `hook_hmd_deactivate` 中确认失活对象匹配当前 `g_hmd` 时同步将 `g_hmd = nullptr`（同时按生命周期复核原钩子与状态重置逻辑）。 |
| **B11-2** | [src/osc/decoder.cpp](../src/osc/decoder.cpp#L98-L99)、[L154-L155](../src/osc/decoder.cpp#L154-L155) | 读取大端 `uint32_t len` 后执行 `pos += 4 + pad4(len)`；虽 64 位下 `pad4(size_t)` 不会 32 位回绕，但若未来有 32 位构建则 `pad4(0xFFFFFFFD)` 回绕为 `0` 造成越界读/死循环。 | 先校验 `len <= remaining` 再调 `pad4(len)`，从根源消除长度与对齐计算溢出。 |
| **B11-3** | [ui/app.js](../ui/app.js#L4730) | `values.reduce(...) / values.length || fallback` 使用逻辑或 `||` 兜底：当有效均值恰好为 `0`（例如边界 `hi = 0`）时误落入 `fallback`（`1`）。 | 改用显式长度判断或 `Number.isFinite(avg) ? avg : fallback`。 |
| **B11-4** | [ui/face.js](../ui/face.js#L217) | 顶点着色器直接索引 `u_mat_spec[int(a_mat)]` 且未钳制边界，若资产中出现异常 `a_mat >= 16` 会触发 GLSL 数组越界未定义行为。 | 使用 `clamp(int(a_mat), 0, 15)`（与 `MAX_MATERIALS - 1` 对齐）保护数组索引。 |
| **B11-5** | [src/ui/main.cpp](../src/ui/main.cpp#L659) | `settings->put_AreDevToolsEnabled(TRUE);` 无条件开启（包括 Release 分发包）。 | 仅在 Debug 构建或显式启用 `--devtools`/环境变量诊断开关时设为 `TRUE`，Release 默认关闭。 |
| **B11-6** | [packaging/release.ps1](../packaging/release.ps1#L129) | 使用 `-SkipRuntime` 参数跳过下载/复制 VRCFT 运行时时，后续 `Compress-Archive -Path (Join-Path $runtimeDest "*")` 因目录为空/不存在直接抛错终止。 | 打压缩包前判断 `Test-Path $runtimeDest` 且非空，再执行归档，或随 `-SkipRuntime` 跳过运行时打包分支。 |

---

## 2. 性能优化方案（P2）

### 2.1 热路径消除堆分配与 `noexcept` 安全隐患

- **现状与定位**：
  1. [src/engine/source_merger.cpp](../src/engine/source_merger.cpp#L16)、[L118-L121](../src/engine/source_merger.cpp#L118-L121)、[L153-L223](../src/engine/source_merger.cpp#L153-L223)：在 120 Hz 主循环 `poll()` 中，`lower()` 每次字符串比较都新分配 `std::string`；且标为 `noexcept` 的 `pick_attribute(...)` 内部调用 `attribute_candidates()` 返回 `std::vector<int>`，一旦在低内存下分配异常会直接触发 `std::terminate()`。
  2. [src/sources/osc_source.cpp](../src/sources/osc_source.cpp#L111)：每条 OSC 地址路由通过 `index_.find(std::string{message.address()})` 构造临时 `std::string`。
  3. [src/sinks/ws_json_sink.cpp](../src/sinks/ws_json_sink.cpp#L169) 与 [src/web/ipc.cpp](../src/web/ipc.cpp) 的高频遥测构造器：每帧/每广播重新分配约 4 KB+ JSON 字符串缓冲。
- **优化方案**：
  1. 在 `SourceMerger::set_policy()` 预计算并缓存各通道候选源下标列表及小写名称，热路径 `poll()` / `pick_attribute()` 使用定长栈数组（例如 `std::array<int, kMaxSources>` + 计数 `size_t`），实现 **100% 零堆分配**，真正满足 ADR/工程规范中的 `noexcept` 热路径要求。
  2. `OscSource::index_` 改用 C++20 透明哈希比较器（自定义 `StringHash` 配合 `std::equal_to<>`），使 `index_.find(message.address())` 直接使用 `std::string_view` 查表零分配。
  3. 为 `WsJsonSink` 与 `IpcServer` 广播器增加成员变量级别的可复用 `scratch_` 缓冲（保留容量 `clear()` 后写入）。

### 2.2 `OpenVrGazeSink` 空转开销消除与跨模块 `vrserver.exe` 进程枚举合并

- **现状与定位**：
  1. [src/sinks/openvr_gaze_sink.cpp](../src/sinks/openvr_gaze_sink.cpp#L475-L494)：默认 `!cfg.enabled` 时，120 Hz `submit()` 仍每帧加锁 `mutex_` 两次、调 `qpc_now()` 并向共享内存执行 `write_disabled_shm()` 写入。
  2. **三处独立重复进程快照**：`IpcServer::pump`（每 200 ms）、`OpenVrGazeSink::monitor_loop`（每 250 ms）、`vrss::Workflow::refresh`（每 2 s）分别独立调用 `CreateToolhelp32Snapshot` 遍历全系统进程判断 `vrserver.exe` 是否运行。
- **优化方案**：
  1. 在 `OpenVrGazeSink` 增加 `std::atomic<bool> enabled_fast_` 快照：未启用时 `submit()` 仅检查原子变量并仅在**状态首次切为禁用时**写一次 disabled SHM，之后直接零锁返回；当未启用 OpenVR 输出且无需退出联动时同步休眠/停用 `monitor_loop`。
  2. 在 `base/` 抽取轻量的共享进程存活探测缓存（或进程状态观察者，TTL 如 200 ms），让 `IpcServer`、`OpenVrGazeSink` 与 `vrss::Workflow` 共用同一份 `vrserver.exe` 快照结果，减少约 2/3 的系统句柄快照开销。

### 2.3 引擎 120 Hz 主循环与 Win32 UI 线程去阻塞化

- **现状与定位**：
  1. `IpcServer::pump()` 与 `Engine::tick_once()` 串行跑在同一主线程（[src/cli/main.cpp](../src/cli/main.cpp#L1699-L1706)）：
     - `delete_module`（[src/web/ipc.cpp](../src/web/ipc.cpp#L3296-L3299)）同步阻塞 `9 * 80 ms = 720 ms`（直接丢失数十帧跟踪）。
     - `scan_modules`、`import_module`、`import_all`、`save_profile_atomic`、`list_calibration_archives`（每次档案变动/查询遍历并反序列化目录内全部 `.ini`）、以及 `gaze_calib_start` / `gaze_probe_start`（同步拉起 `fgb-export-geometry.exe`）全部同步阻塞主线程。
  2. `vrss::Workflow::apply_area` / `clear_identity` / `stop`（[src/vrss/workflow.cpp](../src/vrss/workflow.cpp#L184)、[L207](../src/vrss/workflow.cpp#L207)、[L231](../src/vrss/workflow.cpp#L231)）在 IPC 调用路径上同步 `join()` 旧工作线程。
  3. [src/ui/main.cpp](../src/ui/main.cpp#L816-L901)（`engine_present`、`http_control`）：在 Win32 UI 主线程中通过定时器（如 250 ms 重试定时器与托盘命令）执行同步 `connect`/`recv`（200–300 ms 超时），当引擎卡顿或未就绪时窗口出现间歇微卡顿。
- **优化方案**：
  1. 在 `IpcServer` 中引入有界单工作者队列（或状态机任务协程/异步线程池），将文件 I/O（全量档案列表、模块扫描导入、删除重试等待）与外部子进程探测（`fgb-export-geometry.exe`）剥离出 120 Hz 引擎线程，完成后通过无锁/安全队列回传结果并在 `pump()` 中轻量派发回复。
  2. `vrss::Workflow` 采用状态令牌 + 异步线程收割（或在析构期统一收尾），不在引擎线程同步 `join()`；同时校验同一时刻只允许一个在途任务。
  3. `src/ui/main.cpp` 将对本地引擎 HTTP 控制面的探测与停止命令移入轻量后台线程，结果通过 `PostMessageW` 投递回 UI 线程刷新托盘和菜单状态，保证界面消息泵零阻塞。

---

## 3. 工程质量与可维护性优化（P2）

### 3.1 收敛重复 JSON 解析器与 Windows 编码/时间辅助库

- **现状**：
  - 全仓并存 **5 套** 独立 JSON 读取实现：`base/json.cpp`（子串查找）、`base/json_value.cpp`（完整 AST）、`params/oscquery.cpp`（自写 `Parser`）、`vrcft/module_library.cpp`（自写 `Reader`）、`openvr/steamvr.cpp`（`parse_json_string`）。
  - 至少 **10+ 处** 各自实现 `widen` / `narrow` / `wide_to_utf8` / `path_to_utf8` / `quote` / `timestamp_compact`（分散在 `base/paths.cpp`、`web/ipc.cpp`、`params/calibration.cpp`、`openvr/steamvr.cpp`、`net/update_manager.cpp`、`net/http_client.cpp`、`net/proxy_config.cpp`、`vrcft/module_registry.cpp`、`vrcft/native_library.cpp`、`vrcft/module_library.cpp`、`sources/native_host_source.cpp`、`native_host/host_main.cpp`、`base/crash.cpp`、`base/diagnostics.cpp`），直接诱发第 1.10 节的混用 bug。
- **方案**：
  1. 除 120 Hz 热路径极简 `JsonWriter` 保持零 AST 构造外，其余所有解析场景（`IpcServer::handle_text`、`params/oscquery.cpp`、`vrcft/module_library.cpp`、`openvr/steamvr.cpp`）统一切换到 `base/json_value.hpp`。
  2. 在 `base/paths.hpp` 与新建 `base/win_util.hpp`（或 `base/text.hpp`）中集中导出 UTF-8/UTF-16 转换、进程命令行引用、`ec_to_utf8` 及时间格式化工具，逐文件删除局部重复静态函数。

### 3.2 模块拆分超大型文件（保持零构建步骤前端约束）

- **现状**：
  - [src/web/ipc.cpp](../src/web/ipc.cpp) 已膨胀至 **5014 行**，集成了 HTTP 静态路由、WebSocket 广播、标定读写、模块仓库、Gaze 标定探针和 VRSS 桥接。
  - [ui/app.js](../ui/app.js) 已达 **6228 行**。
- **方案**：
  1. **后端拆文件（不改类对外接口）**：将 `IpcServer` 方法按领域拆分至 `src/web/ipc_http.cpp`、`ipc_calibration.cpp`、`ipc_modules.cpp`、`ipc_gaze.cpp`、`ipc_vrss.cpp`、`ipc_telemetry.cpp`，编译单元职责清晰。
  2. **前端拆模块（严守项目零构建规则）**：在 `ui/` 下按页面或子域拆分为独立脚本文件（利用原生 ES Module `<script type="module">` 或 `window.Fgb.*` 命名空间顺序加载），无需引入 npm/打包器即可降低单文件修改冲突率。

### 3.3 跨进程宿主日志滚动与诊断打包补全

- **现状**：
  - [src/native_host/host_main.cpp](../src/native_host/host_main.cpp#L201-L203) 通过 `_wfreopen_s` 将同一 `log_path` 同时打开两次分别重定向 `stderr` 和 `stdout`，且 `fgb-host-*.log` 缺少 `engine.log` 那样的容量轮转机制；[src/base/diagnostics.cpp](../src/base/diagnostics.cpp) 生成诊断包时也未收集 `fgb-host-*.log`。
- **方案**：
  1. 在 `host_main.cpp` 统一打开句柄并使用 `_dup2` 将 `stdout` / `stderr` 指向同一写端，同时在启动时按 `fgb-host-*.log` 尺寸做定量轮转或复用 `base/log_rotate.hpp`。
  2. 在 `diagnostics::build_bundle` 中纳入最近 N 个 `fgb-host-*.log`，方便排查独立宿主加载原生模块异常。

### 3.4 补齐测试覆盖与 CI 静态门槛

- **现状**：`.github/workflows/ci.yml` 仅覆盖基础编译与 `fgb-tests`，缺少前端 JS 语法自检、格式检查与上述多线程/边界网络/非 ASCII 路径用例。
- **方案**：
  1. 针对第 1 节的全部 P0/P1 缺陷在 `tests/` 中新增对应单元与并发测试。
  2. 在 `ci.yml` 增加轻量无依赖检查：利用 Edge/WebView2 或 Node（若运行环境可用）/ Python 正则或最小脚本检查静态资源完整性，运行 `clang-format --dry-run --Werror`（若纳入团队基线），并增加含非 ASCII 路径的自动化单测。

---

## 4. 分阶段实施路线与验证清单

| 阶段 | 包含条目 | 重点注意事项 | 验证方式与门禁 |
|---|---|---|---|
| **Phase 1 · P0 止血** | 1.1（源与宿主有效位）、1.2（滤波 `gazeDirLocal`）、1.3（`GazeCalibrator` 换档复位）、1.4（`VrcftSource` 锁保护）、1.5（托盘菜单置灰）、1.6（`ReplaySource` 死循环与长度） | 修改 `sdk/fgb_native_host_shm.h` 必须按 ADR-0048 审校版本号（`FGB_HOST_SHM_VERSION` 与 `sdk/fgb_sdk_version.h`）；保持所有既有测试兼容 | **已完成**：Debug/Release 零告警编译，全部 P0 回归测试（含并发状态读取、回放循环、有效位透传、滤波同步、标定复位）通过 |
| **Phase 2 · P1 加固** | 1.7（`WsServer` HTTP 缓冲与分片/连接上限）、1.8（`JsonWriter` `NaN`/`Inf` 与代理项校验）、1.9（SHM/SeqLock 内存序对称性）、1.10（全仓 UTF-8 路径/错误码与 INI BOM）、1.11（HMD 重连/OSC 解码/前端与打包小缺陷） | Windows 路径改造注意不得将 `GetACP()` 字节流直接喂给 `from_utf8`；验证 `packaging/release.ps1 -SkipRuntime` | **已完成**：修复 `gaze_profile.cpp` 重复定义与 `capture_file.cpp`/环境变量中文路径支持；新增 `WsServer`、JSON/UTF-16 代理项、OSCQuery 整型溢出、OSC blob 溢出、中文目录与 INI BOM 单测全部绿灯 |
| **Phase 3 · P2 性能与重构** | 2.1（热路径零分配）、2.2（`OpenVrGazeSink` 快照与进程枚举合并）、2.3（引擎与 UI 主循环异步化）、3.1–3.4（解析器与工具收敛、模块拆分、宿主日志与 CI） | `SourceMerger` / `OscSource` 严禁引入新堆分配与锁；拆分 `ipc.cpp` 与 `ui/app.js` 保持零外部前端构建依赖 | **已完成**：`SourceMerger` 预计算定长索引、`OscSource` 透明哈希、`WsJsonSink`/`IpcServer` 缓冲复用、`OpenVrGazeSink` 零锁快返与 `probe_process` 180 ms 共享缓存、`vrss::Workflow`/`delete_module`/Win32 UI 异步化、`oscquery`/`module_library` 收敛至 `json_value`、`host_main` 单句柄轮转与诊断包收集、`ipc.cpp` 拆为 5 个单元、`ui/app.js` 拆为 5 个零构建脚本、CI 增加 `node --check ui/*.js` |
