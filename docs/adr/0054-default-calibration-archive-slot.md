# ADR-0054 · 「默认存档」拥有自己的文件

- 状态：**已实施**（2026-12-05）
- 日期：2026-12-05
- 修订：[ADR-0049](0049-named-calibration-archives.md) §3/§4 的"当前档案就是一个存档槽"：
  槽位仍然存在，但不再等同于 `calibration.ini`；那一份降级为**启动镜像**
- 影响：`src/params/calibration.*`、`src/web/ipc.*`、`src/base/diagnostics.cpp`、
  `ui/app.js`、`tests/test_calibration.cpp`、`tools/probe_calibration_profiles.py`、
  `tools/probe_calibration_ui.py`、`docs/09-user-guide.md`

## 问题

[ADR-0049](0049-named-calibration-archives.md) 把下拉里的「当前档案」直接当成 `calibration.ini`，
而应用/新建任何命名存档都会把那份存档的内容写进 `calibration.ini`（§4，为了"重启后仍是这一套"）。
两条放在一起，等于**每次切换或新建存档，默认存档的调校就被抹掉**，只剩上一版在 `.bak` 里。

实测的触发路径（用户反馈）：

1. 一直在「默认存档」里调好了一套校准，保存过；
2. 下拉里点「新建：默认参数…」，输入名字回车；
3. 新建的存档是"全透传"（ADR-0049 §3 的约定），它被立刻应用 → `calibration.ini` 变成全透传；
4. 默认存档那套调校随之丢失，而下拉还停在「默认存档」上（见下），
   于是页面显示的是"默认存档 + 全部默认值"，看起来就是"我的默认存档被重置了"。

同一次操作里还叠着第二个 bug：新建后**下拉没有停在新存档上**。
`create_calibration_profile` 的 `ack` 比 `calibration_profiles` 广播先到，
页面在 `ack` 里把选中项设成新名字，紧接着的 `render_cal_archive()` 发现
"这个名字还不在清单里"，就按"存档被删掉"的规则把选中项退回空串；
等广播到达时 `cal_selected_ready` 已经置位，`selected` 不再被采用——于是永远停在默认存档。
两条 bug 合起来才是用户看到的那一幕。

## 决定

### 1. 默认存档的内容放在自己的文件里

```
<启动档案所在目录>\<启动档案主名>-default.ini
例：%LOCALAPPDATA%\FaceGazeBridge\calibration-default.ini
```

`params::calibration_default_slot_path()` 由启动档案路径推导，所以 `--calibration` 指到
临时目录时槽位自动跟着走，探针不会碰到用户的 `%LOCALAPPDATA%`。整个推导只走
`std::filesystem::path` 的宽字符接口，不经过窄字符串（中文用户名，[ADR-0027](0027-named-output-profiles.md)）。

### 2. `calibration.ini` 降级为启动镜像

引擎启动仍然只读 `calibration.ini`（[ADR-0021](0021-calibration-workbench-3d-preview.md)），
它永远是"这次生效的那一套"的副本：应用/新建命名存档、保存、导入都还会写它。
区别只在于——**写它不再等于改默认存档**。

| 动作 | 默认存档槽 | `calibration.ini`（镜像） |
|---|---|---|
| `save_calibration` 不带 `profile`（保存默认存档） | 写 | 写 |
| `import_calibration` 不带 `profile`（导入到默认存档） | 写 | 写 |
| `reload_calibration`（下拉选回默认存档） | 读 | 写 |
| `delete_calibration_profile`（删的是选中的那份） | 读 | 写 |
| `apply_calibration_profile`（切到命名存档） | 不动 | 写 |
| `create_calibration_profile`（新建并应用） | 不动 | 写 |
| `save_calibration` / `import_calibration` 带 `profile` | 不动 | 写 |

顺序都是"先写用户以为的那个文件（存档/槽位），再写镜像"：前者失败就整体失败，
不留下两个文件内容不一致。

### 3. 启动时补齐槽位

老用户只有 `calibration.ini`，它那一套就是用户眼里的默认存档：`IpcServer::start()` 里
若槽位文件不存在，就把 `calibration.ini` 读出来写一份过去（读不出来时用内存里那套）。
**已存在就不动**——槽位是默认存档唯一的权威副本，启动时覆盖等于每次重启都回滚。

### 4. 界面：新建即选中，且不在"清单还没到"的空窗里退回默认存档

`ack` → `calibration_profiles` 之间有一个确定的空窗（服务端先回 ack，再广播清单）。
页面新增 `cal_selected_pending`：记住刚新建的名字，让下拉先把这一项**临时挂进选项表**，
`select.value` 才落得到它身上；清单一到就以服务端列表为准（在不在里面都算有结论）。
`cal_selected_pending` 只在这段空窗里有效，不参与保存/应用命令。

### 5. `calibration_profiles` 增加 `default_path`

选中「默认存档」时，工具条路径行显示的是**槽位文件**，不是镜像：
否则用户以为自己在改 `calibration.ini`，实际生效的是另一份。

### 6. 删掉"正在编辑的那份存档"= 一次切回默认存档

删除存档之后下拉里没有这一项了，界面会退回「默认存档」。但删文件不清内存，
就成了"显示默认存档、跑的是已删存档的参数"——而且这时按「保存」会把那份已删存档的
内容写进默认存档槽，直接覆盖用户真正的默认存档（实测反馈的同一个坑的第二段）。

所以 `delete_calibration_profile` 删的正是 `settings.calibration_archive` 记着的那份时，
删完立刻走一次"切回默认存档"：读槽位 → 写镜像 → 热加载（`apply_calib_default_slot()`，
`reload_calibration` 用的是同一个函数），并把选中项清空。删的是别的存档则什么都不动
（当前校准不该被换掉）。删除确认文案也跟着改了：原来说"当前生效的校准不受影响"，
现在明确"会切回默认存档"。

## 验证

- 单测 `calibration_default_slot_sits_next_to_the_startup_profile`：槽位与启动档案同目录、
  同主名加 `-default`，中文主名走 `path` 拼接，空启动档案时没有槽位；
- IPC 探针 `probe_calibration_profiles.py`（新增段落，直接复现用户路径）：
  默认存档存一套 0.20/0.90 → 新建"默认参数"存档（形状全透传）→ 清单里 `selected` 是新名字
  → `reload_calibration` 切回默认存档，`JawOpen` 仍是 0.20/0.90；
  另有一段专测删除：默认存档改成 0.30/0.85 → 切到命名存档（0.12/0.78）→ 删掉它 →
  内存与镜像都回到 0.30/0.85、`selected` 清空 → 再删另一份（不是选中的）时当前校准不变；
- UI 探针 `probe_calibration_ui.py`：mock 按真实顺序回 `ack` 再回清单，断言下拉停在
  「新建 副本」、路径行跟着切到 `<名字>.ini`；另断言默认存档时路径行显示
  `calibration-default.ini`。

## 不采用的做法

| 做法 | 不用的原因 |
|---|---|
| 把默认存档也放进存档目录（当一份普通存档） | 存档清单里会多一条不可删除/不可重命名的系统项，删除、改名、外部拷入的语义全要特判 |
| 应用命名存档时不写 `calibration.ini`，启动时按 `settings.calibration_archive` 加载对应存档 | 启动档不再可信，诊断包/外部脚本/`--calibration` 读到的是旧的；且 `settings.ini` 写失败就"界面换了、重启又回去了"，正是 ADR-0049 §4 要避免的 |
| 切走时先备份 `calibration.ini` 到 `.prev`，切回来再覆盖回去 | 只有一个槽位，拷入/导入/多点操作会互相踩；本质还是要一份"默认存档的正本"，不如直接给它一个文件 |
| 只修 UI 选中（修 bug 2，不动 bug 1） | 默认存档的调校仍然会在新建/切换时被抹掉，只是"看不到跟踪点"——更糟 |
| 新建不带 `source=default` 的存档时不应用（只落盘） | 与应用其它存档的行为不一致；界面显示"选中某存档"而引擎跑着另一套，下次保存就把别人的内容写进新存档 |

## 已知限制

- 升级后第一次启动，槽位取自当时的 `calibration.ini`。如果用户上次停在某份命名存档上，
  那份内容早已覆盖了镜像——此时"默认存档"只能恢复到那份存档的拷贝，原始默认存档已经丢了
  （旧版行为，无法追溯）。
- `calibration.ini` 由"默认存档 + 各命名存档"共同书写，仍然只保留最近一版的 `.bak`：
  它是镜像，不是历史。
- 槽位文件与启动档案同目录：把 `--calibration` 指到别人的目录里会顺手生成 `<主名>-default.ini`。
