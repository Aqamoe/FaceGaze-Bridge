# ADR-0053 · 记住校准页选中的存档

- 状态：**已实施**（2026-12-04）
- 日期：2026-12-04
- 修订：[ADR-0049](0049-named-calibration-archives.md) §6「列表里不记当前存档」。
  那一条拒绝的是 `active`（此刻的内容等于哪份存档）；本 ADR 记的是 `selected`
  （下拉停在哪儿、保存写回哪份文件），两者不是一回事
- 影响：`src/config/settings.*`、`src/web/ipc.*`、`ui/app.js`、
  `tools/probe_calibration_profiles.py`、`tests/test_outputs.cpp`、`docs/09-user-guide.md`

## 问题

每次打开软件，校准页的存档下拉都停在「默认存档」，而上次明明选的是某份命名存档。

原因是选中状态只活在下拉所在的页面会话里。应用存档做的事是"把存档内容写进
`calibration.ini` 并热加载"（[ADR-0049](0049-named-calibration-archives.md) §4），
写进去的内容不带任何来源标记，页面重启后没有任何依据能推断出它来自哪一份存档。

用户看到的是：切到「夜间」存档、调了滑杆、保存、关掉再打开——下拉写「默认存档」，
但 `calibration.ini` 里的内容又确实是那套夜间参数。于是很自然会怀疑"我的选择没保存"，
接着在这份"默认存档"上再保存一次，把它当成默认档案继续用。内容没错，标注错了，
而这种错会让下一次操作选错目标。

（[ADR-0052](0052-release-webview-when-hidden.md) 之后界面关掉就放掉 WebView2，
页面状态本来也不跨会话，所以不能靠页面自己记。）

## 决定

### 1. `settings.ini` 新增 `[calibration] archive = <存档名>`

只记"上次选中的是哪一份"，即**保存/重新加载的目标**；不记"当前内容等于谁"
（那是 `active`，§ADR-0049 §6 拒绝的字段，现在仍然不提供）。

名字就是存档的展示名，可以带中文/空格；空 = 默认存档。

### 2. 写与清的时机

| 动作 | 写什么 |
|---|---|
| `apply_calibration_profile`（下拉选中即应用） | 该存档名 |
| `create_calibration_profile`（新建即选中） | 新存档名 |
| `save_calibration` 带 `profile`（保存回命名存档） | 该存档名 |
| `import_calibration` 带 `profile`（导入到命名存档） | 该存档名 |
| `reload_calibration`（下拉选回「默认存档」） | 清空 |
| `delete_calibration_profile` 删的正是记住的那份 | 清空 |

写盘失败只记一条 `FGB_WARN`，不影响"已应用"的回执：选存档本身已经生效，把写不成
设置文件说成失败，只会让用户重试一个已经成功的动作。

### 3. `calibration_profiles` 增加 `selected`

只在清单里确实存在这个名字时才给——存档被外部删掉后，服务端不该再指一个不存在的项，
界面收到空串就退回「默认存档」。选中项变化也广播一次，多个页面/探针连上来时下拉一致。

### 4. 界面只在首条清单里采用 `selected`

`cal_selected_ready` 置位后不再接受广播里的 `selected`：之后的选择是用户在本页做的动作，
不能被随后的广播抢回去（保存/应用都会触发清单广播）。

## 为什么落在 settings.ini，而不是页面本地存储

- 界面关掉就放掉 WebView2（[ADR-0052](0052-release-webview-when-hidden.md)），
  页面上下文每次显示都是新的，`localStorage` 解决不了"这次会话之外"；
- 引擎是界面的唯一事实来源（[AGENT.md](../../AGENT.md) §2.1），探针/脚本也走同一条
  `calibration_profiles` 消息——记在服务端，页面、探针、多窗口看到的是同一个值；
- `settings.ini` 本来就是"没有保存按钮的那些设置"的落盘处，语义一致。

## 验证

- 单测 `settings_roundtrip_keeps_ui_values`：`calibration_archive`（含中文）写入并读回，
  整份 `EngineSettings` 比较相等；
- IPC 探针 `probe_calibration_profiles.py`：初始 `selected` 为空 → 应用存档后推回
  `selected=NAME` → 两份存档删光后 `selected` 回到空；
- 重启校验（临时把 `LOCALAPPDATA` 指到临时目录）：新建存档 → 结束引擎 → 再启动，
  首条 `calibration_profiles` 的 `selected` 仍是该存档名。

## 不采用的做法

| 做法 | 不用的原因 |
|---|---|
| 页面 `localStorage` | 关窗即放 WebView2，页面本地状态不跨会话；探针也读不到 |
| 从 `calibration.ini` 内容反推 | 存档内容与启动档案逐字段相同，分不出"来自哪份"；改过滑杆后更无从推断 |
| 提供 `active`（内容等于哪份存档） | [ADR-0049](0049-named-calibration-archives.md) §6 的理由仍成立：88 条滑杆一动就漂移 |
| 认存档目录里"最近修改"的那份 | 复制/备份文件也会刷新时间；最近改过 ≠ 上次选中 |

## 已知限制

- 记住的是名字：存档被外部改名后，下拉退回「默认存档」（过滤器兜住，不会指向不存在的文件）。
- 它表示**保存目标**，不表示内容来源：换了机器或手工替换 `calibration.ini` 后，
  下拉仍然显示上次记住的存档名。
