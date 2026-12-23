"use strict";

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
const ROLE_SELECT_KEYS = ["expression", "upper_expression", "eyes", "gaze", "head"];
const ROLE_CAPS = {
  expression: CAP_EXPRESSION,
  upper_expression: CAP_EXPRESSION | CAP_EYES,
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
  if ((event.type === "click" || event.type === "keydown") &&
      event.target.closest("button, input, a, select, label")) {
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

  const open_dir = el("button", "btn ghost small", t("modules.card.open_dir"));
  open_dir.addEventListener("click", (event) => {
    event.stopPropagation();
    send({ type: "open_module_dir", id: item.id });
  });
  buttons.append(open_dir);

  const open_cfg = el("button", "btn ghost small", t("modules.card.open_config"));
  open_cfg.addEventListener("click", (event) => {
    event.stopPropagation();
    send({ type: "open_module_config", id: item.id });
  });
  buttons.append(open_cfg);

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

  const installed_sig = (item) => {
    const m = installed_by_id.get(String(item.id).toLowerCase());
    return m ? `${m.version || ""}:${m.broken ? 1 : 0}:${m.enabled ? 1 : 0}` : "-";
  };
  const signature = [
    lang,
    filter,
    show_beta ? 1 : 0,
    registry_status.phase || "",
    registry_status.install_id || "",
    visible.map((item) => `${item.id}:${item.latest.version || ""}:${item.compatible ? 1 : 0}:${installed_sig(item)}`).join(","),
    local_visible.map((item) => `${item.id}:${item.version || ""}:${item.broken ? 1 : 0}:${item.enabled ? 1 : 0}`).join(","),
  ].join("|");
  if (list.dataset.signature !== signature) {
    list.dataset.signature = signature;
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
  } else {
    for (const item of visible) {
      const card = list.querySelector(`.lib-card[data-id="${CSS.escape(item.id)}"]`);
      if (card) {
        update_library_card_progress(card, registry_status, item.id);
      }
    }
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

  const installed_sig = items.map((item) => {
    const m = installed.get(String(item.id).toLowerCase());
    return m ? `${item.id}:${m.version || ""}:${m.enabled ? 1 : 0}` : item.id;
  }).join(",");
  const signature = lang + "|" + installed_sig + "|" + (status.phase || "") + "|" +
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
  for (const role of ROLE_SELECT_KEYS) {
    const row = el("div", "role-row");
    row.append(el("span", "role-label", t(`role.${role}`)));
    const select = document.createElement("select");
    select.className = "select role-select";
    select.dataset.role = role;
    const auto = document.createElement("option");
    auto.value = "";
    auto.textContent = role === "upper_expression"
      ? t("modules.roles.auto_upper")
      : t("modules.roles.auto");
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
      for (const key of ROLE_SELECT_KEYS) {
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

