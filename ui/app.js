// FaceGaze Bridge 控制面板。
//
// 与引擎的唯一通道是 WebSocket（/ws），消息格式见 src/web/ipc.cpp：
//   hello   {protocol, version, port}
//   catalog {names[], sent[], count}   参数名表，连接建立时发一次
//   status  {...指标, filter{...}}      10 Hz
//   params  {values[]}                 10 Hz，与 catalog 顺序一一对应
//   calibration {shapes[], eye, dirty}  连接时 / 任何校准改动后
//   preview {raw[], out[], eye, seq}   30 Hz，只在校准页打开时推
//   log     {level, tag, message}
//   ack     {command, ok, error?}      命令回执
//
// 页面不引框架、不打包：改一行 CSS 刷新就能看到。等 UI 复杂到需要构建时再上 TS/Vite，
// 现在引一套构建链只会让"改个滑杆"变成"先 npm i"。
"use strict";

const $ = (id) => document.getElementById(id);

// 外壳（FaceGaze Bridge.exe）的 WebView2 消息桥（ADR-0051）。
//
// 页面上的命令全都走 WebSocket，而 WebSocket 是引擎开的——引擎一退出这条路就断了，
// 所以"重启引擎"按钮在断线时永远发不出去。这个桥不经过 HTTP，引擎死了它还在，
// 是断线自救的唯一通道。纯浏览器打开页面时它是 undefined，功能自动降级为提示。
const shell = (window.chrome && window.chrome.webview) ? window.chrome.webview : null;

function shell_post(command) {
  if (!shell) {
    return false;
  }
  try {
    shell.postMessage(command);
    return true;
  } catch (error) {
    return false;
  }
}

let toast_timer = null;
function show_toast(text, kind) {
  const node = $("toast");
  node.textContent = text;
  node.className = "toast" + (kind === "error" ? " error" : "");
  node.hidden = false;
  clearTimeout(toast_timer);
  toast_timer = setTimeout(() => {
    node.hidden = true;
  }, 4200);
}

let modal_resolve = null;
let modal_prompt = false; // 当前这层弹窗是不是"要一段文字"，决定 close_modal 的返回值
function ask_confirm({ title, message, confirmText, danger = true }) {
  return new Promise((resolve) => {
    if (modal_resolve) {
      modal_resolve(false); // 连续触发时先取消上一个，避免 Promise 悬空
    }
    modal_resolve = resolve;
    modal_prompt = false;
    $("modal-input").hidden = true;
    $("modal-title").textContent = title || t("common.confirm");
    $("modal-message").textContent = message || "";
    $("modal-ok").textContent = confirmText || t("common.confirm");
    $("modal-cancel").textContent = t("common.cancel");
    $("modal-ok").className = "btn" + (danger ? " danger" : "");
    $("modal").hidden = false;
    requestAnimationFrame(() => $("modal-ok").focus());
  });
}

// 需要输入一段文字时用这个（例如给新存档命名）：取消返回 null，确认返回去掉首尾空白的文本。
// 为什么不做成浏览器 prompt：项目规则禁止 window.prompt，而且它挡不住"输入为空"这种状态，
// 这里把空输入也交回调用方，由它决定提示什么。
function ask_prompt({ title, message, placeholder = "", value = "" }) {
  return new Promise((resolve) => {
    if (modal_resolve) {
      modal_resolve(false);
    }
    modal_resolve = resolve;
    modal_prompt = true;
    const input = $("modal-input");
    input.hidden = false;
    input.value = value;
    input.placeholder = placeholder;
    $("modal-title").textContent = title || t("common.confirm");
    $("modal-message").textContent = message || "";
    $("modal-ok").textContent = t("common.confirm");
    $("modal-cancel").textContent = t("common.cancel");
    $("modal-ok").className = "btn";
    $("modal").hidden = false;
    requestAnimationFrame(() => {
      input.focus();
      input.select();
    });
  });
}

function close_modal(result) {
  const wants_text = modal_prompt;
  modal_prompt = false;
  $("modal-input").hidden = true;
  if (!modal_resolve) {
    $("modal").hidden = true;
    return;
  }
  $("modal").hidden = true;
  const resolve = modal_resolve;
  modal_resolve = null;
  resolve(wants_text ? (result === true ? ($("modal-input").value || "").trim() : null) : result);
}

let restart_timer = null;
function set_restarting(active) {
  const banner = $("restart-banner");
  banner.hidden = !active;
  clearTimeout(restart_timer);
  if (active) {
    restart_timer = setTimeout(() => {
      banner.hidden = true;
    }, 30000);
  }
}

// ---------- 本地化 ----------
//
// 文案在 ui/i18n.js，这里只做查表与"缺键回落到中文"。
// 语言记在 localStorage：WebView2 的用户数据目录会保留，所以选过一次就一直生效。
const DICTS = window.FGB_I18N || { zh: {} };
const LANGS = window.FGB_LANGS || [{ code: "zh", label: "简体中文" }];
const FALLBACK_LANG = "zh";

let lang = initial_lang();

function initial_lang() {
  const stored = localStorage.getItem("fgb.lang");
  if (stored && DICTS[stored]) {
    return stored;
  }
  const nav = (navigator.language || "zh").toLowerCase();
  let guess = "en";
  if (nav.startsWith("zh")) {
    guess = "zh";
  } else if (nav.startsWith("ja")) {
    guess = "ja";
  }
  return DICTS[guess] ? guess : FALLBACK_LANG;
}

function t(key, vars) {
  let text = (DICTS[lang] || {})[key];
  if (text === undefined) {
    if (lang !== FALLBACK_LANG) {
      console.warn(`[i18n] ${lang} 缺少文案: ${key}`);
    }
    text = (DICTS[FALLBACK_LANG] || {})[key];
  }
  if (text === undefined) {
    return key;
  }
  if (vars) {
    for (const [name, value] of Object.entries(vars)) {
      text = text.split(`{${name}}`).join(String(value));
    }
  }
  return text;
}

function locale_tag() {
  return lang === "zh" ? "zh-CN" : lang === "ja" ? "ja-JP" : "en-US";
}

// 静态文案走 data-i18n；动态文案在各 render_* 里用 t()。
function apply_l10n() {
  document.documentElement.lang = lang;
  document.querySelectorAll("[data-i18n]").forEach((node) => {
    node.textContent = t(node.dataset.i18n);
  });
  document.querySelectorAll("[data-i18n-placeholder]").forEach((node) => {
    node.placeholder = t(node.dataset.i18nPlaceholder);
  });
  document.querySelectorAll("[data-i18n-title]").forEach((node) => {
    node.title = t(node.dataset.i18nTitle);
  });
  document.querySelectorAll("[data-i18n-aria-label]").forEach((node) => {
    node.setAttribute("aria-label", t(node.dataset.i18nAriaLabel));
  });
  $("brand-version").textContent = state.version ? `v${state.version}` : t("app.subtitle");
  $("about-version").textContent = state.version ? `v${state.version}` : "—";

  // 页面标题、pill、模块卡片等都是动态生成的，切语言后要重画一遍
  update_page_header();
  if (state.status) {
    render_status(state.status);
  }
  // 预设下拉的「自定义」是构建时写进去的，切语言要重建一次
  if (state.output_profiles) {
    render_output_profiles();
  }
  // 存档下拉的选项文案（默认存档/新建/删除）是动态生成的，切语言要重建一次
  render_cal_archive();
  // 开关状态上挂着翻译文案（默认开启/已关闭），切语言时即使没连引擎也要刷新
  sync_output_form();
  if (state.view === "modules" && state.modules) {
    render_modules();
  }
  if (state.view === "library") {
    render_library();
  }
  if (state.view === "calibration") {
    render_calibration();
  }
  // 参数卡片的说明是数据表里的中文/英文，切语言要就地换掉
  refresh_param_descs();
  if (state.view === "settings") {
    render_steamvr();
  }
  update_face_ui();
  if (state.view === "logs") {
    rerender_logs();
  }
  set_link(state.connected ? true : null, state.connected ? t("link.connected") : t("link.connecting"));
}

function set_lang(code) {
  if (!DICTS[code]) {
    return;
  }
  lang = code;
  localStorage.setItem("fgb.lang", code);
  apply_l10n();
  // 下拉框自己也要跟上，否则从代码/探针切换后界面会显示"选的是中文"
  const select = $("lang");
  if (select) {
    select.value = code;
  }
  // 提示条的按钮文案是 JS 填的（随状态变），data-i18n 管不到，得重画一次
  render_update();
  render_pause_button();
}

const state = {
  connected: false,
  // 暂停状态只认服务端 status 里的 paused：页面自己记一份会在重连、多窗口时打架
  paused: false,
  version: "",
  names: [],
  sent: [],
  values: [],
  cells: [],
  mini: [],
  logs: [],
  modules: null,
  library: null,
  calibration: null,
  preview: null,
  cal_rows: [],
  cal_groups: [],
  cal_wide_index: -1,   // EyeWideLeft 在协议顺序里的下标，眼睑预测要用
  cal_wide_index_r: -1, // EyeWideRight
  split_pairs: load_split_pairs(), // 被拆成左右两张卡的基名集合
  cal_curves_sig: "",
  cal_preview_on: false,
  // 注视卡片：临时看标定前的原始点。只在"有原始点 + 已校准"时可用，
  // 换档案或断开重连都会回到校准后——这个状态不该悄悄跨会话存活。
  gaze_raw: false,
  gaze_profile_seen: -1,
  // 上一帧"完整"的注视 + 时刻：模块保持旧帧时管道会短暂判过期，
  // 那几十毫秒不值得把整张卡片重排一次
  gaze_last_good: null,
  gaze_last_msg: null,
  gaze_good_at: 0,
  gaze_holding: false,
  gaze_note_until: 0,
  gaze_note_ms: 0,
  shape_labels: null,   // ui/shapes.json：协议名 → 人话名称/分组/说明
  shape_labels_pending: false,
  param_desc: null,     // ui/param_desc.json：非基础参数的说明（基础 88 个回落到 shapes.json）
  param_desc_pending: false,
  curve_pop: null,      // 曲线编辑浮层（单例，打开时指向某一行）
  steamvr: null,
  steamvr_busy: false,
  face_map: null,
  face_mode: "idle", // idle | loading | 3d | 2d | error
  face_error: "",
  face_loading: false,
  face_renderer: null,
  face_fallback: null,
  face_selected: null,      // 选中行的形状名列表（合并卡两个）；null = 没选
  face_mirror: load_cal_mirror(), // 3D/2D 模型左右镜像，默认开
  import_selection: new Set(),
  expanded_modules: new Set(),
  expanded_library: new Set(),
  library_tab: "native",
  restarting: false,
  modules_synced: false,     // 本次连接是否已收到过 modules：首帧只当基线，不弹重启提示
  restart_prompted: false,   // 这轮"配置≠运行态"是否已经弹过窗，避免每条 modules 消息都弹
  outputs_dirty: false,
  pending_outputs_restart: false,
  vrss: null,
  gaze_calib: null,
  vrss_dirty: false,
  pending_vrss_restart: false,
  pending_vrss_run: false,
  output_profiles: { profiles: [], active: "", dir: "" },
  profile_pending: null, // {action, name}：ack 回来时用本地化文案提示
  calibration_profiles: { profiles: [], paths: [], dir: "", default_path: "", available: false },
  cal_selected: "",          // 当前编辑的存档名；空串 = 默认存档（calibration-default.ini）
  cal_selected_prev: "",     // 切换/应用失败时退回上一个选择
  cal_selected_ready: false, // 是否已经采用过服务端记住的选中存档（只在首条清单时一次）
  // 刚新建、清单广播还没到的那一份。ack 比 calibration_profiles 先到，
  // 这时列表里还没有新名字，不认这一项就会把它当成"存档被删了"退回默认存档
  cal_selected_pending: "",
  cal_profile_pending: null, // {action, name}：存档操作 ack 回来时提示
  update_info: null,
  update: null,              // 最近一次 update 快照（引擎是唯一事实来源）
  update_manual: false,      // 这次检查是用户点的：失败要说话，自动检查失败就安静
  update_dismissed: false,   // 点了「稍后」：本次会话不再显示提示条
  update_tag_seen: "",       // 换到新版本后要重新提醒一次
  status: null,
  gaze: null,
  source_rows: [],
  fps_rows: [],
  channel_pills: [],
  running_rows: [],
  view: "status",
  retry: 0,
  timer: null,
  socket: null,
};

const PAGE_META = {
  status: ["page.status.title", "page.status.sub"],
  modules: ["page.modules.title", "page.modules.sub"],
  library: ["page.library.title", "page.library.sub"],
  params: ["page.params.title", "page.params.sub"],
  calibration: ["page.calibration.title", "page.calibration.sub"],
  output: ["page.output.title", "page.output.sub"],
  vrss: ["page.vrss.title", "page.vrss.sub"],
  logs: ["page.logs.title", "page.logs.sub"],
  settings: ["page.settings.title", "page.settings.sub"],
};


// ---------- WebSocket ----------

function ws_url() {
  const host = location.hostname || "127.0.0.1";
  const port = location.port || "8787";
  return `ws://${host}:${port}/ws`;
}

function connect() {
  clearTimeout(state.timer);
  let socket;
  try {
    socket = new WebSocket(ws_url());
  } catch (error) {
    schedule_reconnect();
    return;
  }
  state.socket = socket;

  socket.onopen = () => {
    state.connected = true;
    state.retry = 0;
    state.restarting = false;
    // 新连接要把重启提示重新对齐：引擎刚从重启里回来时重启提示不能接着弹，
    // 否则"重启了还是不一致"会变成一个自己按自己的循环。
    state.modules_synced = false;
    set_restarting(false);
    set_link(true, t("link.connected"));
    // 引擎重启后新连接是干净的：校准页还开着就重新订阅预览
    if (state.view === "calibration") {
      state.cal_preview_on = false;
      set_cal_preview(true);
    }
    if (state.view === "settings") {
      request_steamvr_refresh();
    }
  };

  socket.onclose = () => {
    state.connected = false;
    // 断线后"看原始"没有意义：重连拿到的可能是另一套档案，回到校准后更安全
    state.gaze_raw = false;
    state.gaze_profile_seen = -1;
    set_link(false, t("link.disconnected"));
    schedule_reconnect();
  };

  socket.onerror = () => {
    if (!state.connected) {
      set_link(null, t("link.failed"));
    }
  };

  socket.onmessage = (event) => {
    let message;
    try {
      message = JSON.parse(event.data);
    } catch (error) {
      return;
    }
    handle(message);
  };
}

function schedule_reconnect() {
  state.retry = Math.min(state.retry + 1, 6);
  const delay = Math.min(400 * Math.pow(1.7, state.retry), 5000);
  clearTimeout(state.timer);
  state.timer = setTimeout(connect, delay);
}

function send(payload) {
  if (state.socket && state.socket.readyState === WebSocket.OPEN) {
    state.socket.send(JSON.stringify(payload));
    return true;
  }
  return false;
}

// 重启引擎：引擎活着就走 WS（它能顺带把运行态收干净），断了就交给外壳去拉。
// 以前这里只有 WS 一条路，于是"引擎已经死了"恰恰是重启命令最发不出去的时候。
function request_restart_engine() {
  if (send({ type: "restart_engine" })) {
    return true;
  }
  return shell_post("restart_engine");
}

function set_link(up, text) {
  const led = $("link-state").querySelector(".led");
  led.className = "led" + (up === true ? " on" : up === false ? " off" : "");
  $("link-text").textContent = text;
  $("link-detail").textContent = ws_url();
  $("s-link").textContent = ws_url();
  // 只有"确认连上"才收起失联条：连都没连上时（null）用户一样需要那个重启入口
  set_engine_bar(up !== true);
}

// 断线提示条：引擎退出后页面还能操作，但所有命令都发不出去。与其让用户对着一堆
// 点了没反应的按钮，不如把"引擎没了、可以从这儿拉起来"直接摆在顶上。
function set_engine_bar(down) {
  const bar = $("engine-bar");
  if (!bar) {
    return;
  }
  bar.hidden = !down;
  const restart = $("eb-restart");
  const log = $("eb-log");
  // 浏览器里没有外壳可叫：与其给一个必然失败的按钮，不如直接说清该怎么办
  if (restart) {
    restart.hidden = !down || !shell;
  }
  if (log) {
    log.hidden = !down || !shell;
  }
  const hint = $("eb-hint");
  if (hint) {
    hint.hidden = !down || !!shell;
  }
}

// 暂停状态以服务端 status 推送为准：重连、多开窗口、托盘改了状态都能对齐
function sync_paused(paused) {
  if (state.paused === paused) {
    return;
  }
  state.paused = paused;
  render_pause_button();
}

function render_pause_button() {
  const btn = $("s-pause");
  if (!btn) {
    return;
  }
  btn.textContent = state.paused ? t("settings.engine.resume") : t("settings.engine.pause");
  // 暂停中给主色：用户过一会儿回来时最可能点的就是"继续追踪"
  btn.className = "btn" + (state.paused ? " primary" : "");
  btn.dataset.paused = state.paused ? "1" : "";
}

function handle(message) {
  switch (message.type) {
    case "hello":
      state.version = message.version || "";
      $("brand-version").textContent = state.version ? `v${state.version}` : t("app.subtitle");
      $("about-version").textContent = state.version ? `v${state.version}` : "—";
      $("u-current").textContent = state.version || "—";
      break;
    case "catalog":
      build_catalog(message.names || [], message.sent || []);
      // 说明表是"锦上添花"：拿不到就只显示参数名，不影响热力图
      ensure_labels_loaded();
      ensure_param_desc_loaded();
      break;
    case "status":
      sync_paused(!!message.paused);
      render_status(message);
      break;
    case "modules":
      prompt_restart_if_needed(message);
      state.modules = message;
      if (state.view === "modules") {
        render_modules();
      } else if (state.view === "library") {
        render_library();
      }
      break;
    case "library": {
      state.library = message;
      // 安装/更新的结果由服务端的 notice 消息广播（下载线程只有它知道成败），
      // 这里不再拿相位变化去猜，免得两处判断各说一套、或者一次装完弹两个 toast。
      if (state.view === "library") {
        render_library();
      }
      break;
    }
    case "notice":
      // 模块删除/安装/更新这类会失败也会耗时的操作，成功失败都要有一句人话提醒
      if (message.message) {
        show_toast(message.message, message.level === "error" ? "error" : undefined);
      }
      break;
    case "params":
      render_params(message.values || []);
      break;
    case "gaze":
      state.gaze = message;
      if (state.view === "status") {
        render_gaze(message);
      }
      break;
    case "calibration":
      state.calibration = message;
      if (state.view === "calibration") {
        render_calibration();
      }
      break;
    case "calibration_profiles":
      state.calibration_profiles = {
        profiles: message.profiles || [],
        paths: message.paths || [],
        dir: message.dir || "",
        default_path: message.default_path || "",
        available: !!message.available,
      };
      // 上次选中的存档由服务端存在 settings.ini 里：首条清单到达时按它初始化下拉，
      // 否则每次打开软件都弹回「默认存档」（内容明明是那份存档的）。
      // 只认第一条：之后的选择是用户在本页做的动作，不能被后续广播抢回去。
      if (!state.cal_selected_ready) {
        state.cal_selected = message.selected || "";
        state.cal_selected_ready = true;
      }
      // 新建时先记下的那个名字只用于"ack 已回、清单未到"这一段：
      // 清单一到就以服务端的列表为准（在不在里面都算有结论）
      state.cal_selected_pending = "";
      render_cal_archive();
      break;
    case "calibration_file":
      // 系统文件对话框是异步的：命令的 ack 只说"请选择…"，真正的结果在这里
      if (message.ok) {
        if (message.action === "import" && message.profile) {
          show_toast(t("calibration.import.done_profile",
            { name: message.profile, path: message.path || "" }));
        } else {
          show_toast(t(message.action === "export"
            ? "calibration.export.done" : "calibration.import.done",
            { path: message.path || "" }));
        }
      } else {
        show_toast(t(message.action === "export"
          ? "calibration.export.failed" : "calibration.import.failed",
          { error: message.error || "?" }), "error");
      }
      break;
    case "preview":
      state.preview = message;
      if (state.view === "calibration") {
        render_preview(message);
      }
      break;
    case "steamvr":
      handle_steamvr(message);
      break;
    case "outputs_profiles":
      state.output_profiles = {
        profiles: message.profiles || [],
        active: message.active || "",
        dir: message.dir || "",
      };
      render_output_profiles();
      break;
    case "vrss":
      state.vrss = message;
      if (state.view === "vrss") {
        render_vrss();
      }
      break;
    case "gaze_calib":
      state.gaze_calib = message;
      render_gaze_calib();
      break;
    case "update":
      apply_update(message);
      break;
    case "diagnostics":
      $("diag-busy").hidden = true;
      $("diag-export").disabled = false;
      if (message.ok) {
        $("diag-path").textContent = message.path || "";
        show_toast(t("settings.diag.done", { path: message.path || "" }));
      } else {
        show_toast(t("settings.diag.failed", { error: message.error || "?" }), "error");
      }
      break;
    case "log":
      push_log(message);
      break;
    case "ack":
      if (message.ok && message.restarting) {
        set_restarting(true);
      }
      if (!message.ok && message.error) {
        // 服务端已经把失败原因写成人话（modules.message）；有就用它，
        // 别把 "delete_module: ..." 这种命令名甩给用户
        show_toast(message.message || `${message.command}: ${message.error}`, "error");
        push_log({ level: "warn", tag: "ui", message: `${message.command}: ${message.error}` });
        if ((message.command || "").includes("steamvr")) {
          state.steamvr_busy = false;
          render_steamvr();
        }
        if (message.command === "set_outputs" || message.command === "apply_output_profile") {
          state.pending_outputs_restart = false;
        }
        if (message.command === "set_vrss") {
          state.pending_vrss_run = false;
        }
        if (message.command === "export_diagnostics") {
          $("diag-busy").hidden = true;
          $("diag-export").disabled = false;
        }
        if (message.command === "check_updates") {
          $("u-busy").hidden = true;
          $("u-check").disabled = false;
        }
        state.profile_pending = null;
        state.cal_profile_pending = null;
        if (message.command === "apply_calibration_profile") {
          // 应用失败时页面里的校准没变：下拉要跟着退回上一个存档，不能停在失败的那个
          state.cal_selected = state.cal_selected_prev || "";
          render_cal_archive();
        }
      } else if (message.command === "set_outputs") {
        set_outputs_dirty(false);
        show_toast(t("output.saved"));
        if (state.pending_outputs_restart) {
          state.pending_outputs_restart = false;
          send({ type: "restart_engine" });
        }
      } else if (message.command === "set_vrss") {
        state.vrss_dirty = false;
        show_toast(t("vrss.settings.saved"));
        if (state.pending_vrss_run) {
          state.pending_vrss_run = false;
          send({ type: "vrss_run" });
        }
        if (state.pending_vrss_restart) {
          state.pending_vrss_restart = false;
          send({ type: "restart_engine" });
        }
      } else if (message.command === "apply_output_profile") {
        set_outputs_dirty(false);
        const pending = state.profile_pending;
        state.profile_pending = null;
        show_toast(t("output.profile.applied", { name: pending ? pending.name : "" }));
        if (state.pending_outputs_restart) {
          state.pending_outputs_restart = false;
          send({ type: "restart_engine" });
        }
      } else if (message.command === "save_output_profile") {
        const pending = state.profile_pending;
        state.profile_pending = null;
        show_toast(t("output.profile.saved", { name: pending ? pending.name : "" }));
        if (pending && state.output_profiles.profiles.includes(pending.name)) {
          $("o-profile-select").value = pending.name;
          refresh_profile_buttons();
        }
      } else if (message.command === "delete_output_profile") {
        const pending = state.profile_pending;
        state.profile_pending = null;
        show_toast(t("output.profile.deleted", { name: pending ? pending.name : "" }));
      } else if (message.command === "save_calibration") {
        const pending = state.cal_profile_pending;
        state.cal_profile_pending = null;
        show_toast(pending && pending.name
          ? t("calibration.saved_to", { name: pending.name })
          : t("calibration.saved"));
      } else if (message.command === "create_calibration_profile") {
        const pending = state.cal_profile_pending;
        state.cal_profile_pending = null;
        if (pending) {
          state.cal_selected = pending.name; // 新建即选中：列表广播随后到
          state.cal_selected_pending = pending.name; // 列表里还没有它，先按名字挂着
        }
        show_toast(t("calibration.archive.created", { name: pending ? pending.name : "" }));
        render_cal_archive();
      } else if (message.command === "apply_calibration_profile") {
        const pending = state.cal_profile_pending;
        state.cal_profile_pending = null;
        show_toast(t("calibration.archive.applied", { name: pending ? pending.name : "" }));
        render_cal_archive();
      } else if (message.command === "delete_calibration_profile") {
        const pending = state.cal_profile_pending;
        state.cal_profile_pending = null;
        state.cal_selected = "";
        show_toast(t("calibration.archive.deleted", { name: pending ? pending.name : "" }));
        render_cal_archive();
      } else if (message.ok && message.message) {
        show_toast(message.message);
        if (message.command === "import_modules") {
          state.import_selection.clear();
        }
      } else if (message.command === "reload_avatar" && message.ok) {
        push_log({ level: "info", tag: "ui", message: t("log.avatar_reloaded") });
      }
      break;
    default:
      break;
  }
}

// ---------- 渲染：状态 ----------

function fmt_vec(v, digits) {
  return `(${v.map((x) => Number(x).toFixed(digits)).join(",")})`;
}

// 逐眼一行：来源给的是 2D 点就显示点，否则显示方向 + 该眼自己的俯仰/偏航。
// 为什么优先点：只做 2D 眼追的模块（如 PICO Connect 私有通道）没有方向模型，
// 方向字段是模块填的占位 -Z，照着显示会让两眼看起来完全一样，把真正的差别藏起来。
function fmt_eye(valid, dir, pitch, yaw, point, in_viewport) {
  if (!valid) {
    return "—";
  }
  if (point) {
    // in_viewport = 已在该眼视口坐标系（模块声明，或 FGB 拟合后 = calibrated）；
    // 否则是来源自己的原始坐标，带 ~ 区分。只认字面 "viewport" 会把校准后的点标成原始。
    const mark = in_viewport ? "2D" : "2D~";
    return `${mark} (${Number(point[0]).toFixed(2)},${Number(point[1]).toFixed(2)})`;
  }
  if (!dir) {
    return "—";
  }
  const text = fmt_vec(dir, 2);
  if (pitch === undefined || pitch === null || yaw === undefined || yaw === null) {
    return text; // 旧引擎只有方向，角度缺字段时不要显示假的 0.0°
  }
  return `${text} ${Number(pitch).toFixed(1)}°/${Number(yaw).toFixed(1)}°`;
}

// 逐眼来源：不同源或时间差 > 50 ms 时标黄，这类情况合并方向会悄悄偏一边
function eye_source_text(gaze) {
  const id = (v) => (Number(v) > 0 ? `#${Number(v)}` : "—");
  const age = (ts) => {
    const delta = Number(gaze.ts_ns) - Number(ts || 0);
    return gaze.ts_ns && ts && delta > 0 ? Math.round(delta / 1e6) : 0;
  };
  return (
    `L ${id(gaze.left_source)} ${age(gaze.left_capture_ts_ns)} ms / ` +
    `R ${id(gaze.right_source)} ${age(gaze.right_capture_ts_ns)} ms`
  );
}

// 有 2D 点就按来源的屏幕坐标画（[0,1]，原点左上），否则按俯仰/偏航映射。
// 两种坐标不能混着比：点没有角度，角度也反推不出点（缺 FOV/内参）。
function place_gaze_dot(el, valid, pitch, yaw, point) {
  if (!valid) {
    el.hidden = true;
    return;
  }
  let x;
  let y;
  if (point) {
    x = Number(point[0]) * 100;
    y = Number(point[1]) * 100;
  } else if (pitch !== undefined && pitch !== null && yaw !== undefined && yaw !== null) {
    x = 50 + (Number(yaw) / 30) * 50;
    y = 50 - (Number(pitch) / 20) * 50;
  } else {
    el.hidden = true;
    return;
  }
  el.style.left = `${Math.max(0, Math.min(100, x))}%`;
  el.style.top = `${Math.max(0, Math.min(100, y))}%`;
  el.hidden = false;
}

// 点空间：说清"这个点是哪来的"。校准后必须带上档案版本与残差——
// 排障时第一个问题就是"这套映射准不准"，答案只有残差能给。
// raw_mode 时改报"标定前"，否则界面上写校准后、数字却是原始值，截图会骗人。
function gaze_point_space_text(gaze, has_point, raw_mode) {
  if (!has_point) {
    return "—";
  }
  if (raw_mode) {
    return t("status.gaze.space.raw", { version: Number(gaze.profile_version || 0) });
  }
  if (gaze.point_space === "calibrated") {
    let text = t("status.gaze.space.calibrated", { version: Number(gaze.profile_version || 0) });
    const residual = Number(gaze.residual);
    if (Number.isFinite(residual) && residual >= 0) {
      text += " · " + t("status.gaze.residual", { value: `${(residual * 100).toFixed(2)}%` });
    }
    return text;
  }
  return gaze.point_space === "viewport"
    ? t("status.gaze.space.viewport")
    : t("status.gaze.space.source");
}

// 方向空间：点型来源没有角度模型，方向就只能报"不适用"——
// 硬把它说成"未标定"会让用户以为调一调还能对上。
function gaze_dir_space_text(gaze, has_dir, has_point) {
  if (!has_dir) {
    return has_point ? t("status.gaze.dir.unused") : "—";
  }
  return gaze.dir_space === "calibrated"
    ? t("status.gaze.dir.calibrated")
    : t("status.gaze.dir.source");
}

// 一帧的"可显示要素"：判断这一帧是不是比上一帧少了东西（有点→没点、校准→未校准）
function gaze_summary(gaze) {
  if (!gaze) {
    return { any: false, point: false, space: "source", version: 0 };
  }
  const left = gaze.left_point_valid === undefined
    ? !!gaze.point2d_valid : !!gaze.left_point_valid;
  const right = gaze.right_point_valid === undefined
    ? !!gaze.point2d_valid : !!gaze.right_point_valid;
  return {
    any: !!gaze.valid || left || right,
    point: left || right,
    space: gaze.point_space || "source",
    version: Number(gaze.profile_version || 0),
  };
}

// 模块"保持上一帧"时，管道会按 50 ms 判过期：那几十毫秒里 point_space 从
// calibrated 掉回 source、profile_version 归零，整张卡跟着重排——看起来就是闪。
// 缺口短就沿用上一帧并在提示行标出来；超过这个时长就老实显示掉线后的样子。
const GAZE_HOLD_MS = 600;
// 几十毫秒的保持值根本不变，为它弹一行黄字只会闪眼；提示出现后也要留一会儿。
const GAZE_NOTE_MIN_MS = 250;
const GAZE_NOTE_KEEP_MS = 1200;

function render_gaze(gaze, held_ms) {
  if (held_ms === undefined) {
    const now = performance.now();
    const cur = gaze_summary(gaze);
    const prev = state.gaze_last_good;
    const degraded = !!prev && (!cur.any ||
      (prev.point && !cur.point) ||
      (prev.space === "calibrated" && cur.space !== "calibrated"));
    const gap = prev ? now - state.gaze_good_at : 0;
    if (prev && degraded && gap < GAZE_HOLD_MS) {
      state.gaze_holding = true;
      return render_gaze(state.gaze_last_msg, gap);
    }
    if (state.gaze_holding) {
      // 保持刚结束。只有数据真的回来时才说"已恢复"——停摆期间说恢复是撒谎，
      // 那种情况交给下面的 nodata 分支报真实原因。
      state.gaze_holding = false;
      if (cur.any && gap >= GAZE_NOTE_MIN_MS) {
        state.gaze_note_ms = Math.round(gap);
        state.gaze_note_until = now + GAZE_NOTE_KEEP_MS;
      }
    }
    if (cur.any) {
      state.gaze_last_good = cur;
      state.gaze_last_msg = gaze;
      state.gaze_good_at = now;
    }
    held_ms = 0;
  }
  // valid = 有可用的合并方向；2D 点是否有效是另一件事（2D-only 源 valid 为假）
  const has_dir = !!(gaze && gaze.valid);
  const eye_point = (side) => {
    if (!gaze) {
      return false;
    }
    const per_eye = gaze[`${side}_point_valid`];
    return per_eye === undefined ? !!gaze.point2d_valid : !!per_eye; // 旧引擎只有全局位
  };
  const left_point = eye_point("left");
  const right_point = eye_point("right");
  const has_point = left_point || right_point;
  // 旧引擎没有 point_space 字段：当时约定就是"由来源定义"，按原始坐标处理更安全。
  // calibrated 也是视口坐标（ADR-0042：非 source 即可用），不能再当成原始点。
  const point_space = (gaze && gaze.point_space) || "source";
  const point_viewport = point_space !== "source";
  // 换档案（或第一次拿到档案）就退出"看原始"。掉线那几帧 version 会归零，
  // 那不是换档案，别拿它当复位条件——否则眨眼两次就把人踢回校准后。
  const profile_version = Number((gaze && gaze.profile_version) || 0);
  if (profile_version > 0 && profile_version !== state.gaze_profile_seen) {
    state.gaze_profile_seen = profile_version;
    state.gaze_raw = false;
  }
  // 只有"来源空间的点被映射过"才留得住原始值：模块声明的视口点、角度来源都没有
  // 标定前坐标，硬造一个对照只会骗人。
  const raw_ok = !!(has_point && gaze && gaze.raw_point_valid &&
    point_space === "calibrated");
  if (!raw_ok) {
    state.gaze_raw = false;
  }
  const raw_mode = raw_ok && state.gaze_raw;
  const left_pt = raw_mode
    ? (left_point ? gaze.raw_left_point : null)
    : (left_point ? gaze.left_point_2d : null);
  const right_pt = raw_mode
    ? (right_point ? gaze.raw_right_point : null)
    : (right_point ? gaze.right_point_2d : null);
  const has_data = has_dir || has_point;
  const left_dir = has_dir && !!gaze.left_valid;
  const right_dir = has_dir && !!gaze.right_valid;
  const left_valid = left_dir || left_point;
  const right_valid = right_dir || right_point;

  $("g-dir").textContent = has_dir
    ? `(${gaze.dir_local.map((v) => Number(v).toFixed(2)).join(", ")})`
    : "—";
  $("g-eye-left").textContent = fmt_eye(
    left_valid, left_dir ? gaze.left_dir_local : null,
    gaze && gaze.left_pitch_deg, gaze && gaze.left_yaw_deg,
    left_pt, raw_mode ? false : point_viewport);
  $("g-eye-right").textContent = fmt_eye(
    right_valid, right_dir ? gaze.right_dir_local : null,
    gaze && gaze.right_pitch_deg, gaze && gaze.right_yaw_deg,
    right_pt, raw_mode ? false : point_viewport);
  $("g-pitch-yaw").textContent = has_dir
    ? `${Number(gaze.pitch_deg).toFixed(1)}° / ${Number(gaze.yaw_deg).toFixed(1)}°`
    : "—";
  $("g-vergence").textContent = has_dir && gaze.vergence_distance > 0
    ? `${Number(gaze.vergence_distance).toFixed(2)} m`
    : "—";
  // 没有方向就没有扫视/注视可算：只有 2D 点时显示 —，而不是"无眼追"或"注视中"
  $("g-fixation").textContent = has_dir
    ? (gaze.fixation
        ? t("status.gaze.fixating", { ms: Math.round(gaze.fixation_ms || 0) })
        : t("status.gaze.saccade_state"))
    : (has_point ? "—" : t("status.gaze.none"));
  $("g-saccade").textContent = has_dir
    ? `${Number(gaze.saccade_vel_deg_s || 0).toFixed(0)} °/s`
    : "—";
  $("g-confidence").textContent = has_data
    ? `${Math.round((gaze.confidence || 0) * 100)}%`
    : "—";
  $("g-source").textContent = has_data
    ? `${gaze.source ? display_source(gaze.source) : t("status.gaze.eye_fallback")} · ` +
      `${Math.round(gaze.source_age_ms || 0)} ms`
    : "—";
  const eye_source = $("g-eye-source");
  eye_source.textContent = has_data ? eye_source_text(gaze) : "—";
  eye_source.classList.toggle(
    "warn",
    has_data &&
      (Number(gaze.left_source || 0) !== Number(gaze.right_source || 0) ||
        Math.abs(
          Number(gaze.left_capture_ts_ns || 0) - Number(gaze.right_capture_ts_ns || 0)) >
          50 * 1e6));
  $("g-head").textContent = gaze && gaze.head_pose
    ? `p (${gaze.head_pose.p.map((v) => Number(v).toFixed(2)).join(", ")})`
    : "—";

  // 口径两行：点能校准不代表方向能校准，两行分开写才说得清"哪半是标准的"
  const point_space_el = $("g-point-space");
  point_space_el.textContent = gaze_point_space_text(gaze, has_point, raw_mode);
  point_space_el.classList.toggle(
    "warn", has_point && (raw_mode || point_space === "source"));
  // 点状态：传感器贴边被冻结时，点会"不动"——不说出来会被当成标定坏了
  const point_state_el = $("g-point-state");
  const saturated = !!(has_point && gaze && gaze.saturated);
  point_state_el.textContent = !has_point
    ? "—"
    : (saturated ? t("status.gaze.sat.frozen") : t("status.gaze.sat.ok"));
  point_state_el.classList.toggle("warn", saturated);
  // 「看原始」只在真有标定前坐标时出现；没有的时候藏起来，不给假入口
  const raw_toggle = $("g-raw-toggle");
  raw_toggle.hidden = !raw_ok;
  if (raw_ok) {
    raw_toggle.textContent = raw_mode
      ? t("status.gaze.raw.back")
      : t("status.gaze.raw.show");
    raw_toggle.setAttribute("aria-pressed", raw_mode ? "true" : "false");
  }
  const dir_space_el = $("g-dir-space");
  dir_space_el.textContent = gaze_dir_space_text(gaze, has_dir, has_point);
  // 点已校准而方向没有：这正是"看起来标定好了、第三方读方向还是偏"的来源
  dir_space_el.classList.toggle(
    "warn", has_dir && point_space === "calibrated" && gaze.dir_space !== "calibrated");

  // 一行解释：先说"这一帧是保持的"，再说没数据的原因，最后是缺几何。
  // 几十毫秒的保持值没变，写一行字只会闪眼：低于阈值完全不提。
  // 提了就至少留 GAZE_NOTE_KEEP_MS，并且换成过去式——保持结束后还能说"正在暂停"就是撒谎。
  const note = $("g-note");
  const note_now = performance.now();
  let note_text = "";
  if (held_ms >= GAZE_NOTE_MIN_MS) {
    state.gaze_note_ms = Math.round(held_ms);
    state.gaze_note_until = note_now + GAZE_NOTE_KEEP_MS;
    note_text = t("status.gaze.hold", { ms: state.gaze_note_ms });
  } else if (note_now < state.gaze_note_until) {
    note_text = t("status.gaze.hold.ended", { ms: state.gaze_note_ms });
  } else if (!has_data && gaze && gaze.nodata && gaze.nodata !== "none") {
    if (gaze.nodata === "no_source") {
      note_text = t("status.gaze.nodata.no_source");
    } else if (gaze.nodata === "no_direction") {
      note_text = t("status.gaze.nodata.no_direction");
    } else if (gaze.nodata === "stale") {
      note_text = t("status.gaze.nodata.stale", {
        ms: Math.round(Number(gaze.nodata_age_ms || 0)),
      });
    }
  } else if (gaze && gaze.geometry_missing) {
    note_text = t("status.gaze.note.geometry");
  }
  // 这一行常驻占位（CSS 给高度，空时也用不换行空格撑住行盒），只换文字不切换
  // hidden——否则它出现/消失时会把下面的说明整体往下挤一次。
  note.textContent = note_text || "\u00A0";

  place_gaze_dot($("g-dot-left"), left_valid,
    gaze && gaze.left_pitch_deg, gaze && gaze.left_yaw_deg, left_pt);
  place_gaze_dot($("g-dot-right"), right_valid,
    gaze && gaze.right_pitch_deg, gaze && gaze.right_yaw_deg, right_pt);
  // 空心 = 正在看标定前的位置，别让截图上的实心点被误当成实际输出
  $("g-dot-left").classList.toggle("raw", raw_mode);
  $("g-dot-right").classList.toggle("raw", raw_mode);
}

function sync_output_form() {
  const vrchat = $("o-vrchat-on").checked;
  const vmc = $("o-vmc-on").checked;
  const shm = $("o-shm-on").checked;
  const ws = $("o-ws-on").checked;
  const udp = $("o-udp-on").checked;
  const openvr = $("o-openvr-on").checked;
  $("o-vrchat").disabled = !vrchat;
  $("o-params-mode").disabled = !vrchat;
  $("o-eye-mode").disabled = !vrchat;
  $("o-vmc-target").disabled = !vmc;
  $("o-shm-name").disabled = !shm;
  $("o-ws-port").disabled = !ws;
  $("o-ws-rate").disabled = !ws;
  $("o-ws-all").disabled = !ws;
  $("o-udp-target").disabled = !udp;
  $("o-udp-rate").disabled = !udp;
  $("o-openvr-rate").disabled = !openvr;
  // 关闭的通道整卡变暗，配置项虽然仍可见，但一眼能看出这路没开
  $("oc-osc").classList.toggle("off", !vrchat);
  $("oc-vmc").classList.toggle("off", !vmc);
  $("oc-shm").classList.toggle("off", !shm);
  $("oc-ws").classList.toggle("off", !ws);
  $("oc-udp").classList.toggle("off", !udp);
  $("oc-openvr").classList.toggle("off", !openvr);

  const osc_state = $("o-vrchat-state");
  osc_state.textContent = vrchat ? t("output.osc.on") : t("output.osc.off");
  osc_state.classList.toggle("on", vrchat);

  // 步进按钮跟随输入框：输入被通道开关禁用时也不能点
  document.querySelectorAll(".num-field").forEach((field) => {
    const input = field.querySelector("input");
    field.querySelectorAll(".num-step").forEach((button) => {
      button.disabled = input.disabled;
    });
  });
}

function set_outputs_dirty(dirty) {
  state.outputs_dirty = dirty;
  $("o-dirty").hidden = !dirty;
}

function apply_outputs(outputs) {
  if (!outputs) {
    return;
  }
  // 用户正在改表单时不要拿 10 Hz 的状态推送覆盖输入
  if (!state.outputs_dirty) {
    $("o-vrchat").value = outputs.vrchat || "";
    // 旧引擎没有这个字段：缺省按开启处理，和引擎默认值一致
    $("o-vrchat-on").checked = outputs.vrchat_enabled !== false;
    $("o-eye-mode").value = outputs.eye_mode || "parameters";
    $("o-params-mode").value = outputs.params_mode || "v2";
    $("o-face-mode").value = outputs.face_mode || "auto";
    $("o-eye-endpoints").value = outputs.eye_endpoints || "auto";
    // 旧引擎没有这个字段：缺省按 eyes 处理，和引擎默认值一致（只读眼睛通道）
    $("o-eye-angles").value = outputs.eye_angles || "eyes";
    $("o-vmc-on").checked = !!outputs.vmc_enabled;
    $("o-vmc-target").value = outputs.vmc_target || "";
    $("o-shm-on").checked = !!outputs.shm_enabled;
    $("o-shm-name").value = outputs.shm_name || "";
    $("o-ws-on").checked = !!outputs.ws_enabled;
    $("o-ws-port").value = outputs.ws_port || 9101;
    $("o-ws-rate").value = outputs.ws_rate ?? 30;
    $("o-ws-all").checked = !!outputs.ws_all;
    $("o-udp-on").checked = !!outputs.udp_enabled;
    $("o-udp-target").value = outputs.udp_target || "";
    $("o-udp-rate").value = outputs.udp_rate ?? 0;
    $("o-openvr-on").checked = !!outputs.openvr_enabled;
    $("o-openvr-rate").value = outputs.openvr_rate ?? 90;
  }
  sync_output_form();
}

function collect_outputs() {
  return {
    type: "set_outputs",
    vrchat: $("o-vrchat").value.trim(),
    vrchat_enabled: $("o-vrchat-on").checked,
    eye_mode: $("o-eye-mode").value,
    params_mode: $("o-params-mode").value,
    face_mode: $("o-face-mode").value,
    eye_endpoints: $("o-eye-endpoints").value,
    eye_angles: $("o-eye-angles").value,
    vmc_enabled: $("o-vmc-on").checked,
    vmc_target: $("o-vmc-target").value.trim(),
    shm_enabled: $("o-shm-on").checked,
    shm_name: $("o-shm-name").value.trim(),
    ws_enabled: $("o-ws-on").checked,
    ws_port: Number($("o-ws-port").value),
    ws_rate: Number($("o-ws-rate").value),
    ws_all: $("o-ws-all").checked,
    udp_enabled: $("o-udp-on").checked,
    udp_target: $("o-udp-target").value.trim(),
    udp_rate: Number($("o-udp-rate").value),
    openvr_enabled: $("o-openvr-on").checked,
    openvr_rate: Number($("o-openvr-rate").value),
  };
}

function save_outputs(restart) {
  state.pending_outputs_restart = !!restart;
  set_outputs_dirty(true);
  send(collect_outputs());
}

// ---------- VRSS 可变速率超采样 ----------

const VRSS_STEPS = ["env", "driver", "driver_audit", "admin", "provider", "vrchat", "verify"];

function render_vrss_steps(steps) {
  const host = $("v-steps");
  host.innerHTML = "";
  const by_id = new Map((steps || []).map((step) => [step.id, step]));
  for (const id of VRSS_STEPS) {
    const step = by_id.get(id) || { state: "pending", detail: "" };
    const row = document.createElement("div");
    row.className = `v-step ${step.state}`;
    const dot = document.createElement("i");
    dot.className = "v-dot";
    const text = document.createElement("div");
    text.className = "v-step-text";
    const title = document.createElement("b");
    title.textContent = t(`vrss.step.${id}`);
    const detail = document.createElement("span");
    detail.textContent = step.detail || t(`vrss.step_state.${step.state}`);
    text.append(title, detail);
    row.append(dot, text);
    host.append(row);
  }
}

// 档案一行：版本 + 分支 + **标定时生效的角度粗调**。
// 最后一项让"过期"变成可核对的事实：把这里的数字和上面四行滑杆对一眼就知道差在哪，
// 不用凭一句黄字猜"到底哪个参数被动了"。
function gaze_profile_line(data) {
  const base = `v${data.profile_version} · ${data.source_kind || "—"}`;
  const saved = data.eye_trim_saved;
  if (!saved || !saved.known) {
    return base; // 旧档案没记指纹：不显示粗调，免得编造一个"当时的值"
  }
  if (!saved.active) {
    return `${base} · ${t("calibration.dot.trim_off")}`;
  }
  const gain = `${Number(saved.gain_x).toFixed(2)}/${Number(saved.gain_y).toFixed(2)}`;
  const center = `${Number(saved.center_x).toFixed(1)}/${Number(saved.center_y).toFixed(1)}`;
  return `${base} · ${t("calibration.dot.trim_saved", { gain, center })}`;
}

function render_gaze_calib() {
  const data = state.gaze_calib;
  if (!data) {
    return;
  }
  const running = data.state === "running";
  const start = $("cal-dot-start");
  const cancel = $("cal-dot-cancel");
  if (start) {
    start.disabled = running;
  }
  if (cancel) {
    cancel.disabled = !running;
  }
  $("cal-dot-state").textContent = t(`calibration.dot.state.${data.state || "idle"}`);
  const total = data.target_count || 13;
  const done = data.done || 0;
  $("cal-dot-progress").textContent = running
    ? `${done}/${total} · ${data.samples || 0}/${(data.samples || 0) + (data.needed || 0)}`
    : `${done}/${total}`;
  const residual = Number(data.residual);
  $("cal-dot-residual").textContent =
    Number.isFinite(residual) && residual >= 0
      ? `${(residual * 100).toFixed(2)}%`
      : "—";
  $("cal-dot-profile").textContent = data.ready
    ? gaze_profile_line(data)
    : t("calibration.dot.no_profile");
  const span = $("cal-dot-span");
  if (span) {
    // 标定进行中不让改：点位已经摆过、样本也在采，换了会让这一轮对不上
    if (running) {
      span.disabled = true;
    } else {
      span.disabled = false;
      if (document.activeElement !== span) {
        span.value = data.span === "narrow" ? "narrow" : "wide";
      }
    }
  }
  $("cal-dot-message").textContent = data.message || "";

  const probe_button = $("cal-dot-probe");
  if (probe_button) {
    probe_button.textContent = data.probe_active
      ? t("calibration.dot.probe_stop")
      : t("calibration.dot.probe");
    probe_button.disabled = running;
  }
  const probe_message = $("cal-dot-probe-message");
  if (probe_message) {
    probe_message.textContent = data.probe_active ? data.probe_message || "" : "";
  }
  // 角度粗调在标定后被改过：仿射不会报错、只会悄悄偏，所以必须明说
  const trim_hint = $("cal-dot-trim");
  if (trim_hint) {
    trim_hint.hidden = data.eye_trim !== "stale";
  }
}

function vrss_bool(value) {
  return value ? t("vrss.status.yes") : t("vrss.status.no");
}

function render_vrss() {
  const vrss = state.vrss || {};
  $("v-state").textContent = t(`vrss.state.${vrss.state || "off"}`);
  render_vrss_steps(vrss.steps || []);
  $("v-error").textContent = vrss.last_error || "";

  const driver = vrss.driver || {};
  if (driver.supported) {
    $("v-driver-status").textContent = `${driver.version || ""} · ${driver.contract || ""}`;
  } else if (driver.nvidia) {
    $("v-driver-status").textContent = t("vrss.status.driver_unsupported");
  } else {
    $("v-driver-status").textContent = t("vrss.status.driver_missing");
  }

  const setup = vrss.setup || {};
  $("v-setup-status").textContent =
    `SteamVR ${vrss_bool(setup.steamvr)} · ` +
    `${t("vrss.status.geometry")} ${vrss_bool(setup.geometry)} · ` +
    `${t("vrss.status.admin")} ${vrss_bool(setup.admin)} · ` +
    `VRChat ${vrss_bool(setup.vrchat_running)}`;

  const provider = vrss.provider || {};
  const sink = vrss.sink || {};
  // 发出的包数与"为什么没发"必须一起显示：只有 sent 会让人以为在跑。
  const sink_bits = [];
  if (sink.messages !== undefined) {
    sink_bits.push(`sink ${sink.messages || 0}`);
  }
  if (sink.message && sink.reason !== "ok") {
    sink_bits.push(sink.message);
  }
  $("v-provider-status").textContent =
    `${provider.registered ? t("vrss.status.registered") : t("vrss.status.unregistered")} · ` +
    `consumer ${provider.consumer_count || 0} · sent ${provider.sent || 0} · ` +
    `failures ${provider.submit_failures || 0}` +
    (sink_bits.length ? ` · ${sink_bits.join(" · ")}` : "");

  // 持久身份：有没有写、是不是我们写的、要不要重启 Steam。
  // 这三件事少一件，用户看到的就是"consumer 一直是 0"却不知道下一步做什么。
  const identity = vrss.identity || {};
  const identity_bits = [];
  if (!vrss.persist_identity) {
    identity_bits.push(t("vrss.identity.off"));
  } else if (!identity.set) {
    identity_bits.push(t("vrss.identity.unset"));
  } else {
    const hex = (value) => `0x${Number(value || 0).toString(16).toUpperCase()}`;
    identity_bits.push(
      `${identity.ours ? t("vrss.identity.ours") : t("vrss.identity.foreign")} ` +
      `${hex(identity.vendor)}:${hex(identity.product)}`);
    if (identity.steam_restart_required) {
      identity_bits.push(t("vrss.identity.restart_steam"));
    }
  }
  if (identity.source) {
    identity_bits.push(identity.source);
  }
  $("v-identity-status").textContent = identity_bits.join(" · ");

  const area_detail = vrss.area_detail || "";
  $("v-area-status").textContent =
    `${vrss.calibration?.area ?? 10}% · ` +
    t(`vrss.area_state.${vrss.area_state || "idle"}`) +
    (area_detail ? `（${area_detail}）` : "");

  if (!state.vrss_dirty) {
    const calibration = vrss.calibration || {};
    $("v-enabled").checked = !!vrss.enabled;
    $("v-port").value = calibration.port || 5556;
    $("v-rate").value = calibration.rate || 90;
    $("v-auto").checked = !!calibration.auto_launch_vrchat;
    $("v-auto-start").checked = !!vrss.auto_start;
    $("v-persist").checked = vrss.persist_identity !== false;
    $("v-area").value = calibration.area ?? 10;
    $("v-area-number").value = Math.round($("v-area").value);
    $("v-area-value").textContent = `${Math.round($("v-area").value)}%`;
    // 进度条（--fill）只在 input 事件里重画，程序化赋值不会触发事件。
    // 不补这一句，每次打开页面都会看到"滑块在 8%，蓝色却画到一半"。
    paint_range($("v-area"));
    // 默认 0.5/0.5：驱动侧 1 = 一个视口宽，而 NDC 按半宽算，正好差 2 倍。
    sync_slider("v-xgain", calibration.x_gain ?? 0.5, 2);
    sync_slider("v-ygain", calibration.y_gain ?? 0.5, 2);
    sync_slider("v-xoffset", calibration.x_offset ?? 0, 2);
    // 标定生效后这四条仍然生效，但含义变成"显示侧微调"：注尺寸换算由档案负责，
    // 它们只补驱动把区域放偏/放大的那一层。文案在 hint 里说清楚，不做硬性禁用。
    const calib_note = $("v-calib-note");
    if (calib_note) {
      calib_note.hidden = vrss.point_space !== "calibrated";
    }
    sync_slider("v-yoffset", calibration.y_offset ?? 0, 2);
    sync_slider("v-stereo", calibration.stereo_offset ?? 0, 3);
    $("v-yinvert").checked = !!calibration.y_invert;
    $("v-allow-source").checked = !!calibration.allow_source_points;
  }
}

function set_vrss_dirty(dirty) {
  state.vrss_dirty = dirty;
}

function collect_vrss() {
  return {
    type: "set_vrss",
    enabled: $("v-enabled").checked,
    port: Number($("v-port").value),
    rate: Number($("v-rate").value),
    auto_launch_vrchat: $("v-auto").checked,
    auto_start: $("v-auto-start").checked,
    persist_identity: $("v-persist").checked,
    area: Number($("v-area").value),
    x_gain: Number($("v-xgain").value),
    y_gain: Number($("v-ygain").value),
    x_offset: Number($("v-xoffset").value),
    y_offset: Number($("v-yoffset").value),
    stereo_offset: Number($("v-stereo").value),
    y_invert: $("v-yinvert").checked,
    allow_source_points: $("v-allow-source").checked,
  };
}

function save_vrss(restart) {
  state.pending_vrss_restart = !!restart;
  set_vrss_dirty(true);
  send(collect_vrss());
}

function run_vrss() {
  // 一键启用应该真的能用：没勾启用时先把开关打开保存，再发流程命令。
  if (!$("v-enabled").checked) {
    $("v-enabled").checked = true;
    state.pending_vrss_run = true;
    set_vrss_dirty(true);
    send(collect_vrss());
    return;
  }
  send({ type: "vrss_run" });
}

function reset_vrss_gain() {
  // 恢复默认 = 真机对齐过的那一套：增益 0.5（驱动侧 2 倍换算）、中心偏移 0、
  // Y 轴反向保持关闭（方向由代码统一处理）。回到 1.0 等于把区域放大一倍。
  for (const [id, value] of [["v-xgain", 0.5], ["v-ygain", 0.5], ["v-xoffset", 0],
                             ["v-yoffset", 0], ["v-stereo", 0]]) {
    $(id).value = value;
    paint_range($(id));
    $(`${id}-v`).textContent = Number(value).toFixed(id === "v-stereo" ? 3 : 2);
  }
  $("v-yinvert").checked = false;
  save_vrss(true);
}

function apply_vrss_area() {
  send({ type: "set_vrss_area", percent: Number($("v-area").value) });
}

function sync_vrss_area(source) {
  let value = Number(source.value);
  if (!Number.isFinite(value)) {
    value = 10;
  }
  value = Math.min(50, Math.max(1, Math.round(value)));
  $("v-area").value = value;
  $("v-area-number").value = value;
  $("v-area-value").textContent = `${value}%`;
  paint_range($("v-area"));
  set_vrss_dirty(true);
}

// ---------- 输出预设 ----------

function refresh_profile_buttons() {
  const name = $("o-profile-select").value;
  $("o-profile-delete").disabled = !name;
  $("o-profile-apply").disabled = !name;
}

function render_output_profiles() {
  const select = $("o-profile-select");
  const had_options = select.options.length > 0;
  const keep = select.value;
  const profiles = state.output_profiles.profiles || [];
  const active = state.output_profiles.active || "";

  select.innerHTML = "";
  const custom = document.createElement("option");
  custom.value = "";
  custom.textContent = t("output.profile.custom");
  select.appendChild(custom);
  for (const name of profiles) {
    const option = document.createElement("option");
    option.value = name;
    option.textContent = name;
    select.appendChild(option);
  }

  if (had_options && (keep === "" || profiles.includes(keep))) {
    select.value = keep;
  } else if (active && profiles.includes(active)) {
    select.value = active;
  } else {
    select.value = "";
  }
  select.title = state.output_profiles.dir || "";
  refresh_profile_buttons();
}

function save_output_profile() {
  const name = $("o-profile-name").value.trim();
  if (!name) {
    show_toast(t("output.profile.name_required"), "error");
    $("o-profile-name").focus();
    return;
  }
  state.profile_pending = { action: "save", name };
  const payload = collect_outputs();
  payload.type = "save_output_profile";
  payload.name = name;
  send(payload);
}

async function apply_output_profile() {
  const name = $("o-profile-select").value;
  if (!name) {
    show_toast(t("output.profile.pick"), "error");
    return;
  }
  if (!(await ask_confirm({
    title: t("output.profile.apply"),
    message: t("output.profile.apply_confirm", { name }),
    danger: false,
  }))) {
    return;
  }
  state.profile_pending = { action: "apply", name };
  state.pending_outputs_restart = true;
  set_outputs_dirty(true);
  send({ type: "apply_output_profile", name });
}

async function delete_output_profile() {
  const name = $("o-profile-select").value;
  if (!name) {
    show_toast(t("output.profile.pick"), "error");
    return;
  }
  if (!(await ask_confirm({
    title: t("output.profile.delete"),
    message: t("output.profile.delete_confirm", { name }),
    danger: true,
  }))) {
    return;
  }
  state.profile_pending = { action: "delete", name };
  send({ type: "delete_output_profile", name });
}

// 顶栏：左边只说"几路输入"，右边按通道各一颗（表情 / 眼追 / 注视 / 头姿）。
// 以前左边把每个模块名拼出来，三四个模块就占掉半行；右边只有一颗写着眼追
// 输出模式（那是保存的配置，永远不变），既挤又看不出哪一路没数据。
function render_topbar(status) {
  const sources = status.sources || [];
  const pill_source = $("pill-source");
  pill_source.textContent =
    `${t("pill.input")} · ${t("pill.input.count", { count: sources.length })}`;
  pill_source.title = status.source || "";
  pill_source.className = "pill" + (status.source_ok ? " accent" : "");

  const group = $("pill-channels");
  if (!group) {
    return;
  }
  if (!state.channel_pills || state.channel_pills.length !== ROLE_KEYS.length) {
    group.textContent = "";
    state.channel_pills = ROLE_KEYS.map((key) => {
      const label = t(`channel.${key}`);
      const pill = el("span", "pill chan", label);
      group.append(pill);
      return { key, label, pill };
    });
  }

  for (const item of state.channel_pills) {
    const label = t(`channel.${item.key}`);
    if (item.label !== label) {
      // 切语言后不用重建 DOM：下一帧顺手把标签换掉
      item.label = label;
      item.pill.textContent = label;
    }
    const live = sources.find((source) => source[item.key] && source.fresh);
    const provided = sources.find((source) => source[`has_${item.key}`]);
    const feed = live ? live.name : (provided ? provided.name : "");
    item.pill.className = "pill chan" + (live ? " accent" : "");
    item.pill.title = live
      ? t("pill.chan.live", { channel: label, source: display_source(feed) })
      : (feed
          ? t("pill.chan.stale", { channel: label, source: display_source(feed) })
          : t("pill.chan.none", { channel: label }));
  }
}

function render_status(status) {
  state.status = status; // 留给调试与探针读最新一帧
  apply_outputs(status.outputs);
  $("m-frames").textContent = fmt_int(status.frames_in);
  $("m-ticks").textContent = fmt_int(status.ticks);
  $("m-late").textContent = fmt_int(status.late_ticks);
  const work = status.tick_work || {};
  const fmt_us = (value) => {
    const us = Number(value || 0);
    return us >= 1000 ? `${(us / 1000).toFixed(2)} ms` : `${us.toFixed(us < 10 ? 1 : 0)} µs`;
  };
  $("p-tick").textContent = work.samples ? fmt_us(work.avg_us) : "—";
  $("p-p95").textContent = work.samples ? fmt_us(work.p95_us) : "—";
  const process = status.process || {};
  $("p-cpu").textContent = process.cpu_percent === undefined
    ? "—" : `${Number(process.cpu_percent).toFixed(0)}%`;
  $("p-mem").textContent = process.working_set_mb === undefined
    ? "—" : `${Number(process.working_set_mb).toFixed(1)} MB`;
  $("p-handles").textContent = process.handles === undefined ? "—" : fmt_int(process.handles);
  $("p-resumes").textContent = fmt_int(status.resumes || 0);
  $("m-messages").textContent = fmt_int(status.messages);
  $("m-bytes").textContent = ((status.bytes || 0) / 1024).toFixed(1);

  render_topbar(status);

  $("a-name").textContent = status.avatar_name || t("status.avatar.missing");
  $("a-id").textContent = (status.avatar_id || "—").slice(0, 24);
  $("a-bound").textContent = status.bound_to_avatar
    ? t("status.avatar.bound.avatar")
    : t("status.avatar.bound.prefix");
  $("a-source").textContent = status.avatar_source
    ? t(`status.avatar.source.${status.avatar_source}`)
    : "—";
  $("a-params").textContent = status.face_native
    ? t("status.avatar.params.native")
    : `${status.param_count || 0} / ${status.matched || 0}`;
  $("a-targets").textContent = status.target_count || 0;
  $("a-binary").textContent = status.binary_count || 0;

  $("o-mode").textContent = status.params_mode || "—";
  $("o-eye").textContent = status.eye_mode || "—";
  // 眼动实际走哪条通道：配置只说明"允许什么"，这里显示这一帧真的发了什么
  // （blob 生效会顶掉端点，gaze 也可能因为本帧没有注视通道而回退）
  if (status.eye_blob === undefined) {
    $("o-eye-live").textContent = "—";
    $("o-eye-angle-live").textContent = "—";
  } else {
    const eye_channels = [];
    if (status.eye_blob) eye_channels.push(t("output.eye_live.blob"));
    if (status.eye_params) eye_channels.push(t("output.eye_live.params"));
    if (status.eye_endpoints) eye_channels.push(t("output.eye_live.endpoints"));
    $("o-eye-live").textContent = eye_channels.length
      ? eye_channels.join(" + ")
      : t("output.eye_live.none");
    $("o-eye-angle-live").textContent = status.eye_angles_from_gaze
      ? t("output.eye_angle_live.gaze")
      : (status.eye_gaze_channel
          ? t("output.eye_angle_live.fallback")
          : t("output.eye_angle_live.eyes"));
  }
  // face_mode 是保存的设置，face_native 是这一帧实际走的通道；auto 下两者可能不一样
  $("o-face").textContent = status.face_native
    ? t("output.face.native")
    : (status.face_mode === "auto" && !status.face_native_known
        ? t("output.face.unknown")
        : t("output.face.params"));
  $("o-targets").textContent = status.target_count || 0;
  $("o-matched").textContent = status.face_native
    ? t("output.matched.native")
    : `${status.matched || 0}${t("output.matched.suffix")}`;
  $("o-binary").textContent = status.binary_count || 0;
  const vmc_out = status.vmc_out || {};
  const vmc_state = $("o-vmc");
  vmc_state.textContent = vmc_out.enabled
    ? `${vmc_out.target} · ${fmt_int(vmc_out.messages)}`
    : t("output.vmc.off");
  vmc_state.classList.toggle("on", !!vmc_out.enabled);
  const shm_out = status.shm_out || {};
  const shm_state = $("o-shm");
  shm_state.textContent = shm_out.enabled
    ? `${shm_out.name} · ${fmt_int(shm_out.messages)}`
    : t("output.shm.off");
  shm_state.classList.toggle("on", !!shm_out.enabled);
  const ws_out = status.ws_out || {};
  const ws_broken = !!ws_out.enabled && ws_out.listening === false;
  const ws_state = $("o-ws");
  ws_state.textContent = ws_out.enabled
    ? (ws_broken
        ? `${ws_out.target} · ${t("output.ws.failed")}`
        : `${ws_out.target} · ${fmt_int(ws_out.messages)} · ${ws_out.clients || 0} ${t("output.clients")}`)
    : t("output.ws.off");
  ws_state.classList.toggle("on", !!ws_out.enabled && !ws_broken);
  ws_state.classList.toggle("err", ws_broken);
  const udp_out = status.udp_out || {};
  const udp_state = $("o-udp");
  udp_state.textContent = udp_out.enabled
    ? `${udp_out.target} · ${fmt_int(udp_out.messages)}`
    : t("output.udp.off");
  udp_state.classList.toggle("on", !!udp_out.enabled);
  const ovr_out = status.openvr_out || {};
  const ovr_state = $("o-openvr");
  if (!ovr_out.enabled) {
    ovr_state.textContent = t("output.openvr.off");
    ovr_state.classList.remove("on", "err");
  } else if (ovr_out.reason === "steamvr-not-running") {
    ovr_state.textContent = t("output.openvr.no_steamvr");
    ovr_state.classList.remove("on", "err");
  } else if (ovr_out.reason === "native-gaze-present") {
    ovr_state.textContent = t("output.openvr.native_conflict");
    ovr_state.classList.remove("on", "err");
  } else if (ovr_out.reason === "driver-not-registered") {
    ovr_state.textContent = t("output.openvr.unregistered");
    ovr_state.classList.remove("on");
    ovr_state.classList.add("err");
  } else if (ovr_out.reason === "driver-not-loaded") {
    ovr_state.textContent = t("output.openvr.restart_steamvr");
    ovr_state.classList.remove("on");
    ovr_state.classList.add("err");
  } else if (ovr_out.reason === "hmd-not-attached") {
    ovr_state.textContent = t("output.openvr.no_hmd");
    ovr_state.classList.remove("on", "err");
  } else if (ovr_out.reason === "waiting-gaze" || ovr_out.reason === "stale-gaze") {
    ovr_state.textContent = t("output.openvr.waiting_gaze");
    ovr_state.classList.remove("on", "err");
  } else {
    ovr_state.textContent = `${t("output.openvr.active")} · ${fmt_int(ovr_out.driver_submitted || ovr_out.messages)}`;
    ovr_state.classList.toggle("on", !!ovr_out.active);
    ovr_state.classList.remove("err");
  }
  $("o-openvr-reg").hidden = !!ovr_out.driver_registered;
  $("o-openvr-unreg").hidden = !ovr_out.driver_registered;
  $("c-source").textContent = display_source_list(status.source);
  $("s-clients").textContent = status.clients || 0;
  if (state.gaze) {
    render_gaze(state.gaze);
  }

  render_input_fps(status.sources || []);

  if (state.view === "modules") {
    render_running_modules(status.modules);
    // 实例行的「停止/启动」要跟着实时状态翻转，不能只在 modules 消息时更新
    update_instance_controls();
    // 卡片上的状态 chip 同理：模块跑起来后 modules 消息不会重推
    update_module_chips(status.modules);
  }
  render_sources(status.sources || []);
  render_role_hint();

  // 日志级别：下拉框要显示引擎"真正在用的那一档"。只在用户自己点过之后才更新，
  // 重启或带 --verbose 启动后界面就会和实际级别对不上。
  const level_select = $("s-level");
  if (level_select && status.log_level && document.activeElement !== level_select &&
      [...level_select.options].some((option) => option.value === status.log_level)) {
    level_select.value = status.log_level;
  }

  const filter = status.filter || {};
  const enabled = $("f-enabled");  const cutoff = $("f-cutoff");
  const beta = $("f-beta");
  const available = !!filter.available;

  enabled.disabled = !available;
  cutoff.disabled = !available || !filter.enabled;
  beta.disabled = !available || !filter.enabled;

  if (available) {
    if (document.activeElement !== enabled) {
      enabled.checked = !!filter.enabled;
    }
    if (document.activeElement !== cutoff) {
      cutoff.value = filter.min_cutoff;
    }
    if (document.activeElement !== beta) {
      beta.value = filter.beta;
    }
    $("f-cutoff-v").textContent = Number(cutoff.value).toFixed(1);
    $("f-beta-v").textContent = Number(beta.value).toFixed(2);
    paint_range(cutoff);
    paint_range(beta);
  } else {
    $("f-cutoff-v").textContent = "—";
    $("f-beta-v").textContent = "—";
  }
}

// ---------- 渲染：参数 ----------

function build_catalog(names, sent) {
  state.names = names;
  state.sent = sent;
  state.values = new Array(names.length).fill(0);

  const heatmap = $("heatmap");
  heatmap.textContent = "";
  state.cells = names.map((name, index) => {
    const cell = document.createElement("div");
    cell.className = "cell";
    cell.dataset.name = name.toLowerCase();
    cell.dataset.index = String(index);

    const label = document.createElement("span");
    label.className = "cell-name";
    label.textContent = short_name(name);
    // 说明和名字一起进搜索索引：用户搜"眯眼"要能搜到 EyeSquintLeft
    const desc = document.createElement("span");
    desc.className = "cell-desc";
    const desc_text = param_desc(name);
    desc.textContent = desc_text;
    cell.dataset.desc = desc_text.toLowerCase();
    cell.title = desc_text ? `${name} · ${desc_text}` : name;

    const value = document.createElement("span");
    value.className = "cell-val";
    value.textContent = "0.000";

    cell.append(label, desc, value);
    heatmap.append(cell);
    return { element: cell, value, desc, name, last: -1 };
  });

  const mini = $("mini-heat");
  mini.textContent = "";
  state.mini = [];
  const step = Math.max(1, Math.floor(names.length / 96));
  for (let i = 0; i < names.length; i += step) {
    const bar = document.createElement("i");
    bar.title = names[i];
    mini.append(bar);
    state.mini.push({ element: bar, index: i, last: -1 });
  }

  apply_param_filter();
}

function short_name(name) {
  return name.startsWith("v2/") ? name.slice(3) : name;
}

function render_params(values) {
  state.values = values;

  if (state.view === "params") {
    for (let i = 0; i < state.cells.length && i < values.length; ++i) {
      const cell = state.cells[i];
      const value = values[i];
      if (Math.abs(value - cell.last) < 0.004) {
        continue;
      }
      cell.last = value;
      cell.element.style.setProperty("--v", Math.min(1, Math.abs(value)).toFixed(3));
      cell.value.textContent = value.toFixed(3);
    }
  }

  if (state.view === "status") {
    for (const bar of state.mini) {
      const value = values[bar.index] || 0;
      const rounded = Math.round(Math.abs(value) * 50) / 50;
      if (rounded === bar.last) {
        continue;
      }
      bar.last = rounded;
      bar.element.style.setProperty("--v", Math.min(1, rounded).toFixed(2));
    }
  }
}

function apply_param_filter() {
  const text = $("param-search").value.trim().toLowerCase();
  const only_sent = $("param-only-sent").checked;
  let visible = 0;

  state.cells.forEach((cell, index) => {
    const desc = cell.element.dataset.desc || "";
    const matches_text = !text || cell.element.dataset.name.includes(text) || desc.includes(text);
    const matches_sent = !only_sent || state.sent[index];
    const show = matches_text && matches_sent;
    cell.element.hidden = !show;
    cell.element.classList.toggle("dim", !state.sent[index]);
    if (show) {
      visible += 1;
    }
  });

  $("param-count").textContent = t("params.count", { visible, total: state.cells.length });
  $("param-empty").hidden = visible !== 0;
}

// ---------- 渲染：输入源 ----------

// 输入帧率按源分开显示。多模块时总和没有参考价值：30 Hz 那一路和停摆那一路
// 加起来还是个体面数字，看不出问题出在哪个模块。
function render_input_fps(sources) {
  const list = $("fps-list");
  if (!list) {
    return;
  }
  if (!sources.length) {
    list.textContent = "";
    delete list.dataset.signature;
    state.fps_rows = [];
    list.append(el("div", "muted", t("status.fps.empty")));
    sync_fps_card_height(list, 0);
    return;
  }

  // 名称列表变了才重建 DOM，其余时候只改数字（10 Hz 更新不该把行节点全换掉）
  const signature = sources.map((source) => source.name).join("\u0001");
  if (list.dataset.signature !== signature) {
    list.dataset.signature = signature;
    list.textContent = "";
    state.fps_rows = sources.map((source) => {
      const row = el("div", "fps-row");
      const name = el("b", "fps-name", display_source(source.name));
      // 提示里留引擎里的真名：命令行 --eye-source 用的是它
      name.title = source.name;
      const value = el("span", "fps-value");
      const number = el("b", "", "0.0");
      value.append(number, el("i", "", "fps"));
      row.append(name, value);
      list.append(row);
      return { row, number };
    });
  }

  sources.forEach((source, index) => {
    const ui = state.fps_rows[index];
    if (!ui) {
      return;
    }
    ui.number.textContent = Number(source.fps || 0).toFixed(1);
    ui.row.classList.toggle("stale", !source.fresh);
  });

  sync_fps_card_height(list, sources.length);
}

// 三行以内四张卡等高（只用一个模块时左右看起来是同一套卡片）；
// 超过三行再让帧率卡独占高度，免得另外三张指标卡被撑出大片空白。
function sync_fps_card_height(list, count) {
  const cards = list.closest(".cards");
  if (cards) {
    cards.classList.toggle("fps-expand", count > 3);
  }
}

// 10 Hz 更新，所以只在"源的数量变了"时重建 DOM，其它时候只改文字与 class
function render_sources(sources) {
  const list = $("source-list");
  if (!list) {
    return;
  }
  if (!sources.length) {
    list.textContent = "";
    list.dataset.count = "0";
    state.source_rows = [];
    list.append(el("div", "muted", t("status.sources.empty")));
    return;
  }

  if (list.dataset.count !== String(sources.length)) {
    list.textContent = "";
    list.dataset.count = String(sources.length);
    state.source_rows = sources.map((source) => {
      const row = el("div", "source-row");
      const name = el("b", "source-name", display_source(source.name));
      name.title = source.name;
      const meta = el("span", "muted source-meta");
      const chips = el("span", "source-chips");
      const chip = (key) => {
        const node = el("span", "source-chip", t(`channel.${key}`));
        chips.append(node);
        return node;
      };
      const made = {
        row,
        meta,
        expression: chip("expression"),
        eyes: chip("eyes"),
        gaze: chip("gaze"),
        head: chip("head"),
      };
      row.append(name, meta, chips);
      list.append(row);
      return made;
    });
  }

  sources.forEach((source, index) => {
    const row = state.source_rows[index];
    if (!row) {
      return;
    }
    row.meta.textContent =
      `${t("status.sources.frames", { count: fmt_int(source.frames) })} · ` +
      t("status.sources.age", { ms: Math.round(source.age_ms) });
    row.row.classList.toggle("stale", !source.fresh);
    for (const key of ["expression", "eyes", "gaze", "head"]) {
      const chip = row[key];
      chip.classList.toggle("on", !!source[key]);
      chip.classList.toggle("has", !source[key] && !!source[`has_${key}`]);
    }
  });
}

// ---------- 渲染：模块 ----------

// 状态 → (文案 key, chip 样式)。文案在 i18n.js 的 state.* 下。
const MODULE_STATE_STYLES = {
  active: "ok",
  starting: "warn",
  error: "err",
  stopped: "err",
  broken: "err",
  installed: "",
  none: "",
  external: "",
};

// 与 sdk/fgb_module_api.h 的 FGB_CAP_* 对齐（ABI v2 是唯一 ABI，ADR-0034）
const CAP_EYES = 0x1;
const CAP_EXPRESSION = 0x2;
const CAP_HEAD = 0x4;
const CAP_GAZE = 0x8;
const ROLE_KEYS = ["expression", "eyes", "gaze", "head"];
const ROLE_CAPS = {
  expression: CAP_EXPRESSION,
  eyes: CAP_EYES,
  gaze: CAP_GAZE,
  head: CAP_HEAD,
};

function capabilities_of(item) {
  return Number((item && (item.capabilities || item.declared_capabilities)) || 0);
}

function capability_chips(item) {
  const caps = capabilities_of(item);
  const chips = [];
  for (const key of ROLE_KEYS) {
    if (caps & ROLE_CAPS[key]) {
      chips.push(el("span", "chip cap", t(`channel.${key}`)));
    }
  }
  return chips;
}

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) {
    node.className = className;
  }
  if (text !== undefined) {
    node.textContent = text;
  }
  return node;
}

function format_state(key) {
  const style = MODULE_STATE_STYLES[key] !== undefined ? MODULE_STATE_STYLES[key] : "";
  return { text: t(`state.${key}`), cls: style };
}

// 换启动模块、增删实例、启停模块都要重启引擎才生效。服务端在 modules 消息里用
// restart_needed 告诉我们"配置和运行态对不上"，这里在它由 false 变 true 的那一刻弹一次窗。
//
// 【为什么不是每条消息都弹】用户点「稍后」之后配置仍然没生效，每条消息都弹等于拿弹窗
// 挡住他继续操作；卡片上方的常驻提醒会一直在，随时能点工具栏的「重启引擎」。
// 【为什么首帧只当基线】引擎冷启动、界面重连时配置本来就可能和运行态不一致
// （上次实例没起来、模块坏了），一进来就弹窗是骚扰，而且重启后仍不一致时会无限循环。
function prompt_restart_if_needed(data) {
  const needed = !!(data && data.restart_needed);
  if (!state.modules_synced) {
    state.modules_synced = true;
    // 首帧已经不一致：当作"已经提示过"，等下一次改动再提醒
    state.restart_prompted = needed;
    return;
  }
  if (!needed) {
    // 重启完成（或配置被改回一致）：下一轮改动可以重新提醒
    state.restart_prompted = false;
    return;
  }
  if (state.restart_prompted) {
    return;
  }
  state.restart_prompted = true;
  show_restart_prompt();
}

async function show_restart_prompt() {
  const restart = await ask_confirm({
    title: t("modules.restart_prompt.title"),
    message: t("modules.restart_prompt.message"),
    confirmText: t("modules.restart_prompt.confirm"),
    danger: false,
  });
  if (restart) {
    // 断线时 WS 发不出去，回退到外壳消息桥；两条都不通才算真失败
    if (!request_restart_engine()) {
      show_toast(t("modules.restart_prompt.offline"), "error");
    }
    return;
  }
  // 选了「稍后」也要给一句落地的指引：否则用户会以为刚才那步没生效
  show_toast(t("modules.restart_prompt.later"));
}

function render_modules() {
  const data = state.modules;
  const items = (data && data.items) || [];
  const list = $("module-list");
  list.textContent = "";

  $("mod-store").textContent = (data && data.store) || "—";
  $("mod-store").title = (data && data.store) || "";
  const installed_ids = new Set(items.map((item) => item.id));
  for (const id of [...state.expanded_modules]) {
    if (!installed_ids.has(id)) {
      state.expanded_modules.delete(id);
    }
  }
  $("mod-installed-count").textContent = t("modules.installed.count", { count: items.length });
  $("mod-picking").hidden = !(data && data.picking);
  $("mod-restart-hint").hidden = !(data && data.restart_needed);

  const runtime = (data && data.runtime) || {};
  const pill = $("mod-runtime");
  if (runtime.available) {
    pill.textContent = `${t("modules.runtime")} · ${t("modules.runtime." + (runtime.origin || "unknown"))}`;
    pill.className = "pill ok";
    pill.title = runtime.path || "";
  } else {
    pill.textContent = t("modules.runtime.missing");
    pill.className = "pill warn";
    pill.title = "";
  }

  if (!items.length) {
    const empty = el("div", "empty");
    empty.append(el("div", "", t("modules.empty")));
    empty.append(el("div", "hint", t("modules.empty.hint")));
    list.append(empty);
  } else {
    for (const item of items) {
      list.append(installed_card(item));
    }
  }

  render_instance_section(data || {});
  render_running_modules(state.status ? state.status.modules : []);
  render_importable((data && data.importable) || []);
}

// 模块图标：清单带 ModuleIcon/icon.*（或 DLL 内嵌图标）时由 /module-icon/<id> 提供。
// 没有图标才渲染首字母头像；有图时不画底色，半透明 PNG 才能直接融进卡片背景。
function module_icon(item, label) {
  const wrap = el("span", "module-icon");
  const text = String(label || (item && (item.name || item.id)) || "?").trim();
  wrap.append(el("span", "module-icon-fallback", (text[0] || "?").toUpperCase()));
  if (item && item.icon) {
    const img = document.createElement("img");
    img.alt = "";
    img.decoding = "async";
    img.src = `/module-icon/${encodeURIComponent(item.id)}` +
      (item.version ? `?v=${encodeURIComponent(item.version)}` : "");
    img.addEventListener("load", () => wrap.classList.add("has-icon"));
    img.addEventListener("error", () => img.remove());
    wrap.append(img);
  }
  return wrap;
}

function library_chevron() {
  const chevron = el("span", "chevron");
  chevron.innerHTML = '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M4 6l4 4 4-4"/></svg>';
  return chevron;
}

function toggle_expanded(card, set, id, event) {
  if (event.type === "click" && event.target.closest("button, input, a, select, label")) {
    return;
  }
  if (event.type === "keydown" && event.key !== "Enter" && event.key !== " ") {
    return;
  }
  event.preventDefault();
  const open = !card.classList.contains("expanded");
  card.classList.toggle("expanded", open);
  if (open) {
    set.add(id);
  } else {
    set.delete(id);
  }
}

// 使用说明与模块页：链接不能写成 <a href>，否则 WebView2 会自己导航走、界面直接丢，
// 统一交给引擎用系统默认浏览器打开。
function module_details_block(usage, page) {
  const fragment = document.createDocumentFragment();
  if (usage) {
    const section = el("div", "module-detail");
    section.append(el("div", "module-detail-label", t("modules.usage")));
    section.append(el("p", "module-detail-text", usage));
    fragment.append(section);
  }
  if (page) {
    const section = el("div", "module-detail");
    section.append(el("div", "module-detail-label", t("modules.page")));
    const link = el("button", "module-page-link", page);
    link.title = t("modules.page_open");
    link.addEventListener("click", (event) => {
      event.stopPropagation();
      send({ type: "open_module_page", url: page });
    });
    section.append(link);
    fragment.append(section);
  }
  return fragment;
}

function fmt_mb(bytes) {
  if (!bytes) {
    return "—";
  }
  return `${(bytes / 1048576).toFixed(1)} MB`;
}

function source_label(source) {
  if (!source) {
    return "—";
  }
  const key = `modules.source.${source}`;
  const text = t(key);
  return text === key ? source : text;
}

// 引擎里的源名带 native:/vrcft: 前缀，--eye-source、start_instance 都按它匹配，
// 不能改。界面上只换显示：原生模块走我们自己的 ABI，标 FGB；VRCFT 模块标 VRCFT。
function display_source(name) {
  const text = String(name === undefined || name === null ? "" : name);
  if (text.startsWith("native:")) {
    return `FGB:${text.slice("native:".length)}`;
  }
  if (text.startsWith("vrcft:")) {
    return `VRCFT:${text.slice("vrcft:".length)}`;
  }
  return text;
}

// status.source 是"+"拼起来的多源列表
function display_source_list(text) {
  const raw = String(text === undefined || text === null ? "" : text).trim();
  if (!raw) {
    return "—";
  }
  return raw.split("+").map((name) => display_source(name.trim())).join("+");
}

function module_chip(item) {
  if (item.broken) {
    return { text: t("state.broken"), cls: "err" };
  }
  if (!item.enabled) {
    return { text: t("state.disabled"), cls: "" };
  }
  // 运行态以 1Hz 的 status 为准：modules 消息只在配置变化时推，模块从
  // 「初始化中」变「运行中」不会触发它，照抄 item.state 会让卡片停在旧文案。
  const live = running_state_of(item.id);
  if (live) {
    return format_state(live);
  }
  if (item.running && !state.status) {
    return format_state(item.state);
  }
  if (item.active) {
    return { text: t("state.selected"), cls: "ok" };
  }
  return { text: t("state.installed"), cls: "" };
}

function installed_card(item) {
  const card = el("article", "module-card");
  card.dataset.id = item.id;
  card.tabIndex = 0;
  if (item.active) {
    card.classList.add("active");
  }
  if (item.broken) {
    card.classList.add("broken");
  }
  if (state.expanded_modules.has(item.id)) {
    card.classList.add("expanded");
  }

  const head = el("div", "module-head module-head-card");
  head.append(module_icon(item));
  const title = el("div", "module-title");
  title.append(el("strong", "", item.name || item.id));
  if (item.version) {
    title.append(el("span", "module-ver", `v${item.version}`));
  }
  if (item.author) {
    title.append(el("span", "module-author", item.author));
  }
  const badges = el("div", "module-badges");
  badges.append(el("span", "chip", item.kind === "native"
    ? t("modules.kind.native") : t("modules.kind.vrcft")));
  for (const node of capability_chips(item)) {
    badges.append(node);
  }
  if (item.host_compatible === false) {
    // 清单声明的 ABI/宿主版本和当前对不上：不用等到启动失败才发现
    const warn = el("span", "chip err", t("modules.incompatible"));
    warn.title = t("modules.incompatible.hint");
    badges.append(warn);
  }
  const chip_state = module_chip(item);
  const chip = el("span", `chip ${chip_state.cls}`.trim(), chip_state.text);
  chip.dataset.role = "chip";
  badges.append(chip);
  const chevron = el("span", "chevron");
  chevron.innerHTML = '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M4 6l4 4 4-4"/></svg>';
  head.append(title, badges, chevron);
  card.append(head);

  if (item.description) {
    card.append(el("p", "module-main-desc", item.description));
  }

  const live = ((state.status && state.status.modules) || [])
    .find((entry) => entry.module_id === item.id);
  const details = el("div", "module-details");
  const meta = el("div", "module-meta");
  meta.append(el("span", "", `${t("modules.id")}  ${item.id}`));
  meta.append(el("span", "", `${t("modules.source")} ${source_label(item.source)}`));
  meta.append(el("span", "", `${t("modules.installed_at")} ${item.installed_at || "—"}`));
  meta.append(el("span", "", `${t("modules.size")} ${fmt_mb(item.bytes)}`));
  if (item.dll) {
    meta.append(el("span", "", item.dll));
  }
  details.append(meta);
  details.append(module_details_block(item.usage, item.page));

  const error = el("div", "module-error");
  error.dataset.role = "error";
  error.hidden = !live || !live.error;
  if (live && live.error) {
    error.textContent = live.error.slice(0, 400);
    error.title = live.error;
  }
  details.append(error);
  card.append(details);

  const actions = el("div", "module-actions");

  const toggle = el("label", "switch mod-toggle");
  const checkbox = document.createElement("input");
  checkbox.type = "checkbox";
  checkbox.checked = !!item.enabled;
  checkbox.addEventListener("change", () => {
    send({ type: "set_module_enabled", id: item.id, enabled: checkbox.checked });
  });
  toggle.append(checkbox, el("span", "", t("modules.enabled")));
  actions.append(toggle);

  const buttons = el("div", "module-buttons");
  // 一旦配置了 [instances]，启动内容以实例列表为准；active 只是旧版单模块回退，
  // 再显示"设为启动"会和实例列表互相打架。
  const has_instances = ((state.modules && state.modules.instances) || []).length > 0;
  if (!has_instances) {
    if (!item.active) {
      const set_button = el("button", "btn ghost small", t("modules.set_active"));
      set_button.addEventListener("click", () => send({ type: "set_module", id: item.id }));
      buttons.append(set_button);
    } else {
      buttons.append(el("span", "module-current", t("modules.current")));
    }
  }

  const add_instance = el("button", "btn ghost small", t("modules.add_instance"));
  add_instance.addEventListener("click", () => {
    const instances = (state.modules && state.modules.instances) || [];
    // 原生模块默认进独立进程（崩溃隔离 + 可热替换 DLL）；VRCFT 模块本来就跑在
    // ModuleProcess.exe 里，这个字段对它没有意义，带 false 只是为了显式。
    send({
      type: "add_instance",
      id: item.id,
      name: default_instance_name(item, instances),
      host_process: item.kind === "native",
    });
  });
  // 一个模块只能有一个实例：同一模块的第二路会抢同一份共享内存/端口与配置，
  // 后起的那个只会一直报错。已经有实例时把按钮换成"已添加"，别让人再点一次。
  const mine = ((state.modules && state.modules.instances) || [])
    .find((instance) => instance.module_id === item.id);
  if (mine) {
    const taken = el("span", "module-current", t("modules.instance_exists", { name: mine.name }));
    taken.title = t("modules.instance_exists_hint");
    buttons.append(taken);
  } else {
    buttons.append(add_instance);
  }

  const remove = el("button", "btn danger small", t("modules.delete"));
  remove.addEventListener("click", async () => {
    // 只有实例真的在跑（DLL 被锁）才需要提示"会先停实例"；停着的模块直接删
    const running = module_running(item.id);
    const text = running
      ? t("modules.delete_confirm_running", { name: item.name || item.id })
      : t("modules.delete_confirm", { name: item.name || item.id });
    if (await ask_confirm({ title: t("confirm.delete_title"), message: text, danger: true })) {
      send({ type: "delete_module", id: item.id });
    }
  });
  buttons.append(remove);
  actions.append(buttons);
  card.append(actions);

  const toggle_card = (event) => toggle_expanded(card, state.expanded_modules, item.id, event);
  card.addEventListener("click", toggle_card);
  card.addEventListener("keydown", toggle_card);
  return card;
}

function render_importable(items) {
  const list = $("importable-list");
  const head = $("importable-head");
  const hint = $("importable-hint");
  const available = new Set(items.map((item) => item.id));
  for (const id of [...state.import_selection]) {
    if (!available.has(id)) {
      state.import_selection.delete(id);
    }
  }

  list.textContent = "";
  head.hidden = !items.length;
  hint.hidden = !items.length;
  $("importable-count").textContent = items.length
    ? t("modules.importable.count", { count: items.length })
    : "";

  for (const item of items) {
    const card = el("label", "import-card");
    const check = document.createElement("input");
    check.type = "checkbox";
    check.className = "import-check";
    check.checked = state.import_selection.has(item.id);
    check.addEventListener("change", () => {
      if (check.checked) {
        state.import_selection.add(item.id);
      } else {
        state.import_selection.delete(item.id);
      }
      update_import_selection_ui();
    });

    const body = el("div", "import-body");
    const header = el("div", "module-head");
    header.append(el("strong", "", item.name || item.id));
    if (item.version) {
      header.append(el("span", "module-ver", `v${item.version}`));
    }
    if (item.author) {
      header.append(el("span", "module-author", item.author));
    }
    header.append(el("span", "chip", item.origin || "VRCFT"));
    body.append(header);

    if (item.description) {
      body.append(el("p", "module-desc", item.description));
    }
    const meta = el("div", "module-meta");
    meta.append(el("span", "", `${t("modules.id")}  ${item.id}`));
    meta.append(el("span", "", item.dir || ""));
    body.append(meta);
    if (item.broken) {
      body.append(el("div", "module-error", t("state.broken")));
    }

    card.append(check, body);
    list.append(card);
  }
  update_import_selection_ui();
}

function update_import_selection_ui() {
  const items = (state.modules && state.modules.importable) || [];
  const total = items.length;
  const selected = state.import_selection.size;
  const button = $("mod-import-selected");
  button.disabled = selected === 0;
  button.textContent = selected
    ? t("modules.import_selected_count", { count: selected })
    : t("modules.import_selected");
  const all = $("import-select-all");
  all.checked = total > 0 && selected === total;
  all.indeterminate = selected > 0 && selected < total;
}

function parse_version(text) {
  const match = String(text || "").trim().replace(/^v/i, "").match(/^(\d+(?:\.\d+)*)/);
  return match ? match[1].split(".").map(Number) : null;
}

// 返回 -1/0/1；任一方无法解析时返回 null（当作"已安装"，避免永远提示更新）
function compare_versions(a, b) {
  const left = parse_version(a);
  const right = parse_version(b);
  if (!left || !right) {
    return null;
  }
  const count = Math.max(left.length, right.length);
  for (let i = 0; i < count; ++i) {
    const x = left[i] || 0;
    const y = right[i] || 0;
    if (x !== y) {
      return x < y ? -1 : 1;
    }
  }
  return 0;
}

// install / update / installed
function library_relation(installed, item) {
  if (!installed) {
    return "install";
  }
  const cmp = compare_versions(installed.version, item.version);
  if (cmp === null) {
    // 旧安装可能没有版本号（如 "local"）。如果库条目有版本，允许更新一次把元数据补齐；
    // 两边都无法解析时才当作已安装，避免永远提示更新。
    return parse_version(item.version) ? "update" : "installed";
  }
  return cmp >= 0 ? "installed" : "update";
}

// 这个模块现在是不是真的被某个实例加载着（DLL 被锁）。
// 卡片上的 running 只在 modules 消息时刷新，实时状态要看 1 Hz 的 status。
function module_running(id) {
  const live = running_state_of(id);
  if (live) {
    return live === "active" || live === "starting" || live === "error";
  }
  const item = ((state.modules && state.modules.items) || []).find((entry) => entry.id === id);
  return !!(item && item.running);
}

// 安装/更新前的确认文案。更新正在跑的模块时，弹窗必须写明"会先停实例、装完自动拉起来"：
// 用户点确定就是授权后台去停，而不是装到一半再让他自己去实例行点「停止」。
function install_question(item, kind, update, version) {
  const name = item.name || item.id;
  const target = version || item.version || (item.latest && item.latest.version) || "";
  let text;
  if (update && target) {
    text = t("modules.library.confirm_update", { name, version: target });
  } else if (kind === "native") {
    text = t("modules.native.confirm", { name, version: target });
  } else {
    text = t("modules.library.confirm", { name });
  }
  if (module_running(item.id)) {
    text += " " + t("modules.library.auto_stop");
  }
  return text;
}

function rating_stars(value) {
  const full = Math.round(value || 0);
  return "★".repeat(Math.max(0, Math.min(5, full))) + "☆".repeat(Math.max(0, 5 - full));
}

function library_card(item, installed, status) {
  const card = el("article", "lib-card");
  card.dataset.id = item.id;
  card.tabIndex = 0;
  if (state.expanded_library.has(item.id)) {
    card.classList.add("expanded");
  }

  const head = el("div", "module-head");
  head.append(module_icon(installed || item, item.name));
  head.append(el("strong", "", item.name || item.id));
  head.append(el("span", "module-ver", `v${item.version || "?"}`));
  if (item.author) {
    head.append(el("span", "module-author", item.author));
  }
  const relation = library_relation(installed, item);
  if (relation !== "install") {
    const badges = el("div", "module-badges");
    badges.append(el("span", `chip ${relation === "update" ? "warn" : "ok"}`.trim(),
      relation === "update" ? t("modules.library.update_available") : t("modules.library.installed")));
    head.append(badges);
  }
  head.append(library_chevron());
  card.append(head);

  if (item.description) {
    card.append(el("p", "lib-desc", item.description));
  }

  const meta = el("div", "lib-meta");
  meta.append(el("span", "rating", `${rating_stars(item.rating)} ${(item.rating || 0).toFixed(1)}`));
  meta.append(el("span", "", t("modules.library.downloads", { count: fmt_int(item.downloads) })));
  if (item.updated) {
    meta.append(el("span", "", item.updated.slice(0, 10)));
  }
  card.append(meta);

  const details = el("div", "lib-details");
  details.append(module_details_block(item.usage, item.page));
  card.append(details);

  const actions = el("div", "lib-actions");
  const installing = status && status.install_id === item.id &&
    (status.phase === "downloading" || status.phase === "installing");
  const button = el("button", "btn small", "");
  const state_text = el("span", "muted", "");
  const progress = el("div", "progress");
  const bar = document.createElement("i");
  progress.append(bar);
  progress.hidden = true;

  if (installing) {
    button.hidden = true;
    progress.hidden = false;
    state_text.dataset.role = "lib-state";
    actions.append(progress, state_text);
  } else {
    button.textContent = relation === "installed" ? t("modules.library.installed") :
      (relation === "update" ? t("modules.library.update") : t("modules.library.install"));
    button.disabled = relation === "installed" || (status && (status.phase === "downloading" ||
      status.phase === "installing"));
    button.addEventListener("click", async () => {
      const question = install_question(item, "vrcft", relation === "update");
      if (await ask_confirm({ title: t("confirm.install_title"), message: question, danger: true })) {
        send({ type: "install_library", id: item.id });
      }
    });
    actions.append(button);
  }
  card.append(actions);
  update_library_card_progress(card, status, item.id);

  const toggle_card = (event) => toggle_expanded(card, state.expanded_library, item.id, event);
  card.addEventListener("click", toggle_card);
  card.addEventListener("keydown", toggle_card);
  return card;
}

function update_library_card_progress(card, status, id) {
  const bar = card.querySelector(".progress i");
  const label = card.querySelector("[data-role=lib-state]");
  if (!bar || !status || status.install_id !== id) {
    return;
  }
  const percent = status.total > 0 ? Math.min(100, (status.received / status.total) * 100) : 0;
  bar.parentElement.hidden = false;
  bar.style.setProperty("--p", `${percent.toFixed(1)}%`);
  if (label) {
    label.textContent = status.phase === "installing"
      ? t("modules.library.installing")
      : t("modules.library.downloading", {
          percent: percent.toFixed(0),
          received: (status.received / 1048576).toFixed(1),
          total: status.total ? (status.total / 1048576).toFixed(1) : "?",
        });
  }
}

// ---------- 原生模块库（fgb-registry，registry schema v2） ----------

function native_snapshot() {
  return (state.library && state.library.native) || null;
}

// 注册表允许 i18n 覆盖 summary/description/usage，键是 BCP-47 语言标签；
// 缺省回落到顶层同名字段（schema 这么定义），所以这里只负责挑最合适的一条。
function native_text(item, field) {
  const map = (item && item.i18n) || {};
  const candidates = lang === "zh"
    ? ["zh", "zh-CN", "zh-Hans", "zh-Hans-CN"]
    : (lang === "ja" ? ["ja", "ja-JP"] : ["en", "en-US", "en-GB"]);
  for (const key of candidates) {
    const text = map[key] && map[key][field];
    if (text) {
      return text;
    }
  }
  for (const key of Object.keys(map)) {
    if (key.split("-")[0] === lang && map[key][field]) {
      return map[key][field];
    }
  }
  return (item && item[field]) || "";
}

// 库条目的图标是远程 https（registry 的 icon 字段）；已安装的模块优先用本地
// /module-icon/<id>，这样离线时也有图。加载失败就退回首字母头像。
function native_icon(item, installed) {
  const wrap = el("span", "module-icon");
  const text = String((item && item.name) || (item && item.id) || "?").trim();
  wrap.append(el("span", "module-icon-fallback", (text[0] || "?").toUpperCase()));
  let src = "";
  if (item.icon && /^https:\/\//i.test(item.icon)) {
    src = item.icon;
  } else if (installed) {
    src = `/module-icon/${encodeURIComponent(item.id)}`;
  }
  if (!src) {
    return wrap;
  }
  const img = document.createElement("img");
  img.alt = "";
  img.decoding = "async";
  img.referrerPolicy = "no-referrer";
  img.src = src;
  img.addEventListener("load", () => wrap.classList.add("has-icon"));
  img.addEventListener("error", () => img.remove());
  wrap.append(img);
  return wrap;
}

function native_relation(installed, item) {
  if (!installed || !item.latest || !item.latest.version) {
    return "install";
  }
  const cmp = compare_versions(installed.version, item.latest.version);
  // 版本号读不出来的旧安装当作已装，避免永远挂一个"更新"按钮
  return cmp === null ? "installed" : (cmp < 0 ? "update" : "installed");
}

function native_incompatible_text(item) {
  const requires = item.requires || {};
  const abi = requires.abi || (item.latest && item.latest.abi_version) || 0;
  switch (item.incompatible_code) {
  case "abi":
    return t("modules.native.incompatible.abi", { abi });
  case "host_version":
    return t("modules.native.incompatible.host_version", { version: requires.min_host_version || "?" });
  case "os":
    return t("modules.native.incompatible.os");
  case "arch":
    return t("modules.native.incompatible.arch");
  default:
    return item.incompatible_reason || t("modules.native.incompatible.unknown");
  }
}

function native_detail_block(label, text) {
  const section = el("div", "module-detail");
  section.append(el("div", "module-detail-label", label));
  section.append(el("p", "module-detail-text", text));
  return section;
}

function native_library_card(item, installed, status) {
  const card = el("article", "lib-card");
  card.dataset.id = item.id;
  card.tabIndex = 0;
  if (state.expanded_library.has(item.id)) {
    card.classList.add("expanded");
  }

  const relation = native_relation(installed, item);
  const head = el("div", "module-head");
  head.append(native_icon(item, installed));
  head.append(el("strong", "", item.name || item.id));
  const shown_version = installed && installed.version ? installed.version : item.latest.version;
  if (shown_version) {
    head.append(el("span", "module-ver", `v${shown_version}`));
  }
  if (item.author) {
    head.append(el("span", "module-author", item.author));
  }
  // 徽标要成组紧跟在标题后面：.chip 默认 margin-left:auto，逐个塞进 head 会被
  // flex 推到各处（"已审核"飘中间、"已安装"贴到右边），看着像坏掉了。
  const badges = el("div", "module-badges");
  if (item.verified) {
    badges.append(el("span", "chip ok", t("modules.native.verified")));
  }
  if (relation === "update") {
    badges.append(el("span", "chip warn", t("modules.library.update_available")));
  } else if (relation === "installed") {
    badges.append(el("span", "chip ok", t("modules.library.installed")));
  }
  if (item.latest.channel === "beta") {
    badges.append(el("span", "chip warn", t("modules.native.beta")));
  }
  if (item.archived) {
    badges.append(el("span", "chip", t("modules.native.archived")));
  }
  if (badges.childElementCount) {
    head.append(badges);
  }
  head.append(library_chevron());
  card.append(head);

  const summary = native_text(item, "summary");
  if (summary) {
    card.append(el("p", "lib-desc", summary));
  }

  const meta = el("div", "lib-meta");
  const capabilities = item.capabilities || [];
  if (capabilities.length) {
    // 能力标签自己成组，避免 .chip 的 margin-left:auto 把整行拆散
    const caps = el("span", "lib-caps");
    for (const capability of capabilities) {
      caps.append(el("span", "chip cap", t(`channel.${capability}`)));
    }
    meta.append(caps);
  }
  const downloads = (item.stats && item.stats.downloads) || 0;
  meta.append(el("span", "", t("modules.library.downloads", { count: fmt_int(downloads) })));
  if (item.updated) {
    meta.append(el("span", "", item.updated.slice(0, 10)));
  }
  if (item.license) {
    meta.append(el("span", "", item.license));
  }
  card.append(meta);

  const details = el("div", "lib-details");
  const description = native_text(item, "description");
  if (description) {
    details.append(native_detail_block(t("modules.native.description"), description));
  }
  details.append(module_details_block(native_text(item, "usage"), item.homepage));
  if (item.latest.notes) {
    details.append(native_detail_block(t("modules.native.release_notes"), item.latest.notes));
  }

  // 版本列表：注册表按版本倒序给，用来降级/回滚（升级走上面的「更新」按钮）
  const versions = item.versions || [];
  if (versions.length > 1) {
    const row = el("div", "module-detail");
    row.append(el("div", "module-detail-label", t("modules.native.pick_version")));
    const select = document.createElement("select");
    select.className = "native-version-select";
    for (const version of versions) {
      const option = document.createElement("option");
      option.value = version.version;
      option.textContent = version.channel === "beta"
        ? `${version.version} (beta)`
        : version.version;
      select.append(option);
    }
    select.value = item.latest.version;
    // 下拉默认就是最新版，此时卡片底部的主按钮已经做了同一件事（安装/更新到最新），
    // 再并排一个"安装"只会让人以为两处不一样。只有真选了别的版本（降级/回滚/换通道）
    // 才让这个按钮出现，文案也改成"切换版本"，与底部的升级按钮区分开。
    const install = el("button", "btn small", t("modules.native.switch_version"));
    install.hidden = true;
    const sync_install = () => {
      install.hidden = !select.value || select.value === item.latest.version;
    };
    select.addEventListener("change", sync_install);
    sync_install();
    const percent = el("span", "muted", "");
    install.addEventListener("click", async () => {
      const version = select.value;
      if (!version) {
        return;
      }
      // 版本下拉是"装回/切到某个版本"，可能还是降级；这里按安装说，
      // 不写"更新到"，否则用户会以为版本号只能往上走
      const question = install_question(item, "native", false, version);
      if (await ask_confirm({
        title: t("confirm.install_title"),
        message: question,
        danger: true,
      })) {
        send({ type: "install_native_library", id: item.id, version });
      }
    });
    const option_row = el("div", "native-version-row");
    option_row.append(select, install, percent);
    row.append(option_row);
    details.append(row);
  }
  card.append(details);

  const actions = el("div", "lib-actions");
  const busy_other = status && (status.phase === "downloading" || status.phase === "installing") &&
    status.install_id !== item.id;
  const installing = status && status.install_id === item.id &&
    (status.phase === "downloading" || status.phase === "installing");
  if (installing) {
    const progress = el("div", "progress");
    progress.append(document.createElement("i"));
    const label = el("span", "muted", "");
    label.dataset.role = "lib-state";
    actions.append(progress, label);
  } else if (!item.compatible) {
    actions.append(el("span", "chip err", native_incompatible_text(item)));
  } else if (relation === "installed") {
    // 头部徽标已经写了"已安装"，这里再放一个灰按钮只是噪音：换成版本提示，
    // 想换版本可以展开用上面的版本下拉。
    actions.append(el("span", "muted", t("modules.native.up_to_date", {
      version: (installed && installed.version) || item.latest.version,
    })));
  } else {
    const button = el("button", "btn small", "");
    button.textContent = relation === "update" ? t("modules.library.update")
                                               : t("modules.library.install");
    button.disabled = !!busy_other;
    button.addEventListener("click", async () => {
      const question = install_question(item, "native", relation === "update", item.latest.version);
      if (await ask_confirm({
        title: t("confirm.install_title"),
        message: question,
        danger: true,
      })) {
        send({ type: "install_native_library", id: item.id, version: item.latest.version });
      }
    });
    actions.append(button);
    if (item.archived) {
      actions.append(el("span", "muted", t("modules.native.archived_hint")));
    }
  }
  card.append(actions);
  update_library_card_progress(card, status, item.id);

  const toggle_card = (event) => toggle_expanded(card, state.expanded_library, item.id, event);
  card.addEventListener("click", toggle_card);
  card.addEventListener("keydown", toggle_card);
  return card;
}

// 已装但库里没有的原生模块（本地 zip 装的、库条目被撤下的）也要能看见，
// 否则用户在「原生模块」页找不到自己刚装的东西。
function native_installed_card(item) {
  const card = el("article", "lib-card");
  card.dataset.id = item.id;
  card.tabIndex = 0;
  if (state.expanded_library.has(item.id)) {
    card.classList.add("expanded");
  }
  const head = el("div", "module-head");
  head.append(module_icon(item));
  head.append(el("strong", "", item.name || item.id));
  if (item.version) {
    head.append(el("span", "module-ver", `v${item.version}`));
  }
  if (item.author) {
    head.append(el("span", "module-author", item.author));
  }
  const chip_state = item.broken ? { text: t("state.broken"), cls: "err" } : module_chip(item);
  head.append(el("span", `chip ${chip_state.cls}`.trim(), chip_state.text));
  head.append(library_chevron());
  card.append(head);
  if (item.description) {
    card.append(el("p", "lib-desc", item.description));
  }
  const meta = el("div", "lib-meta");
  meta.append(el("span", "", `${t("modules.source")} ${source_label(item.source)}`));
  meta.append(el("span", "", `${t("modules.installed_at")} ${item.installed_at || "—"}`));
  meta.append(el("span", "", `${t("modules.size")} ${fmt_mb(item.bytes)}`));
  card.append(meta);

  const details = el("div", "lib-details");
  details.append(module_details_block(item.usage, item.page));
  card.append(details);

  const actions = el("div", "lib-actions");
  const manage = el("button", "btn small", t("modules.library.open_modules"));
  manage.addEventListener("click", () => switch_page("modules"));
  actions.append(manage);
  card.append(actions);

  const toggle_card = (event) => toggle_expanded(card, state.expanded_library, item.id, event);
  card.addEventListener("click", toggle_card);
  card.addEventListener("keydown", toggle_card);
  return card;
}

function render_native_library() {
  const list = $("native-library-list");
  const status_el = $("lib-status");
  const filter = ($("lib-search").value || "").trim().toLowerCase();
  const show_beta = $("lib-native-beta").checked;
  const native = native_snapshot();
  const items = (native && native.items) || [];
  const registry_status = (native && native.status) || {};

  const installed_all = ((state.modules && state.modules.items) || [])
    .filter((item) => item.kind === "native");
  const installed_by_id = new Map(installed_all.map((item) => [String(item.id).toLowerCase(), item]));
  const entry_ids = new Set(items.map((item) => String(item.id).toLowerCase()));
  const local_only = installed_all.filter((item) => !entry_ids.has(String(item.id).toLowerCase()));

  if (!native) {
    status_el.textContent = t("modules.native.not_loaded");
    status_el.title = "";
    list.textContent = "";
    list.append(el("div", "empty", t("modules.native.not_loaded")));
    return;
  }

  if (registry_status.phase === "downloading" || registry_status.phase === "installing") {
    const percent = registry_status.total > 0
      ? Math.min(100, (registry_status.received / registry_status.total) * 100)
      : 0;
    status_el.textContent = registry_status.phase === "installing"
      ? t("modules.library.installing")
      : t("modules.library.downloading", {
          percent: percent.toFixed(0),
          received: (registry_status.received / 1048576).toFixed(1),
          total: registry_status.total ? (registry_status.total / 1048576).toFixed(1) : "?",
        });
  } else if (registry_status.phase === "error") {
    status_el.textContent = t("modules.library.error", { error: registry_status.error || "?" });
  } else if (registry_status.refreshing) {
    status_el.textContent = t("modules.library.refreshing");
  } else if (registry_status.refresh_error) {
    status_el.textContent = t("modules.library.error", { error: registry_status.refresh_error });
  } else if (registry_status.stale) {
    status_el.textContent = t("modules.library.stale", { time: registry_status.fetched_at || "—" });
  } else {
    status_el.textContent = t("modules.native.count", {
      count: items.length,
      installed: installed_all.length,
    });
  }
  status_el.title = registry_status.error || registry_status.refresh_error || "";
  $("lib-refresh").disabled = !!registry_status.refreshing;

  const matches = (item) => {
    const text = `${item.name} ${item.author} ${native_text(item, "summary")} ` +
      `${native_text(item, "description")} ${(item.tags || []).join(" ")}`.toLowerCase();
    return !filter || text.includes(filter);
  };
  const visible = items.filter((item) => {
    if (item.latest.channel === "beta" && !show_beta) {
      return false;
    }
    return matches(item);
  });
  const local_visible = local_only.filter((item) => {
    const text = `${item.name} ${item.author} ${item.description}`.toLowerCase();
    return !filter || text.includes(filter);
  });

  list.textContent = "";
  if (!visible.length && !local_visible.length) {
    list.append(el("div", "empty", items.length || local_only.length
      ? t("modules.library.no_match") : t("modules.native.empty")));
    return;
  }
  for (const item of visible) {
    const installed = installed_by_id.get(String(item.id).toLowerCase());
    list.append(native_library_card(item, installed, registry_status));
  }
  for (const item of local_visible) {
    list.append(native_installed_card(item));
  }
}

function render_library() {
  const list = $("library-list");
  if (!list) {
    return;
  }

  const native = state.library_tab === "native";
  document.querySelectorAll("#lib-tabs .tab").forEach((tab) => {
    tab.classList.toggle("active", tab.dataset.libTab === state.library_tab);
  });
  $("lib-refresh").hidden = false;
  $("lib-native-beta-wrap").hidden = !native;
  $("lib-native-install").hidden = !native;
  list.hidden = native;
  $("native-library-list").hidden = !native;
  $("library-hint").hidden = native;
  $("native-library-hint").hidden = !native;
  if (native) {
    render_native_library();
    return;
  }
  const lib = state.library;
  const status_el = $("lib-status");
  if (!lib) {
    status_el.textContent = t("modules.library.not_loaded");
    if (!list.childElementCount) {
      list.append(el("div", "empty", t("modules.library.not_loaded")));
    }
    return;
  }

  const status = lib.status || {};
  if (status.phase === "downloading" || status.phase === "installing") {
    const percent = status.total > 0 ? Math.min(100, (status.received / status.total) * 100) : 0;
    status_el.textContent = status.phase === "installing"
      ? t("modules.library.installing")
      : t("modules.library.downloading", {
          percent: percent.toFixed(0),
          received: (status.received / 1048576).toFixed(1),
          total: status.total ? (status.total / 1048576).toFixed(1) : "?",
        });
  } else if (status.phase === "error") {
    status_el.textContent = t("modules.library.error", { error: status.error || "?" });
  } else if (status.refreshing) {
    status_el.textContent = t("modules.library.refreshing");
  } else if (status.refresh_error) {
    status_el.textContent = t("modules.library.error", { error: status.refresh_error });
  } else if (status.stale) {
    status_el.textContent = t("modules.library.stale", { time: status.fetched_at || "—" });
  } else {
    status_el.textContent = t("modules.library.updated", { time: status.fetched_at || "—" });
  }
  status_el.title = status.error || status.refresh_error || "";
  $("lib-refresh").disabled = !!status.refreshing;

  const filter = ($("lib-search").value || "").trim().toLowerCase();
  const all_items = lib.items || [];
  const items = all_items.filter((item) => {
    if (!filter) {
      return true;
    }
    return `${item.name} ${item.author} ${item.description}`.toLowerCase().includes(filter);
  });
  const installed = new Map(((state.modules && state.modules.items) || [])
    .map((m) => [String(m.id).toLowerCase(), m]));

  const signature = items.map((item) => item.id).join(",") + "|" + status.phase + "|" +
    (status.install_id || "") + "|" + filter;
  if (list.dataset.signature !== signature) {
    list.dataset.signature = signature;
    list.textContent = "";
    if (!items.length) {
      list.append(el("div", "empty", all_items.length ? t("modules.library.no_match") :
        t("modules.library.empty")));
    } else {
      for (const item of items) {
        list.append(library_card(item, installed.get(String(item.id).toLowerCase()), status));
      }
    }
  } else {
    for (const item of items) {
      const card = list.querySelector(`.lib-card[data-id="${CSS.escape(item.id)}"]`);
      if (card) {
        update_library_card_progress(card, status, item.id);
      }
    }
  }
}

// 运行中的实例：多实例时"谁在跑、哪一路坏了"要分开看，所以单独一块，
// 而不是把状态塞进"磁盘上的模块"卡片里（那两者可能不一致：改了选择还没重启）。
function default_instance_name(item, instances) {
  const raw = (item.name || item.id || "module").trim();
  const base = raw.replace(/[=\[\]\r\n#;]/g, "-").slice(0, 40) || "module";
  let name = base;
  let suffix = 2;
  const taken = new Set((instances || []).map((instance) => String(instance.name).toLowerCase()));
  while (taken.has(name.toLowerCase())) {
    name = `${base}-${suffix++}`;
  }
  return name;
}

function role_options(role) {
  const options = new Map();
  const items = (state.modules && state.modules.items) || [];
  const instances = (state.modules && state.modules.instances) || [];
  const running = (state.status && state.status.modules) || [];
  const bit = ROLE_CAPS[role];
  const add = (value, label, caps) => {
    if (!value || options.has(value)) {
      return;
    }
    if (caps && bit && !(caps & bit)) {
      return;
    }
    options.set(value, label);
  };

  for (const instance of instances) {
    const item = items.find((entry) => entry.id === instance.module_id);
    add(instance.module_id, `${instance.name} · ${instance.module_name || instance.module_id}`,
        capabilities_of(item));
  }
  for (const entry of running) {
    add(entry.module_id, `${display_source(entry.name)} · ${entry.module_name || entry.module_id}`,
        Number(entry.capabilities || 0));
  }
  return options;
}

// 实例行里「停止/启动」按钮的字面值必须跟着实时状态走，
// 否则点完停止按钮还是"停止"，看起来像没生效（modules 消息只在配置变化时推）。
function instance_running_entry(instance) {
  const running = (state.status && state.status.modules) || [];
  return running.find((entry) =>
    entry.module_id === instance.module_id &&
    (entry.name === instance.name || entry.name.endsWith(`:${instance.name}`)));
}

function instance_is_live(instance) {
  const entry = instance_running_entry(instance);
  return !!entry && entry.state !== "stopped";
}

function update_instance_controls() {
  for (const controls of Object.values(state.instance_controls || {})) {
    const entry = instance_running_entry(controls.instance);
    // 新增实例只在引擎启动时加载：没重启引擎前它不在运行列表里，点启动/重启
    // 只会收到 "unknown instance"。这里直接禁用，并把原因写在 tooltip 上。
    const known = !!state.status && state.connected;
    const loaded = !!entry;
    const live = loaded && entry.state !== "stopped";
    controls.toggle.textContent = live ? t("modules.instance.stop") : t("modules.instance.start");
    controls.toggle.dataset.role = live ? "stop" : "start";
    const hint = known && !loaded ? t("modules.instance.not_loaded_hint") : "";
    controls.toggle.title = hint;
    controls.restart.title = hint;
    controls.toggle.disabled = !!controls.busy || (known && !loaded);
    controls.restart.disabled = !!controls.busy || (known && !loaded);
    if (controls.pending) {
      controls.pending.hidden = !(known && !loaded);
    }
  }
}

// 停止/重启要等宿主退出+重新就绪，几百毫秒内再点一次只会重复排队；
// 先禁用一小会儿，状态消息回来后仍会按真实状态刷新文字。
function lock_instance_controls(name) {
  const controls = (state.instance_controls || {})[name];
  if (!controls) {
    return;
  }
  controls.busy = true;
  update_instance_controls();
  setTimeout(() => {
    const latest = (state.instance_controls || {})[name];
    if (latest) {
      latest.busy = false;
      update_instance_controls();
    }
  }, 2500);
}

function render_instance_section(data) {
  const list = $("instance-list");
  const grid = $("role-grid");
  if (!list || !grid) {
    return;
  }
  const instances = data.instances || [];
  state.instance_controls = {};
  list.textContent = "";
  if (!instances.length) {
    list.append(el("div", "muted", t("modules.instances.empty")));
  } else {
    for (const instance of instances) {
      const row = el("div", "instance-row");
      row.append(el("b", "instance-name", instance.name));
      row.append(el("span", "instance-module", instance.module_name || instance.module_id));
      // 「独立进程」只对原生模块有意义；VRCFT 模块永远跑在 ModuleProcess.exe 里，
      // 给它一个开关只会让人以为能切回进程内。
      if (instance.kind === "native") {
        const host = el("label", "switch instance-host");
        host.title = t("modules.instance.host_hint");
        const host_checkbox = document.createElement("input");
        host_checkbox.type = "checkbox";
        host_checkbox.checked = !!instance.host_process;
        host_checkbox.addEventListener("change", () => {
          send({
            type: "set_instance_host",
            name: instance.name,
            host_process: host_checkbox.checked,
          });
        });
        host.append(host_checkbox, el("span", "", t("modules.instance.host")));
        row.append(host);
      } else {
        row.append(el("span", "muted instance-host-fixed", t("modules.instance.vrcft_host")));
      }
      if (!instance.enabled) {
        row.append(el("span", "chip err", t("modules.instance.unavailable")));
      }
      // 配置里有、引擎还没加载（刚添加）：告诉用户差一步重启引擎
      const pending = el("span", "chip warn", t("modules.instance.not_loaded"));
      pending.hidden = true;
      row.append(pending);

      const toggle = el("button", "btn ghost small", t("modules.instance.start"));
      toggle.dataset.role = "start";
      // 点击时再算 live：渲染到点击之间模块可能已经崩溃/自愈了
      toggle.addEventListener("click", () => {
        const live = instance_is_live(instance);
        send({ type: live ? "stop_instance" : "start_instance", name: instance.name });
        lock_instance_controls(instance.name);
      });
      const restart = el("button", "btn ghost small", t("modules.instance.restart"));
      restart.dataset.role = "restart";
      restart.addEventListener("click", () => {
        send({ type: "restart_instance", name: instance.name });
        lock_instance_controls(instance.name);
      });
      row.append(toggle, restart);
      state.instance_controls[instance.name] = { instance, toggle, restart, pending, busy: false };
      const remove = el("button", "btn danger small", t("modules.instance.remove"));
      remove.addEventListener("click", async () => {
        const text = t("modules.instance.remove_confirm", { name: instance.name });
        if (await ask_confirm({
          title: t("modules.instance.remove_title"),
          message: text,
          danger: true,
        })) {
          send({ type: "remove_instance", name: instance.name });
        }
      });
      row.append(remove);
      list.append(row);
    }
    update_instance_controls();
  }

  const roles = data.roles || {};
  grid.textContent = "";
  for (const role of ROLE_KEYS) {
    const row = el("div", "role-row");
    row.append(el("span", "role-label", t(`role.${role}`)));
    const select = document.createElement("select");
    select.className = "select role-select";
    select.dataset.role = role;
    const auto = document.createElement("option");
    auto.value = "";
    auto.textContent = t("modules.roles.auto");
    select.append(auto);

    const values = role_options(role);
    for (const [value, label] of values) {
      const option = document.createElement("option");
      option.value = value;
      option.textContent = label;
      select.append(option);
    }
    const saved = roles[role] || "";
    if (saved && !values.has(saved)) {
      // 配置指向的模块没有在本次运行里出现：仍显示出来，让用户知道配置没丢。
      const option = document.createElement("option");
      option.value = saved;
      option.textContent = `${saved} · ${t("modules.roles.not_running")}`;
      select.append(option);
    }
    select.value = saved;
    select.addEventListener("change", () => {
      const payload = { type: "set_module_roles" };
      for (const key of ROLE_KEYS) {
        const node = grid.querySelector(`.role-select[data-role="${key}"]`);
        payload[key] = node ? node.value : "";
      }
      send(payload);
    });
    row.append(select);
    grid.append(row);
  }
}

function render_role_hint() {
  const hint = $("role-hint");
  if (!hint) {
    return;
  }
  const status = state.status;
  if (!status || !status.frames_in) {
    hint.hidden = true;
    return;
  }
  const sources = status.sources || [];
  const missing = [];
  for (const role of ROLE_KEYS) {
    if (!sources.some((source) => source[role])) {
      missing.push(t(`role.${role}`));
    }
  }
  if (!missing.length) {
    hint.hidden = true;
    return;
  }
  hint.hidden = false;
  hint.className = "role-hint warn";
  hint.textContent = t("modules.roles.missing", { roles: missing.join(" / ") });
}

function render_running_modules(modules) {
  const list = $("running-list");
  if (!list) {
    return;
  }
  const running = modules || [];

  if (!running.length) {
    list.textContent = "";
    delete list.dataset.signature;
    state.running_rows = [];
    list.append(el("div", "muted", t("modules.running.empty")));
    return;
  }

  // 按实例身份而不是行数判断是否重建：删掉一个再换成另一个时行数不变，
  // 只看数量会把旧实例名留在界面上，chip 却已经来自新实例。
  const signature = running.map((item) => `${item.name}\u0000${item.module_id}`).join("\u0001");
  if (list.dataset.signature !== signature) {
    list.dataset.signature = signature;
    list.textContent = "";
    state.running_rows = running.map(() => {
      const row = el("div", "running-row");
      const name = el("b", "running-name", "");
      const module_name = el("span", "running-module", "");
      const chip = el("span", "chip", "");
      row.append(name, module_name, chip);
      list.append(row);

      const extra = el("div", "running-extra");
      list.append(extra);
      return { row, name, module_name, chip, extra };
    });
  }

  running.forEach((item, index) => {
    const ui = state.running_rows[index];
    if (!ui) {
      return;
    }
    ui.name.textContent = display_source(item.name);
    ui.name.title = item.name;
    ui.module_name.textContent = item.module_name || item.module_id;
    const chip_state = format_state(item.state);
    ui.chip.className = `chip ${chip_state.cls}`.trim();
    ui.chip.textContent = chip_state.text;

    const parts = [];
    if (item.host_process) {
      parts.push(t("modules.running.host"));
    }
    parts.push(t("modules.restarts", { count: item.restarts || 0 }));
    if (item.error) {
      // 模块抛出来的经常是整段 .NET 栈：只放前几行，全文挂 title
      parts.push(item.error.slice(0, 160));
    }
    ui.extra.textContent = parts.join(" · ");
    ui.extra.title = item.error || "";
  });
}

// 卡片上的 chip 也反映运行态（"已安装"和"运行中"不该混淆）
function running_state_of(module_id) {
  const running = (state.status && state.status.modules) || [];
  const hit = running.find((item) => item.module_id === module_id);
  return hit ? hit.state : null;
}

// 不重建 DOM 地刷新已装模块卡片的 chip 与错误行：modules 消息只在配置变化时推，
// 而"初始化中 → 运行中"、模块自愈清错都只能从 1Hz 的 status 里看到。
function update_module_chips(modules) {
  const list = $("module-list");
  const items = (state.modules && state.modules.items) || [];
  if (!list || !items.length) {
    return;
  }
  const live = modules || [];
  for (const card of list.querySelectorAll(".module-card")) {
    const item = items.find((entry) => entry.id === card.dataset.id);
    if (!item) {
      continue;
    }
    const chip_state = module_chip(item);
    const chip = card.querySelector("[data-role=chip]");
    if (chip) {
      chip.className = `chip ${chip_state.cls}`.trim();
      chip.textContent = chip_state.text;
    }
    const entry = live.find((row) => row.module_id === item.id);
    const message = entry && entry.error ? entry.error : "";
    const error = card.querySelector("[data-role=error]");
    if (error) {
      error.hidden = !message;
      error.textContent = message.slice(0, 400);
      error.title = message;
    }
  }
}

// ---------- 渲染：校准 ----------
//
// 两条消息分工：calibration 是"档案"（低频，连接时与任何改动后），preview 是"实时数值"
// （30 Hz）。preview 只改数字、不重建 DOM——重建会把正在拖的滑杆从手指底下换掉。

function face_regions(name) {
  if (!name || !state.face_map || !state.face_map.shape_regions) {
    return [];
  }
  return state.face_map.shape_regions[name] || [];
}

// 一张合并卡代表左右两个形状：只取第一个名字会让"左右合并"的卡片在模型上只亮一边，
// 用户看到的是"右边调了却不亮"。所以选中项一律按名字列表取并集。
function face_regions_of(names) {
  const list = Array.isArray(names) ? names : (names ? [names] : []);
  const out = [];
  for (const name of list) {
    for (const region of face_regions(name)) {
      if (!out.includes(region)) {
        out.push(region);
      }
    }
  }
  return out;
}

function rows_selected(names) {
  const selected = state.face_selected;
  return !!selected && names.length === selected.length &&
    names.every((name) => selected.includes(name));
}

// 镜像默认开：模型自己的右侧要出现在屏幕右侧（像照镜子），
// 否则"调右脸"的人会看到左边在动，卡片的左右标签和模型对不上。
// 和左右合并一样属于界面偏好，存 localStorage，不进校准档案。
function load_cal_mirror() {
  try {
    const raw = localStorage.getItem("fgb.cal.mirror");
    return raw === null ? true : raw === "1";
  } catch (error) {
    return true;
  }
}

function save_cal_mirror() {
  try {
    localStorage.setItem("fgb.cal.mirror", state.face_mirror ? "1" : "0");
  } catch (error) {
    // 存不下只影响下次打开还记不记得，不影响这一屏
  }
}

function apply_cal_mirror() {
  const button = $("cal-mirror");
  if (button) {
    button.classList.toggle("mirror-on", state.face_mirror);
    button.setAttribute("aria-pressed", state.face_mirror ? "true" : "false");
  }
  if (state.face_renderer) {
    state.face_renderer.set_mirror(state.face_mirror);
  }
  if (state.face_fallback) {
    state.face_fallback.set_mirror(state.face_mirror);
  }
}

function face_shape_names() {
  return ((state.calibration && state.calibration.shapes) || []).map((shape) => shape.name);
}

function update_face_ui() {
  const pill = $("cal-face-state");
  if (!pill) {
    return;
  }
  const mode = state.face_mode;
  pill.textContent = t(`calibration.preview.state.${mode}`);
  pill.className = "pill" +
    (mode === "3d" ? " accent" : "") +
    (mode === "2d" || mode === "error" ? " warn" : "");

  const has3d = mode === "3d" && !!state.face_renderer;
  const has2d = mode === "2d" && !!state.face_fallback;
  $("cal-canvas").hidden = !has3d;
  $("cal-fallback").hidden = !has2d;
  $("cal-stage-empty").hidden = has3d || has2d;

  if (!has3d && !has2d) {
    $("cal-stage-empty").textContent = mode === "error"
      ? t("calibration.preview.error", { error: state.face_error || "?" })
      : t("calibration.preview.empty");
  }

  const detail = $("cal-face-detail");
  if (mode === "error") {
    detail.textContent = t("calibration.preview.error", { error: state.face_error || "?" });
    return;
  }
  const selected = state.face_selected;
  const regions = face_regions_of(selected);
  if (selected) {
    detail.textContent = regions.length
      ? t("calibration.preview.regions", { regions: regions.join(" · ") })
      : t("calibration.preview.numeric_only_detail");
    return;
  }
  detail.textContent = mode === "2d"
    ? t("calibration.preview.fallback")
    : t("calibration.preview.hint");
}

// names 是这张卡覆盖的形状：合并卡是两个名字，拆开/单侧卡是一个。null 表示取消选中。
function select_face_shape(names) {
  const list = Array.isArray(names) ? names.filter(Boolean) : (names ? [names] : []);
  state.face_selected = list.length ? list : null;
  for (const row of state.cal_rows) {
    row.element.classList.toggle("selected", rows_selected(row.names));
  }
  const regions = face_regions_of(state.face_selected);
  if (state.face_renderer) {
    state.face_renderer.set_highlight(regions);
  }
  if (state.face_fallback) {
    state.face_fallback.set_highlight(regions);
  }
  update_face_ui();
}

async function ensure_face_loaded() {
  if (state.face_loading || state.face_mode === "loading" ||
      state.face_mode === "3d" || state.face_mode === "2d") {
    return;
  }
  state.face_loading = true;
  state.face_mode = "loading";
  state.face_error = "";
  update_face_ui();
  try {
    const map_response = await fetch("face/face_map.json", { cache: "force-cache" });
    if (!map_response.ok) {
      throw new Error(`face_map.json HTTP ${map_response.status}`);
    }
    const map = await map_response.json();
    // 模型文件名以映射表为准：换资产时只改 face_map.model，页面不用动
    const model_name = map.model || "head_v2.fgbface";
    const model_response = await fetch(`face/${model_name}`, { cache: "force-cache" });
    if (!model_response.ok) {
      throw new Error(`${model_name} HTTP ${model_response.status}`);
    }
    const buffer = await model_response.arrayBuffer();
    state.face_map = map;

    // 2D 降级先建好：WebGL2 初始化失败时直接切过去，校准功能不受影响
    state.face_fallback = new window.FGBFace.Fallback(
      document.querySelector("#cal-fallback svg"));
    state.face_fallback.set_highlight(face_regions_of(state.face_selected));
    state.face_fallback.set_mirror(state.face_mirror);

    try {
      const model = window.FGBFace.parse_model(buffer);
      const renderer = new window.FGBFace.Renderer($("cal-canvas"), model, map);
      renderer.set_shape_indices(face_shape_names());
      renderer.set_eye(state.preview && state.preview.eye);
      renderer.set_values(state.preview ? state.preview.out : []);
      renderer.set_highlight(face_regions_of(state.face_selected));
      renderer.set_mirror(state.face_mirror);
      state.face_renderer = renderer;
      state.face_mode = "3d";
      if (state.view === "calibration") {
        renderer.start();
      }
    } catch (error) {
      state.face_mode = "2d";
      state.face_error = String((error && error.message) || error);
    }
  } catch (error) {
    state.face_mode = "error";
    state.face_error = String((error && error.message) || error);
  } finally {
    state.face_loading = false;
    update_face_ui();
    // 模型映射到了之后，行里要出现「仅数值」标记
    if (state.calibration && state.view === "calibration") {
      render_calibration();
    }
  }
}

// 校准：形状名称、分组、曲线
//
// shapes.json 是"人话"来源：协议名（不可改）→ 中文名/英文名/分组/一句话说明。
// 它和 face_map.json 是两份数据：前者描述"这个参数是什么"，后者描述"它在模型上动哪里"。
// 换模型资产时只动后者，名字不该跟着变。

const CAL_MIN_SPAN = 0.02;
const CAL_STEP_BAND = 0.02;
const CAL_CURVE_PRESETS = [
  ["linear", "calibration.curve.linear"],
  ["ease_in", "calibration.curve.ease_in"],
  ["ease_out", "calibration.curve.ease_out"],
  ["smooth", "calibration.curve.smooth"],
  ["step", "calibration.curve.step"],
];

function cal_clamp(v) {
  return Math.max(0, Math.min(1, v));
}

function shape_info(name) {
  const table = state.shape_labels && state.shape_labels.shapes;
  return (table && table[name]) || null;
}

// shapes.json / param_desc.json 里每个条目都带 zh / en / ja 三个字段，
// 字段名就是语言代号。缺某一种语言时按 ja → en → zh 依次回落：
// 宁可显示另一种语言，也不要让整张卡片变成空白。
function localized(info, fallback = "") {
  if (!info) {
    return fallback;
  }
  return info[lang] || info.ja || info.en || info.zh || fallback;
}

function shape_label(name) {
  return localized(shape_info(name), name);
}

function shape_tip(name) {
  const info = shape_info(name);
  if (!info) {
    return "";
  }
  // 提示句只有中文和日语两版；英文界面不显示（数据里本来就没有英文 tip）
  if (lang === "ja") {
    return info.tip_ja || "";
  }
  if (lang === "zh") {
    return info.tip || "";
  }
  return "";
}

// 参数页卡片的一句话说明。基础 88 个形状的名字在 shapes.json（校准页共用），
// 其余（v2 派生 / v1 legacy）在 param_desc.json；两份都拿不到就只显示协议名。
function param_desc(name) {
  const key = name.startsWith("v2/") ? name.slice(3) : name;
  const params = state.param_desc && state.param_desc.params;
  return localized((params && params[key]) || shape_info(key), "");
}

// 说明表是异步到的，也可能因为切语言而变：把已建好的格子刷一遍，不重建 DOM
function refresh_param_descs() {
  for (const cell of state.cells) {
    const text = param_desc(cell.name || "");
    cell.element.dataset.desc = text.toLowerCase();
    if (cell.desc) {
      cell.desc.textContent = text;
    }
  }
}

function shape_group_id(name) {
  const info = shape_info(name);
  return (info && info.group) || "";
}

function shape_groups() {
  const table = state.shape_labels;
  if (!table || !Array.isArray(table.groups)) {
    return [{ id: "", zh: "", en: "" }];
  }
  return table.groups;
}

// 曲线求值必须和后端 apply_curve 一致：缩略图和实际输出不同步，
// 用户就会觉得"我看到的不是我在用的"。
// 单调三次 Hermite 的切线（Fritsch–Carlson），与后端 curve_tangents 逐行对应。
// 表情映射必须连续：折线在控制点有折角，普通样条又会过冲，两者放到脸上都是"抽"。
function cal_curve_tangents(points) {
  const n = points.length;
  const slope = [];
  for (let i = 0; i < n - 1; i += 1) {
    const dx = points[i + 1][0] - points[i][0];
    slope[i] = dx > 1e-6 ? (points[i + 1][1] - points[i][1]) / dx : 0;
  }
  const tangent = new Array(n).fill(0);
  if (n === 2) {
    tangent[0] = slope[0];
    tangent[1] = slope[0];
    return tangent;
  }
  tangent[0] = slope[0];
  tangent[n - 1] = slope[n - 2];
  for (let i = 1; i < n - 1; i += 1) {
    tangent[i] = 0.5 * (slope[i - 1] + slope[i]);
  }
  for (let i = 0; i < n - 1; i += 1) {
    if (Math.abs(slope[i]) < 1e-6) {
      tangent[i] = 0;
      tangent[i + 1] = 0;
      continue;
    }
    const a = tangent[i] / slope[i];
    const b = tangent[i + 1] / slope[i];
    const s = a * a + b * b;
    if (s > 9) {
      const tau = 3 / Math.sqrt(s);
      tangent[i] = tau * a * slope[i];
      tangent[i + 1] = tau * b * slope[i];
    }
  }
  return tangent;
}

function cal_hermite(y0, y1, m0, m1, dx, u) {
  const u2 = u * u;
  const u3 = u2 * u;
  return (2 * u3 - 3 * u2 + 1) * y0 + (u3 - 2 * u2 + u) * dx * m0 +
    (-2 * u3 + 3 * u2) * y1 + (u3 - u2) * dx * m1;
}

function cal_curve_value(spec, t) {
  t = cal_clamp(t);
  const name = spec.curve || "linear";
  if (name.indexOf("custom:") === 0) {
    const points = spec.points;
    if (!points || points.length < 2) {
      return t;
    }
    if (t <= points[0][0]) {
      return points[0][1];
    }
    const tangent = cal_curve_tangents(points);
    for (let i = 1; i < points.length; i += 1) {
      if (t <= points[i][0]) {
        const dx = points[i][0] - points[i - 1][0];
        if (dx <= 1e-6) {
          return points[i][1];
        }
        const u = (t - points[i - 1][0]) / dx;
        return cal_clamp(cal_hermite(points[i - 1][1], points[i][1],
          tangent[i - 1], tangent[i], dx, u));
      }
    }
    return points[points.length - 1][1];
  }
  if (name === "ease_in") {
    return t * t;
  }
  if (name === "ease_out") {
    return t * (2 - t);
  }
  if (name === "smooth") {
    return t * t * (3 - 2 * t);
  }
  if (name === "step") {
    const threshold = cal_clamp(spec.param === undefined ? 0.5 : spec.param);
    if (t <= threshold - CAL_STEP_BAND) {
      return 0;
    }
    if (t >= threshold + CAL_STEP_BAND) {
      return 1;
    }
    return (t - (threshold - CAL_STEP_BAND)) / (2 * CAL_STEP_BAND);
  }
  return t;
}

function cal_curve_points(spec, samples) {
  const out = [];
  for (let i = 0; i <= samples; i += 1) {
    const t = i / samples;
    out.push([t, cal_curve_value(spec, t)]);
  }
  return out;
}

// 采样点 → SVG path。pad 给描边留位置，否则 0 和 1 两端会被裁掉半条线。
// 采样密度按"缩略图看不出来折角"定：32 段足够让 28×18 的小图和 140×140 的画布都顺滑。
function cal_curve_path(spec, w, h, pad) {
  const points = cal_curve_points(spec, 32);
  return points.map(([x, y], i) => {
    const px = pad + x * (w - pad * 2);
    const py = h - pad - y * (h - pad * 2);
    return `${i === 0 ? "M" : "L"}${px.toFixed(2)} ${py.toFixed(2)}`;
  }).join(" ");
}

function cal_curve_icon(spec) {
  const w = 28;
  const h = 18;
  return `<svg viewBox="0 0 ${w} ${h}" aria-hidden="true"><path d="${cal_curve_path(spec, w, h, 2)}" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round"/></svg>`;
}

// "custom:2" → 2；预设返回 -1
function cal_custom_slot(curve) {
  return curve && curve.indexOf("custom:") === 0 ? Number(curve.slice(7)) : -1;
}

function cal_parse_points(text) {
  if (!text) {
    return [];
  }
  return text.split(/\s+/).filter(Boolean).map((token) => {
    const [x, y] = token.split(",");
    return [Number(x) || 0, Number(y) || 0];
  });
}

function cal_points_text(points) {
  return points.map(([x, y]) => `${x.toFixed(3)},${y.toFixed(3)}`).join(" ");
}

// 行的曲线描述：把 "custom:N" 展开成实际控制点，画图和求值都只认这个对象。
// 正在编辑的那一行优先用浮层里的草稿点：服务端广播回来之前，缩略图也得跟着手走。
function row_curve_spec(row) {
  const slot = cal_custom_slot(row.curve);
  const pop = state.curve_pop;
  if (slot >= 0 && pop && pop.row === row && pop.slot === slot && pop.points.length >= 2) {
    return { curve: row.curve, param: row.curve_param, points: pop.points };
  }
  const text = slot >= 0 && state.calibration
    ? ((state.calibration.curves || [])[slot] || "") : "";
  return { curve: row.curve, param: row.curve_param, points: cal_parse_points(text) };
}

function cal_apply_filter() {
  const text = ($("cal-search").value || "").trim().toLowerCase();
  const only_active = $("cal-only-active").checked;
  let visible = 0;
  for (const group of state.cal_groups) {
    let shown = 0;
    for (const row of group.items) {
      const show = (!text || row.haystack.includes(text)) &&
        (!only_active || row.check.checked);
      row.element.hidden = !show;
      if (show) {
        shown += 1;
      }
    }
    group.element.hidden = shown === 0;
    group.count.textContent = String(shown);
    visible += shown;
  }
  $("cal-empty").hidden = visible !== 0;
}

// 哪些"左右对"被拆开了。存 localStorage 而不是校准档案：这属于界面偏好，
// 换台机器/换份档案不该让卡片的组织方式跟着变。
function load_split_pairs() {
  try {
    const raw = JSON.parse(localStorage.getItem("fgb.cal.splitPairs") || "[]");
    return new Set(Array.isArray(raw) ? raw : []);
  } catch (error) {
    return new Set();
  }
}

function save_split_pairs() {
  try {
    localStorage.setItem("fgb.cal.splitPairs", JSON.stringify([...state.split_pairs]));
  } catch (error) {
    // 存不下只影响"下次打开记不记得"，不影响校准本身
  }
}

// 左右成对的形状共用一张卡片：88 项里有一半是镜像对，分开显示就是同一件事看两遍。
// 默认同步调，需要时可以单独拆开（状态存在 localStorage，属于界面偏好而不是校准数据）。
function pair_base(name) {
  if (name.endsWith("Right")) {
    return name.slice(0, -5);
  }
  if (name.endsWith("Left")) {
    return name.slice(0, -4);
  }
  return "";
}

function paired_label(name) {
  const label = shape_label(name);
  if (lang === "zh") {
    // "右眼 眯眼" → "双眼 眯眼"；"右嘴角 上提" → "双嘴角 上提"
    return label.replace(/^[左右]/, "双");
  }
  if (lang === "ja") {
    // "右目 細目" → "両目 細目"
    return label.replace(/^[左右]/, "両");
  }
  return `${label.replace(/\bright\b|\bleft\b/gi, "").replace(/\s+/g, " ").trim()} (L/R)`;
}

// 名字像一对不代表是镜像。"JawRight / JawLeft" 是"下颌向右 / 向左"两个相反动作，
// 把它们的 lo/hi 绑在一起调，人就只能同时往两边撇嘴。这类在 shapes.json 里标 mirror:false。
function can_pair(name) {
  const info = shape_info(name);
  return !info || info.mirror !== false;
}

function build_cal_rows(shapes) {
  const list = $("cal-list");
  list.textContent = "";
  state.cal_rows = [];
  state.cal_groups = [];

  // 配对：遍历时先到的那一侧把另一侧领走，落单的（JawOpen 这类）自己一张卡
  const by_name = new Map();
  shapes.forEach((shape, index) => by_name.set(shape.name, index));
  const seen = new Set();
  const entries = [];
  for (const shape of shapes) {
    if (seen.has(shape.name)) {
      continue;
    }
    const partner = mirror_shape_name(shape.name);
    const split = state.split_pairs.has(pair_base(shape.name));
    if (partner && by_name.has(partner) && can_pair(shape.name) && !split) {
      seen.add(shape.name);
      seen.add(partner);
      entries.push({ names: [shape.name, partner], indices: [by_name.get(shape.name), by_name.get(partner)] });
    } else {
      seen.add(shape.name);
      entries.push({ names: [shape.name], indices: [by_name.get(shape.name)] });
    }
  }

  // 再按分组桶装：88 个形状平铺找不到东西
  const buckets = new Map();
  for (const group of shape_groups()) {
    buckets.set(group.id, []);
  }
  for (const entry of entries) {
    const gid = shape_group_id(entry.names[0]);
    if (!buckets.has(gid)) {
      buckets.set(gid, []);
    }
    buckets.get(gid).push(entry);
  }

  for (const group of shape_groups()) {
    const items = buckets.get(group.id) || [];
    if (!items.length) {
      continue;
    }
    const details = document.createElement("details");
    details.className = "cal-group";
    details.open = true;
    const summary = document.createElement("summary");
    const count = el("span", "cal-group-count", "0");
    summary.append(el("b", "", localized(group, group.id)), count);
    details.append(summary);
    const body = el("div", "cal-group-body");
    details.append(body);
    list.append(details);

    const group_rows = [];
    for (const entry of items) {
      const row = build_cal_row(entry.names, entry.indices, shapes);
      body.append(row.element);
      state.cal_rows.push(row);
      group_rows.push(row);
    }
    state.cal_groups.push({ element: details, count, items: group_rows });
  }

  // 顺序按分组排了，但 index 仍是协议顺序：preview 的 raw/out 数组按协议顺序发
  state.cal_rows.sort((a, b) => a.index - b.index);
  state.cal_wide_index = shapes.findIndex((shape) => shape.name === "EyeWideLeft");
  state.cal_wide_index_r = shapes.findIndex((shape) => shape.name === "EyeWideRight");
}

function build_cal_row(names, indices, shapes) {
  const shape = shapes[indices[0]];
  const paired = names.length > 1;
  const row = el("div", "cal-row");
  row.dataset.name = names.join(" ").toLowerCase();
  row.dataset.index = String(indices[0]);

  // 合并卡的数值取两侧平均：两边曾经单独调过时，拖一下就会重新对齐
  const avg = (key, fallback) => {
    const values = indices.map((i) => Number(shapes[i][key]));
    return values.reduce((a, b) => a + b, 0) / Math.max(1, values.length) || fallback;
  };

  const ui = {
    element: row,
    index: indices[0],
    indices,
    names,
    name: names[0],
    paired,
    check: null,
    raw: el("span", "cal-raw", "—"),
    out: el("span", "cal-out", "—"),
    lo: avg("lo", 0),
    hi: avg("hi", 1),
    curve: shape.curve || "linear",
    curve_param: Number(shape.curve_param === undefined ? 0.5 : shape.curve_param),
    lo_input: null,
    hi_input: null,
    span: null,
    thumb_lo: null,
    thumb_hi: null,
    curve_btn: null,
    dragging: false,
    drag: null,
    timer: null,
    haystack: "",
  };

  const head = el("div", "cal-head");
  const name_label = el("label", "cal-name");
  const check = document.createElement("input");
  check.type = "checkbox";
  check.checked = indices.every((i) => shapes[i].active);
  ui.check = check;

  const names_box = el("span", "cal-names");
  names_box.append(el("b", "cal-zh", paired ? paired_label(names[0]) : shape_label(shape.name)));
  // 说明放在协议名后面同一行：它原来单独占一列，被右边的「原/出」挤到只剩省略号
  const sub = el("span", "cal-en");
  sub.append(el("span", "cal-en-name", paired ? pair_base(names[0]) : shape.name));
  const tip = shape_tip(shape.name);
  if (tip) {
    sub.append(el("span", "cal-tip", `· ${tip}`));
  }
  names_box.append(sub);
  name_label.append(check, names_box);
  name_label.title = tip ? `${shape_label(shape.name)}｜${tip}` : names.join(" / ");

  head.append(name_label);

  // 右侧一列固定宽度：数值、区域、按钮各就各位，89 行竖着看才对得齐。
  // 之前直接往 head 里塞，任何一项内容变长都会把前面的「原/出」推走。
  const tail = el("div", "cal-tail");
  tail.append(ui.raw, ui.out);

  const region_slot = el("span", "cal-region-slot");
  if (state.face_map) {
    // 合并卡把两侧区域去重后显示：eyelidR + eyelidL → "eyelid"，
    // 直接并集会得到 "eyelidR · cheekR · eyelidL" 这种又长又乱的串
    const regions = paired
      ? [...new Set(names.flatMap((name) => face_regions(name)).map((name) => name.replace(/[LR]$/, "")))]
      : face_regions(names[0]);
    if (regions.length) {
      region_slot.append(el("span", "cal-model-region", regions.slice(0, 3).join(" · ")));
    } else {
      // 没有模型映射就必须标出来：否则用户调了半天看不到变化，会以为坏了
      region_slot.append(el("span", "cal-model-none", t("calibration.preview.numeric_only")));
    }
  }
  tail.append(region_slot);

  const SPLIT_ICON = '<svg viewBox="0 0 16 12" aria-hidden="true"><path d="M1 3.5h8M6.5 1.5l2.5 2-2.5 2M15 8.5H7M9.5 6.5L7 8.5l2.5 2" fill="none" stroke="currentColor" stroke-width="1.2" stroke-linecap="round" stroke-linejoin="round"/></svg>';
  const toggle_split = (split) => {
    if (split) {
      state.split_pairs.add(pair_base(names[0]));
    } else {
      state.split_pairs.delete(pair_base(names[0]));
    }
    save_split_pairs();
    // 拆/合之后卡的形状集合变了，原来的"选中"已经不存在：一并清掉，
    // 免得模型上留着高亮却没有任何卡片处于选中态
    select_face_shape(null);
    $("cal-list").dataset.signature = "";
    render_calibration();
  };

  if (paired) {
    const split_btn = el("button", "cal-split-btn");
    split_btn.type = "button";
    split_btn.title = t("calibration.pair.split");
    split_btn.innerHTML = SPLIT_ICON;
    split_btn.addEventListener("click", (event) => {
      event.stopPropagation();
      toggle_split(true);
    });
    tail.append(split_btn);
  } else if (pair_base(names[0]) && can_pair(names[0])) {
    const merge_btn = el("button", "cal-split-btn active");
    merge_btn.type = "button";
    merge_btn.title = t("calibration.pair.merge");
    merge_btn.innerHTML = SPLIT_ICON;
    merge_btn.addEventListener("click", (event) => {
      event.stopPropagation();
      toggle_split(false);
    });
    tail.append(merge_btn);
  } else {
    // 占位：没有配对的行也留出同样宽度，否则这些行的「原/出」会比别人靠右
    tail.append(el("span", "cal-split-slot"));
  }

  const curve_btn = el("button", "cal-curve-btn");
  curve_btn.type = "button";
  curve_btn.addEventListener("click", (event) => {
    event.stopPropagation();
    open_curve_popover(ui, curve_btn);
  });
  ui.curve_btn = curve_btn;
  tail.append(curve_btn);

  head.append(tail);

  row.append(head);
  row.append(build_dual_range(ui));
  // 整张卡都选中：合并卡要同时高亮左右两侧的区域
  row.addEventListener("click", () => select_face_shape(names));
  // 重建列表（改曲线、拆合左右）不该丢掉选中态
  row.classList.toggle("selected", rows_selected(names));

  const info = shape_info(shape.name);
  ui.haystack = [
    names.join(" "),
    paired ? pair_base(names[0]) : "",
    shape_label(shape.name),
    paired ? paired_label(names[0]) : "",
    paired ? names.map((name) => shape_label(name)).join(" ") : "",
    (info && info.en) || "",
    (info && info.zh) || "",
    tip,
    shape_group_id(shape.name),
  ].join(" ").toLowerCase();

  check.addEventListener("change", () => push_cal_shape(ui));
  paint_curve_icon(ui);
  render_dual_range(ui);
  return ui;
}

// 两端各一个数字框，中间一条轨道两个拇指。
//
// 【为什么不用两个 input[type=range] 叠起来】原生 range 做不出"拖中间那一段整体平移"，
// 而平移恰恰是这个界面最常用的动作：调完 lo 往往要同步移 hi。自绘的代价是要自己处理
// 键盘与命中判定，但换来的是可控的手感。
function build_dual_range(ui) {
  const wrap = el("div", "cal-slider");

  const make_input = (which) => {
    const input = document.createElement("input");
    input.type = "number";
    input.className = "cal-num";
    input.min = "0";
    input.max = "1";
    input.step = "0.005";
    input.value = Number(which === "lo" ? ui.lo : ui.hi).toFixed(3);
    input.addEventListener("change", () => {
      const value = cal_clamp(Number(input.value) || 0);
      if (ui.check && !ui.check.checked) {
        ui.check.checked = true; // 手填了数就是想让它生效，别让它静默不工作
      }
      if (which === "lo") {
        ui.lo = Math.max(0, Math.min(value, ui.hi - CAL_MIN_SPAN));
      } else {
        ui.hi = Math.min(1, Math.max(value, ui.lo + CAL_MIN_SPAN));
      }
      render_dual_range(ui);
      push_cal_shape(ui);
    });
    return input;
  };
  ui.lo_input = make_input("lo");
  ui.hi_input = make_input("hi");

  const track = el("div", "cal-track");
  const rail = el("div", "cal-rail");
  const span = el("div", "cal-span");
  ui.span = span;
  ui.thumb_lo = el("div", "cal-thumb lo");
  ui.thumb_hi = el("div", "cal-thumb hi");
  for (const [thumb, which] of [[ui.thumb_lo, "lo"], [ui.thumb_hi, "hi"]]) {
    thumb.tabIndex = 0;
    thumb.setAttribute("role", "slider");
    thumb.setAttribute("aria-label", `${ui.name} ${which}`);
    thumb.addEventListener("keydown", (event) => {
      const big = event.shiftKey ? 0.05 : 0.005;
      let delta = 0;
      if (event.key === "ArrowLeft" || event.key === "ArrowDown") {
        delta = -big;
      } else if (event.key === "ArrowRight" || event.key === "ArrowUp") {
        delta = big;
      } else if (event.key === "Home") {
        delta = -1;
      } else if (event.key === "End") {
        delta = 1;
      } else {
        return;
      }
      event.preventDefault();
      nudge_dual_range(ui, which, delta);
    });
  }
  track.append(rail, span, ui.thumb_lo, ui.thumb_hi);
  track.addEventListener("pointerdown", (event) => begin_drag(ui, event));
  track.addEventListener("pointermove", (event) => move_drag(ui, event));
  track.addEventListener("pointerup", (event) => end_drag(ui, event));
  track.addEventListener("pointercancel", (event) => end_drag(ui, event));

  wrap.append(ui.lo_input, track, ui.hi_input, build_capture_buttons(ui));
  return wrap;
}

function build_capture_buttons(ui) {
  const box = el("div", "cal-capture");
  for (const which of ["lo", "hi"]) {
    const button = el("button", "btn tiny", which === "lo"
      ? t("calibration.capture.lo") : t("calibration.capture.hi"));
    button.type = "button";
    button.title = t("calibration.capture.hint", { end: which });
    button.addEventListener("click", (event) => {
      event.stopPropagation();
      capture_row_end(ui, which);
    });
    box.append(button);
  }
  return box;
}

// 单形状走后端（它顺带做"跨度太小就报错"的校验）；合并卡在前端取两侧平均，
// 因为这个动作的语义就是"两边的物理值折中一下"，发两次 capture 只会互相覆盖。
function capture_row_end(ui, which) {
  if (ui.names.length === 1) {
    send({ type: "capture_calibration", shape: ui.names[0], which });
    return;
  }
  const preview = state.preview;
  if (!preview || !preview.raw) {
    show_toast(t("calibration.capture.no_data"));
    return;
  }
  const values = ui.indices.map((index) => Number(preview.raw[index]) || 0);
  const average = values.reduce((a, b) => a + b, 0) / Math.max(1, values.length);
  if (which === "lo") {
    ui.lo = Math.max(0, Math.min(average, ui.hi - CAL_MIN_SPAN));
  } else {
    ui.hi = Math.min(1, Math.max(average, ui.lo + CAL_MIN_SPAN));
  }
  if (ui.check && !ui.check.checked) {
    ui.check.checked = true;
  }
  render_dual_range(ui);
  push_cal_shape(ui);
}

function track_value(track, client_x) {
  const rect = track.getBoundingClientRect();
  return cal_clamp((client_x - rect.left) / Math.max(1, rect.width));
}

function begin_drag(ui, event) {
  if (event.button !== 0) {
    return;
  }
  const track = event.currentTarget;
  const value = track_value(track, event.clientX);
  const px = 14 / Math.max(1, track.getBoundingClientRect().width);
  const d_lo = Math.abs(value - ui.lo);
  const d_hi = Math.abs(value - ui.hi);
  let mode;
  if (d_lo <= px) {
    mode = "lo";
  } else if (d_hi <= px) {
    mode = "hi";
  } else if (value > ui.lo && value < ui.hi) {
    mode = "pan"; // 落在中间段：整段平移，跨度不变
  } else {
    mode = d_lo < d_hi ? "lo" : "hi";
  }
  ui.drag = {
    mode,
    pointer: event.pointerId,
    start_value: value,
    start_lo: ui.lo,
    start_hi: ui.hi,
  };
  ui.dragging = true;
  track.setPointerCapture(event.pointerId);
  if (ui.check && !ui.check.checked) {
    ui.check.checked = true; // 开始拖就是在调这个形状，顺手启用，省一次点击
  }
  event.preventDefault();
  move_drag(ui, event);
}

function move_drag(ui, event) {
  if (!ui.drag || event.pointerId !== ui.drag.pointer) {
    return;
  }
  const value = track_value(event.currentTarget, event.clientX);
  const drag = ui.drag;
  if (drag.mode === "lo") {
    ui.lo = Math.max(0, Math.min(value, ui.hi - CAL_MIN_SPAN));
  } else if (drag.mode === "hi") {
    ui.hi = Math.min(1, Math.max(value, ui.lo + CAL_MIN_SPAN));
  } else {
    const delta = value - drag.start_value;
    let lo = drag.start_lo + delta;
    let hi = drag.start_hi + delta;
    if (lo < 0) {
      hi -= lo;
      lo = 0;
    }
    if (hi > 1) {
      lo -= hi - 1;
      hi = 1;
    }
    ui.lo = Math.max(0, lo);
    ui.hi = Math.min(1, hi);
  }
  render_dual_range(ui);
  queue_cal_shape(ui);
}

function end_drag(ui, event) {
  if (!ui.drag || event.pointerId !== ui.drag.pointer) {
    return;
  }
  ui.drag = null;
  ui.dragging = false;
  push_cal_shape(ui);
}

function nudge_dual_range(ui, which, delta) {
  if (delta <= -1 || delta >= 1) {
    if (which === "lo") {
      ui.lo = 0;
    } else {
      ui.hi = 1;
    }
  } else if (which === "lo") {
    ui.lo = Math.max(0, Math.min(ui.lo + delta, ui.hi - CAL_MIN_SPAN));
  } else {
    ui.hi = Math.min(1, Math.max(ui.hi + delta, ui.lo + CAL_MIN_SPAN));
  }
  render_dual_range(ui);
  queue_cal_shape(ui);
}

function render_dual_range(ui) {
  if (!ui.span) {
    return;
  }
  const lo = cal_clamp(ui.lo);
  const hi = cal_clamp(ui.hi);
  ui.span.style.left = `${lo * 100}%`;
  ui.span.style.width = `${Math.max(0, hi - lo) * 100}%`;
  ui.thumb_lo.style.left = `${lo * 100}%`;
  ui.thumb_hi.style.left = `${hi * 100}%`;
  ui.thumb_lo.setAttribute("aria-valuenow", lo.toFixed(3));
  ui.thumb_hi.setAttribute("aria-valuenow", hi.toFixed(3));
  if (document.activeElement !== ui.lo_input) {
    ui.lo_input.value = lo.toFixed(3);
  }
  if (document.activeElement !== ui.hi_input) {
    ui.hi_input.value = hi.toFixed(3);
  }
  // 跨度就是灵敏度：贴得太近时标黄，提示这个形状几乎成了开关
  ui.element.classList.toggle("narrow", hi - lo < 0.08);
}

function paint_curve_icon(ui) {
  if (!ui.curve_btn) {
    return;
  }
  ui.curve_btn.innerHTML = cal_curve_icon(row_curve_spec(ui));
  const slot = cal_custom_slot(ui.curve);
  ui.curve_btn.classList.toggle("custom", slot >= 0);
  const preset = CAL_CURVE_PRESETS.find((entry) => entry[0] === ui.curve);
  ui.curve_btn.title = slot >= 0
    ? t("calibration.curve.custom_title", { n: slot + 1 })
    : t(preset ? preset[1] : "calibration.curve.linear");
}

// 拖动时 60 ms 一次：再快只会让引擎把同一份约 2 KB 的档案广播十几次，滑杆本身也不会更顺
function queue_cal_shape(ui) {
  if (!ui || ui.timer) {
    return;
  }
  ui.timer = setTimeout(() => {
    ui.timer = null;
    push_cal_shape(ui);
  }, 60);
}

function push_cal_shape(ui) {
  if (!ui) {
    return;
  }
  clearTimeout(ui.timer);
  ui.timer = null;
  // 合并卡发两条：后端按名字逐条处理，"同步调节"在协议层就是两条一样的指令
  for (const name of ui.names) {
    send({
      type: "set_calibration_shape",
      name,
      lo: Number(ui.lo),
      hi: Number(ui.hi),
      active: ui.check.checked,
      curve: ui.curve,
      curve_param: Number(ui.curve_param),
    });
  }
}

function paint_range(node) {
  const min = Number(node.min || 0);
  const max = Number(node.max || 100);
  const value = Number(node.value || 0);
  const pct = max > min ? ((value - min) / (max - min)) * 100 : 0;
  node.style.setProperty("--fill", `${Math.max(0, Math.min(100, pct))}%`);
}

function sync_slider(id, value, digits) {
  const node = $(id);
  if (!node || value === undefined || value === null) {
    return;
  }
  // 用户正在拖这一条时不要把值抢回去，否则滑杆会"弹"
  if (document.activeElement !== node) {
    node.value = value;
  }
  paint_range(node);
  const label = $(`${id}-v`);
  if (label) {
    label.textContent = Number(node.value).toFixed(digits);
  }
}

// 校准存档：下拉就是"现在在编辑哪一份档案"。
//  - 「默认存档」= calibration-default.ini（它自己那份），保存写它；
//    calibration.ini 只是启动镜像，应用/新建命名存档只会覆盖镜像，见 ADR-0054；
//  - 命名存档 = 选中即应用（同时写成启动镜像），保存写回那份文件；
//  - 下拉底部的动作项负责新建（默认参数 / 复制当前）与删除。
// 服务端不推 active：88 条滑杆每改一次都会让"当前等于哪份存档"失效；
// 但会推 selected（上次选中哪份），打开软件时据此恢复下拉——存档内容在应用时就写进
// calibration.ini 了，只看内容分不出来源，不记住这一项就每次弹回默认存档。
const CAL_ARCHIVE_NEW_DEFAULT = "__new_default";
const CAL_ARCHIVE_NEW_CURRENT = "__new_current";
const CAL_ARCHIVE_DELETE = "__delete";

function cal_archive_selected_path() {
  const data = state.calibration_profiles;
  const index = (data.profiles || []).indexOf(state.cal_selected || "");
  if (index >= 0 && data.paths && data.paths[index]) {
    return data.paths[index];
  }
  // 「默认存档」有自己的文件：calibration.ini 只是启动镜像，切到命名存档时会被覆盖，
  // 所以选中它时要把真正在编辑的那份显示出来，不能显示镜像（ADR-0054）
  if (!state.cal_selected && data.default_path) {
    return data.default_path;
  }
  return state.calibration ? (state.calibration.path || "") : "";
}

function refresh_cal_archive_path() {
  const path = cal_archive_selected_path();
  // 工具条只放文件名：完整路径太长，会把按钮挤到第二行；tooltip 里留全路径
  const name = path ? path.split(/[\\/]/).pop() : "";
  $("cal-path").textContent = name || "—";
  $("cal-path").title = path || "";
  // 窄窗口下这行文件名会藏起来（style.css）：把完整路径也挂到下拉上，
  // 免得"看不出来在编辑哪个文件"变成无解的问题
  const select = $("cal-archive");
  if (select) {
    select.title = path ? `${t("calibration.archive.title")}\n${path}` : t("calibration.archive.title");
  }
}

function render_cal_archive() {
  const select = $("cal-archive");
  if (!select) {
    return;
  }
  const data = state.calibration_profiles;
  const profiles = data.profiles || [];
  // 刚新建的那份还没进清单（ack 先于 calibration_profiles 到达）：不能因为
  // "列表里没有"就退回默认存档，否则用户看到的是"新建了却没选中"
  const pending = state.cal_selected_pending;
  // 存档被删/被外部移走后不能停在一个不存在的选项上
  if (state.cal_selected && !profiles.includes(state.cal_selected) &&
      state.cal_selected !== pending) {
    state.cal_selected = "";
  }

  // 校准每次改动都会重发 calibration，进而走到这里；选项没变就不要重建，
  // 否则用户正开着原生下拉时会被整个换掉
  const usable = !!(state.calibration && state.calibration.available) && data.available;
  const pending_name = pending && !profiles.includes(pending) ? pending : "";
  const signature =
    `${lang}|${profiles.join("\n")}|${state.cal_selected}|${usable}|${pending_name}`;
  if (select.dataset.signature !== signature) {
    select.innerHTML = "";
    const append = (value, text, disabled = false) => {
      const option = document.createElement("option");
      option.value = value;
      option.textContent = text;
      option.disabled = disabled;
      select.appendChild(option);
    };
    append("", t("calibration.archive.current"));
    for (const name of profiles) {
      append(name, name);
    }
    // 还没广播到的那个新名字先挂进表里：否则 select.value 落不到它身上，
    // 下拉会先闪回「默认存档」，等清单到了才跳回来
    if (pending_name) {
      append(pending_name, pending_name);
    }
    append("", "────────", true); // 分隔项：disabled，不会被选中
    append(CAL_ARCHIVE_NEW_DEFAULT, t("calibration.archive.new_default"));
    append(CAL_ARCHIVE_NEW_CURRENT, t("calibration.archive.new_current"));
    append(CAL_ARCHIVE_DELETE, t("calibration.archive.delete"), !state.cal_selected);
    select.dataset.signature = signature;
  }

  select.value = state.cal_selected || "";
  select.title = t("calibration.archive.title");
  select.setAttribute("aria-label", t("calibration.archive.title"));
  // 存档功能要同时有"校准可用"和"存档目录可用"；少了任何一个，下拉和保存都别装成能用
  select.disabled = !usable;
  refresh_cal_archive_path();
}

async function on_cal_archive_change() {
  const select = $("cal-archive");
  const value = select.value;
  const previous = state.cal_selected || "";

  if (value === CAL_ARCHIVE_NEW_DEFAULT || value === CAL_ARCHIVE_NEW_CURRENT) {
    select.value = previous;
    await create_cal_archive(value === CAL_ARCHIVE_NEW_DEFAULT ? "default" : "current");
    return;
  }
  if (value === CAL_ARCHIVE_DELETE) {
    select.value = previous;
    await delete_selected_cal_archive();
    return;
  }
  if (value === previous) {
    return;
  }

  // 切换 = "离开这一份"：先把还没落盘的改动写回当前目标，再应用新的（ADR-0055）。
  // 两条命令按发送顺序处理，所以写的一定是切换前那份存档。
  autosave_calibration();
  state.cal_selected_prev = previous;
  state.cal_selected = value;
  if (!value) {
    send({ type: "reload_calibration" });
  } else {
    state.cal_profile_pending = { action: "apply", name: value };
    send({ type: "apply_calibration_profile", name: value });
  }
  render_cal_archive();
}

async function create_cal_archive(source) {
  if (!(state.calibration && state.calibration.available) ||
      !state.calibration_profiles.available) {
    return;
  }
  const name = await ask_prompt({
    title: t("calibration.archive.new_title"),
    message: source === "default"
      ? t("calibration.archive.new_default_message")
      : t("calibration.archive.new_current_message"),
    placeholder: t("calibration.archive.name"),
  });
  if (name === null) {
    return;
  }
  if (!name) {
    show_toast(t("calibration.archive.name_required"), "error");
    return;
  }
  // 新建会立刻应用"全透传"或"当前这套"，当前存档的未落盘改动先写回去，别让新建顺手抹掉它
  autosave_calibration();
  state.cal_profile_pending = { action: "create", name };
  send({ type: "create_calibration_profile", name, source });
}

async function delete_selected_cal_archive() {
  const name = state.cal_selected || "";
  if (!name) {
    show_toast(t("calibration.archive.pick_for_delete"), "error");
    return;
  }
  if (!(await ask_confirm({
    title: t("calibration.archive.delete"),
    message: t("calibration.archive.delete_confirm", { name }),
    danger: true,
  }))) {
    return;
  }
  state.cal_profile_pending = { action: "delete", name };
  send({ type: "delete_calibration_profile", name });
}

function save_calibration_page() {
  if (!(state.calibration && state.calibration.available)) {
    return;
  }
  const name = state.cal_selected || "";
  state.cal_profile_pending = { action: "save", name };
  // 选中命名存档时让保存写回那份文件；「默认存档」仍是原来的 save_calibration
  send(name ? { type: "save_calibration", profile: name } : { type: "save_calibration" });
}

// 导入/导出都在引擎那边弹系统文件对话框：页面只发命令，结果由 calibration_file 消息回报。
// 对话框打开期间再点一次会被服务端拒（同一时间只允许一个对话框），页面不额外禁用按钮——
// 用户很可能正拿它一边看着滑杆一边选文件。
function export_calibration_page() {
  if (!(state.calibration && state.calibration.available)) {
    return;
  }
  send({ type: "export_calibration", profile: state.cal_selected || "" });
}

function import_calibration_page() {
  if (!(state.calibration && state.calibration.available)) {
    return;
  }
  send({ type: "import_calibration", profile: state.cal_selected || "" });
}

// 自动保存（ADR-0055）：离开校准页 / 切换存档 / 关窗时把还没落盘的改动写回"选中的那一份"。
// 服务端自己判断有没有改动、该写哪儿，页面不先看 dirty——少一处本地与远端会分叉的状态。
function autosave_calibration() {
  if (!(state.calibration && state.calibration.available)) {
    return;
  }
  send({ type: "autosave_calibration", profile: state.cal_selected || "" });
}

function reload_calibration_page() {
  // 自动保存之后磁盘就是内存那套，重新加载只剩一个用途：读入用户在外部手改过的文件。
  // 所以不再问"会丢弃未保存的改动"——那种情况已经不存在了
  const name = state.cal_selected || "";
  if (name) {
    // 命名存档没有单独的"重读"命令：应用就是把它读出来并写成启动档案
    state.cal_profile_pending = { action: "reload", name };
    send({ type: "apply_calibration_profile", name });
  } else {
    send({ type: "reload_calibration" });
  }
}

function render_calibration() {
  const data = state.calibration;
  if (!data) {
    return;
  }
  const available = !!data.available;
  for (const id of ["cal-save", "cal-reload", "cal-import", "cal-export",
    "cal-eye-active",
    "cal-eye-gain-x", "cal-eye-gain-y", "cal-eye-center-x", "cal-eye-center-y",
    "cal-eyelid-gain", "cal-eyelid-lo", "cal-eyelid-sep", "cal-eyelid-capture",
    "cal-eye-capture", "cal-eye-reset"]) {
    $(id).disabled = !available;
  }
  render_cal_archive();
  // 不再有"未保存"标记（ADR-0055）：改动会在离开校准页/切换存档/关窗/退出时自动落盘，
  // 一直挂着一个红点只会让用户以为又出了什么没存上的事。dirty 字段仍由服务端给，探针用。

  const shapes = data.shapes || [];
  // 语言也进签名：切语言后按钮上的「取当前」得跟着换；face_map 到了要补「仅数值」
  const signature = `${lang}|${state.face_map ? "m" : "n"}|${shapes.length}|${shapes.map((s) => s.name).join(",")}`;
  const list = $("cal-list");
  if (list.dataset.signature !== signature) {
    build_cal_rows(shapes);
    list.dataset.signature = signature;
  }

  // 逐行同步：拖拽中的行不要被广播抢回数值，否则滑杆会在手指底下弹
  for (const row of state.cal_rows) {
    const parts = row.indices.map((i) => shapes[i]).filter(Boolean);
    if (!parts.length) {
      continue;
    }
    // 合并卡显示两侧平均：曾经单独调过时，下一次拖动就会重新对齐（这就是"同步"的含义）
    const mean = (key, fallback) => {
      const values = parts.map((part) => Number(part[key]));
      return values.reduce((a, b) => a + b, 0) / values.length || fallback;
    };
    if (!row.dragging) {
      row.lo = mean("lo", 0);
      row.hi = mean("hi", 1);
      render_dual_range(row);
    }
    const active = parts.every((part) => part.active);
    if (document.activeElement !== row.check) {
      row.check.checked = active;
    }
    row.element.classList.toggle("inactive", !active);

    const curve = parts[0].curve || "linear";
    const param = Number(parts[0].curve_param === undefined ? 0.5 : parts[0].curve_param);
    if (row.curve !== curve || row.curve_param !== param) {
      row.curve = curve;
      row.curve_param = param;
      paint_curve_icon(row);
      refresh_curve_popover(row);
    }
  }

  // 自定义曲线被改写时，所有指向该槽的缩略图都要重画（它们共享一条曲线）
  const curves_sig = (data.curves || []).join("|");
  if (curves_sig !== state.cal_curves_sig) {
    state.cal_curves_sig = curves_sig;
    for (const row of state.cal_rows) {
      if (cal_custom_slot(row.curve) >= 0) {
        paint_curve_icon(row);
      }
    }
    refresh_curve_popover();
  }

  cal_apply_filter();

  if (state.face_renderer) {
    state.face_renderer.set_shape_indices(face_shape_names());
  }

  const eye = data.eye || {};
  if (document.activeElement !== $("cal-eye-active")) {
    $("cal-eye-active").checked = !!eye.active;
  }
  sync_slider("cal-eye-gain-x", eye.gain_x, 2);
  sync_slider("cal-eye-gain-y", eye.gain_y, 2);
  sync_slider("cal-eye-center-x", eye.center_x, 1);
  sync_slider("cal-eye-center-y", eye.center_y, 1);
  sync_slider("cal-eyelid-gain", eye.eyelid_gain, 2);
  sync_slider("cal-eyelid-lo", eye.eyelid_lo, 3);
  sync_slider("cal-eyelid-sep", eye.eyelid_sep, 1);

  const linkages = data.linkages || {};
  for (const box of document.querySelectorAll("[data-linkage]")) {
    box.disabled = !available;
    if (document.activeElement !== box) {
      box.checked = !!linkages[box.dataset.linkage];
    }
  }
  if (state.preview) {
    render_preview(state.preview);
  }
  update_face_ui();
}

// 眼睑预测：v2 的 EyeLid = openness × 0.75 + EyeWide × 0.25。
// 这里抄一份公式，是为了拖增益时立刻看到结果，而不是等参数页下一次刷新。
function update_eyelid_live(eye, out) {
  const step1 = $("cal-eyelid-step1");
  const step2 = $("cal-eyelid-step2");
  const step3 = $("cal-eyelid-step3");
  if (!step1 || !step2 || !step3) {
    return;
  }
  if (!eye.valid) {
    step1.textContent = t("calibration.eye.no_data");
    step2.textContent = "";
    step3.textContent = "";
    return;
  }
  const gain = Number($("cal-eyelid-gain").value) || 1;
  const lo = Number($("cal-eyelid-lo").value) || 0;
  const sep = Number($("cal-eyelid-sep").value) || 1;
  const span = Math.max(0.001, 1 - lo);
  // 与后端同一条式子：先扣基线、按剩余范围归一化，再乘增益
  const norm = (value) => cal_clamp(((value - lo) / span) * gain);
  const wide_at = (index) => (index >= 0 ? (Number(out[index]) || 0) : 0);

  const open_l = Number(eye.open_l) || 0;
  const open_r = Number(eye.open_r) || 0;
  // 左右分离：把模块压扁的左右差异还原，和后端同一条式子
  const mid = (open_l + open_r) * 0.5;
  const half = (open_l - open_r) * 0.5 * sep;
  const in_l = cal_clamp(mid + half);
  const in_r = cal_clamp(mid - half);

  const wide_l = wide_at(state.cal_wide_index);
  const wide_r = wide_at(state.cal_wide_index_r);
  const norm_l = norm(in_l);
  const norm_r = norm(in_r);
  const lid_l = cal_clamp(norm_l * 0.75 + wide_l * 0.25);
  const lid_r = cal_clamp(norm_r * 0.75 + wide_r * 0.25);
  // 合并参数就是后端 v2 的 EyeLid：左右各半。wink 时它必然落在中间，
  // 这里单列出来，就是为了让"睁着的那只眼被闭着的那只拖下去"看得见
  const lid = cal_clamp((norm_l + norm_r) * 0.5 * 0.75 + (wide_l + wide_r) * 0.5 * 0.25);

  const f2 = (value) => value.toFixed(2);
  const f3 = (value) => value.toFixed(3);
  // 分离没开时省掉中间那一箭：公式短一截，也更贴近"原始值直接进映射"的事实
  const chain = (open, value) => (sep === 1 ? f2(open) : `${f2(open)} → ${f2(value)}`);
  const line = (side, open, value, norm_value, lid_value) =>
    `${side}  ${chain(open, value)}  →  (${f3(value)} − ${f3(lo)}) ÷ ${f3(span)} × ${f2(gain)}` +
    ` = ${f2(norm_value)}  →  EyeLid ${f2(lid_value)}`;
  step1.textContent = line(t("calibration.eyelid.side_l"), open_l, in_l, norm_l, lid_l);
  step2.textContent = line(t("calibration.eyelid.side_r"), open_r, in_r, norm_r, lid_r);
  step3.textContent =
    `${t("calibration.eyelid.side_both")}  EyeLid = (${f2(norm_l)} + ${f2(norm_r)}) ÷ 2 × 0.75` +
    ` + EyeWide ${f2((wide_l + wide_r) * 0.5)} × 0.25 = ${f2(lid)}`;
}

function render_preview(message) {
  const raw = message.raw || [];
  const out = message.out || [];
  for (const row of state.cal_rows) {
    const idx = row.indices.filter((i) => i < raw.length);
    if (!idx.length) {
      continue;
    }
    const raw_avg = idx.reduce((a, i) => a + (Number(raw[i]) || 0), 0) / idx.length;
    const out_avg = idx.reduce((a, i) => a + (Number(out[i]) || 0), 0) / idx.length;
    row.raw.textContent = `${t("calibration.raw")} ${raw_avg.toFixed(3)}`;
    row.out.textContent = `${t("calibration.out")} ${out_avg.toFixed(3)}`;
  }
  const eye = message.eye || {};
  // 和形状卡片同样的写法：左边是校准前、右边是校准后，一眼看出增益/中心的作用
  $("cal-eye-raw").textContent = eye.valid
    ? `${t("calibration.raw")} x ${Number(eye.x).toFixed(1)}° y ${Number(eye.y).toFixed(1)}°`
    : t("calibration.eye.no_data");
  $("cal-eye-out").textContent = eye.valid
    ? `${t("calibration.out")} x ${Number(eye.out_x || 0).toFixed(1)}° y ${Number(eye.out_y || 0).toFixed(1)}°`
    : "";
  update_eyelid_live(eye, out);

  // 模型看的是"实际发出去的输出值"（校准 + 滤波之后），不是原始值
  if (state.face_renderer) {
    state.face_renderer.set_eye(eye);
    state.face_renderer.set_values(out);
  }
  update_curve_cursor(message);
}

// ---------- 校准：曲线编辑浮层 ----------
//
// 单例浮层而不是新页面：调曲线要看"当前这一帧的原始值落在曲线的哪一段"，
// 离开列表就看不到上下文了。
const CC_SIZE = 168;
const CC_PAD = 14;

function cc_x(x) {
  return CC_PAD + x * (CC_SIZE - CC_PAD * 2);
}

function cc_y(y) {
  return CC_SIZE - CC_PAD - y * (CC_SIZE - CC_PAD * 2);
}

function mirror_shape_name(name) {
  if (name.endsWith("Right")) {
    return `${name.slice(0, -5)}Left`;
  }
  if (name.endsWith("Left")) {
    return `${name.slice(0, -4)}Right`;
  }
  return "";
}

function ensure_curve_pop() {
  if (state.curve_pop) {
    return state.curve_pop;
  }
  const root = el("div", "cal-curve-pop");
  root.hidden = true;
  root.innerHTML = `
    <div class="cc-head"><b class="cc-title"></b><span class="cc-sub"></span></div>
    <div class="cc-grid"></div>
    <div class="cc-custom" hidden>
      <svg class="cc-canvas" viewBox="0 0 ${CC_SIZE} ${CC_SIZE}" role="img"></svg>
      <div class="cc-tools">
        <button type="button" class="btn tiny" data-act="add"></button>
        <button type="button" class="btn tiny" data-act="remove"></button>
      </div>
    </div>    <div class="cc-foot">
      <span class="cc-live"></span>
      <button type="button" class="btn tiny" data-act="mirror"></button>
    </div>`;
  document.body.append(root);

  const pop = {
    root,
    title: root.querySelector(".cc-title"),
    sub: root.querySelector(".cc-sub"),
    grid: root.querySelector(".cc-grid"),
    custom: root.querySelector(".cc-custom"),
    canvas: root.querySelector(".cc-canvas"),
    live: root.querySelector(".cc-live"),
    mirror: root.querySelector("[data-act=mirror]"),
    row: null,
    anchor: null,
    points: [],
    slot: -1,
    timer: null,
  };

  pop.grid.textContent = "";
  for (const [id, key] of CAL_CURVE_PRESETS) {
    const card = el("button", "cc-card");
    card.type = "button";
    card.dataset.curve = id;
    card.innerHTML = `<span class="cc-icon">${cal_curve_icon({ curve: id })}</span>`;
    card.append(el("span", "cc-name", t(key)));
    card.addEventListener("click", () => {
      if (!pop.row) {
        return;
      }
      pop.row.curve = id;
      paint_curve_icon(pop.row);
      push_cal_shape(pop.row);
      refresh_curve_popover();
    });
    pop.grid.append(card);
  }
  const custom = el("button", "cc-card");
  custom.type = "button";
  custom.dataset.curve = "custom";
  // 自定义也给个形状：一条手绘感的 S，表示的正是"你自己定"的那类曲线
  custom.innerHTML = `<span class="cc-icon">${
    cal_curve_icon({ curve: "custom:0", points: [[0, 0], [0.28, 0.12], [0.72, 0.88], [1, 1]] })
  }</span>`;
  custom.append(el("span", "cc-name", t("calibration.curve.custom")));
  custom.addEventListener("click", () => {
    if (!pop.row) {
      return;
    }
    use_custom_curve(pop.row);
  });
  pop.grid.append(custom);

  root.querySelector("[data-act=add]").textContent = t("calibration.curve.add_point");
  root.querySelector("[data-act=remove]").textContent = t("calibration.curve.remove_point");
  root.querySelector("[data-act=add]").addEventListener("click", () => {
    if (pop.points.length >= 8) {
      return;
    }
    // 插在最宽的一段中间：用户想加点的位置几乎总是"不够细"的那一段
    let best = 0;
    for (let i = 1; i < pop.points.length; i += 1) {
      if (pop.points[i][0] - pop.points[i - 1][0] >
          pop.points[best][0] - pop.points[best - 1 < 0 ? 0 : best - 1][0]) {
        best = i;
      }
    }
    const a = pop.points[Math.max(0, best - 1)];
    const b = pop.points[best];
    pop.points.splice(best, 0, [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2]);
    commit_custom_curve(pop);
  });
  root.querySelector("[data-act=remove]").addEventListener("click", () => {
    if (pop.points.length <= 2) {
      return;
    }
    pop.points.splice(Math.floor(pop.points.length / 2), 1);
    commit_custom_curve(pop);
  });
  pop.mirror.addEventListener("click", apply_curve_to_mirror);

  // 点外部关闭。用 pointerdown 而不是 click：拖完控制点松手在浮层外时，
  // click 会落在 body 上，把刚打开的面板关掉。
  document.addEventListener("pointerdown", (event) => {
    if (root.hidden || !pop.row) {
      return;
    }
    if (root.contains(event.target)) {
      return;
    }
    if (pop.anchor && pop.anchor.contains(event.target)) {
      return;
    }
    close_curve_popover();
  });
  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape" && !root.hidden) {
      close_curve_popover();
    }
  });

  bind_custom_canvas(pop);
  state.curve_pop = pop;
  return pop;
}

function open_curve_popover(ui, anchor) {
  const pop = ensure_curve_pop();
  pop.row = ui;
  pop.anchor = anchor;
  pop.root.hidden = false;
  pop.title.textContent = ui.paired
    ? `${paired_label(ui.names[0])} · ${pair_base(ui.names[0])}`
    : `${shape_label(ui.name)} · ${ui.name}`;
  refresh_curve_popover();
  update_curve_cursor(state.preview);

  const rect = anchor.getBoundingClientRect();
  const width = pop.root.offsetWidth || 328;
  const height = pop.root.offsetHeight || 300;
  let left = rect.right - width;
  left = Math.max(12, Math.min(left, window.innerWidth - width - 12));
  let top = rect.bottom + 8;
  if (top + height > window.innerHeight - 12) {
    top = Math.max(12, rect.top - height - 8);
  }
  pop.root.style.left = `${left}px`;
  pop.root.style.top = `${top}px`;
}

function close_curve_popover() {
  const pop = state.curve_pop;
  if (!pop) {
    return;
  }
  pop.root.hidden = true;
  pop.row = null;
  pop.anchor = null;
}

// 只重画选中态和自定义画布：每次拖动都重建整块 DOM 会把正在拖的圆点换掉
function refresh_curve_popover(row) {
  const pop = state.curve_pop;
  if (!pop || pop.root.hidden || !pop.row) {
    return;
  }
  if (row && row !== pop.row) {
    return;
  }
  const ui = pop.row;
  const slot = cal_custom_slot(ui.curve);
  for (const card of pop.grid.querySelectorAll(".cc-card")) {
    const id = card.dataset.curve;
    const active = id === "custom" ? slot >= 0 : id === ui.curve;
    card.classList.toggle("active", active);
  }
  pop.custom.hidden = slot < 0;
  pop.sub.textContent = slot >= 0
    ? t("calibration.curve.custom_hint")
    : t("calibration.curve.preset_hint");

  // 合并卡两侧已经同步，再给"同步到另一侧"只会让人以为还有第三个形状
  const mirror = ui.paired ? "" : mirror_shape_name(ui.name);
  pop.mirror.hidden = !mirror;
  if (mirror) {
    pop.mirror.textContent = t("calibration.curve.mirror", { name: shape_label(mirror) });
  }

  if (slot >= 0) {
    // 只在"换了槽"时重新读服务端数据：拖点过程中服务端会广播旧值，
    // 每次都用它覆盖本地点会让拇指在手指底下弹回去
    if (pop.slot !== slot) {
      const text = (state.calibration && (state.calibration.curves || [])[slot]) || "";
      pop.points = cal_parse_points(text);
      if (pop.points.length < 2) {
        pop.points = cal_curve_points(row_curve_spec(ui), 4);
      }
      pop.slot = slot;
    }
    pop.custom.hidden = false;
    draw_custom_canvas(pop);
  } else {
    pop.slot = -1;
    pop.custom.hidden = true;
  }
  reposition_curve_pop();
}

// 展开自定义画布后浮层会变高：不重新定位就会顶出视口底部
function reposition_curve_pop() {
  const pop = state.curve_pop;
  if (!pop || pop.root.hidden || !pop.anchor) {
    return;
  }
  const rect = pop.anchor.getBoundingClientRect();
  const height = pop.root.offsetHeight;
  let top = rect.bottom + 8;
  if (top + height > window.innerHeight - 12) {
    top = Math.max(12, window.innerHeight - height - 12);
  }
  pop.root.style.top = `${top}px`;
}

// 切到自定义时，用当前曲线的形状做起点：视觉上不跳变，用户只在需要的地方改
function use_custom_curve(ui) {
  const pop = state.curve_pop;
  let slot = cal_custom_slot(ui.curve);
  if (slot < 0) {
    slot = 0;
    const used = new Set();
    for (const row of state.cal_rows) {
      const s = cal_custom_slot(row.curve);
      if (s >= 0) {
        used.add(s);
      }
    }
    for (let i = 0; i < 8; i += 1) {
      if (!used.has(i)) {
        slot = i;
        break;
      }
    }
  }
  pop.points = cal_curve_points(row_curve_spec(ui), 4);
  pop.slot = slot;
  ui.curve = `custom:${slot}`;
  ui.curve_param = 0.5;
  commit_custom_curve(pop);
  refresh_curve_popover();
}

function commit_custom_curve(pop) {
  const points = pop.points.slice().sort((a, b) => a[0] - b[0]);
  // 端点锚定：这里也做一次，保证发出去的东西和后端 sanitize 后一致
  points[0] = [0, 0];
  points[points.length - 1] = [1, 1];
  pop.points = points;
  draw_custom_canvas(pop);
  if (pop.row) {
    paint_curve_icon(pop.row);
  }
  send({
    type: "set_calibration_curve",
    slot: pop.slot,
    points: cal_points_text(points),
  });
  if (pop.row) {
    push_cal_shape(pop.row);
  }
}

function draw_custom_canvas(pop) {
  const points = pop.points;
  const grid = [0.25, 0.5, 0.75].map((t) => {
    const x = cc_x(t).toFixed(1);
    const y = cc_y(t).toFixed(1);
    return `<line x1="${x}" y1="${CC_PAD}" x2="${x}" y2="${CC_SIZE - CC_PAD}" class="cc-grid-line"/>` +
      `<line x1="${CC_PAD}" y1="${y}" x2="${CC_SIZE - CC_PAD}" y2="${y}" class="cc-grid-line"/>`;
  }).join("");
  const smooth = cal_curve_points({ curve: `custom:${pop.slot < 0 ? 0 : pop.slot}`, points }, 48)
    .map(([x, y], i) => `${i === 0 ? "M" : "L"}${cc_x(x).toFixed(1)} ${cc_y(y).toFixed(1)}`)
    .join(" ");
  const dots = points.map(([x, y], i) =>
    `<circle class="cc-dot${i === 0 || i === points.length - 1 ? " locked" : ""}" data-i="${i}" cx="${cc_x(x).toFixed(1)}" cy="${cc_y(y).toFixed(1)}" r="5"/>`).join("");
  pop.canvas.innerHTML = `
    <rect class="cc-frame" x="${CC_PAD}" y="${CC_PAD}" width="${CC_SIZE - CC_PAD * 2}" height="${CC_SIZE - CC_PAD * 2}" rx="4"/>
    ${grid}
    <path class="cc-ref" d="M${cc_x(0)} ${cc_y(0)} L${cc_x(1)} ${cc_y(1)}"/>
    <path class="cc-line" d="${smooth}"/>
    ${dots}`;
}

function bind_custom_canvas(pop) {
  let drag = null;
  pop.canvas.addEventListener("pointerdown", (event) => {
    const dot = event.target.closest ? event.target.closest(".cc-dot") : null;
    if (!dot || dot.classList.contains("locked")) {
      return;
    }
    drag = Number(dot.dataset.i);
    pop.canvas.setPointerCapture(event.pointerId);
    event.preventDefault();
  });
  pop.canvas.addEventListener("pointermove", (event) => {
    if (drag === null) {
      return;
    }
    const rect = pop.canvas.getBoundingClientRect();
    const x = cal_clamp((event.clientX - rect.left) / Math.max(1, rect.width));
    const y = cal_clamp(1 - (event.clientY - rect.top) / Math.max(1, rect.height));
    // 中间点只能在自己的邻居之间移动：x 一旦交叉，曲线就不再是函数
    const prev = pop.points[drag - 1];
    const next = pop.points[drag + 1];
    pop.points[drag] = [
      Math.max(prev[0] + 0.02, Math.min(x, next[0] - 0.02)),
      y,
    ];
    draw_custom_canvas(pop);
    clearTimeout(pop.timer);
    pop.timer = setTimeout(() => commit_custom_curve(pop), 80);
  });
  const stop = (event) => {
    if (drag === null) {
      return;
    }
    drag = null;
    pop.canvas.releasePointerCapture?.(event.pointerId);
    commit_custom_curve(pop);
  };
  pop.canvas.addEventListener("pointerup", stop);
  pop.canvas.addEventListener("pointercancel", stop);
}

function apply_curve_to_mirror() {
  const pop = state.curve_pop;
  if (!pop || !pop.row) {
    return;
  }
  const target = mirror_shape_name(pop.row.name);
  if (!target) {
    return;
  }
  // 复制的是"整组手感"：端点 + 曲线。左右脸用不同参数几乎没有正当理由。
  send({
    type: "set_calibration_shape",
    name: target,
    lo: Number(pop.row.lo),
    hi: Number(pop.row.hi),
    active: true,
    curve: pop.row.curve,
    curve_param: Number(pop.row.curve_param),
  });
}

// 实时游标：让用户看到"这一帧的原始值落在曲线的哪一段"，比任何说明都直观
function update_curve_cursor(message) {
  const pop = state.curve_pop;
  if (!pop || pop.root.hidden || !pop.row || !message) {
    return;
  }
  const indices = pop.row.indices.filter((i) => i < (message.raw || []).length);
  if (!indices.length) {
    pop.live.textContent = t("calibration.curve.no_data");
    return;
  }
  const mean_of = (list) => indices.reduce((a, i) => a + (Number(list[i]) || 0), 0) / indices.length;
  const raw = mean_of(message.raw || []);
  const out = mean_of(message.out || []);
  if (!Number.isFinite(raw)) {
    pop.live.textContent = t("calibration.curve.no_data");
    return;
  }
  const span = Math.max(1e-4, pop.row.hi - pop.row.lo);
  const t_value = cal_clamp((raw - pop.row.lo) / span);
  pop.live.textContent = t("calibration.curve.cursor", {
    raw: raw.toFixed(3),
    t: t_value.toFixed(3),
    out: Number.isFinite(out) ? out.toFixed(3) : "—",
  });
}

// 预览是"订阅制"：页面关掉就停，引擎热路径回到零额外开销（ADR-0021）
// 名称表是"锦上添花"：拿不到就退回协议名，校准本身照常可用。
// 失败只 warn 不弹错——用户不该因为一个翻译文件没读到就没法调表情。
async function ensure_labels_loaded() {
  if (state.shape_labels || state.shape_labels_pending) {
    return;
  }
  state.shape_labels_pending = true;
  try {
    const response = await fetch("shapes.json", { cache: "force-cache" });
    if (!response.ok) {
      throw new Error(`shapes.json HTTP ${response.status}`);
    }
    state.shape_labels = await response.json();
    // 名字和分组都变了，列表必须重建：signature 清掉即可，下一次渲染会自己重建
    const list = $("cal-list");
    if (list) {
      list.dataset.signature = "";
    }
    if (state.view === "calibration") {
      render_calibration();
    }
    // 参数页的 88 个基础形状也从这张表取名，读完要回填一次
    refresh_param_descs();
  } catch (error) {
    console.warn("shapes.json 加载失败，退回协议名", error);
  } finally {
    state.shape_labels_pending = false;
  }
}

// 「参数在动，但不知道 JawZ 是什么」是参数页最常见的困惑；说明表就是为这个存在的。
// 同样是锦上添花：读不到就只显示参数名，热力图本身照常工作。
async function ensure_param_desc_loaded() {
  if (state.param_desc || state.param_desc_pending) {
    return;
  }
  state.param_desc_pending = true;
  try {
    const response = await fetch("param_desc.json", { cache: "force-cache" });
    if (!response.ok) {
      throw new Error(`param_desc.json HTTP ${response.status}`);
    }
    state.param_desc = await response.json();
  } catch (error) {
    console.warn("param_desc.json 加载失败，参数卡片只显示协议名", error);
  } finally {
    state.param_desc_pending = false;
    refresh_param_descs();
  }
}

function set_cal_preview(on) {
  if (state.cal_preview_on === on) {
    return;
  }
  state.cal_preview_on = on;
  send({ type: "set_preview", enabled: on });
  if (on) {
    ensure_face_loaded();
    ensure_labels_loaded();
  }
  if (state.face_renderer) {
    if (on) {
      state.face_renderer.start();
    } else {
      state.face_renderer.stop();
    }
  }
  update_face_ui();
}

function push_cal_eye() {
  send({
    type: "set_calibration_eye",
    active: $("cal-eye-active").checked,
    gain_x: Number($("cal-eye-gain-x").value),
    gain_y: Number($("cal-eye-gain-y").value),
    center_x: Number($("cal-eye-center-x").value),
    center_y: Number($("cal-eye-center-y").value),
    // 眼睑两项与视线是两件事：只拖它们不该顺带打开"启用视线校准"
    eyelid_gain: Number($("cal-eyelid-gain").value),
    eyelid_lo: Number($("cal-eyelid-lo").value),
    eyelid_sep: Number($("cal-eyelid-sep").value),
  });
}

function push_cal_linkages() {
  const payload = { type: "set_calibration_linkages" };
  for (const box of document.querySelectorAll("[data-linkage]")) {
    payload[box.dataset.linkage] = box.checked;
  }
  send(payload);
}

let cal_eye_timer = null;
function queue_cal_eye() {
  if (cal_eye_timer) {
    return;
  }
  cal_eye_timer = setTimeout(() => {
    cal_eye_timer = null;
    push_cal_eye();
  }, 60);
}

// ---------- 渲染：SteamVR ----------
//
// 引擎侧所有 OpenVR 调用都在后台线程完成：这里看到的 busy 只是快照。
// 命令发出去后先本地置 busy，收到下一次 steamvr 消息再以服务端为准。

function sv_reason_text(reason) {
  const key = `settings.steamvr.reason.${reason || "not_checked"}`;
  const text = t(key);
  return text === key ? (reason || "?") : text;
}

function sv_failure_text(data) {
  return t("settings.steamvr.failed", { reason: sv_reason_text(data.reason) });
}

function handle_steamvr(message) {
  const previous = state.steamvr;
  state.steamvr = message;
  state.steamvr_busy = !!message.busy;

  // 动作完成：busy 从 true 回到 false 时给一次 toast；刷新不打扰
  const action = message.action || "refresh";
  if (previous && previous.busy && !message.busy && action !== "refresh") {
    if (!message.ok) {
      show_toast(sv_failure_text(message), "error");
    } else if (action === "enable") {
      show_toast(t("settings.steamvr.enabled"));
    } else if (action === "disable") {
      show_toast(t("settings.steamvr.disabled"));
    } else if (action === "remove") {
      show_toast(t("settings.steamvr.removed"));
    }
  }
  if (state.view === "settings") {
    render_steamvr();
  }
}

function render_steamvr() {
  const data = state.steamvr || {
    available: false,
    state: "unknown",
    reason: "not_checked",
    busy: false,
    registered: false,
  };
  const available = !!data.available;
  const busy = state.steamvr_busy || !!data.busy;
  const state_id = data.state || "unknown";

  const pill = $("sv-state");
  pill.textContent = t(`settings.steamvr.state.${state_id}`);
  pill.className = "pill" +
    (state_id === "on" ? " accent" : "") +
    (state_id === "error" || state_id === "not_running" || state_id === "not_installed" ? " warn" : "");

  $("sv-autolaunch").checked = !!data.autolaunch;
  // 只有 on/off 才是"SteamVR 在跑、可以改"的状态；not_running 时开关禁用并提示先启动
  $("sv-autolaunch").disabled =
    !available || busy || (state_id !== "on" && state_id !== "off");
  // 自动退出是本地偏好（写 outputs.ini），SteamVR 没跑也能改；引擎没提供控制时整张卡片只读
  $("sv-exit").checked = !!data.exit_with_steamvr;
  $("sv-exit").disabled = !available || busy;
  $("sv-refresh").disabled = !available || busy;
  $("sv-remove").disabled = !available || busy || !data.registered;
  $("sv-busy").hidden = !busy;

  $("sv-runtime").textContent = data.runtime_dir || "—";
  $("sv-runtime").title = data.runtime_dir || "";
  $("sv-manifest").textContent = data.manifest_path || "—";
  $("sv-manifest").title = data.manifest_path || "";
  $("sv-binary").textContent = data.binary_path || "—";
  $("sv-binary").title = data.binary_path || "";

  const detail = $("sv-detail");
  if (!available) {
    detail.textContent = t("settings.steamvr.unavailable");
  } else if (busy) {
    detail.textContent = t("settings.steamvr.working");
  } else {
    const reason = sv_reason_text(data.reason);
    const extra = data.detail && data.reason !== "ok" ? ` · ${data.detail}` : "";
    detail.textContent = `${reason}${extra}`;
  }
}

function request_steamvr_refresh() {
  if (!state.connected) {
    return;
  }
  if (state.steamvr && state.steamvr.available === false) {
    return;
  }
  state.steamvr_busy = true;
  send({ type: "refresh_steamvr" });
  render_steamvr();
}

function set_steamvr_autolaunch(enabled) {
  state.steamvr_busy = true;
  if (!send({ type: "set_steamvr_autolaunch", enabled })) {
    state.steamvr_busy = false;
    show_toast(t("link.failed"), "error");
  }
  render_steamvr();
}

// 自动退出开关：引擎会把新值随下一条 steamvr 消息推回来，页面不自己改真值
function set_steamvr_exit_with_steamvr(enabled) {
  state.steamvr_busy = true;
  if (!send({ type: "set_steamvr_exit_with_steamvr", enabled })) {
    state.steamvr_busy = false;
    show_toast(t("link.failed"), "error");
  }
  render_steamvr();
}

// ---------- 日志 ----------

const LEVEL_ORDER = { trace: 0, debug: 1, info: 2, warn: 3, error: 4 };

function push_log(entry) {
  state.logs.push({ ...entry, time: new Date() });
  if (state.logs.length > 600) {
    state.logs.shift();
  }
  if (state.view === "logs" && pass_level(entry.level)) {
    append_log_line(entry, new Date());
  }
}

function pass_level(level) {
  const min = $("log-level").value;
  return (LEVEL_ORDER[level] ?? 2) >= (LEVEL_ORDER[min] ?? 2);
}

function append_log_line(entry, time) {
  const box = $("logs");
  const line = document.createElement("div");
  line.className = `log-line log-level-${entry.level || "info"}`;

  // 不能叫 t：会把全局的翻译函数 t() 遮住，后面所有文案都变成 "t is not a function"
  const time_span = document.createElement("span");
  time_span.className = "t";
  time_span.textContent = time.toLocaleTimeString(locale_tag(), { hour12: false });
  const lv = document.createElement("span");
  lv.className = "lv";
  lv.textContent = (entry.level || "info").toUpperCase();
  const tg = document.createElement("span");
  tg.className = "tg";
  tg.textContent = entry.tag || "-";
  const msg = document.createElement("span");
  msg.textContent = entry.message || "";

  line.append(time_span, lv, tg, msg);
  box.append(line);

  while (box.childElementCount > 600) {
    box.firstElementChild.remove();
  }
  if ($("log-follow").checked) {
    box.scrollTop = box.scrollHeight;
  }
}

function rerender_logs() {
  const box = $("logs");
  box.textContent = "";
  for (const entry of state.logs) {
    if (pass_level(entry.level)) {
      append_log_line(entry, entry.time);
    }
  }
}

// ---------- 交互 ----------

function update_page_header() {
  const [title_key, subtitle_key] = PAGE_META[state.view] || ["", ""];
  $("page-title").textContent = title_key ? t(title_key) : "";
  $("page-subtitle").textContent = subtitle_key ? t(subtitle_key) : "";
}

async function switch_page(page) {
  if (state.view === page) {
    return;
  }
  // 离开校准页 = 结束这次编辑：把改动写回选中的存档（ADR-0055）。不再问"改动会丢弃"——
  // 用户离开后不会回来点保存，问了也只是多一次点击
  if (state.view === "calibration") {
    autosave_calibration();
  }

  state.view = page;
  document.querySelectorAll(".nav-item").forEach((item) => {
    item.classList.toggle("active", item.dataset.page === page);
  });
  document.querySelectorAll(".page").forEach((item) => {
    item.classList.toggle("active", item.dataset.page === page);
  });
  update_page_header();
  set_cal_preview(page === "calibration");

  if (page === "logs") {
    rerender_logs();
  }
  if (page === "modules") {
    render_modules();
  }
  if (page === "params") {
    apply_param_filter();
    render_params(state.values);
  }
  if (page === "calibration") {
    render_calibration();
  }
  if (page === "status") {
    render_params(state.values);
  }
  if (page === "vrss") {
    render_vrss();
  }
  if (page === "library") {
    render_library();
  }
  if (page === "settings") {
    render_steamvr();
    request_steamvr_refresh();
  }
}

function push_filter() {
  send({
    type: "set_filter",
    enabled: $("f-enabled").checked,
    min_cutoff: Number($("f-cutoff").value),
    beta: Number($("f-beta").value),
  });
}

function wire() {
  document.querySelectorAll(".nav-item").forEach((item) => {
    item.addEventListener("click", () => switch_page(item.dataset.page));
  });

  $("v-run").addEventListener("click", run_vrss);
  $("v-stop").addEventListener("click", async () => {
    const ok = await ask_confirm({
      title: t("vrss.stop"),
      message: t("vrss.stop_confirm"),
      danger: true,
    });
    if (ok) {
      send({ type: "vrss_stop" });
    }
  });
  $("v-confirm").addEventListener("click", () => send({ type: "vrss_confirm_msaa" }));
  $("v-launch").addEventListener("click", () => send({ type: "vrss_launch_vrchat" }));
  $("v-clear-identity").addEventListener("click", () => send({ type: "vrss_clear_identity" }));
  $("v-save").addEventListener("click", () => save_vrss(false));
  $("v-save-restart").addEventListener("click", () => save_vrss(true));
  $("v-reset-gain").addEventListener("click", reset_vrss_gain);
  $("v-apply-area").addEventListener("click", apply_vrss_area);
  $("v-area").addEventListener("input", () => sync_vrss_area($("v-area")));
  $("v-area-number").addEventListener("input", () => sync_vrss_area($("v-area-number")));
  for (const id of ["v-enabled", "v-port", "v-rate", "v-auto", "v-auto-start", "v-persist",
                    "v-area", "v-area-number", "v-yinvert", "v-allow-source"]) {
    const node = $(id);
    node.addEventListener("input", () => set_vrss_dirty(true));
    node.addEventListener("change", () => set_vrss_dirty(true));
  }
  // 四条微调滑杆：拖的时候实时刷新数值标签，保存后立即生效
  for (const [id, digits] of [["v-xgain", 2], ["v-ygain", 2], ["v-xoffset", 2], ["v-yoffset", 2],
                              ["v-stereo", 3]]) {
    const node = $(id);
    node.addEventListener("input", () => {
      paint_range(node);
      $(`${id}-v`).textContent = Number(node.value).toFixed(digits);
      set_vrss_dirty(true);
    });
  }

  // 静态滑杆先画一次进度；校准页的行是动态建的，在 make_range 里画
  document.querySelectorAll('input[type="range"]').forEach((node) => {
    paint_range(node);
    node.addEventListener("input", () => paint_range(node));
  });

  // 数字输入的步进按钮：原生 spinner 在暗底上太突兀，换成右侧自绘的上下箭头
  document.querySelectorAll(".num-step").forEach((button) => {
    button.addEventListener("click", () => {
      const field = button.closest(".num-field");
      const input = field ? field.querySelector("input") : null;
      if (!input || input.disabled) {
        return;
      }
      const step = Number(input.step) || 1;
      const min = input.min === "" ? -Infinity : Number(input.min);
      const max = input.max === "" ? Infinity : Number(input.max);
      const current = input.value === "" ? 0 : Number(input.value);
      const next = Math.min(max, Math.max(min, current + step * Number(button.dataset.step || 1)));
      input.value = String(next);
      // 走一遍与手动输入相同的通知，outputs_dirty 与联动禁用才会跟上
      input.dispatchEvent(new Event("input", { bubbles: true }));
      input.dispatchEvent(new Event("change", { bubbles: true }));
    });
  });

  $("param-search").addEventListener("input", apply_param_filter);
  $("param-only-sent").addEventListener("change", apply_param_filter);

  $("f-enabled").addEventListener("change", push_filter);
  $("f-cutoff").addEventListener("input", () => {
    $("f-cutoff-v").textContent = Number($("f-cutoff").value).toFixed(1);
  });
  $("f-beta").addEventListener("input", () => {
    $("f-beta-v").textContent = Number($("f-beta").value).toFixed(2);
  });
  $("f-cutoff").addEventListener("change", push_filter);
  $("f-beta").addEventListener("change", push_filter);

  $("sv-refresh").addEventListener("click", request_steamvr_refresh);
  $("sv-autolaunch").addEventListener("change", () => {
    if ($("sv-autolaunch").disabled) {
      return;
    }
    set_steamvr_autolaunch($("sv-autolaunch").checked);
  });
  $("sv-exit").addEventListener("change", () => {
    if ($("sv-exit").disabled) {
      return;
    }
    set_steamvr_exit_with_steamvr($("sv-exit").checked);
  });
  $("sv-remove").addEventListener("click", async () => {
    if (!(await ask_confirm({
      title: t("settings.steamvr.remove"),
      message: t("settings.steamvr.remove_confirm"),
      danger: true,
    }))) {
      return;
    }
    state.steamvr_busy = true;
    send({ type: "remove_steamvr_manifest" });
    render_steamvr();
  });

  $("cal-search").addEventListener("input", cal_apply_filter);
  $("cal-only-active").addEventListener("change", cal_apply_filter);

  $("cal-view-reset").addEventListener("click", () => {
    if (state.face_renderer) {
      state.face_renderer.reset();
    }
    // 复位是"回到默认视角"，默认状态里没有选中任何形状：
    // 留着上一次的高亮，会让人以为复位只转了相机、没复位成功
    select_face_shape(null);
  });
  $("cal-mirror").addEventListener("click", () => {
    state.face_mirror = !state.face_mirror;
    save_cal_mirror();
    apply_cal_mirror();
  });
  apply_cal_mirror();
  document.querySelectorAll(".cal-presets [data-view]").forEach((button) => {
    button.addEventListener("click", () => {
      if (state.face_renderer) {
        state.face_renderer.set_view(button.dataset.view);
      }
    });
  });

  $("cal-save").addEventListener("click", save_calibration_page);
  $("cal-reload").addEventListener("click", reload_calibration_page);
  // 没有「恢复默认」按钮：全透传的干净档案用下拉里的「新建：默认参数…」得到，
  // 那一步会同时写存档并立刻生效，比"只改内存、还要记得保存"少一个坑。
  $("cal-archive").addEventListener("change", on_cal_archive_change);
  $("cal-export").addEventListener("click", export_calibration_page);
  $("cal-import").addEventListener("click", import_calibration_page);

  for (const id of ["cal-eye-gain-x", "cal-eye-gain-y", "cal-eye-center-x", "cal-eye-center-y",
    "cal-eyelid-gain", "cal-eyelid-lo", "cal-eyelid-sep"]) {
    // 基线的有效位比增益细一档：0.005 的步长用两位小数会被显示成台阶
    const digits = id.includes("center") ? 1 : (id === "cal-eyelid-lo" ? 3 : (id === "cal-eyelid-sep" ? 1 : 2));
    $(id).addEventListener("input", () => {
      $(`${id}-v`).textContent = Number($(id).value).toFixed(digits);
      queue_cal_eye();
    });
    $(id).addEventListener("change", push_cal_eye);
  }
  $("cal-eye-active").addEventListener("change", push_cal_eye);
  for (const box of document.querySelectorAll("[data-linkage]")) {
    box.addEventListener("change", push_cal_linkages);
  }
  $("cal-eyelid-capture").addEventListener("click", () => {
    // 取实时预览里的原始 openness：它正是模块"此刻"报的值。
    // 闭眼时点一下就是底噪，比让用户猜一个数字靠谱。
    const eye = state.preview && state.preview.eye;
    if (!eye || !eye.valid) {
      show_toast(t("calibration.eye.no_data"));
      return;
    }
    const value = Math.min(0.5, cal_clamp(Number(eye.open_l) || 0));
    $("cal-eyelid-lo").value = value.toFixed(3);
    $("cal-eyelid-lo-v").textContent = value.toFixed(3);
    push_cal_eye();
  });
  $("cal-dot-start").addEventListener("click", () => send({ type: "gaze_calib_start" }));
  $("cal-dot-cancel").addEventListener("click", () => send({ type: "gaze_calib_cancel" }));
  $("cal-dot-span").addEventListener("change", () => {
    send({ type: "set_gaze_calib_span", span: $("cal-dot-span").value });
  });
  $("cal-dot-probe").addEventListener("click", () => {
    const active = state.gaze_calib && state.gaze_calib.probe_active;
    send({ type: active ? "gaze_probe_stop" : "gaze_probe_start" });
  });
  $("cal-dot-clear").addEventListener("click", async () => {
    const ok = await ask_confirm({
      title: t("calibration.dot.clear"),
      message: t("calibration.dot.clear_confirm"),
      confirmText: t("calibration.dot.clear"),
    });
    if (ok) {
      send({ type: "gaze_calib_clear" });
    }
  });
  $("cal-eye-capture").addEventListener("click", () => {
    send({ type: "capture_calibration", shape: "", which: "center" });
  });
  $("cal-eye-reset").addEventListener("click", () => {
    // 只复位视线这四项：整页「恢复默认」会连眼睑和 88 个形状一起清掉
    for (const [id, value, digits] of [
      ["cal-eye-gain-x", 1, 2], ["cal-eye-gain-y", 1, 2],
      ["cal-eye-center-x", 0, 1], ["cal-eye-center-y", 0, 1],
    ]) {
      $(id).value = value;
      $(`${id}-v`).textContent = Number(value).toFixed(digits);
    }
    push_cal_eye();
  });

  $("o-reload").addEventListener("click", () => {
    send({ type: "reload_avatar" });
  });
  $("o-openvr-reg").addEventListener("click", () => {
    send({ type: "openvr_register_driver" });
  });
  $("o-openvr-unreg").addEventListener("click", () => {
    send({ type: "openvr_unregister_driver" });
  });
  // 表单里**所有**控件都要标脏。以前是手写白名单，后加的 face_mode / eye_endpoints /
  // eye_angles 漏在里面，改完不标脏 → 下一次 10 Hz 状态推送按保存值回填，选择当场被
  // 打回原形（看着像"重置成第一个选项"，其实是被回读覆盖）。改成按容器取，新增字段
  // 不用再记得来这里加一行。
  for (const element of document.querySelectorAll(".out-cards input, .out-cards select")) {
    element.addEventListener("input", () => {
      set_outputs_dirty(true);
    });
    element.addEventListener("change", () => {
      set_outputs_dirty(true);
      sync_output_form();
    });
  }
  $("o-save").addEventListener("click", () => save_outputs(false));
  $("o-save-restart").addEventListener("click", async () => {
    if (await ask_confirm({
      title: t("output.save_restart"),
      message: t("output.save_restart_confirm"),
      danger: false,
    })) {
      save_outputs(true);
    }
  });
  $("o-profile-select").addEventListener("change", () => {
    $("o-profile-name").value = $("o-profile-select").value;
    refresh_profile_buttons();
  });
  $("u-check").addEventListener("click", () => {
    $("u-busy").hidden = false;
    $("u-check").disabled = true;
    $("u-open").disabled = true;
    state.update_manual = true;
    $("u-status").textContent = t("settings.update.checking");
    send({ type: "check_updates" });
  });
  $("ub-primary").addEventListener("click", () => update_primary_action());
  $("ub-later").addEventListener("click", () => {
    // 只是"这次别烦我"：下载/安装状态照旧，引擎那边不受影响
    state.update_dismissed = true;
    render_update();
  });
  $("ub-skip").addEventListener("click", () => skip_update_version());
  $("u-skip").addEventListener("click", () => skip_update_version());
  $("u-install").addEventListener("click", () => install_update());
  $("u-open").addEventListener("click", () => {
    const info = state.update || state.update_info;
    if (info && info.url) {
      send({ type: "open_update_page", url: info.url });
    }
  });
  // 关于卡片的外链：引擎侧只放行作者的 GitHub 页面，外部站点不会被内嵌打开
  document.querySelectorAll("[data-open-url]").forEach((button) => {
    button.addEventListener("click", () => {
      send({ type: "open_update_page", url: button.dataset.openUrl });
    });
  });
  $("diag-export").addEventListener("click", () => {
    $("diag-busy").hidden = false;
    $("diag-export").disabled = true;
    send({ type: "export_diagnostics", reveal: true });
  });
  $("o-profile-save").addEventListener("click", save_output_profile);
  $("o-profile-apply").addEventListener("click", apply_output_profile);
  $("o-profile-delete").addEventListener("click", delete_output_profile);

  $("mod-rescan").addEventListener("click", () => {
    send({ type: "scan_modules" });
  });
  $("mod-install").addEventListener("click", () => {
    send({ type: "install_module_archive" });
  });
  $("mod-library").addEventListener("click", () => {
    switch_page("library");
  });
  $("mod-open").addEventListener("click", () => {
    send({ type: "open_modules_dir" });
  });
  $("mod-restart").addEventListener("click", async () => {
    if (await ask_confirm({
      title: t("modules.restart"),
      message: t("modules.restart_confirm"),
      danger: false,
    })) {
      if (!request_restart_engine()) {
        show_toast(t("modules.restart_prompt.offline"), "error");
      }
    }
  });
  $("import-select-all").addEventListener("change", () => {
    const items = (state.modules && state.modules.importable) || [];
    const all = $("import-select-all").checked;
    state.import_selection.clear();
    if (all) {
      for (const item of items) {
        state.import_selection.add(item.id);
      }
    }
    if (state.modules) {
      render_importable(items);
    }
  });
  $("mod-import-selected").addEventListener("click", () => {
    if (!state.import_selection.size) {
      return;
    }
    send({ type: "import_modules", ids: [...state.import_selection].join(",") });
  });
  $("lib-refresh").addEventListener("click", () => {
    send({ type: state.library_tab === "native" ? "refresh_native_library" : "refresh_library" });
  });
  $("lib-search").addEventListener("input", () => {
    render_library();
  });
  $("lib-native-beta").addEventListener("change", () => {
    render_native_library();
  });
  document.querySelectorAll("#lib-tabs .tab").forEach((tab) => {
    tab.addEventListener("click", () => {
      state.library_tab = tab.dataset.libTab === "native" ? "native" : "vrcft";
      render_library();
    });
  });
  $("lib-native-install").addEventListener("click", () => {
    send({ type: "install_module_archive" });
  });

  $("log-level").addEventListener("change", rerender_logs);
  $("log-clear").addEventListener("click", () => {
    state.logs = [];
    $("logs").textContent = "";
  });

  // 「看原始」只切显示口径，不动数据：断开重连或换档案都会回到校准后
  $("g-raw-toggle").addEventListener("click", () => {
    state.gaze_raw = !state.gaze_raw;
    if (state.gaze) {
      render_gaze(state.gaze);
    }
  });

  $("s-level").addEventListener("change", () => {
    send({ type: "set_log_level", level: $("s-level").value });
  });

  // 暂停/继续追踪（ADR-0051）：以前这里是「停止引擎」，点完引擎进程就没了，
  // 页面跟着变成一块死界面——按钮把自己唯一的通道关掉了。暂停只断输出，
  // 引擎和界面都在，恢复是瞬时的。
  $("s-pause").addEventListener("click", () => {
    const next = !state.paused;
    if (!send({ type: "set_paused", paused: next })) {
      show_toast(t("settings.engine.pause.offline"), "error");
      return;
    }
    // 状态以服务端 status 推送为准，这里只做乐观禁用，避免连点两下发两条相反命令
    $("s-pause").disabled = true;
    setTimeout(() => { $("s-pause").disabled = false; }, 600);
  });

  // 断线条上的两个按钮：都是走外壳，不需要引擎活着
  $("eb-restart").addEventListener("click", () => {
    if (!shell_post("restart_engine")) {
      show_toast(t("engine.down.restart_failed"), "error");
      return;
    }
    show_toast(t("engine.down.restarting"));
  });
  $("eb-log").addEventListener("click", () => {
    shell_post("open_log");
  });

  // 语言选择器：选项来自 i18n.js 的 FGB_LANGS，选完立刻整页重画
  const lang_select = $("lang");
  for (const item of LANGS) {
    const option = document.createElement("option");
    option.value = item.code;
    option.textContent = item.label;
    lang_select.append(option);
  }
  lang_select.value = lang;
  lang_select.addEventListener("change", () => {
    set_lang(lang_select.value);
  });

  $("modal-ok").addEventListener("click", () => close_modal(true));
  $("modal-cancel").addEventListener("click", () => close_modal(false));
  $("modal").addEventListener("click", (event) => {
    if (event.target === $("modal")) {
      close_modal(false);
    }
  });
  document.addEventListener("keydown", (event) => {
    if ($("modal").hidden) {
      return;
    }
    if (event.key === "Escape") {
      event.preventDefault();
      close_modal(false);
    } else if (event.key === "Enter") {
      event.preventDefault();
      close_modal(true);
    }
  });

  window.addEventListener("beforeunload", () => {
    if (state.socket) {
      state.socket.close();
    }
  });

  // 关窗/收进托盘时 WebView2 会被整套释放（ADR-0052），页面随即消失：趁还能发消息
  // 先落盘一次（ADR-0055）。visibilitychange 与 pagehide 都挂——不同 WebView2 版本
  // 触发顺序不一样，多挂一个只是可能多发一条 autosave，服务端会按"没改动"跳过。
  document.addEventListener("visibilitychange", () => {
    if (document.visibilityState === "hidden") {
      autosave_calibration();
    }
  });
  window.addEventListener("pagehide", autosave_calibration);
}

// ---------- 自动更新（ADR-0036）----------
// 状态只由引擎给（idle/checking/available/downloading/ready/installing/failed），
// 页面不猜"该不该提示"：它只把快照画出来，并把用户的选择发回引擎。
function update_percent(info) {
  const total = (info && info.progress && info.progress.total) || 0;
  const got = (info && info.progress && info.progress.received) || 0;
  if (!total || total <= 0) {
    return null;
  }
  return Math.max(0, Math.min(100, Math.round((got / total) * 100)));
}

function apply_update(info) {
  const stage = (info && info.state) || "idle";
  // 换了新版本：上次点过的「稍后」不再作数
  if (info && info.latest && info.latest !== state.update_tag_seen) {
    state.update_tag_seen = info.latest;
    state.update_dismissed = false;
  }
  const previous = state.update ? state.update.state : "";
  state.update = info;

  if (stage === "failed" && state.update_manual) {
    show_toast(t("settings.update.failed", { error: (info && info.error) || "?" }), "error");
  }
  if (stage === "ready" && previous !== "ready") {
    show_toast(t("update.ready_toast", { latest: (info && info.latest) || "" }));
  }
  if (stage === "installing" && previous !== "installing") {
    show_toast(t("update.installing_toast"));
  }
  if (stage !== "checking") {
    state.update_manual = false;
  }
  render_update();
}

function render_update() {
  const info = state.update;
  const stage = (info && info.state) || "idle";
  const percent = update_percent(info);

  // ---- 设置页 ----
  $("u-current").textContent = (info && info.current) || "—";
  $("u-latest").textContent = (info && info.latest) || "—";
  $("u-busy").hidden = stage !== "checking";
  $("u-check").disabled = stage === "checking" || stage === "downloading";
  $("u-progress").hidden = stage !== "downloading";
  if (stage === "downloading" && percent !== null) {
    $("u-progress-fill").style.setProperty("--p", `${percent}%`);
  }
  $("u-install").hidden = stage !== "ready";
  $("u-skip").hidden = !(info && info.available && stage !== "installing");
  $("u-open").disabled = !(info && info.url && info.available);

  let status = "—";
  if (stage === "checking") {
    status = t("settings.update.checking");
  } else if (stage === "downloading") {
    status = t("settings.update.downloading", { percent: percent === null ? "?" : percent });
  } else if (stage === "ready") {
    status = t("settings.update.ready", { latest: (info && info.latest) || "" });
  } else if (stage === "installing") {
    status = t("update.text.installing");
  } else if (stage === "failed") {
    status = t("settings.update.failed", { error: (info && info.error) || "?" });
  } else if (stage === "available" || (info && info.available)) {
    status = t("settings.update.available", { latest: (info && info.latest) || "" });
    if (info && info.error) {
      status += ` · ${info.error}`;
    }
  } else if (info && info.latest) {
    status = t("settings.update.latest_state");
  }
  $("u-status").textContent = status;

  // ---- 顶部提示条 ----
  // checking/failed/idle 不打扰：失败只写进设置页（自动检查失败时弹条会很烦人）
  const show_bar = !!info &&
    ["available", "downloading", "ready", "installing"].includes(stage) &&
    (stage === "installing" || !state.update_dismissed);
  $("update-bar").hidden = !show_bar;
  if (!show_bar) {
    return;
  }

  const latest = (info && info.latest) || "";
  $("ub-badge").textContent = t(`update.badge.${stage}`);
  let text = "";
  if (stage === "available") {
    text = t("update.text.available", { latest });
    if (info.error) {
      text += ` · ${info.error}`;
    }
  } else if (stage === "downloading") {
    text = t("update.text.downloading", {
      latest,
      percent: percent === null ? "…" : percent,
    });
  } else if (stage === "ready") {
    text = t("update.text.ready", { latest });
  } else if (stage === "installing") {
    text = t("update.text.installing");
  }
  $("ub-text").textContent = text;

  $("ub-progress").hidden = stage !== "downloading";
  if (stage === "downloading" && percent !== null) {
    $("ub-progress-fill").style.setProperty("--p", `${percent}%`);
  }

  const primary = $("ub-primary");
  primary.hidden = !(stage === "ready" || stage === "available");
  primary.dataset.action = stage === "ready" ? "install" : "page";
  primary.textContent = stage === "ready" ? t("update.action.install") : t("update.action.download");
  $("ub-skip").hidden = stage !== "ready" && stage !== "available";
  $("ub-later").hidden = stage === "installing";
}

function update_primary_action() {
  const action = $("ub-primary").dataset.action;
  if (action === "install") {
    install_update();
    return;
  }
  const info = state.update;
  if (info && info.url) {
    send({ type: "open_update_page", url: info.url });
  }
}

async function install_update() {
  const info = state.update;
  if (!info) {
    return;
  }
  const confirmed = await ask_confirm({
    title: t("update.action.install"),
    message: t("update.install_confirm", { latest: info.latest || "" }),
    confirmText: t("update.action.install"),
    danger: false,
  });
  if (!confirmed) {
    return;
  }
  send({ type: "install_update" });
}

function skip_update_version() {
  const info = state.update;
  if (!info) {
    return;
  }
  send({ type: "skip_update_version" });
  show_toast(t("update.skipped_toast", { latest: info.latest || "" }));
  state.update_dismissed = true;
  render_update();
}

function fmt_int(value) {
  return (value || 0).toLocaleString(locale_tag());
}

apply_l10n();
wire();
sync_output_form();
connect();
