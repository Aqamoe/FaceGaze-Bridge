# ADR-0050 · 校准档案的导入与导出

- 状态：**已实施**（2026-12-04）
- 影响：`src/params/calibration.*`（`import_profile_file`）、`src/web/ipc.*`
  （`export_calibration` / `import_calibration` + 异步文件对话框 + `calibration_file` 消息）、
  `ui/`（校准页工具条两个按钮 + 三语文案）、`tests/test_calibration.cpp`、
  `tools/probe_calibration_profiles.py`、`tools/probe_calibration_ui.py`
- 关系：沿用 [ADR-0049](0049-named-calibration-archives.md) 的文件格式与
  `save_profile_atomic()`；对话框与异步结果沿用 [ADR-0028](0028-crash-dumps-and-diagnostics.md)
  的"后台做完再推一条消息"与模块安装包选择（`start_picker`）的线程模型

## 问题

命名存档（ADR-0049）解决了"同一个人多套校准"，但存档只活在
`%LOCALAPPDATA%\FaceGazeBridge\calibration-profiles\` 里：

- 换机器、重装系统、给别人调好一套再发过去，都要用户自己去那个隐藏目录拷文件；
- 教人调参时想说"先用我这份底稿"，只能靠描述 lo/hi；
- 调之前想留一份"确认可用"的备份，得先新建一个存档，存档列表会越堆越长。

本质需求是**跨机器、跨人的一份校准**，也就是一个用户能自由放置的文件。

## 决定

### 1. 导出/导入的就是存档格式，不新增第二套格式

导出 = 把当前内存里这套档案按 `save_profile` 写出去，导入 = `load_profile` 读回来。
不发明"导出专用格式"：存档已经是稳定、可手改、带注释的 ini，
多一套格式就多一份解析器和一处会漂移的兼容逻辑。

选中命名存档时导出会额外写 `[profile] name=`，文件在别的机器上导入后
`load_profile` 能读出这个名字（当前实现只用于提示与展示，不自动建档）。
导出取的是**内存里这一套**，包含还没点「保存」的改动——用户看到什么就该导出什么。

### 2. 对话框在引擎侧弹，页面不碰文件系统

页面是 `http://127.0.0.1:<port>` 加载的，`<input type=file>` 与 Blob 下载在
WebView2 里都要另配下载目录与权限，还会把"文件到底存哪了"变成浏览器的行为。
所以按钮只发命令，`GetSaveFileNameW` / `GetOpenFileNameW` 由引擎弹，
和手动安装模块包（`start_picker`）走同一条路。

对话框是模态阻塞的，因此：

- 在后台线程弹，结果由 `pump()` 里的 `poll_calibration_dialog()` 取回，
  和诊断包、SteamVR 操作同一种"后台做完，主循环统一广播"的模式
  （`WsServer` 不是线程安全的，跨线程 send 会把帧写乱）；
- 同一时间只允许一个对话框，第二个命令直接拒绝并说明原因；
- 用户取消不弹提示——主动关掉的对话框不需要被通知一次。

### 3. IPC

| 方向 | 消息 | 说明 |
|---|---|---|
| UI→ | `export_calibration`（可选 `path`、`profile`） | 有 `path` 时同步写文件（探针/脚本用），否则弹保存对话框 |
| UI→ | `import_calibration`（可选 `path`、`profile`） | 有 `path` 时同步导入，否则弹打开对话框 |
| →UI | `calibration_file`（`action=export\|import`、`ok`、`path`、`profile`、`error`） | 对话框关闭后的唯一结果出口 |
| →UI | `calibration` / `calibration_profiles` | 导入成功后照常广播，页面不用自己猜状态 |

`ack` 对"要弹对话框"的情况只回一句"请选择导出位置…"，因为真正的结果要等用户选完。

### 4. 导入 = 应用 + 保存，写哪里跟「保存」一致

导入不是"读进内存等用户点保存"：

1. 先按文件做校验（见 §5）；
2. 选中命名存档时先把这套写进该存档（`.bak` 留旧内容）；
3. 写 `calibration.ini` 并 `set_profile()` 热加载。

理由与 ADR-0049 §4 相同：写盘失败就保持现状，不出现"界面换了、重启又回去了"；
而"选中的存档就是保存目标"已经是这个页面的既有语义，导入不该另立一套。

### 5. 不是档案的文件一律拒绝

`import_profile_file()` 比启动时的 `load_profile` 严：

- 不存在 / 空文件 / 超过 1 MiB → 直接失败（一份档案是十几 KB）；
- 一行都读不懂（没有 `[eye]` / `[shapes]` 可识别内容）→ 失败。

导入是用户手选的文件，**读成"零个形状"再热加载等于静默清空校准**，
这比报错难查得多。启动档案仍用宽容的 `load_profile`：那份文件是程序自己写的，
坏掉时我们要尽量救回来，而不是拒绝启动。

### 6. 界面

校准页工具条里加「导入…」「导出…」两个 ghost 按钮（`data-i18n-title` 说明用途），
排在一起、导入在左（先选源、再选目标，和读写的先后一致）；同一次改版里移除了
「恢复默认」按钮（见 [ADR-0049](0049-named-calibration-archives.md) 的变更说明），
工具条仍然一行放得下。三语文案齐全。失败用 `show_toast(..., "error")` 显示服务端的
人话原因，成功在 toast 里带完整路径——用户下一步就是去资源管理器里找它。

## 验证

```
单测：导出→导入逐字段相等（含自定义曲线与 `[profile] name`）；
      不存在/空/别的 ini（只有 [outputs]）都被拒且 error 非空
IPC 探针：导出到显式 path → 文件里有 JawOpen 与 name → 恢复默认 → 导入 →
          /api/calibration 回读 lo/hi → 非校准文件与不存在文件被拒
UI 探针：两个按钮在工具条里且可用；点导出发 export_calibration（profile 为空）、
          toast 带路径；点导入发 import_calibration
```

## 不采用的做法

| 做法 | 不用的原因 |
|---|---|
| 导出成一个新格式（JSON/zip） | 多一套解析器与兼容分支；ini 已经能手改、能进存档 |
| 导出到固定目录再打开资源管理器 | 用户还要自己找文件、改名、拷走；对话框只多一次点击 |
| 页面用 `<input type=file>` + Blob 下载 | WebView2 的下载目录与权限是浏览器的行为，用户找不到文件；页面也不该碰文件系统 |
| 导入只改内存，等用户点保存 | 与「应用存档」不一致，且用户很容易以为导完就已经生效 |
| 导入时按文件名新建一个存档 | 名字冲突与清洗规则（ADR-0049 §2）会把一件小事变成一堆选择；要留档请先新建再导入 |
| 严格的 ini schema 校验（拒绝未知键） | 手改档案、旧版本档案都会因此失效；只要求"读得出一点内容" |

## 已知限制

- 不含注视圆盘标定（`gaze.ini`）、滤波与输出设置——和存档一样只管这份校准。
- 导入会覆盖当前档案（上一版在 `calibration.ini.bak`）；导出到已存在的文件也会留 `.bak`。
- 对话框只在 Windows 上弹；其它平台命令直接按"取消"处理（本项目只发 Windows 包）。
