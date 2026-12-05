# ADR-0055 · 校准自动保存（只在这些时机落盘）

- 状态：**已实施**（2026-12-05）
- 日期：2026-12-05
- 关系：延续 [ADR-0049](0049-named-calibration-archives.md)（命名存档）、
  [ADR-0054](0054-default-calibration-archive-slot.md)（默认存档槽）与
  [ADR-0021](0021-calibration-workbench-3d-preview.md)（热更新）
- 影响：`src/params/calibration.*`、`src/web/ipc.*`、`src/cli/main.cpp`、`ui/`（app.js /
  index.html / i18n.js）、`tests/test_calibration.cpp`、
  `tools/probe_calibration_profiles.py`、`tools/probe_calibration_ui.py`、`docs/09-user-guide.md`

## 问题

校准一直是"改了立即生效、点「保存」才落盘"，于是每一条离开路径都要问一句
"改动会丢弃，继续吗？"：

| 离开方式 | 结果 |
|---|---|
| 切到别的页面 | 弹确认，改动留在内存里（引擎还在跑，但用户以为结束了） |
| 切换到别的存档 | 弹确认，改动被新存档的内容覆盖 |
| 关窗（收进托盘） | 页面被整套释放（[ADR-0052](0052-release-webview-when-hidden.md)），改动只在引擎内存里 |
| 引擎退出 / 重启引擎 / 装更新 / SteamVR 自动退出 | **改动直接丢**：退出路径一行都不写盘 |

用户真正会做的事是"调完 → 关掉软件"。这时候那句确认弹窗往往被当成噪音点掉，
剩下的改动就只活在内存里；而"点保存"这件事在产品里被重复了四次（四个离开点各问一次）。

## 决定

### 1. 只在离散的"编辑结束点"落盘，不做逐次保存

拖动滑杆是 60 ms 一条命令（`queue_cal_shape`），逐次写盘会把 `.bak` 冲成"一秒前的自己"。
所以自动保存只挂在这些事件上：

| 事件 | 谁触发 | 存到哪 |
|---|---|---|
| 离开校准页 | 页面 `switch_page` → `autosave_calibration` | 当前选中的存档（空 = 默认存档槽） |
| 切换存档 / 新建存档（应用前） | 页面 `on_cal_archive_change` / `create_cal_archive` | 切换前那份（两条命令按发送顺序处理） |
| 关窗 / 收进托盘 | 页面 `visibilitychange` / `pagehide`（best-effort） | 当前选中的存档 |
| 引擎退出（托盘退出 / Ctrl+C / 重启 / 装更新 / SteamVR 自动退出） | 引擎 `flush_calibration()` | 当前选中的存档 |

明确**不**自动保存的：`reload_calibration`（用户就是要以磁盘为准）、
`delete_calibration_profile`（文件马上删）、`import_calibration`（马上被文件内容覆盖）。

### 2. 退出兜底必须在引擎侧

关窗就释放 WebView2，页面那条 autosave 不保证发得出去；`/api/quit` 也不经过页面。
所以 `IpcServer::flush_calibration()` 在 `cmd_run` 的主循环结束、`engine.stop()` **之前**
调用一次（此时 applier 还活着，profile 是最新那份）：没有改动（`profile == saved_profile_`）
就不写盘；写失败只 `FGB_WARN`，不拦住退出。

页面那三条（切页/切存档/关窗）是"让用户不用等退出"，引擎这条才是"一定不会白做"。

### 3. 自动保存不轮转 `.bak`

`save_profile_atomic` / `save_calibration_archive` 增加 `rotate_backup` 参数，自动保存与退出兜底
传 `false`。`.bak` 保住"上一次手动保存前的样子"——自动保存如果也轮转，用户拖错之后
唯一能回退的副本就变成了刚刚那个错的状态。

手动「保存」仍然轮转 `.bak`，语义不变。

### 4. 选中的存档不存在时，自动保存必须失败

自动保存是"顺手"发生的，绝不能顺手创建文件：存到一份已经被删掉的存档上，等于
让删掉的东西过一会儿自己回来了（还会和 [ADR-0054](0054-default-calibration-archive-slot.md) §6
的"删完切回默认存档"打架）。所以先按展示名确认存档还在，不在就报"存档不存在"。

### 5. 界面：留「保存」按钮，去掉「未保存」标记与三处确认

- 红点（`#cal-dirty`）删掉：自动保存之后它几乎恒为 false，留着只会误导；
- `calibration.leave_confirm` / `archive.switch_confirm` / `reload_confirm` 三条确认一起删；
- 「保存」保留：它现在表示"立刻落盘并给我一个确认"，也是手动轮转 `.bak` 的唯一入口；
- `dirty` 字段仍在 `calibration` 消息里（探针与排障用），只是页面不再画它。

## 验证

- IPC 探针 `probe_calibration_profiles.py`：
  ① 没有改动时 `autosave_calibration` 不写盘（槽位 mtime 不变）；
  ② 有改动时写进当前存档，且 `.bak` 的 mtime **不变**（没被轮转）；
  ③ 存到不存在的存档名 → 报"存档不存在"，存档目录里没有凭空多出文件；
  ④ 改一条形状后直接 `quit`，引擎退出后槽位文件里已经是那条改动（退出兜底）。
- UI 探针 `probe_calibration_ui.py`：切换存档不弹框、先发 `autosave_calibration`（带旧存档名）
  再发 `apply_calibration_profile`；离开校准页发 `autosave_calibration`（带当前存档名）；
  工具条里没有 `#cal-dirty`。
- 单测：`save_profile_atomic` 的 `rotate_backup=false` 分支随存档用例覆盖。

## 不采用的做法

| 做法 | 不用的原因 |
|---|---|
| 每次改动（60 ms）就写盘 | 拖动期间每秒十几次写两份文件；`.bak` 变成"一秒前"，回退失去意义 |
| 空闲 1.5 s 就落盘（连续自动保存） | 写盘仍跟着拖动节奏走；用户在外部手改 ini 会被悄悄覆盖；本次只做离散事件，日后要加再单开一条 |
| 只在退出时保存 | 切页/切存档的确认弹窗还得留着；引擎被强杀时仍然全丢 |
| 去掉「保存」按钮，完全自动 | 用户失去"确实存下来了"的显式反馈，也没有手动轮转 `.bak` 的入口 |
| 自动保存写入 `.bak` | 见 §3：会把唯一的回退副本冲成刚出错的状态 |

## 已知限制

- 崩溃 / 任务管理器强杀 / 断电不在覆盖范围内：只有离散事件之间的改动会丢（最多一次会话）。
- 页面 `visibilitychange`/`pagehide` 是 best-effort：WebView2 被直接销毁时可能发不出去，
  最终仍由引擎退出兜底。
- 自动保存后，用户在外部手改 `calibration-default.ini` / 存档文件会被下一次落盘覆盖；
  「重新加载」是唯一的"以磁盘为准"入口（现在不再弹确认，点了就读盘）。
- 自动保存与手动保存写的是同一份文件，`saved_profile_` 因此几乎恒等于内存：
  「保存」按钮在正常情况下是幂等的（内容是同一套），但仍会轮转 `.bak`。
