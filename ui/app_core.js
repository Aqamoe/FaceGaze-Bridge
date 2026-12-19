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

// 主题：system / dark / light，持久化在 localStorage("fgb.theme")
const theme_media = window.matchMedia ? window.matchMedia("(prefers-color-scheme: light)") : null;
function apply_theme(pref) {
  const mode = pref === "light" || pref === "dark" ? pref : "system";
  const resolved = mode === "system"
    ? (theme_media && theme_media.matches ? "light" : "dark")
    : mode;
  document.documentElement.dataset.theme = resolved;
  const select = $("theme-select");
  if (select && select.value !== mode) {
    select.value = mode;
  }
}
function set_theme(pref) {
  const mode = pref === "light" || pref === "dark" ? pref : "system";
  try {
    localStorage.setItem("fgb.theme", mode);
  } catch (error) {}
  apply_theme(mode);
}
if (theme_media && typeof theme_media.addEventListener === "function") {
  theme_media.addEventListener("change", () => {
    let pref = "system";
    try {
      pref = localStorage.getItem("fgb.theme") || "system";
    } catch (error) {}
    if (pref === "system") {
      apply_theme("system");
    }
  });
}
try {
  apply_theme(localStorage.getItem("fgb.theme") || "system");
} catch (error) {
  apply_theme("system");
}

async function copy_text(text) {
  if (!text || text === "—") {
    return false;
  }
  try {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      await navigator.clipboard.writeText(text);
      show_toast(t("common.copied"));
      return true;
    }
  } catch (error) {}
  try {
    const area = document.createElement("textarea");
    area.value = text;
    area.style.position = "fixed";
    area.style.opacity = "0";
    document.body.append(area);
    area.select();
    const ok = document.execCommand("copy");
    area.remove();
    if (ok) {
      show_toast(t("common.copied"));
      return true;
    }
  } catch (error) {}
  return false;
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
let modal_prev_focus = null;
function ask_confirm({ title, message, confirmText, danger = true }) {
  return new Promise((resolve) => {
    if (modal_resolve) {
      modal_resolve(modal_prompt ? null : false); // 连续触发时按上一个弹窗类型取消，避免 Promise 悬空
    } else {
      modal_prev_focus = document.activeElement;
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
      modal_resolve(modal_prompt ? null : false);
    } else {
      modal_prev_focus = document.activeElement;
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
  const prev = modal_prev_focus;
  modal_prev_focus = null;
  if (prev && typeof prev.focus === "function" && prev.isConnected) {
    try {
      prev.focus();
    } catch (error) {}
  }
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
  if (typeof render_gaze_calib === "function") {
    render_gaze_calib();
  }
  if (typeof refresh_curve_popover_l10n === "function") {
    refresh_curve_popover_l10n();
  }
  if (typeof render_capture_files === "function") {
    render_capture_files();
  }
  if (state.cells && state.cells.length && typeof apply_param_filter === "function") {
    apply_param_filter();
  }
  update_face_ui();
  if (state.view === "logs") {
    rerender_logs();
  }
  const led = $("link-state").querySelector(".led");
  const link_up = state.connected ? true : (led.classList.contains("off") ? false : null);
  const link_key = link_up === true ? "link.connected"
    : link_up === false ? "link.failed" : "link.connecting";
  set_link(link_up, t(link_key));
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

// 镜像与左右拆分属于校准页界面偏好，存 localStorage；state 在本文件初始化，
// 这两个读取函数必须先于 state 定义（不能放在后加载的 app_calibration.js 里）。
function load_cal_mirror() {
  try {
    const raw = localStorage.getItem("fgb.cal.mirror");
    return raw === null ? true : raw === "1";
  } catch (error) {
    return true;
  }
}

function load_split_pairs() {
  try {
    const raw = JSON.parse(localStorage.getItem("fgb.cal.splitPairs") || "[]");
    return new Set(Array.isArray(raw) ? raw : []);
  } catch (error) {
    return new Set();
  }
}

const state = {
  connected: false,
  // 暂停状态只认服务端 status 里的 paused：页面自己记一份会在重连、多窗口时打架
  paused: false,
  version: "",
  names: [],
  sent: [],
  addresses: [],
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
  direct_dirty: false,
  pending_direct_restart: false,
  osc_map: null,
  captures: [],
  replay_dirty: false,
  pending_replay_restart: false,
  zip_upload: null,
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
  update_beta_pending: null, // 正在保存的 Beta 通道开关值，ack 回来时用于三语提示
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
      send({ type: "list_captures" });
    }
    if (state.view === "modules") {
      send({ type: "get_osc_map" });
    }
  };

  socket.onclose = () => {
    state.connected = false;
    if (state.zip_upload && state.zip_upload.reject) {
      const reject = state.zip_upload.reject;
      state.zip_upload = null;
      reject(new Error(t("link.disconnected")));
    }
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
      build_catalog(message.names || [], message.sent || [], message.addresses || []);
      // 说明表是"锦上添花"：拿不到就只显示参数名，不影响热力图
      ensure_labels_loaded();
      ensure_param_desc_loaded();
      break;
    case "osc_map":
      if (typeof handle_osc_map === "function") {
        handle_osc_map(message);
      }
      break;
    case "captures":
      if (typeof handle_captures === "function") {
        handle_captures(message);
      }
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
        if (message.command === "set_direct_inputs") {
          state.pending_direct_restart = false;
        }
        if (message.command === "set_replay") {
          state.pending_replay_restart = false;
        }
        if (state.zip_upload && message.command && message.command.startsWith("upload_zip_")) {
          const reject = state.zip_upload.reject;
          state.zip_upload = null;
          if (reject) reject(new Error(message.message || message.error || "upload failed"));
        }
        if (message.command === "set_vrss") {
          state.pending_vrss_run = false;
          state.pending_vrss_restart = false;
        }
        if (message.command === "export_diagnostics") {
          $("diag-busy").hidden = true;
          $("diag-export").disabled = false;
        }
        if (message.command === "check_updates") {
          $("u-busy").hidden = true;
          $("u-check").disabled = false;
          render_update();
        }
        if (message.command === "set_update_beta") {
          // 服务端拒了（例如正在检查/下载）就把勾选退回真值
          state.update_beta_pending = null;
          render_update();
        }
        state.profile_pending = null;
        state.cal_profile_pending = null;
        if (message.command === "apply_calibration_profile" ||
            message.command === "reload_calibration") {
          // 应用/重载失败时页面里的校准没变：下拉要跟着退回上一个存档，不能停在失败的那个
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
      } else if (message.command === "set_direct_inputs") {
        if (typeof set_direct_dirty === "function") set_direct_dirty(false);
        show_toast(message.message || t("modules.direct.saved"));
        if (state.pending_direct_restart) {
          state.pending_direct_restart = false;
          send({ type: "restart_engine" });
        }
      } else if (message.command === "set_replay") {
        state.replay_dirty = false;
        show_toast(message.message || t("settings.capture.saved"));
        if (state.pending_replay_restart) {
          state.pending_replay_restart = false;
          send({ type: "restart_engine" });
        }
      } else if (message.command && message.command.startsWith("upload_zip_")) {
        if (state.zip_upload && state.zip_upload.resolve) {
          const resolve = state.zip_upload.resolve;
          state.zip_upload = null;
          resolve(message);
        }
        if (message.command === "upload_zip_end" && message.message) {
          show_toast(message.message);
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
        if (pending && pending.name) {
          state.output_profile_selected_pending = pending.name;
          if (state.output_profiles.profiles.includes(pending.name)) {
            $("o-profile-select").value = pending.name;
            state.output_profile_selected_pending = "";
            refresh_profile_buttons();
          }
        }
        show_toast(t("output.profile.saved", { name: pending ? pending.name : "" }));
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
      } else if (message.command === "set_update_beta") {
        const enabled = state.update_beta_pending;
        state.update_beta_pending = null;
        if (enabled !== null) {
          show_toast(t(enabled ? "settings.update.beta_enabled_toast"
                               : "settings.update.beta_disabled_toast"));
        }
      } else if (message.command === "skip_update_version") {
        // skip_update_version 已在触发时弹出本地化 toast，不再用服务端中文 ack 覆盖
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

