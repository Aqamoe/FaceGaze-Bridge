# 03 · 路线图与里程碑

> 估算单位为**人日**（1 人日 ≈ 6 小时有效工作），按"有 C++ 经验、不熟 VR 生态"的开发者估算。
> 单人全职完成 v1.0 约 **130–150 人日**，加 25% 缓冲约 **8 个月**；业余时间（每周 15 小时）约 **18–20 个月**。

---

## 0. 总体节奏

```
M0 验证     ██░░░░░░░░░░░░░░░░░░  10-14 人日   ← 只验证，不写产品代码
M1 骨架     ░░███░░░░░░░░░░░░░░░  22-26 人日   ← 端到端点亮（最关键）
M2 兼容层   ░░░░░███░░░░░░░░░░░░  18-22 人日   ← 吃下 VRCFT 生态
M3 参数完整 ░░░░░░░░███░░░░░░░░░  24-28 人日   ← 从"能用"到"好用"
M4 多输出   ░░░░░░░░░░░██░░░░░░░  14-18 人日
M5 注视点   ░░░░░░░░░░░░░███░░░░░  20-26 人日
M6 硬化     ░░░░░░░░░░░░░░░░███░  16-20 人日   ← 发布质量
────────────────────────────────────────────
合计                              124-158 人日

M7 增强（可选，v1.0 之后）          22-39 人日   ← 托盘 + 校准工作台 + SteamVR
```

> M7 是 v1.0 之后的增强项，不计入上面的 124–158 人日，也不在 v1.0 的关键路径上。

**核心原则 · 垂直切片优先**：M1 结束时就要求"戴着头显、打开 VRChat、眼睛会动"。绝不允许出现"框架搭了三个月，什么都跑不起来"。

---

## M0 · 技术预研（10–14 人日）

**唯一目标：验证 5 个架构假设。任一证伪，回炉改架构。**

这一段写的代码全部是可丢弃的 spike，不进产品分支。

### 假设 1：能在不安装 VRCFT 的机器上驱动 `ModuleProcess.exe`

| 项 | 内容 |
|---|---|
| 验证方法 | 拷贝 `ModuleProcess.exe` + `VRCFaceTracking.Core.dll` + `VRCFaceTracking.SDK.dll` 到干净目录，用 `CreateProcess` 带 `--port/--module` 启动，尝试握手 |
| 关键未知 | 启动参数的确切形式与顺序；是否检查安装路径；是否有额外的运行时依赖（VC++ 运行库、WebView2） |
| 通过标准 | 收到 `HandshakePacket`，完成 init，收到 5 秒连续 `ReplyUpdatePacket` |
| 失败兜底 | 改为"要求用户安装 VRCFT 并复用其目录"，功能不减，但分发体验变差 |

### 假设 2：能正确解码 `ReplyUpdatePacket`（含分片重组）

| 项 | 内容 |
|---|---|
| 验证方法 | Wireshark 抓回环 UDP + 对照 VRCFT 源码结构推断字段布局；构造 3 种不同模块（眼追 only / 表情 only / 双支持）对比 |
| 关键未知 | 字段序、浮点精度（float/double）、形状数组长度是否随版本变化、分片头格式 |
| 通过标准 | 解码出的 `JawOpen` / `EyeLidLeft` 数值与 VRCFT 官方 UI 显示一致（误差 < 1e-4） |
| 失败兜底 | 改用"自带一个改造版 ModuleProcess"（Apache-2.0 允许 fork），协议自定义，但兼容性靠 fork 维护 |

> ⚠️ 这是整个项目**最大的技术风险点**。M0 花一半时间在它上面是值得的。

### 假设 3：VRChat 原生眼追通道可用且优于 avatar 参数

| 项 | 内容 |
|---|---|
| 验证方法 | 写 200 行 Python 脚本，向 `:9000` 发 `/tracking/eye/LeftRightPitchYaw` 与 `EyesClosedAmount`，观察 VRChat 内头像反应 |
| 关键未知 | 是否需要 avatar 侧开启什么；与 VRCFT 参数是否冲突；实际延迟差异 |
| 通过标准 | 眼睛跟随、眨眼正常；与参数驱动相比延迟不劣化 |
| 失败兜底 | 回退到纯 avatar 参数路径（功能不减，参数占用变多） |

### 假设 4：OSCQuery 参数裁剪能显著降低开销

| 项 | 内容 |
|---|---|
| 验证方法 | 对比"全量发 130 参数 @ 90 Hz" vs "只发 avatar 实际存在的 40 个" 的 VRChat 帧时间与网络包量 |
| 通过标准 | 裁剪后 VRChat 帧时间改善 > 3%，或包量下降 > 60% |
| 失败兜底 | 仍做裁剪（无害），但降低优先级 |

### 假设 5：WebView2 + C++ 后端方案可用

| 项 | 内容 |
|---|---|
| 验证方法 | 最小 demo：C++ 起 HTTP+WS 服务，WebView2 加载本地页面，实时画 120 个参数条 |
| 关键未知 | 200% DPI 下的清晰度；无网络环境的运行时可用性；启动耗时 |
| 通过标准 | 冷启动 < 1.5 s，内存 < 90 MB，DPI 无模糊 |
| 失败兜底 | 换 Dear ImGui（丑但快）或 Qt（重但稳） |

### M0 产出物

- `spike/` 目录下 5 个可丢弃程序
- 一份 `docs/adr/0001-protocol-findings.md`：协议字段表（这是后续所有工作的地基）
- 结论：**继续 / 调整架构 / 放弃**

---

## M1 · 核心骨架 + 端到端点亮（22–26 人日）

**目标：一条最短路径跑通 —— 硬件 → FGB → VRChat 眼睛会动。**

不追求功能完整，追求"管道打通"。

### 任务分解

| # | 任务 | 人日 | 产出 |
|---|---|---|---|
| 1.1 | 仓库骨架、CMake 预设、vcpkg manifest、CI（Win x64 Debug/Release） | 2 | 能 clone 就能编 |
| 1.2 | 基础库：日志（spdlog 封装）、时钟、配置（TOML）、断言/错误码 | 2 | `fgb-base` |
| 1.3 | `SpscRing` + `SnapshotStore`（seqlock）+ 单元测试（含 TSAN 跑通） | 2 | `fgb-core/cont` |
| 1.4 | 数据模型：`Shape` 枚举（代码生成）、`FaceFrame`、序列化 | 2 | `fgb-core/model` |
| 1.5 | OSC 编解码：消息、bundle、类型标签、零分配写入器 + 基准测试 | 3 | `fgb-osc` |
| 1.6 | UDP 收发封装（Winsock，非阻塞，批量收） | 1 | `fgb-net` |
| 1.7 | VMC 输入源（解析 `/VMC/Ext/Blend/*`） | 2 | 第一个真实数据源 |
| 1.8 | 映射层：VMC 名称 → `Shape`（表驱动） | 1 | |
| 1.9 | VRChat OSC Sink（avatar 参数，全量发送，无裁剪） | 2 | |
| 1.10 | `MergeThread` 固定 tick 调度 + 高精度定时器 | 2 | |
| 1.11 | `fgb-cli`：`run --source vmc --sink vrchat` | 1 | |
| 1.12 | 端到端联调（VSeeFace → FGB → VRChat） | 3 | **里程碑演示** |
| 1.13 | 延迟埋点与 `diag latency` 命令 | 1 | |
| | **合计** | **24** | |

### 验收标准

- [ ] VSeeFace 输出 VMC → FGB → VRChat 头像表情跟随
- [ ] `fgb-cli diag latency` 显示软件侧 P99 < 3 ms
- [ ] 连续运行 1 小时无崩溃、无内存增长
- [ ] OSC 编码吞吐 > 500k msg/s（单核）
- [ ] CI 绿灯（含单测 + 静态分析）

### 为什么先做 VMC 而不是 VRCFT 兼容

VMC 协议简单、可控、无需逆向，能在 2 天内拿到真实数据跑通全链路。**先用简单源验证管道，再接复杂源**——顺序反了会在调试时无法区分"是管道错还是协议解析错"。

---

## M2 · VRCFT 兼容层（18–22 人日）

**目标：VRCFT 注册表前 10 的模块，FGB 全部能加载。**

### 任务分解

| # | 任务 | 人日 | 说明 |
|---|---|---|---|
| 2.1 | 协议层：`IpcPacket` 基类、各包类型编解码 | 4 | 按 M0 的字段表实现 |
| 2.2 | 分片重组（`PartialPacket` 处理、乱序、超时丢弃） | 2 | |
| 2.3 | 握手状态机（含超时、重试、PID 校验） | 2 | |
| 2.4 | 进程宿主：`CreateProcess`、Job Object（父死子亡）、stdout 捕获 | 2 | |
| 2.5 | 模块发现：扫目录、读 `metadata.json`、去重 | 1 | |
| 2.6 | 版本探测与多版本解码器 | 2 | |
| 2.7 | `SourceMgr`：健康度、心跳、重启退避、故障隔离 | 3 | |
| 2.8 | 模块日志回传与 UI 展示 | 1 | |
| 2.9 | 内置 pinned 运行时（打包、许可证文件） | 1 | |
| 2.10 | 10 个真实模块逐个验证 + 兼容性矩阵 | 4 | 需要真实硬件，**最大不确定性** |
| | **合计** | **22** | |

### 验收标准

- [ ] 官方注册表前 10 模块中，能拿到的硬件全部通过
- [ ] 模块崩溃时主进程存活，UI 显示故障原因，30 s 内自动重试
- [ ] 主进程被强杀时，`ModuleProcess` 在 10 s 内退出（无僵尸进程）
- [ ] 单模块 CPU 占用 < 1.5%（不含模块自身）

### 风险

**硬件依赖是这一阶段最硬的墙。** 没有 Quest Pro / PICO 4 Pro / Vive Pro Eye 就无法验证对应模块。建议：

- 优先级：VD（Quest Pro）> PICO > LiveLink（iPhone，可借）> MediaPipe（无需硬件）> 其他
- 至少保证 2 个真实硬件 + 2 个纯软件模块（MediaPipe、LiveLink 模拟）通过

---

## M3 · 参数完整 + 校准 + UI（24–28 人日）

**目标：从"能用"到"别人愿意用"。**

### 任务分解

| # | 任务 | 人日 |
|---|---|---|
| 3.1 | v2 全量参数表（代码生成自 JSON 规范） | 3 |
| 3.2 | v1 legacy 派生规则（逐条对齐 + 回归测试） | 3 |
| 3.3 | 简化参数（Simplified） | 1 |
| 3.4 | binary 编码（bool 位分解） | 1 |
| 3.5 | 参数相关性裁剪（OSCQuery + avatar 配置 JSON 解析） | 3 |
| 3.6 | VRChat 配置读写（备份/还原/容错） | 1 |
| 3.7 | 眼追输出模式（默认参数 / `native` / `both` 切换） | 2 |
| 3.8 | 滤波链（One Euro、限速、死区）+ 参数热调 | 2 |
| 3.9 | 校准：中立位 + 5 点拟合 + 残差验证 + 漂移补偿 | 5 |
| 3.10 | UI：状态页 + 参数热力图 + 模块页 | 4 |
| 3.11 | UI：输出页 + 设置页 + 日志页 | 3 |
| 3.12 | UI ↔ 后端 IPC（WebSocket 协议设计） | 2 |
| 3.13 | 本地化框架（简中/英/日） | 1 |
| | **合计** | **31**（含 buffer，估 26–31） |

> **进度（2026-10-30 更新）**：**M4 部分完成**——
> ① 多输入源合并层：按表情 / 眼追 / 注视 / 头姿四通道选提供者（注视通道 2026-10-30
> 由 [ADR-0030](adr/0030-native-module-v2-composition.md) v1.1 补齐），可重复 `--source`
> （[ADR-0013](adr/0013-source-merging.md)）；
> ② VMC 第二路输出：`--vmc-out`，与 VRChat 并行且共享同一份 blendshape 名字表
> （[ADR-0014](adr/0014-vmc-output-sink.md)）；
> ③ 模块页按实例显示运行态，多实例（两个模块）不再是黑盒（[ADR-0015](adr/0015-multi-instance-modules.md)）；
> ④ 发版形态收敛为单入口 `FaceGaze Bridge.exe`：窗口拉起隐藏引擎、关窗即停，去掉 `.cmd`
> （[ADR-0016](adr/0016-single-entry-desktop-app.md)；关窗语义后来由
> [ADR-0022](adr/0022-tray-shell-and-close-semantics.md) 改成"收进托盘"）；
> ⑤ 模块改为独立模块仓（导入/zip 安装/启停/删除）+ 模块库一键安装 + 内置精简 VRCFT 运行时
> （[ADR-0017](adr/0017-module-store-library-runtime.md)）；
> ⑥ B 层原生 C ABI v1 落地（进程内加载 + 示例模块 + 单测/端到端验证，
> 见 [ADR-0018](adr/0018-native-c-abi-v1.md)）；
> ⑦ 共享内存输出（双缓冲 + seqlock，`--shm <name>`，见 [ADR-0019](adr/0019-shared-memory-output.md)）；
> ⑧ 参数裁剪/头像发现：OSCQuery（mDNS 动态 HTTP 端口 + `/avatar/change` 轮询，
> 换头像约 2 s 内热重绑）+ 本地 JSON 回退，状态页显示参数来源
> （[ADR-0023](adr/0023-oscquery-avatar-discovery.md)），3.5 完成。
> 3.10 / 3.11 / 3.12 已完成——`fgb-ui`（WebView2 外壳）+
> 本机 WebSocket IPC，六个页面（状态 / 模块 / 参数热力图 / 输出 / 日志 / 设置）已接真实数据，
> 见 [ADR-0010](adr/0010-webview2-ui-and-websocket-ipc.md)；模块页含扫描、选择与故障原因，
> 见 [ADR-0011](adr/0011-module-management.md)；**3.13 已完成**（简中/英/日三语文案表 + 界面内切换，
> 见 [ADR-0012](adr/0012-ui-localization.md)）。3.10 里"多模块并发"当时只到 CLI；
> 2026-10-30 由 [ADR-0030](adr/0030-native-module-v2-composition.md) v1.1 补齐
> 实例列表 + 四角色来源选择（整通道组合；属性级组合仍是 v2）。
>
> **输入协议补齐（2026-10-30）**：VMC 之外新增 **ARKit LiveLink**（UDP 11111，61 曲线二进制，
> 52 blendshape + 头姿 + 眼姿）与 **通用 OSC**（`osc_map.ini` 地址→形状/眼睛映射，
> scale/offset/invert）。两路都有单测与 `tools/probe_inputs.py` 端到端探针；
> LiveLink **未在 iPhone 真机验收**，OSC 的界面表格编辑器尚未做。见
> [ADR-0029](adr/0029-arkit-livelink-and-osc-input.md)。
>
> **模块卡片详情（2026-10-31）**：模块库与模块页的卡片可点击展开，显示完整描述、
> 使用说明（`UsageInstructions`）与模块页；链接经 `open_module_page` 校验后交给系统
> 默认浏览器。已安装模块重新扫描时读取 `module.json` 的同名字段；原生清单
> `fgb-native.json` 同步支持（sdk/docs/native-module-guide.md）。卡片标题旁显示 `ModuleIcon`（或 `icon.*`），
> 由 `/module-icon/<id>` 提供；没有图片文件时先取 DLL 的 Win32 图标资源（ICO），
> 再找 .NET 资源里 16–512 见方的内嵌 PNG，仍没有才用首字母头像兜底，
> VRCFT 兼容模块因此也能显示图标。

### 验收标准

- [ ] 官方 VRCFT 测试头像（v1 与 v2 各一）表情与 VRCFT 对比无明显差异
- [ ] 5 点校准后，注视角误差 < 2°（P95）
- [ ] UI 冷启动 < 2 s，参数热力图 120 格刷新不掉帧
- [ ] 只发送 avatar 实际存在的参数（用 OSC 抓包验证）

### 关键交付 · 对比验收

这一阶段必须做一次**盲测对比**：让 3 个用户在同一硬件上分别用 VRCFT 和 FGB，回答"哪个更跟手/更自然"。如果 FGB 输了，说明滤波或时间对齐有问题，必须查。

---

## M4 · 多输出 + 录制回放（14–18 人日）

| # | 任务 | 人日 |
|---|---|---|
| 4.1 | `ISink` 抽象重构 + per-sink 节流配置 | 2 |
| 4.2 | 共享内存输出 + 双缓冲协议 | 2 |
| 4.3 | Unity C# 示例包（可运行） | 2 |
| 4.4 | VMC 输出 | 1 |
| 4.5 | WebSocket JSON 输出 | 1 |
| 4.6 | UDP 二进制输出 | 1 |
| 4.7 | `.fgbcap` 录制 / 回放 + 注入模式 | 4 |
| 4.8 | 配置预设（Profile）+ 切换 | 1 |
| 4.9 | 多 Sink 并发压力测试（5 sink @ 90 Hz） | 2 |
| | **合计** | **16** |

> **进度（2026-10-30）**：**M4 全部完成**。4.1 节流（统一的 `SinkThrottle`）、
> 4.2 共享内存、4.4 VMC、4.5 WebSocket JSON、4.6 UDP 二进制、4.7 录制回放；
> 4.8 输出设置持久化 + 输出页编辑 + 命名预设/快速切换
> （[ADR-0025](adr/0025-output-settings-persistence.md)、[ADR-0027](adr/0027-named-output-profiles.md)）；
> 4.9 五 Sink 并发压测（单测 5 路 @ 90 Hz 扇出 Debug ~30 µs/帧；
> `tools/probe_sinks_stress.py` 实测各帧率达标、late_ticks=0，五路相对基线的
> **引擎 tick P95 增量约 +115 µs**（< 500 µs；UDP 端到端只作参考，受 Python 调度抖动影响））；
> 4.3 Unity 示例包 `sdk/samples/unity-face-gaze/`（UPM + 共享内存驱动，C# 已用 Roslyn 桩编译，
> 并用 .NET 读取端对真实引擎验证过 88 形状与延迟；**未在 Unity 编辑器内实机验收**）。
> 流式输出格式与取舍见 [ADR-0024](adr/0024-streaming-outputs.md) 和
> [流式输出](../sdk/docs/streaming-outputs.md)。

> **v1.1 已实施（2026-10-30）**：原生模块的独立注视通道、多模块角色组合见
> [ADR-0030](adr/0030-native-module-v2-composition.md)，覆盖“面捕 A + 整眼 B”
> “完整 A + 注视 B”“面捕 A + 整眼 B + 注视 C”三类组合。
>
> **V2 阶段 A 已实施（2026-10-30）**：属性级眼睛合成见
> [ADR-0031](adr/0031-native-module-v2-attribute-fusion.md)——左右眼/左右注视可分源，
> 头像眼睛可保留 A 的 openness/pupil、改用 B 的 gaze 方向；默认仍是 v1.1 行为。
> **V2 阶段 B 已实施（2026-10-30）**：`FgbFrameSlot` 属性掩码与
> `fgb_module_query_v2` 落地，支持只给 openness/pupil 或单眼属性的模块。
>
> **V2 阶段 C MVP 已实施（2026-10-30）**：`fgb-host-native.exe` 一模块一进程，
> 共享内存 seqlock 传帧；CLI `--native-host` 与模块页实例级「独立进程」开关
> （`modules.ini [instance_host]`）均可开启，崩溃隔离已验证。
>
> **V2 阶段 C.2 已实施（2026-10-30）**：宿主日志 ring 回传、崩溃自动重启
> （默认 3 次退避、后台线程，不阻塞引擎）、模块页「停止/启动/重启实例」热替换；
> 逐属性有序源列表与置信度融合（B.2 `--attr-source` / `--attr-fuse`）也已落地。
> V2 计划内条目已完成。见
> [ADR-0031](adr/0031-native-module-v2-attribute-fusion.md)、
> [ADR-0032](adr/0032-native-host-process.md)。
>
> **ABI v1 已移除（2026-10-31）**：v2 成为唯一 ABI（`fgb_module_query_v2` +
> 属性帧 + 能力位门控），旧的整眼原子接口、`FgbGazeV1`、`FGB_GAZE_*` 全部删除；
> v1 装机量为 0，示例/测试/文档随之迁移，见
> [ADR-0034](adr/0034-native-module-v2-only.md)。
>
> **原生模块在线库已实施（2026-10-31）**：接入 `Aqamoe/fgb-registry`
> （`registry.json`，registry schema v2），界面「模块库 → 原生模块」从"只有已安装列表"
> 变成在线列表：搜索、测试版开关、能力/审核/归档徽标、版本下拉回滚、更新说明与模块主页。
> 安装链路是"下载 → 校验 `size` 与 `sha256` → 解压 → 核对包内 `fgb-native.json`
> 的 `ModuleId`/`AbiVersion`/DLL → 装入模块仓"，不兼容条目（ABI/宿主版本/系统/架构）
> 仍然列出但禁止安装。IPC 在 `library` 消息里加 `native` 段，新增
> `refresh_native_library` / `install_native_library` 命令；单测
> `tests/test_native_library.cpp`、`tools/probe_ipc.py` 与 `tools/probe_ui.py` 覆盖，
> 见 [ADR-0035](adr/0035-native-module-registry.md)。
>
> **模块操作反馈与自动停实例已实施（2026-10-31）**：删除 / 安装 / 更新正在运行的模块时，
> 服务端在用户确认后自己停掉目标实例（`Engine::stop_source`），删文件或换 DLL 之后再自动
> 拉起；装不上时实例恢复运行。以前"请先在模块页停止该实例"的手工步骤彻底去掉。
> 异步安装的结果（模块库下载落盘、手动 .zip 安装）统一用新 IPC 消息 `notice` 广播，
> 界面弹成功/失败 toast 并写日志，不再只落在 `engine.log`。删除成功后还会把该模块的
> 实例与输入源从引擎里摘掉（`Engine::remove_source`），「运行中的实例 / 输入源 / 输入帧率」
> 立刻不再显示它，不需要重启引擎。相关：
> `ModuleRegistry::peek_package_id`（安装前探测目标模块）、
> `tests/test_modules.cpp` 与 `tools/probe_module_actions.py`（真停实例的端到端探针）。
>
> **模块日志折叠与日志滚动已实施（2026-11-05）**：一份用户诊断包里的 `engine.log`
> 是 494,262 行 / 71 MB，95% 是模块每帧重报的同一句话（未识别 OSC 地址 + 一个算错
> 时钟的"没有数据"看门狗）。模块是第三方代码，但"它报什么就原样写多少"是宿主的选择：
> 现在模块日志与状态错误都过 `log::RepetitionGate`（数字抹平后 10 s 一处 + 结算计数），
> 外壳每次拉起引擎前把超过 16 MB 的 `engine.log` 滚成 `engine.log.1`。单测
> `tests/test_log_gate.cpp` + 夹具模块 `tests/fixtures/log_spam_module.cpp`；
> 真机 25 秒复现从 21,600 行降到 12 行。见
> [ADR-0046](adr/0046-module-log-fold-and-rotate.md)。

**验收**：5 个 Sink 同时输出时，主链路延迟不增加 > 0.5 ms；录制 10 分钟文件 < 20 MB。

---

## M5 · 注视点服务（20–26 人日）

| # | 任务 | 人日 | 优先级 |
|---|---|---|---|
| 5.1 | `GazeEstimator`：聚散度、扫视检测、注视点稳定化 | 5 | 高 |
| 5.2 | `GET /api/gaze` + WebSocket 推送 | 2 | 高 |
| 5.3 | 头部位姿接入（OpenXR / VMC / SteamVR） | 3 | 高 |
| 5.4 | 注视点预测（速度外推，补偿 20–50 ms 管线延迟） | 3 | 高 |
| 5.5 | OpenXR API Layer 骨架（manifest、链路注入、`xrEndFrame` 直通） | 3 | 中 |
| 5.6 | 眼追注入（`XR_EXT_eye_gaze_interaction` 伪装） | 3 | 中 |
| 5.7 | 委托式 ETFR（`XR_VARJO_foveated_rendering` 声明） | 3 | 低 |
| 5.8 | 与 1 个串流方案对接验证（ALVR 优先，开源可改） | 4 | 中 |
| 5.9 | NVIDIA VRSS2（可变速率超采样/注视点抗锯齿）：独立页面、六步流程、驱动探测与 provider | 8 | 高 |
| 5.10 | 统一注视管线（规范化 / 标定 / 稳定化）+ VR 圆盘标定 + `GazeProfile` | 8 | 高 |
| | **合计** | **42** | |

> **进度（2026-10-30）**：5.1 基础 `GazeEstimator`（角速度扫视 / 80 ms 注视迟滞）与
> 5.2 `/api/gaze` + 30 Hz WebSocket `gaze` 推送已完成，状态页有注视卡片；
> 5.3 的头姿已在 `FaceFrame` 里（VMC/模块来源），OpenXR 头姿接入未做；
> 5.4 预测、5.5–5.8 OpenXR Layer / ETFR / ALVR 未做。
> 2026-10-31 补：状态页注视卡片改为左右眼分行显示（逐眼方向/角度/来源 + 双点），
> `/api/gaze` 增 `left/right_pitch_deg`、`left/right_yaw_deg`——5.4 的外推作用在合并方向上，
> 逐眼可见后才能验证它是否破坏聚散一致性。
> 同日真机（PICO + 一个只给逐眼 2D 点的原生模块）：`left_valid/right_valid` 均为真、
> 逐眼点差异稳定 3–9% 屏宽，但该模块没有方向模型，方向恒 `-Z` → 状态页改为**有点显示点**。
> 2026-11-01：5.9 实施中。VRSS 输出走新的独立页面（不是输出页）；驱动白名单外自动只读探测，
> 通过后生成实验合同；流程停在需要用户操作的步骤（MSAA 一键确认、UAC、启动 VRChat）。
> 同日完成「方向有效」与「2D 点有效」解耦（`sources/native_gaze_parse.hpp`）：
> 只置点位属性的帧不再被丢，`valid` 在有方向时才为真、
> `fixation` 对 2D-only 源不再恒「注视中」；`/api/gaze` 增 `left/right_point_valid`。
> 示例模块加了 `FGB_SAMPLE_GAZE_POINTS_ONLY=1` 覆盖这条 ABI 路径。
> 同日收口 ADR-0030 的「2D 点坐标约定」开放问题 → [ADR-0033](adr/0033-gaze-point-2d-space.md)：
> 该眼显示视口归一化 `[0,1]`／左上原点／畸变前／逐眼独立／越界保留／NaN 逐眼否掉，
> 映射责任在模块，宿主只做合法性校验与越界告警（连续 30 帧）。
> 2026-11-02：5.9 落地并提交（`c39557e`）。真机暴露的问题促成 5.10：注视有两条输入分支
> （模块 2D 点 / 面捕角度+方向）、三套表示（合并方向 / 逐眼方向 / 逐眼点）、两处校准
> （`calibration.ini [eye]` 按度数、`outputs.ini [vrss]` 按 NDC），且 `CalibrationApplier`
> 只缩放了角度、没重算方向 → 面捕 look 已校准而 VRSS 方向路径未校准。
> → [ADR-0042](adr/0042-unified-gaze-pipeline.md) 定下三段式管线与唯一校准档案，
> 实施分解见 [13 · 注视管线](13-gaze-pipeline-plan.md)（P0 止血 → P1 规范层 → P2 圆盘标定 → P3 契约）。
> 见 [ADR-0026](adr/0026-gaze-estimator-and-api.md)、[注视服务](../sdk/docs/gaze-service.md)。

> **补充（2026-12-10）**：新增默认关闭的 **OpenVR / SteamVR 注视点输出**（`OpenVrGazeSink` +
> SteamVR 眼追驱动 `driver_fgb_eye.dll`，见 [ADR-0056](adr/0056-openvr-gaze-output.md)）：
> 仅在 SteamVR 运行且当前无原生注视点数据时注入，检测到原生眼追（驱动侧 `UpdateEyeTrackingComponent`
> 或客户端 `GetEyeTrackedFoveationCenter`）自动退让避让，输出页可开关与管理驱动注册。

**验收**：在 1 个原本不支持眼追的 Unity OpenXR 游戏里，`XR_EXT_eye_gaze_interaction` 能返回 FGB 的注视数据且延迟 < 30 ms。

**砍功能建议**：若进度紧张，5.7 直接砍到 v1.x；5.8 若 ALVR 侧不配合，改为"提供 UDP 输出 + 文档，等社区接入"。

---

## M6 · 硬化与发布（16–20 人日）

| # | 任务 | 人日 |
|---|---|---|
| 6.1 | 性能剖析与优化（火焰图、分配热点） | 4 |
| 6.2 | 稳定性：8 小时长跑、休眠唤醒、设备热插拔、断网重连 | 4 |
| 6.3 | 崩溃捕获（Crashpad）+ 本地转储 + 诊断包导出 | 2 |
| 6.4 | 安装包（Inno Setup / WiX）+ 静默安装 + 卸载清理 | 2 |
| 6.5 | 自动更新（**已完成**：启动自检 + 静默下载 + 用户确认安装；不做差分） | 2 |
| 6.6 | 文档：用户手册、模块兼容表、FAQ、故障排查 | 3 |
| 6.7 | 发布前安全审查（无隐私泄漏、无越权写配置） | 1 |
| 6.8 | v1.0 候选版回归 | 2 |
| | **合计** | **20** |

> **进度（2026-10-30）**：6.1 性能指标、6.2 休眠恢复与长跑脚本、6.3 崩溃转储与诊断包、
> 6.6 用户手册/兼容表/FAQ、6.7 安全审查已完成。
> 6.1：状态页/`/api/status` 有 tick 耗时（avg/p50/p95/max）、CPU/工作集/句柄；Release
> 回放实测 avg 57 µs / p95 103 µs / late 0。6.2：`TickStats` 与 `GazeEstimator` 在
> ≥1 s 停顿后自动复位；`tools/soak.py`（默认 10 分钟，可 `--duration 28800` 跑 8 小时）
> 本机 60 s 实测内存 +1.4 MB、句柄 0 增长、late 0；**8 小时长跑仍需真机/过夜执行**。
> 6.3：Windows 原生 MiniDump（无第三方）+ `fgb-cli diag bundle` + 设置页一键导出
> （[ADR-0028](adr/0028-crash-dumps-and-diagnostics.md)）。
> 6.6：[09-user-guide.md](09-user-guide.md)；模块兼容表目前只有 PICO 真机，
> Quest/iPhone 等仍待硬件（2.10 的 ≥5 模块目标未达）。
> 6.7：[10-security-review.md](10-security-review.md)（修复静态文件前缀比较、UDP 输入默认
> 绑回环）。
> 6.4：Inno Setup 用户级安装包（`packaging/facegazebridge.iss` +
> `packaging/build_installer.ps1`），支持静默安装/卸载、SteamVR 注册清理；
> 本机已用临时 dist 编译出 Setup.exe，**安装/卸载未在真实用户数据上执行**。
> 6.5：自动更新按 [ADR-0036](adr/0036-auto-update.md) 实施（2026-10-31）：启动 10 秒后
> 自检（24h 节流 + 6h 失败退避）、只对安装版静默下载 Setup 并校验 sha256
> （`digest` → `SHA256SUMS.txt`，无哈希不下载）、顶部提示条「立即安装/稍后/忽略此版本」，
> 安装器以 `CREATE_BREAKAWAY_FROM_JOB` 启动、装完自动重启。
> 探针 `tools/probe_update.py`（含 `--ui` 走 CDP）覆盖检查→下载→校验→忽略→安装失败路径。
> 2026-11-27 补：1.2.1→1.3.0 真实自动更新暴露出安装器在旧外壳退出前被 Restart Manager
> 判成"无法关闭"而回滚（宿主进程还多活 1–2 秒）。安装器改为先等外壳窗口消失并结束后台
> 助手进程，1.2.1→1.3.1 实机验证成功（[ADR-0036](adr/0036-auto-update.md) §8）。
> **不做差分**（见 ADR-0036 备选表）；真实"装 1.0.x → 升到新版本"的人工验收仍未做。
> 6.8：本机回归见 [11-regression-2026-10-30.md](11-regression-2026-10-30.md)（Debug/Release/`/WX`
> 构建、159 单测、全部探针通过）；**仍未通过**：8 小时长跑、真实安装/卸载、≥5 模块硬件矩阵、
> 3 用户盲测、SteamVR 真机注册。

**发布门禁**：
- [ ] 8 小时长跑零中断
- [ ] 休眠唤醒后自动恢复输出
- [ ] 卸载后无残留（注册表 / `%AppData%` / 服务）
- [ ] 全量单测 + 集成测试通过，覆盖率 > 60%（core 层 > 75%）
- [ ] 无 P0/P1 缺陷

---

## M7 · 校准工作台与桌面集成（P2，22–39 人日，v1.0 之后）

**目标：把"校准"从命令行档案变成看得见的操作；补上托盘常驻；让 FGB 能跟随 SteamVR 启动。**
三项都不阻塞 v1.0，按用户反馈决定先后。已确认的顺序是：**先做托盘（M7.0），
再做 SteamVR 自启动（M7.2）**；校准工作台可并行或先做数据链路。

评估与取舍见 [ADR-0020](adr/0020-steamvr-autostart.md)、
[ADR-0021](adr/0021-calibration-workbench-3d-preview.md)。

### M7.0 · 托盘常驻壳（2–4 人日，SteamVR 自启动的前置）**✅ 已完成（2026-10-29）**

| # | 任务 | 人日 |
|---|---|---|
| 7.0.1 | 托盘图标 + 菜单（显示窗口 / 启动·停止引擎 / 重启引擎 / 退出） | 1–2 |
| 7.0.2 | `--tray` 启动：不弹窗口、不预建 WebView2；单实例恢复现有窗口 | 0.5–1 |
| 7.0.3 | 关闭窗口的语义：收进托盘；补 [ADR-0022](adr/0022-tray-shell-and-close-semantics.md) 并修订 ADR-0016 | 0.5–1 |

**验收（实测通过，Windows 10 22H2）**：

- [x] `FaceGaze Bridge.exe --tray` 启动后无窗口、托盘有图标、引擎在跑
      （额外验证：`msedgewebview2` 进程数为 0，窗口第一次打开才创建）
- [x] 托盘菜单能恢复窗口、停止引擎、重启引擎、退出；退出后无残留进程
- [x] 已有实例时再次启动只恢复现有窗口，不产生第二个托盘图标
- [x] 关闭窗口的行为有明确文档（收进托盘；托盘「退出」才停引擎）
- [x] 资源管理器重启（`TaskbarCreated`）后图标会重新加回

**实现要点**：外壳用 `POST /api/quit` / `POST /api/restart` 控制引擎（不实现 WebSocket
客户端）；`--debug-port` / `--url` 实例不参与单实例检查，保证探针能单独起测试实例。
细节与代价见 [ADR-0022](adr/0022-tray-shell-and-close-semantics.md)。

> **补充（2026-12-04）**：关窗之后 WebView2 不再空转——收进托盘时整套释放浏览器/渲染/GPU
> 进程（用户实测原先是关窗后仍占 45 MB / 1.9% GPU），再次显示重新冷启动；最小化只停合成、
> 保留页面状态（[ADR-0052](adr/0052-release-webview-when-hidden.md)，
> 探针 `tools/probe_shell_idle.py`）。

### M7.1 · 校准工作台（18–31 人日）

> **进度（2026-10-29）**：P1/P2/P3（7.1.1–7.1.6）**已完成**；7.1.8 的单测/探针也补上了。
> 校准页现在有实时 3D 预览、旋转、区域高亮、2D 降级与「仅数值」标记。
> 7.1.7 的模型资产已从程序化占位头换成 **Google GNM Head（Apache-2.0）烘焙的扫描级
> 中性头**（13k 顶点 / 32 morph / 1.37 MiB，`tools/bake_gnm_head.py`）；换资产保持
> `.fgbface` v2 与 morph/区域名即可。落地细节见
> [ADR-0021](adr/0021-calibration-workbench-3d-preview.md) 的 P3/P4 实施记录。
> 按原计划的 Go/No-Go 仍然有效：正式美术投入前先看真实用户是否用它调映射。
>
> **补充（2026-11-27）**：7.1.9 命名校准存档完成，多套校准可另存/切换
> （[ADR-0049](adr/0049-named-calibration-archives.md)）。
>
> **补充（2026-12-04）**：7.1.10 校准档案导入/导出完成：工具条两个按钮走系统文件对话框，
> 与存档同一种 ini 格式，可直接备份或发给别人（[ADR-0050](adr/0050-calibration-file-import-export.md)）。
>
> **补充（2026-12-05）**：修复"新建/切换存档会抹掉默认存档、且新建后下拉不选中新存档"
> （用户实测反馈）。「默认存档」改由自己的 `calibration-default.ini` 承载，`calibration.ini`
> 降级为启动镜像；页面在 ack→清单广播的空窗里不再把新建项退回默认存档。
> 同日第二段：删掉正在编辑的存档后，下拉写着「默认存档」而参数还是已删存档那套——
> 删除现在等价于一次切回默认存档（[ADR-0054](adr/0054-default-calibration-archive-slot.md) §6）。
>
> **补充（2026-12-05）**：校准改为"编辑结束点自动保存"：离开校准页 / 切换存档 / 关窗 /
> 退出软件时写回当前选中的存档，引擎退出前再去一次兜底；「未保存」红点与三处
> "改动会丢弃"的确认一起删掉，`.bak` 只由手动「保存」轮转
> （[ADR-0055](adr/0055-calibration-autosave.md)）。

| # | 任务 | 人日 | 依赖 | 状态 |
|---|---|---|---|---|
| 7.1.1 | `PreviewTap`（校准前原始值快照）+ 30 Hz `preview` IPC，仅页面打开时推 | 2–3 | 现有 engine/IPC | ✅ |
| 7.1.2 | `CalibrationApplier` profile 热更新（seqlock）+ 默认档案自动加载 | 2–3 | 7.1.1 | ✅ |
| 7.1.3 | IPC：`set/save/reload/reset/capture` 校准命令 + 持久化（原子写、`.bak`） | 2–3 | 7.1.2 | ✅ |
| 7.1.4 | 校准页（无 3D）：形状列表、原始/输出、lo/hi 滑杆、取当前、三语 | 3–5 | 7.1.3 | ✅ |
| 7.1.5 | `.fgbface` 模型格式 + 导出脚本 + `face_map.json`（形状→morph/区域） | 2–4 | 资产 | ✅ |
| 7.1.6 | WebGL2 渲染器：轨道相机、光照、morph、区域高亮、2D 降级 | 5–8 | 7.1.5 | ✅ |
| 7.1.7 | 模型资产：中性人头 + ~24 morph + 区域标注 | 4–8 | 美术/外包 | ✅ GNM 扫描头（32 morph/32 区域/逐顶点基色）；皮肤贴图未做 |
| 7.1.8 | 单测（映射完整性、INI 往返、热更新并发）、探针、性能验收 | 2–4 | 全部 | ✅（新增 `check_face_model.py` 与 3D 探针） |
| 7.1.9 | 命名校准存档：多套档案另存/切换（存档目录 + IPC + 校准页工具条下拉 + 探针） | 1–2 | 7.1.2/7.1.3 | ✅（[ADR-0049](adr/0049-named-calibration-archives.md)） |
| 7.1.10 | 校准档案导入/导出：工具条按钮 + 系统文件对话框（异步）+ ini 往返 + 探针 | 0.5–1 | 7.1.9 | ✅（[ADR-0050](adr/0050-calibration-file-import-export.md)） |

**验收**（P1–P3 已实测；7.1.7 为占位资产）：

- [x] 校准页能实时显示面部；拖动可旋转看侧面；双击复位（P3，占位头模）
- [x] 选中 `JawOpen` 时下颌/下唇/口腔高亮；调 lo/hi 模型随 30 Hz 预览更新（P3）
- [x] 原始/输出值与 `/api/preview` 的 raw/out 一致（探针断言）；
      `/api/params` 是校准后的派生参数，不作为对照口径
- [x] 保存后重启仍生效；`--calibration` 显式档案优先
- [x] 无模型映射的形状显示"仅数值"（17 个），不允许"调了没反应"（P3）
- [x] WebGL2 不可用时有 2D 降级，校准功能仍可用（P3，SVG 高亮同源）
- [x] 页面关闭后不再推 preview；引擎 tick 抖动无变化

**Go/No-Go**：7.1.4 做完后先给 3 个用户试用。如果没人真的用它调映射，
7.1.5–7.1.7 的 3D 投入就暂停，只保留数据链路与列表。

### M7.2 · SteamVR 启动项（2–4 人日，前置 M7.0）

> **进度（2026-10-29）**：代码与设置页已完成；本机 SteamVR 已安装但未运行，
> 实测了 `not_running` 状态、开关禁用与原因文案。真实注册/读回/移除仍待在
> SteamVR 运行环境手动验收（见 ADR-0020 的"未完成/待验收"）。

| # | 任务 | 人日 | 状态 |
|---|---|---|---|
| 7.2.1 | 运行库定位（`openvrpaths.vrpath` / Steam 路径）+ `openvr_api.dll` 动态加载 | 0.5–1 | ✅ |
| 7.2.2 | OpenVR 小封装：`VR_Init(Background)`、manifest 注册/移除、自启动读写 | 0.5–1 | ✅ |
| 7.2.3 | `app.vrmanifest` 随包 + 外壳 `--tray`（依赖 M7.0）+ 单实例守卫 | 0.5–1 | ✅ |
| 7.2.4 | 设置页「SteamVR」卡片：四态、读回校验、失败原因、三语 | 0.5–1 | ✅ |
| 7.2.5 | 手动验收（装/未装、运行/未运行、开关、卸载残留）+ 文档 | 0.5–1 | ◐ 未运行分支已实测；真实注册待 SteamVR 运行环境 |

**验收**：

- [x] SteamVR 未运行时开关禁用并说明原因，不崩溃、不自动注册（实测 `not_running`）
- [ ] SteamVR 未安装时开关禁用（逻辑覆盖，缺无 SteamVR 的实机）
- [ ] 打开开关后读回 true；SteamVR 重启后 FGB 进入托盘、不弹窗口（待实机）
- [ ] 关闭开关后不再自启动；「移除注册」后启动项消失（待实机）
- [x] 已有 FGB 实例时不会出现第二个窗口/托盘图标（M7.0 实测）
- [x] 托盘（M7.0）已完成，设置页开放此功能
- [x] CI 不依赖 SteamVR，只有纯逻辑单测（`tests/test_steamvr.cpp`）

**风险**：真实注册只能在装 SteamVR 的机器上验收；托盘是硬前置，且会改变
ADR-0016 的关窗语义（见 ADR-0020）。

### M7.3 · VRChat 原生面捕输出（1–2 人日）**✅ 已完成（2026-11-02）**

> VRChat 在 Avatars SDK 3.10.6 / 客户端 2026.4.1 把面捕做进了 Avatar Descriptor，
> 数据入口变成 `/tracking/face/v1` 的 102 字节 blob。老模型继续走 avatar 参数。
> 取舍见 [ADR-0043](adr/0043-vrchat-native-face-tracking.md)。

| # | 任务 | 人日 | 状态 |
|---|---|---|---|
| 7.3.1 | OSC 编码器补 blob 写入/读取（`add_blob` / `get_blob`） | 0.2 | ✅ |
| 7.3.2 | 102 字节负载构造（14 眼 + 88 形状，与形状枚举同序，编译期断言） | 0.3 | ✅ |
| 7.3.3 | `VrchatSink` 第三条通道 + `auto/native/parameters` 互斥切换 | 0.3 | ✅ |
| 7.3.4 | OSCQuery 读 `/avatar/avatarfullfacetracking`，区分"没开/不知道" | 0.2 | ✅ |
| 7.3.5 | CLI `--vrchat-face`、`outputs.ini`、IPC 状态、输出页三语 | 0.3 | ✅ |
| 7.3.6 | 单测：负载布局、模式解析、OSCQuery 标记、回环端到端 | 0.2 | ✅ |

**验收**：

- [x] 中性帧整包为 0；眼字节 0–13 与形状偏移 14–101 有逐项断言
- [x] `auto` 在拿不到原生面捕标记时走 avatar 参数（端到端收包验证）
- [x] 显式 `native` 时发送 `/tracking/face/v1`（blob 长度 102、JawOpen 字节 255）
- [ ] 真机 + 原生面捕头像的整链路口径（眼字节符号、Eye Gaze Mode 各模式）

---

## 团队配置建议

| 配置 | 周期 | 说明 |
|---|---|---|
| **1 人全职** | 8 个月 | 可行，但 M2 的硬件验证会很慢；必须砍掉 P3 功能 |
| **2 人**（1 C++ + 1 全栈/TS） | 5 个月 | 推荐。TS 独立负责 UI，C++ 专注引擎 |
| **3 人**（+1 硬件/逆向） | 3.5 个月 | M2/M5 的逆向与硬件适配会快很多 |

**不建议**：一开始就 4 人以上。架构未定时的并行开发会产生大量返工。

---

## 关键路径

```
M0.假设1(协议) ──▶ M2.2.1(协议实现) ──▶ M2.2.10(硬件验证) ──▶ v1.0
       │                                                        ▲
       └──▶ M1(管道) ──▶ M3(参数/校准) ──▶ M4(多输出) ──────────┘
```

**M0 假设 1/2 是全项目最长的一根钉子。** 它们失败，M2 要重做，总工期 +30%。所以 M0 不允许压缩。

---

## 里程碑检查点（Go / No-Go）

| 检查点 | 问题 | 不通过怎么办 |
|---|---|---|
| M0 末 | 5 个假设全部或大部分成立？ | 改架构，或降级为"必须装 VRCFT" |
| M1 末 | 端到端能点亮？ | 找最短板（通常是定时器/线程），专项攻关 |
| M2 末 | ≥ 5 个真实模块通过？ | 收缩支持范围，先发"仅 VD + LiveLink"版本 |
| M3 末 | 盲测不输 VRCFT？ | 停功能开发，专项调滤波与时间对齐 |
| M5 末 | 至少 1 个注视点场景可用？ | 砍到纯数据服务，渲染部分推迟 |

---

## 建议的第一个动作

不要从 M0 开始写代码。先做这两件事（各半天）：

1. **装 VRCFT，用一个真实模块，把 VRChat 跑起来**——建立"正确是什么样"的基准感知
2. **用 Wireshark 抓 30 秒 VRCFT 与 ModuleProcess 的 UDP 流量**——看一眼真实协议长什么样

有了这两个直觉，M0 的验证效率会高一倍。

---

## 附：如果只有 2 周做原型

优先级排序（砍掉一切其余）：

| 天 | 做什么 |
|---|---|
| 1–2 | 环境、CMake、OSC 库最小实现 |
| 3–4 | VMC 输入 → Shape 映射 → VRChat 输出，跑通 |
| 5–7 | VRCFT 协议握手 spike（不追求完整解码） |
| 8–10 | 接入 1 个真实 VRCFT 模块，驱动眼睛 |
| 11–12 | 最小 UI（一个页面，显示参数条） |
| 13–14 | 打包、录 demo 视频 |

这个原型足以判断"值不值得继续投入"，也能作为融资/招募材料。
