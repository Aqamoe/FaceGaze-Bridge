"use strict";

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
  $("o-face-mode").disabled = !vrchat;
  $("o-output-scope").disabled = !vrchat;
  $("o-eye-endpoints").disabled = !vrchat;
  $("o-eye-angles").disabled = !vrchat;
  $("o-scope-note").hidden = !vrchat || $("o-output-scope").value === "all";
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
    $("o-output-scope").value = outputs.output_scope || "all";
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
    output_scope: $("o-output-scope").value,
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

  const calib_note = $("v-calib-note");
  if (calib_note) {
    calib_note.hidden = vrss.point_space !== "calibrated";
  }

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
  save_vrss(false);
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

  if (state.output_profile_selected_pending && profiles.includes(state.output_profile_selected_pending)) {
    select.value = state.output_profile_selected_pending;
    state.output_profile_selected_pending = "";
  } else if (had_options && (keep === "" || profiles.includes(keep))) {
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

  const paused_pill = $("pill-paused");
  if (paused_pill) {
    paused_pill.hidden = !status.paused;
  }
  const ob_card = $("onboarding-card");
  if (ob_card) {
    const installed_count = ((state.modules && state.modules.items) || []).length;
    const running_sources = (status.sources || []).length;
    ob_card.hidden = installed_count > 0 || running_sources > 0;
  }

  $("a-name").textContent = status.avatar_name || t("status.avatar.missing");
  const full_avatar_id = status.avatar_id || "";
  $("a-id").textContent = full_avatar_id ? full_avatar_id.slice(0, 24) : "—";
  $("a-id").dataset.full = full_avatar_id;
  $("a-id").title = full_avatar_id;
  const id_copy = $("a-id-copy");
  if (id_copy) {
    id_copy.hidden = !full_avatar_id;
  }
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
    : (status.output_scope && status.output_scope !== "all"
        ? t("output.face.params_scoped")
        : (status.face_mode === "auto" && !status.face_native_known
            ? t("output.face.unknown")
            : t("output.face.params")));
  $("o-scope").textContent = status.output_scope
    ? t(`output.scope.live.${status.output_scope}`)
    : "—";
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
  const c_proc = $("c-process");
  if (c_proc) {
    const filter_on = !(status.filter && status.filter.enabled === false);
    c_proc.textContent = filter_on
      ? t("output.chain.process.on")
      : t("output.chain.process.off");
  }
  const c_derive = $("c-derive");
  if (c_derive) {
    c_derive.textContent = status.face_native
      ? t("output.chain.derive.native")
      : t("output.chain.derive.params", { mode: status.params_mode || "v2" });
  }
  const c_out = $("c-out");
  if (c_out) {
    const outs = status.outputs || {};
    const names = [];
    if (outs.vrchat_enabled !== false) names.push("VRChat OSC");
    if (outs.vmc_enabled) names.push("VMC");
    if (outs.shm_enabled) names.push("SHM");
    if (outs.ws_enabled) names.push("WS");
    if (outs.udp_enabled) names.push("UDP");
    if (outs.openvr_enabled) names.push("OpenVR");
    c_out.textContent = names.length ? names.join(" · ") : "—";
  }
  $("s-clients").textContent = status.clients || 0;
  if (state.gaze && state.view === "status") {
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

  // Batch 3B: 眨眼注视保持、直连网络输入、抓包录制与回放状态同步
  if (typeof sync_gaze_stabilizer === "function") {
    sync_gaze_stabilizer(status.gaze_stabilizer);
  }
  if (typeof sync_direct_inputs === "function") {
    sync_direct_inputs(status.direct_inputs);
  }
  if (typeof sync_capture_replay === "function") {
    sync_capture_replay(status.capture, status.replay);
  }
}

// ---------- 渲染：参数 ----------

function build_catalog(names, sent, addresses) {
  state.names = names;
  state.sent = sent;
  state.addresses = Array.isArray(addresses) ? addresses : [];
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
    const addr = state.addresses[index] || "";
    cell.dataset.desc = `${desc_text} ${addr}`.toLowerCase();
    const bind_note = addr ? addr : t("params.unbound");
    cell.title = desc_text ? `${name} · ${desc_text}\n${bind_note}` : `${name}\n${bind_note}`;

    const value = document.createElement("span");
    value.className = "cell-val";
    value.textContent = "0.000";

    const addr_el = document.createElement("span");
    addr_el.className = "cell-addr mono";
    addr_el.textContent = addr ? addr.replace("/avatar/parameters/", "") : t("params.unbound");
    addr_el.classList.toggle("unbound", !addr);

    cell.append(label, desc, addr_el, value);
    heatmap.append(cell);
    return { element: cell, value, desc, addr_el, name, last: -1 };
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
  const mode_el = $("param-match-filter");
  const mode = mode_el ? mode_el.value : "sent";
  let visible = 0;
  let matched_total = 0;

  state.cells.forEach((cell, index) => {
    const is_sent = !!state.sent[index];
    if (is_sent) {
      matched_total += 1;
    }
    const desc = cell.element.dataset.desc || "";
    const matches_text = !text || cell.element.dataset.name.includes(text) || desc.includes(text);
    const matches_mode = mode === "all" || (mode === "sent" ? is_sent : !is_sent);
    const show = matches_text && matches_mode;
    cell.element.hidden = !show;
    cell.element.classList.toggle("dim", !is_sent);
    if (show) {
      visible += 1;
    }
  });

  const unmatched_total = Math.max(0, state.cells.length - matched_total);
  $("param-count").textContent = t("params.count_detail", {
    visible,
    matched: matched_total,
    unmatched: unmatched_total,
    total: state.cells.length,
  });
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
    list.dataset.sig = "";
    state.source_rows = [];
    list.append(el("div", "muted", t("status.sources.empty")));
    return;
  }

  const sig = `${lang}|${sources.map((s) => s.name).join(",")}`;
  if (list.dataset.sig !== sig) {
    list.textContent = "";
    list.dataset.sig = sig;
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
        upper_expression: chip("upper_expression"),
        eyes: chip("eyes"),
        gaze: chip("gaze"),
        head: chip("head"),
      };
      made.upper_expression.hidden = true;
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
    // 仅当该源只承担上半脸（未同时承担主表情通道）时显示「上半脸」芯片，保持单源视图简洁
    const upper_only = !!source.upper_expression && !source.expression;
    row.upper_expression.hidden = !upper_only;
    row.upper_expression.classList.toggle("on", upper_only);
  });
}

