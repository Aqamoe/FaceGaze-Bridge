# AGENT.md · 项目规则与作业须知

面向"接手这个仓库的人或 AI"。目标只有一个：**改动不能把已经跑通的东西弄坏**，
而且每次交付都要能被用户双击运行、亲手验证。

先读这三份，别从代码开始猜：

| 文档 | 作用 |
|---|---|
| `docs/01-architecture.md` | 分层、线程模型、数据流 |
| `docs/03-roadmap.md` | 计划与验收标准（"按计划进行"指的是这个） |
| `docs/adr/` | 所有"为什么这么选"的决定。新决定要补 ADR，别只写在提交信息里 |

---

## 1. 铁律

1. **不提交 `.workbuddy/`**。那里是本项目的内部工作数据（记忆、临时抓包、截图、探针脚本草稿），
   `.gitignore` 已排除；不要在仓库其它位置散落临时文件。
2. **每次代码改完必须构建出"用户能直接跑测试"的程序**：用 VS2022 preset 出 Debug 产物
   （`build/windows-vs2022/bin/Debug/fgb-tests.exe`），自己先跑一遍全部用例（当前 218 个），
   并在答复里给出可执行文件路径。不要求用户自己先编译，也不要用"CI 会验证"顶替本地跑过。
3. **提交前三件套**：本地构建成功 → 单测全绿 → 改动涉及 IPC/UI 时探针通过（见 §3.4）。
   **不要**"先推上去让 CI 告诉我哪错"。
4. **每次推送后必须盯 CI 到绿**：`gh run watch <id> --exit-status`。CI 带 `/WX`（警告即错误），
   本机 preset 也开了 werror，两边必须一致，否则漏错。
5. **每完成一个计划点，出一份可双击运行的发布包**（§3.3）。用户要实测，不要只给源码。
6. **打 tag 就等于"本地也必须有 dist"**：建 tag 之后必须本地 Release 构建 +
   `cmake --install … --prefix dist` + 补 runtime，并真的启动一次 `dist/FaceGaze Bridge.exe`；
   tag 指向的提交与 dist 里的版本号必须一致。等 CI 出包或者只推 tag 不建 dist 都不算完成。
   SDK 包版本另算：`dist/fgb-cli.exe version` 等于 tag，SDK 压缩包用 `sdk/fgb_sdk_version.h` 的版本。
7. **一个计划点一次提交**，提交信息说清"为什么"，不要堆一大坨混合改动。
8. **不做没要求的重构**。大文件不要整份重写，用精确替换。
9. **注释只写"为什么"**，中文；不写"这行在干什么"。
10. **不引第三方库**（JSON、WS、测试框架、格式化都自己写了几十行）。真要引，先写 ADR 并说明体积/许可证代价。

## 2. 代码规矩

- C++20，MSVC `/W4 /permissive- /utf-8`；**热路径零分配、零异常**（见 `docs/04-engineering.md` §4）。
- 跨线程共享要么 `std::atomic`，要么有明确的所有权注释；无锁容器在 `core/cont/`。
- 公开头文件不 `#include <windows.h>`（宏污染），需要时 PIMPL / 前置声明。
- 坐标系转换只允许出现在 `core/coord.hpp`。
- 结构化数据一律**数据驱动**（参数目录、模块元数据都是查表，不硬编码分支）。
- UI 是原生 JS，无构建步骤；**不要**为了一个功能引入 npm 工具链。
- 界面文案一律走 `ui/i18n.js` 的 `t()`：新增文案**三语齐全**（zh/en/ja），
  静态文案用 `data-i18n` 属性。引擎日志保持中文，不要翻译。
- **原生模块必须带 `fgb-native.json`**（字段同 module.json），模块仓不加载 DLL 就列出元数据；
  运行态统一走 `ISource::module_status()`，不要按具体 Source 类型分支。
- **模块图标**走清单 `ModuleIcon`（或模块根目录 `icon.*`），只允许模块目录内的图片、
  ≤1 MB；没有图标文件时从 DLL 提取：先 `RT_GROUP_ICON` 资源，再找 .NET 资源里
  16–512 见方的内嵌 PNG（`LOAD_LIBRARY_AS_DATAFILE`，不执行 DllMain）。界面统一用
  `/module-icon/<id>` 取图，再没有才用首字母头像。
- **原生模块只有一套 ABI**（`sdk/fgb_module_api.h`，导出 `fgb_module_query_v2`，属性帧）。
  v1 已于 2026-10-31 移除（[ADR-0034](docs/adr/0034-native-module-v2-only.md)）：
  不要再加"第二套并行 ABI/兼容分支"，扩展只能在结构末尾追加字段并升 `abi_version`。
- **SDK 包版本独立于软件版本**（`sdk/fgb_sdk_version.h`，[ADR-0048](docs/adr/0048-sdk-independent-version.md)）：
  改了 `sdk/` 下的 ABI 头、文档或示例就 bump 它（CI 会拦"改了却没 bump"），只改软件代码不要动它。
  `FaceGazeBridge-SDK-<SDK 版本>.zip` 与 tag `v<软件版本>` 是两套版本号，不要互换；
  模块清单的 `MinHostVersion` 比较的是宿主版本，不是 SDK 版本。
- **两个在线库不许合并**：VRCFT 老注册表（`vrcft/module_library.*`，扁平数组 + MD5）与
  原生库（`vrcft/native_library.*`，registry schema v2 + sha256）各有一份解析器与缓存。
  原生库安装必须走"size/sha256 → 解压 → 包内 `fgb-native.json` 的 ModuleId/AbiVersion/DLL
  → 装入仓"这条链路，`schemaVersion != 2` 整体拒绝
  （[ADR-0035](docs/adr/0035-native-module-registry.md)）。
- **模块只从 `%LOCALAPPDATA%\FaceGazeBridge\modules` 加载**；VRCFT 的 `CustomLibs` 只是导入候选，
  任何"直接扫别人的目录然后 LoadLibrary"的写法都不要加（[ADR-0017](docs/adr/0017-module-store-library-runtime.md)）。
- **新增输入源必须声明 `frame.channels`**（`channel::kExpression / kEyes / kGaze / kHead`）。
  合并层只认声明，不猜值——`FaceFrame::neutral()` 里眼睛是 valid 的，靠值猜会让源被误判成眼追来源。
- **VMC 的 blendshape 名字表只有一份**（`src/vmc/vmc_map`）。输入和输出都 include 它，
  不要各写一份——漂移的症状是"能收不能发"，且看起来像对端的问题。

### 2.1 界面规则（每一条都是踩过坑后加的）

| 规则 | 具体要求 |
|---|---|
| 技术栈 | 原生 JS/HTML/CSS，无构建步骤，不引前端框架/图标库；图标用内联 SVG，颜色用 `:root` 变量 |
| 文案 | 所有可见文字走 `ui/i18n.js`：静态用 `data-i18n`，动态用 `t()`；**新增文案必须 zh/en/ja 三语齐全**，缺键会回落中文 |
| 确认框 | **禁止 `window.confirm/alert/prompt`**。用应用内 `ask_confirm({title,message,danger})`，支持 Esc/遮罩取消、Enter 确认 |
| 操作反馈 | 任何会失败或耗时的操作都必须有反馈：进行中状态 + 成功 toast + 失败 toast（`show_toast(text,"error")`）。**不允许点完没反应** |
| 长任务 | 下载/安装显示进度条与百分比；刷新期间列表仍可浏览和安装缓存里的模块，不因刷新禁用整个页面 |
| 隐藏元素 | 全局 `[hidden]{display:none!important}` 必须保留——组件自己的 `display:flex/grid` 会压过 UA 的 `[hidden]`，曾导致空弹窗盖住页面 |
| 滚动 | 滚动容器（`.main`/`.content`）必须显式 `min-height:0`，否则 flex/grid 子项撑破视口、底部内容看不到 |
| 页面结构 | 模块管理（已安装/导入）与在线模块库是两个独立页面；模块库有侧栏入口，模块页有快捷按钮 |
| 失败文案 | 显示可操作的具体原因（端口占用、缺 DLL、校验失败），不要只给红点或"失败" |
| 状态一致性 | 服务端消息是唯一事实来源；UI 只做展示与命令发送，不在页面里猜状态。库/模块同步后必须重算"已安装/可更新" |
| 源名显示 | 引擎里的源名是 `native:xxx` / `vrcft:xxx`（`--eye-source`、`start_instance` 按它匹配，不能改）。界面一律用 `display_source()` 显示成 `FGB:xxx` / `VRCFT:xxx`，tooltip 里留引擎真名 |
| 参数说明 | 参数卡片除了协议名还要有一句人话说明，**三种语言（zh/en/ja）齐全**：基础 88 个形状在 `ui/shapes.json`（校准页共用，含 `tip`/`tip_ja`），其余在 `ui/param_desc.json`（由 `tools/gen_param_desc.py` 生成，别手改）；缺说明或缺某种语言时 `fgb-tests` 会红 |
| 版本比较 | 已安装/有新版本用**语义版本比较**，不要字符串相等；包内版本可能比库条目新 |
| 边界 | 最小窗口 1100×700 DIP 下布局可用；窄窗口侧栏只留图标；窗口尺寸按 DIP 缩放 |
| 验证 | 界面改动必须用 `tools/probe_ui.py`（CDP）验证真实数据与交互，不能只靠截图或"看起来对" |
| 关窗语义 | 关闭窗口 = 收进托盘，追踪继续；托盘「退出」才停引擎（[ADR-0022](docs/adr/0022-tray-shell-and-close-semantics.md)）。页面/文档不要再写"关窗即停"。**关窗会整套释放 WebView2**（再打开要冷启动一次，[ADR-0052](docs/adr/0052-release-webview-when-hidden.md)），最小化只停合成 |


## 3. 构建 / 测试 / 发布

### 3.1 本机工具链

- **本机与 CI 统一 VS2022**（`Visual Studio 17 2022`，x64）：构建目录 `build/windows-vs2022`，
  preset `windows-vs2022`（Debug/Release 共用，`FGB_WARNINGS_AS_ERRORS=ON` 对齐 CI 的 `/WX`）。
- `build/test`、`build/release`、`build/werror` 是早期 VS2019 目录，只作历史产物，可随时删。
- CI 用同一套 VS2022，Debug + Release 各跑一遍 ctest，两边都要过。

### 3.2 日常命令（PowerShell）

```powershell
# 配置（一次）
cmake --preset windows-vs2022

# 每次改完代码就增量构建 Debug：产物是"用户能直接跑"的测试程序
cmake --build --preset windows-vs2022 --parallel

# 单测（当前 246 个用例）：直接跑 exe，或走 ctest
./build/windows-vs2022/bin/Debug/fgb-tests.exe
ctest --test-dir build/windows-vs2022 -C Debug --output-on-failure
```

原生模块示例（`sdk/samples/native-sine`）由 `-DFGB_BUILD_SAMPLE_MODULE=ON` 构建（默认开），
产物 `fgb-sample-native.dll` 在 bin 目录；它不依赖硬件，单测和 `--source vrcft`
（模块仓里选它）都能直接跑。

WebView2 SDK 不在 vcpkg：configure 时从 NuGet 抓一次到 `build/_deps`。
离线/内网用 `-DFGB_WEBVIEW2_DIR=<已解压目录>`；完全不要界面用 `-DFGB_BUILD_UI=OFF`。
`ui/` 里的资源由 CMake 在 `fgb-cli` 链接后复制到 exe 旁——**只改页面也要重新构建 fgb-cli**
（或手动 `cmake -E copy_directory ui build/windows-vs2022/bin/Debug/ui`），否则跑的还是旧页面。

模块仓与运行时（[ADR-0017](docs/adr/0017-module-store-library-runtime.md)）：

```
%LOCALAPPDATA%\FaceGazeBridge\modules\<id>\   module.json / fgb-native.json + dll + config.ini
%LOCALAPPDATA%\FaceGazeBridge\modules.ini       启用/启动选择/来源
%LOCALAPPDATA%\FaceGazeBridge\library.json      VRCFT 模块库缓存
%LOCALAPPDATA%\FaceGazeBridge\native-library.json  原生模块库缓存（fgb-registry）
<exe>/runtime/vrcft/                          内置精简 VRCFT 运行时（发布包带）
```

```powershell
fgb-cli modules                     # 仓里有什么、本机有什么可导入、运行时来源
fgb-cli modules import-all          # 导入本机 VRCFT 模块（复制进仓）
fgb-cli modules install <x.zip|dll> # 手动安装
fgb-cli modules use <id>|none       # 启动模块（重启引擎后生效）
fgb-cli modules enable|disable <id>
fgb-cli modules remove <id>
```

### 3.3 发布包（用户双击就能跑）

```powershell
cmake --preset windows-vs2022
cmake --build build/windows-vs2022 --config Release --parallel
cmake --install build/windows-vs2022 --config Release --prefix dist
```

**打 tag 的完整流程**（铁律 6：tag 与 dist 必须同时存在，等 CI 出包不算）：

```powershell
git tag v1.2.3
cmake --preset windows-vs2022
cmake --build build/windows-vs2022 --config Release --parallel
cmake --install build/windows-vs2022 --config Release --prefix dist
python tools/build_vrcft_runtime.py --dest dist/runtime/vrcft   # 需要本机装 VRCFT
& "dist/FaceGaze Bridge.exe"                                     # 真的启动一次，确认窗口+界面正常
git push origin v1.2.3
```

版本号对不上就重来：`dist/fgb-cli.exe version` 必须等于 tag。

产物在 `dist/`：

```
dist/FaceGaze Bridge.exe   唯一入口：界面窗口 + 拉起引擎（图标/版本信息在资源里）
dist/fgb-cli.exe           引擎（命令行用；外壳启动时会调用它）。不带产品图标，
                           免得在资源管理器里被当成第二个启动入口
dist/fgb-host-native.exe   原生模块跨进程宿主（--native-host 时使用）
dist/runtime/vrcft/        精简 VRCFT 宿主运行时（约 106 MB，卸载 VRCFT 也能跑模块）
dist/sdk/                  原生模块 SDK：ABI 头、docs/、samples/（与仓库 sdk/ 一致）
dist/ui/                   页面资源（index.html / app.js / face.js / style.css / i18n.js / logo.png）
dist/ui/face/              3D 模型与形状映射（head_v2.fgbface / face_map.json）
dist/app.vrmanifest        SteamVR 启动项注册清单（与入口 exe 同目录）
dist/NOTICE                第三方许可证说明（含 OpenVR / VRCFT）
dist/licenses/             openvr.h 的 BSD-3-Clause 许可证原文
dist/README.txt            怎么用、日志在哪
```

`cmake --install` **不会**生成 `runtime/vrcft`（不能把 100 MB 二进制塞进仓库），
装完补一步（需要本机装有 VRCFT）：

```powershell
python tools/build_vrcft_runtime.py --dest dist/runtime/vrcft
```

发布时 `packaging/pack_sdk.ps1` 会把 `dist/sdk/` 打成
`dist-installer/FaceGazeBridge-SDK-<SDK 版本>.zip`（`release.ps1` 与 CI 自动调用）；
SDK 版本取自 `sdk/fgb_sdk_version.h`，与软件版本各自独立（ADR-0048），
软件只更新功能时这个压缩包保持不变。
解压后根目录就是 SDK，可直接作为模块工程的 submodule/FetchContent 目录。

入口只有一个（[ADR-0016](docs/adr/0016-single-entry-desktop-app.md)）：
外壳探到 8787 没有引擎就隐藏启动 `fgb-cli run --source vrcft --panel 8787`，
用 Job 对象把引擎绑在**外壳进程**的生命周期上（[ADR-0022](docs/adr/0022-tray-shell-and-close-semantics.md)）：
关闭窗口 = 收进托盘、追踪继续；托盘「退出」才停引擎。不再有 `.cmd`。

`FaceGaze Bridge.exe --tray` 是自启动形态：不显示窗口、不预建 WebView2，只驻留托盘
（SteamVR 自启动会用它）。已有实例时再次启动只把现有窗口带到前台，不会开第二个托盘图标。

发布前**必须**真的启动一次 `dist/FaceGaze Bridge.exe`，确认窗口起来、界面连上
（`tools/probe_ui.py` 可以顶替肉眼）。发布包不随仓库提交（`/dist/` 已忽略）。

### 3.4 探针（比截图可靠）

```powershell
# 控制面 IPC：HTTP 诊断 + WebSocket 推送/命令（含 /api/gaze、30 Hz gaze、
# library.native 段与 refresh_native_library 回执）
python tools/probe_ipc.py 8787

# 模块管理动作：临时 LOCALAPPDATA + 本地 registry，真的删除/更新一个正在运行的
# 原生模块，验证"自动停实例 → 删/换 → 自动恢复 → notice 结果"
python tools/probe_module_actions.py

# 界面：通过 WebView2 远程调试端口跑 JS，验证页面真的渲染了数据
# 包含 3D 模型加载、morph、区域高亮、原生模块库标签页、SteamVR 卡片（只读检测，不切换真实自启动）
# 一键起一个"可调试"的面板：双击 tools\ui_debug.cmd（也可命令行传端口/路径）。
# 它自己带 --debug-port 9222、独立 user-data、%TEMP% 下的临时校准/输出配置，
# 引擎已在跑就 attach（会提示用的是真实配置），调试端口被占就直接拒绝，不会开错窗口。
# 校准页/输出设置页会真的保存：自己拉起的引擎已经指到 %TEMP%，attach 的那份是用户的。
tools\ui_debug.cmd [cdp端口] [面板端口] [界面程序路径]
python tools/probe_ui.py 9222 8787
```

带 `--debug-port` 的实例不参与单实例检查，可以故意多开（ADR-0022 §4）；
但 CDP 端口一个只够一个页面，第二个请换端口（脚本会拦）。

**别从 agent/自动化会话里启动外壳**（2026-12-04 踩过）：那种进程是提权 + 受限作业里跑的，
WebView2 的渲染进程起不来（任务管理器里只有 browser/gpu/utility/crashpad，**没有 renderer**），
页面永远加载不出来，CDP 看到的目标 URL 为空、一 evaluate 就 `Target crashed`。
这不是 `--debug-port` 的问题——不加任何参数、换成 `about:blank` 一样失败；用资源管理器
（普通权限）启动同一个 exe 就一切正常。排查顺序：先看有没有 renderer 进程，再看
`engine.log` 里新增的 `[shell] … 页面加载失败（WebErrorStatus=…，引擎已应答）`。
需要在自动化里验界面时，用 Edge headless 打 `http://127.0.0.1:<panel>/index.html`
（页面没有用 WebView2 专有 API），或者双击 `tools\ui_debug.cmd` 自己起一个再连。

```powershell
# 校准页离线渲染：不需要引擎和硬件。起 HTTP+WS mock 喂一份合成档案，用 Edge headless
# 断言 88 行 / 9 组 / 176 个拇指 / 曲线浮层能开 / 自定义面板能展开 / 中文搜索命中 /
# 合并卡选中后两侧区域一起高亮 / 镜像默认开启且真的改变渲染 / 复位取消选中
python tools/probe_calibration_ui.py

# OSCQuery：不开 FGB，直接看 mDNS 端点、头像名/ID、可写参数计数
python tools/probe_oscquery.py

# 流式输出：WS JSON 握手/字段/实测帧率；UDP 二进制长度/magic/属性位/形状
fgb-cli run --source replay --replay <抓包> --replay-loop --ws-out 9101 --udp-out 127.0.0.1:9102
python tools/probe_ws_out.py 9101 5
python tools/probe_udp_out.py 9102 5

# VMC 第二路输出：按接收端视角收包，检查 Blend/Val + Apply + 头姿
fgb-cli.exe run --source replay --replay <抓包> --replay-loop --vmc-out 127.0.0.1:9100
python tools/probe_vmc_out.py 9100 5

# 五路 Sink 并发压测：VRChat/VMC/SHM/WS/UDP 同时开，报帧率与延迟增量
python tools/probe_sinks_stress.py --seconds 5

# 输出预设：自己拉起临时引擎，走保存/应用/删除（会写临时 outputs.ini）
python tools/probe_output_profiles.py

# 校准存档：临时引擎上改形状 → 存默认存档（写自己的 default 槽位）→ 新建默认参数存档 →
#           切回默认存档（调校必须还在）→ 自动保存（无改动不写盘 / 有改动写回且不动 .bak /
#           存到不存在的存档被拒）→ 存存档 → 恢复默认 → 应用 → /api/calibration 回读 →
#           导出 → 恢复默认 → 导入 → 非校准文件被拒 → 删掉选中的那份（必须切回默认存档）→
#           删除 → 改一条后直接 quit（退出兜底必须落盘）
python tools/probe_calibration_profiles.py

# 崩溃捕获：故意空指针子进程，检查 dmp/说明文件
python tools/probe_crash.py

# 引擎退出后的界面自救（ADR-0051）：自己起外壳 → 杀引擎 → 看外壳自动拉起 →
# 连杀四次到上限 → 页面提示条的「重新启动引擎」→ 暂停/继续追踪
python tools/probe_engine_recovery.py
# 本机 WebView2 渲染进程会偶发崩溃，用浏览器模式只验页面（headless Edge + CDP）
python tools/probe_engine_recovery.py --browser

# 关窗/最小化后的 WebView2 生命周期（ADR-0052）：关窗后 msedgewebview2 必须归零，
# 引擎继续跑，托盘唤醒要能重建；最小化只停合成、不拆进程
python tools/probe_shell_idle.py

# 长跑：默认 10 分钟，--duration 28800 为 8 小时
python tools/soak.py --duration 600

# 更新检查（探针内置本地 HTTP 服务，不走 GitHub）
python tools/probe_ipc.py 8787
# 自动更新全链路：检查→静默下载→sha256 校验→忽略版本→安装失败要报错
# （--ui 额外用 CDP 验证顶部提示条；安装包是假字节，永远不会真的安装）
python tools/probe_update.py --ui
# 安装包（需要 Inno Setup 6；先 cmake --install 到 dist）
powershell -ExecutionPolicy Bypass -File packaginguild_installer.ps1
```

没有真机数据时用回放跑通链路：

```powershell
./build/windows-vs2022/bin/Debug/fgb-cli.exe run --source replay --replay .workbuddy/tmp/golden.fgbrec --replay-loop --panel 8787
```

`.workbuddy/tmp/golden.fgbrec` 是 25 秒真实 PICO 抓包（不进仓库），金样测试与回放都靠它。

多源合并的本地验证（**不需要硬件**）：

```powershell
./build/windows-vs2022/bin/Debug/fgb-cli.exe run --source vmc --source replay `
    --replay .workbuddy/tmp/golden.fgbrec --replay-loop --panel 8787
python tools/send_vmc.py            # 30 Hz 灌 jawOpen，造第二路输入
# then: GET /api/status 的 sources 里，vmc 应只喂表情、replay 只喂眼追；
# 加 --expression-source replay 后两路互换。界面的「输入源」卡片同理。
```

## 4. 推送流程

```powershell
git add -A && git commit -F <消息文件>
git push origin main
gh run list --limit 1          # 拿 run id
gh run watch <id> --exit-status
```

- 提交信息：英文祈使句标题（≤72 字符）+ 正文解释动机与取舍，列出验证方式。
- **不 amend 已推送的提交，不 force push main。**
- `CRLF will be replaced by LF` 的警告是正常的（仓库按 LF 存，工作区是 CRLF）。
- 误提交大文件/产物/缓存时，补一个 `chore:` 提交清理，并补 `.gitignore`，不要改写历史。

## 5. 已知坑（都是踩过的）

| 坑 | 现象 | 处理 |
|---|---|---|
| MSVC printf + 中文/全角标点紧跟 `%s` | C4474「参数太多」，`/WX` 下编译失败 | `%s` 前留 ASCII 字符，或 `std::string` 拼好再 `fputs`（`FGB_*` 宏没有格式检查，不受影响） |
| JS 局部 `const state` 遮蔽全局 `state` | `Cannot access 'state' before initialization`，表现为界面某块永远不刷新 | 局部变量换名（如 `chip_state`） |
| WebView2 导航完成事件 | `ICoreWebView2NavigationCompletedHandler` 不存在 | 正确名字是 `...EventHandler` |
| `CoreWebView2EnvironmentOptions` | `Make<T>(args)` 编译失败 | 只有默认构造：`Make<T>()` 后 `put_AdditionalBrowserArguments(...)` |
| 页面连不上 `ws://` | https 页面被 mixed-content/PNA 拦 | 页面必须由引擎的 `http://127.0.0.1:<port>/` 提供（同源同端口） |
| 模块 sandbox socket | 模块报 `SocketException (10048)` | 上一个模块进程/VRCFT 本体占着端口；先关掉再试 |
| 后台进程 | 命令返回后进程被杀 | 启动→验证→收尾写在**同一条命令**里 |
| 自动更新"点了没反应" | 安装器跑到一半消失，日志里没有任何失败 | 引擎/外壳在 `KILL_ON_JOB_CLOSE` 的 Job 里，子进程会被连带杀掉。安装器必须 `CREATE_BREAKAWAY_FROM_JOB`，且 Job 要带 `JOB_OBJECT_LIMIT_BREAKAWAY_OK`（[ADR-0036](docs/adr/0036-auto-update.md)）。这是唯一的豁免口，别把它当成"顺手放开 Job" |
| 自动更新装到一半 `Rolling back changes...` | 安装器退出，版本仍是旧的；应用日志显示引擎已按退出码 4 结束 | Restart Manager 在旧外壳拆 WebView2 之前扫描，判定"无法关闭"后按 Abort 回滚；`fgb-host-native` 还会比外壳晚退 1–2 秒。安装器 `PrepareToInstall` 必须等外壳窗口消失并结束 `fgb-host-native` / `fgb-vrss-provider` / `fgb-cli`（ADR-0036 §8） |
| 装完新版还提示"可以安装" / 装完当天不自动检查 | `update.ini` 里的 staged 记录与 `next_check_at` 是跨版本沿用的，安装器不会清 | 构造 `update::Manager` 时必须作废：`staged_version <= 当前版本` 就丢弃（连文件一起删），`checked_version != 当前版本` 就把 `next_check_at` 清零（[ADR-0036](docs/adr/0036-auto-update.md) §7） |
| 本机探针全挂、`/api/*` 返回 502 | 开发机设了 `http_proxy`，Python 的 urllib 把 `127.0.0.1` 也发进代理 | 探针里用 `build_opener(ProxyHandler({}))`，或跑之前 `no_proxy=127.0.0.1,localhost`。引擎自己的 `http_get` 本来就会对本机地址绕过代理 |
| 更新探针拿到 `eligible=false` | 页面能连上、提示条也在，但状态是"不是安装器装的" | 探针的第二台引擎没绑上 VMC 端口（默认 39539 被前一台占着）就退出了，外壳又拉起一台**不带** `--update-assume-installed` 的引擎。给探针引擎单独 `--vmc-port` |
| 端口探测 | 首次启动要多等 2–3 s | 有的机器（防火墙/安全软件）对未监听端口的 SYN 静默丢弃，逐个 `/healthz` 会等满超时。先用 bind 判断有没有人监听，只对有人听的端口做健康检查 |
| 截图偏移/尺寸不对 | 截出来的窗口错位 | PowerShell 先 `SetProcessDpiAwarenessContext(-4)` 再量窗口 |
| 新建校准存档后下拉退回「默认存档」，默认存档的调校还像被重置了 | 新建后没选中新建的那份，页面停在默认存档上，而参数是全透传 | 两件事：`ack` 比 `calibration_profiles` 广播先到，页面不能在这段空窗里按"名字不在清单"把选中项清掉（`cal_selected_pending`）；默认存档有自己的文件，`calibration.ini` 只是启动镜像（[ADR-0054](docs/adr/0054-default-calibration-archive-slot.md)） |
| 删掉选中的存档后下拉写着「默认存档」，参数却还是已删存档的 | 删文件只清了 `settings.archive`，内存/镜像没动 | 删的正是正在编辑的那份时，删完要立刻"切回默认存档"：`apply_calib_default_slot()`（读槽位→写镜像→热加载，与 `reload_calibration` 同一函数）。不补这一步，下一次「保存」会把已删存档的内容写进默认存档槽（[ADR-0054](docs/adr/0054-default-calibration-archive-slot.md) §6） |
| `fgb.ini` 写盘 | 整份重写 | 加新键时必须**先读再写**，否则盖掉用户手改的内容 |
| zip 安装 | 解压后目录结构不对/越界 | 用系统 `tar.exe` 解压，再校验路径/符号链接/体积；不要自己拼 zip 解析 |
| 模块更新失败 | 提示"正在被占用" | 引擎加载模块时 DLL 被锁。正常路径由 IPC 先 `stop_source` 再装（用户确认即授权），装完自动拉起；仍失败说明是**别的进程**占着 DLL，报错要指明这一点 |
| 删除运行中的模块 | 报「删除失败（正在被占用）」 | 同上：先停该模块的所有实例再删，失败时把实例恢复运行；只有 `remove_all` 真的删掉了才清配置 |
| 删除后「运行中的实例 / 输入源」还在 | 只 `stop_source` 不摘源 | 合并器槽位与 `ctx_.running_modules` / `source_names` 仍留着它。删除成功后必须 `Engine::remove_source`（停止 + 从合并器、源列表摘除），`IpcServer::forget_module_instances()` 已封装 |
| 某个模块起不来，整个引擎跟着退出、界面打不开 | `engine.log` 里只有一条 `source … 启动失败`，进程随即结束 | 引擎同时是界面宿主，一路输入失败不能带走它：`Engine::start()` 只记 error 继续跑（[ADR-0045](docs/adr/0045-engine-survives-a-failed-source.md)）；老配置里同模块的重复实例在 `cli/main` 启动时跳过 |
| 模块装完仍显示"安装" | 包内没有 module.json，ID 退化成 DLL 名 | 模块库安装必须传 `ModuleMetadataOverride` 兜底；版本比较用语义版本，不要用字符串相等 |
| 模块库刷新超时 | WinHTTP 12002 | registry.vrcft.io 偶发卡 20 s；库内部重试一次，失败时保留缓存 |
| 装模块/更新包全失败，开代理也没用 | 日志里 `12152` 与 `12002` 交替；浏览器能下载 | WinHTTP 默认代理只认 `netsh winhttp`，看不到 Clash 开的 IE 系统代理。公网请求统一走 `src/net/proxy_config.*`（`ProxyEnable`/`ProxyServer`/`AutoConfigURL`，PAC 现算，见 ADR-0039）；只填了 `socks=` 等于没代理（WinHTTP 不支持 SOCKS） |
| 原生模块库报「结构版本是 N」 | fgb-registry 升了 `schemaVersion` | 宿主只认 2，**不要猜着解析**；升程序或改回 2，别在 UI 里吞掉这条错误 |
| 原生模块装不上「ModuleId 不一致」 | 包内 `fgb-native.json` 与索引条目对不上 | 索引侧（`modules/*.json`）与包内清单必须同源；宿主不做"以谁为准"的猜测 |
| 原生面捕头像眼睛只跳 0/1 | 眼球永远顶在眼角、没有中间位置；`eye_mode=parameters` 的老模型反而正常 | blob 前 14 字节本身就是眼动，再发 `/tracking/eye/*` 就是同一份数据驱动两次，眼球被推到动画/骨骼极限。`eye_endpoints=auto`（1.4.2 默认）让 blob 独占；参考实现 VRCFT 也从不同时发。别把「端点更精确」当理由双发（[ADR-0043](docs/adr/0043-vrchat-native-face-tracking.md) §4） |
| 原生模块「SHA-256 不一致」 | 打完包又改/重压了 zip，或索引还是旧哈希 | 重新压缩会换哈希；索引里的 `sha256` 必须对应最终资产 |
| 原生库卡片按钮全灰 | 条目的 `requires.abi` / `minHostVersion` / `os` / `arch` 不满足 | 卡片上有 `incompatible_code` 对应文案；不是按钮坏了 |
| WebView2 调试端口 | 9222 不监听 | 已有实例共用 user-data 时新实例不会开 CDP；测试实例加 `--user-data %TEMP%\...` |
| `hidden` 不生效 | 弹窗/提示条启动就在，按钮点不动 | 组件 CSS 的 `display:flex/grid` 会压过 UA 的 `[hidden]`；全局加 `[hidden]{display:none!important}` |
| 页面不能滚动/底部被裁 | 内容超出窗口但没有滚动条 | grid/flex 子项默认 `min-height:auto`；`.main`/`.content` 必须显式 `min-height:0`，否则 `.content` 的 `overflow-y:auto` 不生效 |
| 托盘图标消失 | 资源管理器重启后图标不再显示 | `Shell_NotifyIcon` 的图标属于 explorer；收到系统广播 `TaskbarCreated` 要重新 `NIM_ADD`（`src/ui/main.cpp` 已接） |
| `FindWindow` 找不到自家窗口 | 另一个进程里按类名找隐藏窗口返回 0，`EnumWindows` 却能看到 | 不要用 `FindWindow` 做单实例唤醒；用 `PostMessageW(HWND_BROADCAST, 注册消息)`（ADR-0022 §4） |
| 校准档案写坏 | 保存时断电/被杀，档案变成半截，下次启动校准全丢 | 用 `save_profile_atomic()`：`.tmp` → 旧档案留 `.bak` → `MoveFileExW(REPLACE_EXISTING)` |
| 校准页滑杆"动了没反应" | 勾了启用但 lo/hi 还是 0..0 | `set_calibration_shape` 在"启用且跨度近 0"时给 0..1 默认；`capture_calibration` 跨度不足会明确回 error |
| 调完校准直接关软件，改动"没了" | 页面已销毁、退出路径没写盘 | 改动手上有两个落盘点：页面在离开校准页/切存档/关窗时发 `autosave_calibration`，引擎在 `cmd_run` 主循环结束后调 `flush_calibration()`（必须在 `engine.stop()` 之前）。自动保存不轮转 `.bak`，也不要为不存在的存档名造文件（[ADR-0055](docs/adr/0055-calibration-autosave.md)） |
| 引擎在 24 秒后 CPU 100% | 回放 `--replay-loop` 到 EOF 后整份文件在同一 tick 里无限重放 | `ReplaySource::poll()` 的 `elapsed` 必须在循环内重算（loop 会重置 `t0_`） |
| 页面一卡/暂停，引擎就不动了 | 阻塞 socket 的 `send` 等对端读；`accept` 在无连接时还会再阻塞一次 | 监听/客户端 socket 都设非阻塞；accept 一次只收一个；出站缓冲 + 写集合，慢客户端丢弃（`net/ws_server.cpp`） |
| 3D 模型与映射表对不上 | morph/区域改名后页面请求不到，或选中高亮为空 | 跑 `python tools/check_face_model.py`；资产由 `tools/bake_gnm_head.py` 从 GNM 权重烘焙，morph/区域名是契约 |
| SteamVR 开关一直是灰的 | 状态是 `not_running`/`not_installed`，或缺失 manifest | 卡片会写原因；`/api/steamvr` 可 curl；真实注册必须 SteamVR 正在运行 |
| OSCQuery 找不到或误判 | 启动回退本地 JSON；同机 OVRToolkit 也广播 `_oscjson._tcp` | mDNS 收满 150 ms 窗口再选，只认实例名以 VRChat 开头；HTTP 端口动态，别探 9001；`python tools/probe_oscquery.py` 先确认 |
| 输出帧率比设定低 | 90 Hz 实际 60、30 Hz 实际 24 | `now-last >= interval` 在 120 Hz tick 下会被量化；用 `sinks/throttle.hpp` 的 `SinkThrottle` 按截止时间调度 |
| 输出页保存了但没生效 | 运行态仍是旧目标/开关 | 保存只写 `outputs.ini`，要点「保存并重启引擎」；`status.outputs` 是保存值，`*_out` 是运行态（ADR-0025） |
| 中文预设名让测试 abort | 堆栈在 `std::filesystem::_Convert_narrow_to_wide` | Windows 的 `path(std::string)` 按 ANSI 解释；用户文本路径走 `config::path_from_utf8()`，INI 层用宽字符 API（ADR-0027） |
| VMC/模块 UDP 收不到局域网包 | 这是刻意加固：输入口默认只绑 `127.0.0.1`；mDNS 显式 `any_interface=true` | 不要把输入口改回 `INADDR_ANY`（docs/10） |
| 崩溃后找不到转储 | 看 `%LOCALAPPDATA%\FaceGazeBridge\crashes\` 的 `.dmp`+`.txt`；设置页可导出诊断包 | MiniDump 不是全内存 dump；堆损坏严重时可能写失败（ADR-0028） |
| PowerShell/Inno 脚本中文乱码或解析失败 | `.ps1`/`.iss` 必须保存为 **UTF-8 with BOM**（Windows PowerShell 5.1 按 ANSI 读无 BOM 文件） | 编辑后确认前 3 字节是 EF BB BF |
| 安装器找不到 ISCC.exe | Inno Setup 可能装在 `%LOCALAPPDATA%\Programs\Inno Setup 6` | `build_installer.ps1` 已覆盖该路径；也可 `winget install JRSoftware.InnoSetup` |
| 参数页 / `fgb-cli params` 显示某参数"未发送" | 头像只声明了二进制位（`<名>1/2/4`）时参数**确实在发**，但 `address()` 只有主参数地址，判空就成了"没绑定"——用户会报"这个参数没有输出" | 判断绑定用 `ParamRouter::bound()` / `VrchatSink::bound_flags()`；`address()` 只用于取主参数地址 |
| `engine.log` 一天涨到 GB 级 | 上游模块在 `update()` 里每帧报同一句话（真机：100 行/秒刷同一个未识别 OSC 地址 + 一个算错时钟的"没有数据"看门狗），宿主原样透传、文件只追加 | 模块日志与状态错误都过 `log::RepetitionGate`（`sources/native_source`，数字抹平后 10 s 一处 + 结算计数）；外壳每次拉起引擎前按 16 MB 滚动 `engine.log` → `engine.log.1`。见 [ADR-0046](docs/adr/0046-module-log-fold-and-rotate.md) |

## 6. 代码地图

```
src/base/      日志（含订阅回调、重复折叠 log_gate、文件滚动 log_rotate）、时钟、极简 JSON（一层标量）/ JSON 树（模块库深结构）、
               文件摘要（SHA-256/MD5）、进程资源、崩溃转储、诊断包
src/core/      数据模型（含 GazeState）、无锁容器、滤波、校准与 GazeEstimator
src/osc/       OSC 编解码（零分配写入器）
src/net/       UDP / TCP / WebSocket 服务端（自写 RFC 6455 子集）、WinHTTP 下载、
               更新检查与自动更新（update_manager：节流/下载/校验/启动安装器）、mDNS 发现
src/config/    INI 与输出设置（outputs.ini + outputs-profiles/ 命名预设；命令行可覆盖）
src/vrcft/     VRCFT 协议、沙箱、模块进程托管、模块仓（module_registry）、
               VRCFT 模块库（module_library）、原生模块库（native_library，fgb-registry）
src/vmc/       VMC blendshape 名字表（输入/输出共用，只有这一份）
src/params/    参数目录、v2/v1 派生、地址路由、OSCQuery 头像发现、校准（含预览取样 preview_tap、命名存档）
src/sources/   输入（VMC / VRCFT 模块 / 原生 C ABI 模块 / 抓包回放）
src/sinks/     输出（VRChat OSC / VMC / 共享内存 / WebSocket JSON / UDP 二进制；SinkThrottle）
src/engine/    合并、快照发布、扇出
src/openvr/    SteamVR 启动项：运行库定位、openvr_api.dll 动态加载、IVRApplications 注册
src/web/       控制面 IPC（WS 消息 + 静态页面）
src/ui/        FaceGaze Bridge.exe：WebView2 窗口 + 托盘 + 拉起/回收引擎（无业务逻辑）
sdk/           原生模块 SDK：ABI 头（模块 / 共享内存 / UDP / 宿主共享内存）、
               fgb_sdk_version.h（SDK 独立版本）、docs/（集成文档）、
               samples/（无硬件示例与 Unity 包）
ui/            页面资源（无构建步骤；face.js 是 WebGL2 渲染器，face/ 是模型与映射表）
tools/         抓包、冒烟、探针，以及 build_vrcft_runtime.py（出精简运行时）、
               bake_gnm_head.py / face_contract.py / check_face_model.py（3D 资产烘焙与校验）、
               gen_param_desc.py（参数卡片说明表 → ui/param_desc.json）
docs/          方案、ADR、路线图、用户手册；SDK 集成文档在 sdk/docs/
```

## 7. IPC 协议速查（`ws://127.0.0.1:<port>/ws`）

| 方向 | 消息 | 频率 / 时机 |
|---|---|---|
| →UI | `hello`（协议版本、版本号、端口） | 连接时 |
| →UI | `catalog`（365 个参数名 + 是否已绑定） | 连接时 / 换头像后 |
| →UI | `modules`（已安装 + 可导入 + 运行时 + 启动选择） | 连接时 / 扫描或任何模块变更后 |
| →UI | `library`（VRCFT 模块库列表 + 缓存状态 + 下载进度；`native` 段为原生库的同构内容 + 兼容性判定） | 连接时 / 刷新或安装过程中 5 Hz |
| →UI | `status`（总帧率、tick、OSC、头像、滤波、`modules[]` 每实例状态、`sources[]` 每源贡献与每源 `fps`） | 10 Hz |
| →UI | `params`（数值数组，顺序同 `catalog`） | 10 Hz |
| →UI | `gaze`（方向/俯仰偏航/聚散/置信度/fixation/saccade/head_pose） | 30 Hz |
| →UI | `calibration`（88 个形状的 lo/hi/active + 视线 + 路径 + `dirty` 位；页面不再画"未保存"红点） | 连接时 / 任何校准改动后 |
| →UI | `calibration_profiles`（命名校准存档名 + 文件路径 + 目录 + `selected`＝上次选中的存档 + `default_path`＝「默认存档」自己的文件） | 连接时 / 存/删存档后 / 切换选中后 |
| →UI | `preview`（校准前 `raw[88]` + 校准后 `out[88]` + 视线 + seq） | 30 Hz，**只在校准页订阅时** |
| →UI | `steamvr`（状态/原因/路径/registered/autolaunch/busy） | 连接时快照；每次检测/开关/移除完成后 |
| →UI | `outputs_profiles`（预设名列表/active/dir） | 连接时 / 任何预设或保存值变更后 |
| →UI | `diagnostics`（导出结果/路径/错误） | 后台打包完成后 |
| →UI | `update`（state=idle/checking/available/downloading/ready/installing/failed、current/latest/tag/name/url/available/eligible/skipped/include_beta/prerelease/progress/staged/error） | 状态变化时；连接时补发一次 |
| →UI | `notice`（level=info/error + message）：模块删除/安装/更新的最终结果 | 安装落盘结束、删除完成时（异步动作的唯一权威反馈） |
| →UI | `log`（级别/tag/正文；连接时补发最近 120 行） | 有日志时 |
| UI→ | `set_filter` / `set_outputs` / `set_module` / `set_module_enabled` / `scan_modules` / `reload_avatar` / `set_log_level` / `quit` | 按操作 |
| UI→ | `import_module` / `import_modules`（逗号分隔 id）/ `import_all` / `install_module_archive` / `delete_module` / `open_modules_dir` / `open_module_page`（只允许已安装模块或模块库条目登记的 `http(s)` 页面） | 模块管理 |
| UI→ | `refresh_library` / `install_library` / `restart_engine` | VRCFT 模块库与重启（退出码 3） |
| UI→ | `refresh_native_library` / `install_native_library`（`id` + 可选 `version`） | 原生模块库（install 会先校验 sha256 与包内清单） |
| UI→ | `set_preview` / `set_calibration_shape` / `set_calibration_eye` / `capture_calibration` / `save_calibration` / `reload_calibration` / `reset_calibration` | 校准（实时生效；改动在离开校准页/切存档/关窗/退出时自动落盘，ADR-0055） |
| UI→ | `save_calibration`（可选 `profile` 名）/ `autosave_calibration`（可选 `profile` 名）/ `create_calibration_profile`（`source=default/current`）/ `apply_calibration_profile` / `delete_calibration_profile` / `save_calibration_profile` | 命名校准存档：保存写选中存档 + `calibration.ini`；应用/新建会热加载，不重启引擎。`autosave_calibration` 只在有改动时落盘、不动 `.bak`（[ADR-0055](docs/adr/0055-calibration-autosave.md)）。`calibration.ini` 只是启动镜像，默认存档的内容在 `calibration-default.ini`；删掉选中的那份会切回默认存档（[ADR-0054](docs/adr/0054-default-calibration-archive-slot.md)） |
| UI→ | `export_calibration` / `import_calibration`（可选 `path`、`profile`） | 校准档案导入导出（[ADR-0050](docs/adr/0050-calibration-file-import-export.md)）：系统文件对话框在后台线程弹，结果推 `calibration_file`；给 `path` 时同步完成（探针用） |
| UI→ | `refresh_steamvr` / `set_steamvr_autolaunch` / `remove_steamvr_manifest` | SteamVR（后台线程执行，完成后推 `steamvr`） |
| UI→ | `save_output_profile` / `apply_output_profile` / `delete_output_profile` | 命名输出预设（应用会写 outputs.ini，界面随后重启引擎） |
| UI→ | `export_diagnostics`（可选 `out` 路径、`reveal` 布尔） | 后台导出诊断包，完成后推 `diagnostics`；`reveal=true` 时导出成功会在资源管理器里选中 zip |
| UI→ | `check_updates`（可选 `url`，探针用）/ `set_update_beta`（`enabled` 布尔，默认关）/ `install_update` / `skip_update_version` / `open_update_page` | 手动检查绕过节流；Beta 开关落盘到 `update.ini`；安装会启动安装器并让引擎以退出码 4 结束 |
| →UI | `ack`（命令、ok、error） | 每条命令 |

HTTP（同一端口，只绑回环）：`/healthz`、`/api/status`、`/api/params`、
`/api/calibration`、`/api/preview`、`/api/gaze`、`/api/steamvr`、`/api/update`、
`/module-icon/<id>` 只读；
`/api/quit`、`/api/restart`
是控制动作，只给托盘外壳与排障用（外壳不实现 WebSocket 客户端，见 ADR-0022 §5）。

## 8. 完成的定义（DoD）

一个计划点算"做完"，要同时满足：

- [ ] 代码 + 注释（说清为什么）
- [ ] 单测覆盖新增逻辑（能测的部分）
- [ ] 涉及界面/IPC 时，探针通过（不是"我看了一眼觉得对"）
- [ ] `docs/03-roadmap.md` 的进度说明更新；架构级取舍补 ADR
- [ ] Release 发布包出到 `dist/` 且真的启动过一次
- [ ] 提交 → 推送 → CI 绿
