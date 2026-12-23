"use strict";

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
// 和左右合并一样属于界面偏好，存 localStorage，不进校准档案（load_cal_mirror 在 app_core.js）。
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
  state.cells.forEach((cell, index) => {
    const text = param_desc(cell.name || "");
    const addr = (state.addresses && state.addresses[index]) || "";
    cell.element.dataset.desc = `${text} ${addr}`.toLowerCase();
    if (cell.desc) {
      cell.desc.textContent = text;
    }
    if (cell.addr_el) {
      cell.addr_el.textContent = addr ? addr.replace("/avatar/parameters/", "") : t("params.unbound");
      cell.addr_el.classList.toggle("unbound", !addr);
    }
    const bind_note = addr ? addr : t("params.unbound");
    cell.element.title = text ? `${cell.name} · ${text}\n${bind_note}` : `${cell.name}\n${bind_note}`;
  });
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

// 哪些"左右对"被拆开了。存 localStorage 而不是校准档案（load_split_pairs 在 app_core.js）。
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
  // 重建列表前清理旧定时器与曲线浮层，避免旧 row 定时器或 detached 浮层在切换/重载后误写
  close_curve_popover();
  if (Array.isArray(state.cal_rows)) {
    for (const old of state.cal_rows) {
      if (old.timer) {
        clearTimeout(old.timer);
        old.timer = null;
      }
    }
  }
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
    const values = indices.map((i) => Number(shapes[i][key])).filter((v) => Number.isFinite(v));
    return values.length ? values.reduce((a, b) => a + b, 0) / values.length : fallback;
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

  const reset_btn = el("button", "btn tiny ghost cal-row-reset", "↺");
  reset_btn.type = "button";
  reset_btn.title = t("calibration.row.reset");
  reset_btn.setAttribute("aria-label", t("calibration.row.reset"));
  reset_btn.addEventListener("click", (event) => {
    event.stopPropagation();
    ui.lo = 0;
    ui.hi = 1;
    ui.curve = "linear";
    ui.curve_param = 0.5;
    if (ui.check) {
      ui.check.checked = false;
    }
    paint_curve_icon(ui);
    render_dual_range(ui);
    push_cal_shape(ui);
  });
  tail.append(reset_btn);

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
  const raw_tick = el("div", "cal-raw-tick");
  raw_tick.hidden = true;
  ui.raw_tick = raw_tick;
  track.append(rail, span, raw_tick, ui.thumb_lo, ui.thumb_hi);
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
  if (delta <= -1) {
    if (which === "lo") {
      ui.lo = 0;
    } else {
      ui.hi = Math.min(1, ui.lo + CAL_MIN_SPAN);
    }
  } else if (delta >= 1) {
    if (which === "lo") {
      ui.lo = Math.max(0, ui.hi - CAL_MIN_SPAN);
    } else {
      ui.hi = 1;
    }
  } else if (which === "lo") {
    ui.lo = Math.max(0, Math.min(ui.lo + delta, ui.hi - CAL_MIN_SPAN));
  } else {
    ui.hi = Math.min(1, Math.max(ui.hi + delta, ui.lo + CAL_MIN_SPAN));
  }
  if (ui.check && !ui.check.checked) {
    ui.check.checked = true;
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

function flush_pending_cal_edits() {
  if (Array.isArray(state.cal_rows)) {
    for (const ui of state.cal_rows) {
      if (ui.timer) {
        clearTimeout(ui.timer);
        ui.timer = null;
        push_cal_shape(ui);
      }
    }
  }
  if (cal_eye_timer) {
    clearTimeout(cal_eye_timer);
    cal_eye_timer = null;
    push_cal_eye();
  }
  const pop = state.curve_pop;
  if (pop && pop.timer) {
    clearTimeout(pop.timer);
    pop.timer = null;
    if (pop.slot >= 0 && pop.row) {
      commit_custom_curve(pop);
    }
  }
}

function save_calibration_page() {
  if (!(state.calibration && state.calibration.available)) {
    return;
  }
  flush_pending_cal_edits();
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
  flush_pending_cal_edits();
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
  flush_pending_cal_edits();
  send({ type: "autosave_calibration", profile: state.cal_selected || "" });
}

function reload_calibration_page() {
  // 自动保存之后磁盘就是内存那套，重新加载只剩一个用途：读入用户在外部手改过的文件。
  // 所以不再问"会丢弃未保存的改动"——那种情况已经不存在了
  const name = state.cal_selected || "";
  state.cal_selected_prev = name;
  if (name) {
    // 命名存档没有单独的"重读"命令：应用就是把它读出来并写成启动档案
    state.cal_profile_pending = { action: "reload", name };
    send({ type: "apply_calibration_profile", name });
  } else {
    state.cal_profile_pending = { action: "reload", name: "" };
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
      if (!values.length) {
        return fallback;
      }
      const avg = values.reduce((a, b) => a + b, 0) / values.length;
      return Number.isFinite(avg) ? avg : fallback;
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

  let wide_l = wide_at(state.cal_wide_index);
  let wide_r = wide_at(state.cal_wide_index_r);
  const norm_l = norm(in_l);
  const norm_r = norm(in_r);
  const open_to_wide = $("cal-link-open-to-wide");
  if (open_to_wide && open_to_wide.checked) {
    wide_l = Math.max(wide_l, cal_clamp((norm_l - 0.75) / 0.25));
    wide_r = Math.max(wide_r, cal_clamp((norm_r - 0.75) / 0.25));
  }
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
    if (row.raw_tick) {
      row.raw_tick.hidden = false;
      row.raw_tick.style.left = `${cal_clamp(raw_avg) * 100}%`;
    }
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
    <div class="cc-step-row" hidden>
      <span class="cc-step-label"></span>
      <input type="range" class="cc-step-range" min="0.05" max="0.95" step="0.01" value="0.5">
      <b class="cc-step-val">0.50</b>
    </div>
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
    step_row: root.querySelector(".cc-step-row"),
    step_label: root.querySelector(".cc-step-label"),
    step_range: root.querySelector(".cc-step-range"),
    step_val: root.querySelector(".cc-step-val"),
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

  pop.step_label.textContent = t("calibration.curve.step_threshold");
  pop.step_range.addEventListener("input", () => {
    if (!pop.row) {
      return;
    }
    const v = Number(pop.step_range.value);
    pop.row.curve_param = Number.isFinite(v) ? v : 0.5;
    pop.step_val.textContent = pop.row.curve_param.toFixed(2);
    paint_curve_icon(pop.row);
    queue_cal_shape(pop.row);
  });
  pop.step_range.addEventListener("change", () => {
    if (!pop.row) {
      return;
    }
    push_cal_shape(pop.row);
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
  if (pop.timer) {
    clearTimeout(pop.timer);
    pop.timer = null;
    if (pop.slot >= 0 && pop.row) {
      commit_custom_curve(pop);
    }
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
  pop.step_row.hidden = ui.curve !== "step";
  if (ui.curve === "step") {
    const param = Number.isFinite(Number(ui.curve_param)) ? Number(ui.curve_param) : 0.5;
    pop.step_range.value = param.toFixed(2);
    pop.step_val.textContent = param.toFixed(2);
  }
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

// 切语言时同步更新已打开的曲线浮层文案
function refresh_curve_popover_l10n() {
  const pop = state.curve_pop;
  if (!pop) {
    return;
  }
  for (const [id, key] of CAL_CURVE_PRESETS) {
    const label = pop.grid.querySelector(`.cc-card[data-curve="${id}"] .cc-name`);
    if (label) {
      label.textContent = t(key);
    }
  }
  const custom_label = pop.grid.querySelector('.cc-card[data-curve="custom"] .cc-name');
  if (custom_label) {
    custom_label.textContent = t("calibration.curve.custom");
  }
  const add_btn = pop.root.querySelector("[data-act=add]");
  const rm_btn = pop.root.querySelector("[data-act=remove]");
  if (add_btn) add_btn.textContent = t("calibration.curve.add_point");
  if (rm_btn) rm_btn.textContent = t("calibration.curve.remove_point");
  if (pop.step_label) pop.step_label.textContent = t("calibration.curve.step_threshold");
  if (!pop.root.hidden && pop.row) {
    const ui = pop.row;
    pop.title.textContent = ui.paired
      ? `${paired_label(ui.names[0])} · ${pair_base(ui.names[0])}`
      : `${shape_label(ui.name)} · ${ui.name}`;
    refresh_curve_popover();
  }
}

// 切到自定义时，用当前曲线的形状做起点：视觉上不跳变，用户只在需要的地方改
function use_custom_curve(ui) {
  const pop = state.curve_pop;
  let slot = cal_custom_slot(ui.curve);
  if (slot >= 0) {
    // 已经是自定义曲线：重复点击不再把控制点重置回 4 点采样
    refresh_curve_popover();
    return;
  }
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
  if (slot < 0) {
    show_toast(t("calibration.curve.slots_full"), "error");
    return;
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
    const span = CC_SIZE - CC_PAD * 2;
    const sx = (event.clientX - rect.left) / Math.max(1, rect.width) * CC_SIZE;
    const sy = (event.clientY - rect.top) / Math.max(1, rect.height) * CC_SIZE;
    const x = cal_clamp((sx - CC_PAD) / span);
    const y = cal_clamp(1 - (sy - CC_PAD) / span);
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
    if (pop.timer) {
      clearTimeout(pop.timer);
      pop.timer = null;
    }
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
  if (cal_eye_timer) {
    clearTimeout(cal_eye_timer);
    cal_eye_timer = null;
  }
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
  if (state.preview) {
    update_eyelid_live(state.preview.eye || {}, state.preview.out || []);
  }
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

