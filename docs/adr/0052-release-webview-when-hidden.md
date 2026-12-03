# ADR-0052 · 界面收起来就放掉 WebView2

- 状态：**已实施**（2026-12-04）
- 日期：2026-12-04
- 补充：[ADR-0022](0022-tray-shell-and-close-semantics.md) §2「关窗 = 收进托盘」只说了窗口收起来，
  没说 WebView2 也跟着收；本 ADR 补的就是这后半句
- 影响：`src/ui/main.cpp`（`release_webview()`、`WM_CLOSE`/`WM_SIZE`、创建回调的世代号）、
  `tools/probe_shell_idle.py`、`AGENT.md` §3.4

## 问题

用户关掉界面窗口后，任务管理器里 `WebView2 GPU 进程` 还在：45.3 MB 常驻、0.4% CPU、1.9% GPU。
关窗后进程还活着本身是**设计**（托盘常驻，追踪不能停），但"界面还在空转"不是：

原来是 `WM_CLOSE` → `ShowWindow(SW_HIDE)` 就结束了。窗口不可见，可是

- `ICoreWebView2Controller` 还挂在窗口上，页面继续跑 `requestAnimationFrame`、
  图表重绘和那条到引擎的 WebSocket；
- `ICoreWebView2Environment` 是浏览器进程的根，只要它还在，浏览器进程、GPU 进程、
  渲染进程就都不会退出。

于是"关掉的界面"一直在吃内存和 GPU——用户看得见，也确实是他被占用的资源。

## 决定

### 1. 关窗（收进托盘）= 整套释放，下次显示重新冷启动

`release_webview()`：`controller->Close()` → `Reset` 控制器/WebView/环境，并把
`webview_requested` 清掉。环境放掉之后 `msedgewebview2.exe` 才会真正退出（实测归零），
下次「显示窗口」走 `show_main_window()` 重新建一套，加载画面顶住这段冷启动。

代价是重新打开会多一次 WebView2 冷启动（本机 0.5–2 s），页面从头加载、局部状态
（停在哪一页、滚动位置）不保留。这与 [ADR-0022](0022-tray-shell-and-close-semantics.md) §3
对 `--tray` 的判断一致：没打开的界面不值得先养浏览器进程。页面的业务状态来自引擎
（[AGENT.md](../../AGENT.md) §2.1「服务端消息是唯一事实来源」），重新连上就补齐。

### 2. 最小化 ≠ 关窗：只停合成，不拆进程

`WM_SIZE` 收到 `SIZE_MINIMIZED` 时 `controller->put_IsVisible(FALSE)`，还原时置回 `TRUE`。
页面变成 `visibilityState=hidden`，合成与 rAF 停下（GPU 占用归零），但页面状态、
WS 连接都保留。

这么分是因为最小化/还原是高频动作：每次都冷启动一遍会让"最小化回来"像卡死。
而"关掉界面"本来就是一个愿意等一次的语义。

### 3. 退出路径统一走 `release_webview()`

`WM_CLOSE`（`quitting`）与消息循环之后都改成同一函数，环境也一起放。安装器升级时
要等旧外壳把 WebView2 收干净（[ADR-0036](0036-auto-update.md) §8 记过 Restart Manager
判定"无法关闭"导致回滚），早一点放掉只会更好。

### 4. 创建回调带世代号，迟到的控制器直接关掉

释放和创建可能重叠（用户点了关窗，`CreateCoreWebView2Controller` 还在飞）。没有保护
的话，回调回来会把控制器挂到一个已经藏起来的窗口上——白白留下一个用户看不见、却在
后台跑页面的浏览器进程，等于这个 ADR 白做。

`g_host.webview_epoch` 在 `release_webview()` 里自增；环境/控制器回调、`WebMessageReceived`、
`NavigationCompleted` 都带着创建时的号，号对不上就自己作废（控制器 `Close` 掉、事件忽略）。

## 备选

| 方案 | 为什么不采纳 |
|---|---|
| `ICoreWebView2_3::TrySuspend()` 挂起 | 能保留页面状态，但只承诺"尽量释放内存"，浏览器/GPU 进程是否退出由运行时决定；"关掉之后任务管理器里没有它"这个验收点没法用进程数证明。还要和现有的导航重试定时器、`put_IsVisible` 交互，状态更多 |
| 关窗就 `DestroyWindow` | 那就不是托盘常驻了，违背 [ADR-0022](0022-tray-shell-and-close-semantics.md) |
| 只 `put_IsVisible(FALSE)` 不拆 | GPU 占用能降下来，但渲染进程与浏览器进程仍常驻几十 MB——用户报的就是这个 |

## 代价与风险

- **再次打开要等一次冷启动**：加载画面（`paint_loading`）本来就为冷启动准备，文案是
  「正在加载界面」。首屏比"永远开着"慢，但省下的是关窗期间的全部内存与 GPU。
- **页面局部状态丢失**：当前页签、滚动位置、表单草稿。本地控制面板没有"未保存的编辑"
  （校准存档、输出预设都以引擎/配置文件为准），所以不额外做会话恢复。
- **界面关着的时候没有页面那条 WS 客户端**：`/healthz` 的 `clients` 为 0。引擎侧的告警
  不受影响；页面上的「引擎已断开」提示条在关窗期间无从显示，重新导航时按最新状态渲染。
- **释放与创建重叠**：靠世代号兜底；这条路径没有单测（WebView2 生命周期不可伪造），
  由 `tools/probe_shell_idle.py` 的"关窗 → 唤醒"往返覆盖。

## 验证（2026-12-04，Windows 10 22H2，Debug 构建）

`python tools/probe_shell_idle.py`：

- [x] 窗口打开时外壳名下有 `msedgewebview2` 子进程
- [x] `WM_CLOSE` 后窗口收起、外壳与引擎都还在（`/healthz` 正常，追踪继续）
- [x] 关窗 20 s 内 `msedgewebview2` 全部退出（浏览器 + 渲染 + GPU 一起走）
- [x] 托盘单击唤醒后窗口回来、WebView2 重新创建
- [x] 最小化不会拆掉 WebView2（`visibilityState` 视渲染进程是否健康而定）

> 本机 WebView2 渲染进程偶发崩溃（导航 `CONNECTION_ABORTED`，见 `AGENT.md` §5），
> 这时页面那条断言降级为 WARN；进程生命周期（这个 ADR 的核心）仍然是硬断言。

## 未做（后续）

- 界面关着时是否还需要页面侧的最后一条告警（例如引擎反复崩溃）——目前只靠托盘气泡
- 多窗口/多标签页（每次显示都重建一套，不会累积）
