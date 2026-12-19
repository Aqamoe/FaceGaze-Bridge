"use strict";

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
  const item = { ...entry, time: new Date() };
  state.logs.push(item);
  if (state.logs.length > 600) {
    state.logs.shift();
  }
  const tag = item.tag || "-";
  const tag_sel = $("log-tag");
  if (tag_sel && ![...tag_sel.options].some((o) => o.value === tag)) {
    const opt = document.createElement("option");
    opt.value = tag;
    opt.textContent = tag;
    tag_sel.append(opt);
  }
  if (state.view === "logs" && pass_log_filter(item)) {
    append_log_line(item, item.time);
  }
}

function pass_level(level) {
  const min = $("log-level").value;
  return (LEVEL_ORDER[level] ?? 2) >= (LEVEL_ORDER[min] ?? 2);
}

function pass_log_filter(entry) {
  if (!pass_level(entry.level)) {
    return false;
  }
  const tag_sel = $("log-tag");
  if (tag_sel && tag_sel.value && (entry.tag || "-") !== tag_sel.value) {
    return false;
  }
  const search = $("log-search");
  const q = search ? search.value.trim().toLowerCase() : "";
  if (q) {
    const hay = `${entry.tag || ""} ${entry.level || ""} ${entry.message || ""}`.toLowerCase();
    if (!hay.includes(q)) {
      return false;
    }
  }
  return true;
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
    if (pass_log_filter(entry)) {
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
    send({ type: "get_osc_map" });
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
    send({ type: "list_captures" });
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
  $("v-area-number").addEventListener("change", () => sync_vrss_area($("v-area-number")));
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
  const param_filter = $("param-match-filter");
  if (param_filter) {
    param_filter.addEventListener("change", apply_param_filter);
  }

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
    // 闭眼时点一下就是底噪，比让用户猜一个数字靠谱；双眼平均避免单眼偶发偏低。
    const eye = state.preview && state.preview.eye;
    if (!eye || !eye.valid) {
      show_toast(t("calibration.eye.no_data"));
      return;
    }
    const samples = [];
    if (Number.isFinite(Number(eye.open_l))) {
      samples.push(cal_clamp(Number(eye.open_l)));
    }
    if (Number.isFinite(Number(eye.open_r))) {
      samples.push(cal_clamp(Number(eye.open_r)));
    }
    const raw = samples.length
      ? samples.reduce((a, b) => a + b, 0) / samples.length
      : 0;
    const value = Math.min(0.5, cal_clamp(raw));
    $("cal-eyelid-lo").value = value.toFixed(3);
    $("cal-eyelid-lo-v").textContent = value.toFixed(3);
    paint_range($("cal-eyelid-lo"));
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
    if (!send({ type: "check_updates" })) {
      state.update_manual = false;
      show_toast(t("link.failed"), "error");
      render_update();
    }
  });
  // Beta 更新通道：页面不自己改真值，发给引擎落盘后由 update 广播回填
  $("u-beta").addEventListener("change", () => {
    const beta = $("u-beta");
    if (beta.disabled) {
      return;
    }
    const enabled = beta.checked;
    state.update_beta_pending = enabled;
    if (!send({ type: "set_update_beta", enabled })) {
      state.update_beta_pending = null;
      show_toast(t("link.failed"), "error");
      render_update();
    }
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
    if (!send({ type: "export_diagnostics", reveal: true })) {
      $("diag-busy").hidden = true;
      $("diag-export").disabled = false;
      show_toast(t("link.failed"), "error");
    }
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
  const theme_select = $("theme-select");
  if (theme_select) {
    let pref = "system";
    try {
      pref = localStorage.getItem("fgb.theme") || "system";
    } catch (error) {}
    theme_select.value = pref;
    theme_select.addEventListener("change", () => set_theme(theme_select.value));
  }

  // Batch 3A: 顶栏暂停徽章、新手引导、一键复制、VRSS 步进器、校准子页签、日志筛选
  const paused_pill = $("pill-paused");
  if (paused_pill) {
    paused_pill.addEventListener("click", () => {
      send({ type: "set_paused", paused: false });
    });
  }
  const ob_lib = $("ob-library");
  if (ob_lib) ob_lib.addEventListener("click", () => switch_page("library"));
  const ob_cal = $("ob-calib");
  if (ob_cal) ob_cal.addEventListener("click", () => switch_page("calibration"));
  const ob_out = $("ob-output");
  if (ob_out) ob_out.addEventListener("click", () => switch_page("output"));

  const id_copy = $("a-id-copy");
  if (id_copy) id_copy.addEventListener("click", () => copy_text($("a-id").dataset.full || $("a-id").textContent));
  const link_copy = $("s-link-copy");
  if (link_copy) link_copy.addEventListener("click", () => copy_text($("s-link").textContent));
  const log_path_copy = $("s-log-copy");
  if (log_path_copy) log_path_copy.addEventListener("click", () => copy_text($("s-log-path").textContent));

  const area_dec = $("v-area-dec");
  const area_inc = $("v-area-inc");
  if (area_dec) {
    area_dec.addEventListener("click", () => {
      const next = Math.max(1, Math.round(Number($("v-area-number").value || 10)) - 1);
      $("v-area-number").value = next;
      sync_vrss_area($("v-area-number"));
    });
  }
  if (area_inc) {
    area_inc.addEventListener("click", () => {
      const next = Math.min(50, Math.round(Number($("v-area-number").value || 10)) + 1);
      $("v-area-number").value = next;
      sync_vrss_area($("v-area-number"));
    });
  }

  const cal_subtabs = $("cal-subtabs");
  if (cal_subtabs) {
    const apply_cal_tab = (tab) => {
      cal_subtabs.querySelectorAll(".tab").forEach((b) => {
        b.classList.toggle("active", b.dataset.calTab === tab);
      });
      const show_eyes = tab === "all" || tab === "eyes";
      const show_shapes = tab === "all" || tab === "shapes";
      document.querySelectorAll(".cal-eye-card, .cal-dot-card, .cal-eyelid-card, .cal-flow").forEach((n) => {
        n.hidden = !show_eyes;
      });
      document.querySelectorAll(".cal-linkage-card, #cal-list").forEach((n) => {
        n.hidden = !show_shapes;
      });
      const empty = $("cal-empty");
      if (empty && !show_shapes) empty.hidden = true;
    };
    cal_subtabs.querySelectorAll(".tab").forEach((btn) => {
      btn.addEventListener("click", () => apply_cal_tab(btn.dataset.calTab || "all"));
    });
  }

  const log_tag = $("log-tag");
  if (log_tag) log_tag.addEventListener("change", rerender_logs);
  const log_search = $("log-search");
  if (log_search) log_search.addEventListener("input", rerender_logs);
  const log_copy = $("log-copy");
  if (log_copy) {
    log_copy.addEventListener("click", () => {
      const lines = state.logs.filter(pass_log_filter).map((entry) =>
        `${entry.time.toLocaleTimeString(locale_tag(), { hour12: false })} ${(entry.level || "info").toUpperCase()} ${entry.tag || "-"} ${entry.message || ""}`
      );
      if (lines.length) {
        copy_text(lines.join("\n"));
      }
    });
  }
  const log_open_file = $("log-open-file");
  if (log_open_file) {
    log_open_file.hidden = !shell;
    log_open_file.addEventListener("click", () => shell_post("open_log"));
  }
  const logs_box = $("logs");
  if (logs_box) {
    logs_box.addEventListener("scroll", () => {
      const at_bottom = logs_box.scrollHeight - logs_box.scrollTop - logs_box.clientHeight < 24;
      $("log-follow").checked = at_bottom;
    }, { passive: true });
  }
  const content_box = document.querySelector(".content");
  if (content_box) {
    content_box.addEventListener("scroll", () => {
      if (typeof close_curve_popover === "function") {
        close_curve_popover();
      }
    }, { passive: true });
  }

  $("modal-ok").addEventListener("click", () => close_modal(true));
  $("modal-cancel").addEventListener("click", () => close_modal(false));
  $("modal").addEventListener("click", (event) => {
    if (event.target === $("modal")) {
      close_modal(false);
    }
  });
  document.addEventListener("keydown", (event) => {
    if (!$("modal").hidden) {
      if (event.isComposing) {
        return;
      }
      if (event.key === "Escape") {
        event.preventDefault();
        close_modal(false);
      } else if (event.key === "Tab") {
        const focusables = [...$("modal").querySelectorAll("button, input, select, textarea")]
          .filter((n) => !n.hidden && !n.disabled && n.offsetParent !== null);
        if (focusables.length) {
          const first = focusables[0];
          const last = focusables[focusables.length - 1];
          if (event.shiftKey && document.activeElement === first) {
            event.preventDefault();
            last.focus();
          } else if (!event.shiftKey && document.activeElement === last) {
            event.preventDefault();
            first.focus();
          }
        }
      } else if (event.key === "Enter") {
        // 焦点在取消或其他按钮上时交回浏览器默认触发，避免把取消误按成确认
        const active = document.activeElement;
        if (active === $("modal-cancel") ||
            (active && active.tagName === "BUTTON" && active !== $("modal-ok"))) {
          return;
        }
        event.preventDefault();
        close_modal(true);
      }
      return;
    }

    // 桌面快捷键：Ctrl+F 聚焦当前页搜索框、Ctrl+S 保存当前页、Ctrl+P 暂停/恢复
    if ((event.ctrlKey || event.metaKey) && !event.altKey) {
      const k = (event.key || "").toLowerCase();
      if (k === "f") {
        const map = { calibration: "cal-search", params: "param-search", library: "lib-search", logs: "log-search" };
        const target = map[state.view] ? $(map[state.view]) : null;
        if (target) {
          event.preventDefault();
          target.focus();
          target.select?.();
        }
      } else if (k === "s") {
        const map = { calibration: "cal-save", output: "o-save", vrss: "v-save" };
        const btn = map[state.view] ? $(map[state.view]) : null;
        if (btn && !btn.disabled) {
          event.preventDefault();
          btn.click();
        }
      } else if (k === "p") {
        const tag = (document.activeElement && document.activeElement.tagName) || "";
        if (tag !== "INPUT" && tag !== "TEXTAREA" && tag !== "SELECT") {
          event.preventDefault();
          const paused = !!(state.status && state.status.paused);
          send({ type: "set_paused", paused: !paused });
        }
      }
    }
  });

  // 关窗/收进托盘时 WebView2 会被整套释放（ADR-0052），页面随即消失：趁连接还开着
  // 先发自动保存（ADR-0055），不要在 beforeunload 里提前 close() 把自己的保存帧掐断。
  // visibilitychange / pagehide / beforeunload 都挂上，服务端会按"没改动"跳过重复请求。
  window.addEventListener("beforeunload", autosave_calibration);
  document.addEventListener("visibilitychange", () => {
    if (document.visibilityState === "hidden") {
      autosave_calibration();
    }
  });
  window.addEventListener("pagehide", autosave_calibration);

  wire_batch3b();
}

// ---------- Batch 3B：眨眼保持 / 直连输入 / osc_map / 拖放安装 / 抓包回放 ----------

function sync_gaze_stabilizer(gs) {
  const en = $("gs-enabled");
  const enter = $("gs-enter");
  const tail = $("gs-tail");
  const handoff = $("gs-handoff");
  if (!en || !gs) {
    return;
  }
  if (document.activeElement !== en) {
    en.checked = gs.blink_hold !== false;
  }
  if (document.activeElement !== enter && Number.isFinite(Number(gs.blink_enter))) {
    enter.value = Number(gs.blink_enter).toFixed(2);
    $("gs-enter-v").textContent = Number(enter.value).toFixed(2);
    paint_range(enter);
  }
  if (document.activeElement !== tail && Number.isFinite(Number(gs.tail_ms))) {
    tail.value = String(Math.round(Number(gs.tail_ms)));
    $("gs-tail-v").textContent = `${Math.round(Number(tail.value))}`;
    paint_range(tail);
  }
  if (document.activeElement !== handoff && Number.isFinite(Number(gs.handoff_deg))) {
    handoff.value = Number(gs.handoff_deg).toFixed(1);
    $("gs-handoff-v").textContent = `${Number(handoff.value).toFixed(1)}°`;
    paint_range(handoff);
  }
  const disabled = !en.checked;
  enter.disabled = disabled;
  tail.disabled = disabled;
  handoff.disabled = disabled;
}

function push_gaze_stabilizer() {
  const en = $("gs-enabled");
  if (!en) {
    return;
  }
  send({
    type: "set_gaze_stabilizer",
    blink_hold: en.checked,
    blink_enter: Number($("gs-enter").value),
    tail_ms: Number($("gs-tail").value),
    handoff_deg: Number($("gs-handoff").value),
  });
}

function set_direct_dirty(dirty) {
  state.direct_dirty = !!dirty;
  const pill = $("di-dirty");
  if (pill) {
    pill.hidden = !dirty;
  }
}

function sync_direct_inputs(di) {
  const vmc_on = $("di-vmc-on");
  if (!vmc_on || !di) {
    return;
  }
  if (!state.direct_dirty) {
    vmc_on.checked = !!di.vmc_enabled;
    $("di-vmc-port").value = di.vmc_port || 39539;
    $("di-ll-on").checked = !!di.livelink_enabled;
    $("di-ll-port").value = di.livelink_port || 11111;
    $("di-osc-on").checked = !!di.osc_enabled;
    $("di-osc-port").value = di.osc_port || 9103;
  }
  $("di-vmc-port").disabled = !vmc_on.checked;
  $("di-ll-port").disabled = !$("di-ll-on").checked;
  $("di-osc-port").disabled = !$("di-osc-on").checked;
}

function save_direct_inputs(restart) {
  state.pending_direct_restart = !!restart;
  set_direct_dirty(true);
  send({
    type: "set_direct_inputs",
    vmc_enabled: $("di-vmc-on").checked,
    vmc_port: Number($("di-vmc-port").value) || 39539,
    livelink_enabled: $("di-ll-on").checked,
    livelink_port: Number($("di-ll-port").value) || 11111,
    osc_enabled: $("di-osc-on").checked,
    osc_port: Number($("di-osc-port").value) || 9103,
  });
}

function handle_osc_map(message) {
  state.osc_map = {
    port: message.port || 9103,
    path: message.path || "",
    mappings: Array.isArray(message.mappings) ? message.mappings.map((m) => ({ ...m })) : [],
  };
  render_osc_map();
}

function make_osc_map_row(row_data) {
  const tr = document.createElement("tr");
  const td_addr = document.createElement("td");
  const in_addr = document.createElement("input");
  in_addr.type = "text";
  in_addr.className = "om-addr mono";
  in_addr.placeholder = "/avatar/parameters/JawOpen";
  in_addr.value = row_data.address || "";
  td_addr.append(in_addr);

  const td_target = document.createElement("td");
  const in_target = document.createElement("input");
  in_target.type = "text";
  in_target.className = "om-target mono";
  in_target.placeholder = "JawOpen";
  in_target.value = row_data.target || "";
  td_target.append(in_target);

  const td_scale = document.createElement("td");
  const in_scale = document.createElement("input");
  in_scale.type = "number";
  in_scale.className = "om-scale";
  in_scale.step = "0.1";
  in_scale.value = row_data.scale !== undefined ? String(row_data.scale) : "1";
  td_scale.append(in_scale);

  const td_offset = document.createElement("td");
  const in_offset = document.createElement("input");
  in_offset.type = "number";
  in_offset.className = "om-offset";
  in_offset.step = "0.05";
  in_offset.value = row_data.offset !== undefined ? String(row_data.offset) : "0";
  td_offset.append(in_offset);

  const td_inv = document.createElement("td");
  const in_inv = document.createElement("input");
  in_inv.type = "checkbox";
  in_inv.className = "om-invert";
  in_inv.checked = !!row_data.invert;
  td_inv.append(in_inv);

  const td_del = document.createElement("td");
  const btn_del = document.createElement("button");
  btn_del.type = "button";
  btn_del.className = "btn tiny ghost danger";
  btn_del.textContent = "×";
  btn_del.addEventListener("click", () => tr.remove());
  td_del.append(btn_del);

  tr.append(td_addr, td_target, td_scale, td_offset, td_inv, td_del);
  return tr;
}

function render_osc_map() {
  const body = $("osc-map-body");
  if (!body || !state.osc_map) {
    return;
  }
  const path_el = $("osc-map-path");
  if (path_el) {
    path_el.textContent = state.osc_map.path || "—";
  }
  const port_el = $("osc-map-port");
  if (port_el) {
    port_el.value = String(state.osc_map.port || 9103);
  }
  body.textContent = "";
  for (const m of state.osc_map.mappings || []) {
    body.append(make_osc_map_row(m));
  }
}

function collect_osc_map() {
  const body = $("osc-map-body");
  const mappings = [];
  if (body) {
    for (const tr of body.querySelectorAll("tr")) {
      const address = tr.querySelector(".om-addr").value.trim();
      const target = tr.querySelector(".om-target").value.trim();
      if (!address || !target) {
        continue;
      }
      const raw_scale = tr.querySelector(".om-scale").value.trim();
      const raw_offset = tr.querySelector(".om-offset").value.trim();
      const parsed_scale = raw_scale === "" ? 1 : Number(raw_scale);
      const parsed_offset = raw_offset === "" ? 0 : Number(raw_offset);
      mappings.push({
        address,
        target,
        scale: Number.isFinite(parsed_scale) ? parsed_scale : 1,
        offset: Number.isFinite(parsed_offset) ? parsed_offset : 0,
        invert: tr.querySelector(".om-invert").checked,
      });
    }
  }
  return {
    type: "set_osc_map",
    port: Number($("osc-map-port").value) || 9103,
    mappings,
  };
}

function handle_captures(message) {
  state.captures = Array.isArray(message.files) ? message.files : [];
  render_capture_files();
}

function render_capture_files() {
  const sel = $("rep-file");
  if (!sel) {
    return;
  }
  const keep = sel.value || (state.status && state.status.replay && state.status.replay.path) || "";
  sel.textContent = "";
  const empty_opt = document.createElement("option");
  empty_opt.value = "";
  empty_opt.textContent = state.captures.length ? t("settings.capture.select_file") : t("settings.capture.no_files");
  sel.append(empty_opt);
  for (const item of state.captures) {
    const opt = document.createElement("option");
    opt.value = item.path || "";
    const kb = Math.max(1, Math.round((item.bytes || 0) / 1024));
    opt.textContent = `${item.name} (${kb} KB)`;
    sel.append(opt);
  }
  if (keep && [...sel.options].some((o) => o.value === keep)) {
    sel.value = keep;
  }
}

function sync_capture_replay(capture, replay) {
  const cap_state = $("cap-state");
  const cap_toggle = $("cap-toggle");
  if (cap_state && cap_toggle && capture) {
    cap_toggle.disabled = !capture.available;
    if (capture.recording) {
      cap_state.textContent = t("settings.capture.recording", { frames: fmt_int(capture.frames || 0) });
      cap_toggle.textContent = t("settings.capture.stop");
      cap_toggle.className = "btn danger";
      cap_toggle.dataset.recording = "1";
    } else {
      cap_state.textContent = capture.available ? t("settings.capture.idle") : "—";
      cap_toggle.textContent = t("settings.capture.start");
      cap_toggle.className = "btn";
      cap_toggle.dataset.recording = "";
    }
  }
  if (replay && !state.replay_dirty) {
    const en = $("rep-enabled");
    const speed = $("rep-speed");
    const loop = $("rep-loop");
    const file_sel = $("rep-file");
    if (en && document.activeElement !== en) en.checked = !!replay.enabled;
    if (speed && document.activeElement !== speed) {
      speed.value = Number(replay.speed ?? 1).toFixed(2);
      $("rep-speed-v").textContent = `${Number(speed.value).toFixed(2)}×`;
      paint_range(speed);
    }
    if (loop && document.activeElement !== loop) loop.checked = replay.loop !== false;
    if (file_sel && replay.path && document.activeElement !== file_sel &&
        [...file_sel.options].some((o) => o.value === replay.path)) {
      file_sel.value = replay.path;
    }
  }
}

function send_upload_cmd(payload) {
  return new Promise((resolve, reject) => {
    state.zip_upload = { resolve, reject };
    if (!send(payload)) {
      state.zip_upload = null;
      reject(new Error(t("link.failed")));
    }
  });
}

function bytes_to_base64(bytes) {
  let binary = "";
  const step = 0x8000;
  for (let i = 0; i < bytes.length; i += step) {
    binary += String.fromCharCode(...bytes.subarray(i, i + step));
  }
  return btoa(binary);
}

async function upload_module_zip(file) {
  if (!file || !file.name.toLowerCase().endsWith(".zip")) {
    show_toast(t("modules.drop_invalid"), "error");
    return;
  }
  const max_bytes = 64 * 1024 * 1024;
  if (file.size <= 0 || file.size > max_bytes) {
    show_toast(t("modules.drop_too_large"), "error");
    return;
  }
  try {
    show_toast(t("modules.drop_uploading", { name: file.name, percent: 0 }));
    await send_upload_cmd({ type: "upload_zip_begin", name: file.name, size: file.size });
    const buf = new Uint8Array(await file.arrayBuffer());
    const chunk_size = 256 * 1024;
    for (let offset = 0; offset < buf.length; offset += chunk_size) {
      const slice = buf.subarray(offset, Math.min(buf.length, offset + chunk_size));
      await send_upload_cmd({ type: "upload_zip_chunk", data: bytes_to_base64(slice) });
    }
    await send_upload_cmd({ type: "upload_zip_end" });
  } catch (err) {
    show_toast((err && err.message) || t("modules.drop_failed"), "error");
  }
}

function wire_batch3b() {
  // 眨眼保持
  const gs_en = $("gs-enabled");
  if (gs_en) {
    gs_en.addEventListener("change", () => {
      const dis = !gs_en.checked;
      $("gs-enter").disabled = dis;
      $("gs-tail").disabled = dis;
      $("gs-handoff").disabled = dis;
      push_gaze_stabilizer();
    });
    $("gs-enter").addEventListener("input", () => {
      $("gs-enter-v").textContent = Number($("gs-enter").value).toFixed(2);
    });
    $("gs-tail").addEventListener("input", () => {
      $("gs-tail-v").textContent = String(Math.round(Number($("gs-tail").value)));
    });
    $("gs-handoff").addEventListener("input", () => {
      $("gs-handoff-v").textContent = `${Number($("gs-handoff").value).toFixed(1)}°`;
    });
    for (const id of ["gs-enter", "gs-tail", "gs-handoff"]) {
      $(id).addEventListener("change", push_gaze_stabilizer);
    }
  }

  // 直连网络输入
  for (const id of ["di-vmc-on", "di-vmc-port", "di-ll-on", "di-ll-port", "di-osc-on", "di-osc-port"]) {
    const node = $(id);
    if (!node) continue;
    node.addEventListener("input", () => {
      set_direct_dirty(true);
      $("di-vmc-port").disabled = !$("di-vmc-on").checked;
      $("di-ll-port").disabled = !$("di-ll-on").checked;
      $("di-osc-port").disabled = !$("di-osc-on").checked;
    });
    node.addEventListener("change", () => {
      set_direct_dirty(true);
      $("di-vmc-port").disabled = !$("di-vmc-on").checked;
      $("di-ll-port").disabled = !$("di-ll-on").checked;
      $("di-osc-port").disabled = !$("di-osc-on").checked;
    });
  }
  const di_save = $("di-save");
  if (di_save) di_save.addEventListener("click", () => save_direct_inputs(false));
  const di_save_restart = $("di-save-restart");
  if (di_save_restart) {
    di_save_restart.addEventListener("click", async () => {
      if (await ask_confirm({
        title: t("modules.direct.save_restart"),
        message: t("output.save_restart_confirm"),
        danger: false,
      })) {
        save_direct_inputs(true);
      }
    });
  }

  // osc_map.ini 编辑器
  const om_details = $("osc-map-details");
  if (om_details) {
    om_details.addEventListener("toggle", () => {
      if (om_details.open && !state.osc_map) {
        send({ type: "get_osc_map" });
      }
    });
  }
  const om_add = $("osc-map-add");
  if (om_add) om_add.addEventListener("click", () => $("osc-map-body").append(make_osc_map_row({ scale: 1, offset: 0 })));
  const om_reload = $("osc-map-reload");
  if (om_reload) om_reload.addEventListener("click", () => send({ type: "get_osc_map" }));
  const om_save = $("osc-map-save");
  if (om_save) om_save.addEventListener("click", () => send(collect_osc_map()));

  // 模块页拖放安装 .zip
  const mod_page = document.querySelector('.page[data-page="modules"]');
  const overlay = $("mod-drop-overlay");
  if (mod_page && overlay) {
    let drag_depth = 0;
    const has_files = (e) => e.dataTransfer && [...e.dataTransfer.types].includes("Files");
    mod_page.addEventListener("dragenter", (e) => {
      if (!has_files(e)) return;
      e.preventDefault();
      drag_depth += 1;
      overlay.hidden = false;
    });
    mod_page.addEventListener("dragover", (e) => {
      if (!has_files(e)) return;
      e.preventDefault();
    });
    mod_page.addEventListener("dragleave", (e) => {
      if (!has_files(e)) return;
      drag_depth = Math.max(0, drag_depth - 1);
      if (drag_depth === 0) overlay.hidden = true;
    });
    mod_page.addEventListener("drop", (e) => {
      if (!has_files(e)) return;
      e.preventDefault();
      drag_depth = 0;
      overlay.hidden = true;
      const file = e.dataTransfer.files && e.dataTransfer.files[0];
      if (file) upload_module_zip(file);
    });
  }

  // 抓包录制与回放
  const cap_toggle = $("cap-toggle");
  if (cap_toggle) {
    cap_toggle.addEventListener("click", () => {
      send({ type: cap_toggle.dataset.recording ? "stop_capture" : "start_capture" });
    });
  }
  const cap_refresh = $("cap-refresh");
  if (cap_refresh) cap_refresh.addEventListener("click", () => send({ type: "list_captures" }));
  const rep_speed = $("rep-speed");
  if (rep_speed) {
    rep_speed.addEventListener("input", () => {
      $("rep-speed-v").textContent = `${Number(rep_speed.value).toFixed(2)}×`;
      state.replay_dirty = true;
    });
  }
  for (const id of ["rep-file", "rep-enabled", "rep-loop"]) {
    const node = $(id);
    if (node) node.addEventListener("change", () => { state.replay_dirty = true; });
  }
  const rep_apply = $("rep-apply");
  if (rep_apply) {
    rep_apply.addEventListener("click", async () => {
      const enabled = $("rep-enabled").checked;
      const path = $("rep-file").value;
      if (enabled && !path) {
        show_toast(t("settings.capture.pick_file"), "error");
        return;
      }
      if (await ask_confirm({
        title: t("settings.capture.apply_restart"),
        message: t("output.save_restart_confirm"),
        danger: false,
      })) {
        state.pending_replay_restart = true;
        state.replay_dirty = true;
        send({
          type: "set_replay",
          enabled,
          path,
          speed: Number($("rep-speed").value),
          loop: $("rep-loop").checked,
        });
      }
    });
  }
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
  const beta = $("u-beta");
  if (beta) {
    beta.checked = state.update_beta_pending !== null
      ? !!state.update_beta_pending
      : !!(info && info.include_beta);
    beta.disabled = !info || stage === "checking" || stage === "downloading" || stage === "installing";
  }
  $("u-busy").hidden = stage !== "checking";
  $("u-check").disabled = stage === "checking" || stage === "downloading" || stage === "installing";
  $("u-progress").hidden = stage !== "downloading";
  if (stage === "downloading" && percent !== null) {
    $("u-progress-fill").style.setProperty("--p", `${percent}%`);
  }
  $("u-install").hidden = stage !== "ready";
  const has_update = !!(info && (info.available || stage === "available" || stage === "ready"));
  $("u-skip").hidden = !(has_update && stage !== "installing");
  $("u-open").disabled = !(info && info.url && has_update);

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
