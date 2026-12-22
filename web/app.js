/* 小地瓜 · 语音对话助手 前端（无依赖，SSE 实时） */
(function () {
  "use strict";

  var $ = function (id) { return document.getElementById(id); };

  /* ================= 声源定位 ================= */
  var NS = "http://www.w3.org/2000/svg";
  var svg = $("stage");
  var angleEl = $("angleVal");
  var rotBtn = $("rotBtn"), rotHint = $("rotHint");
  // 6mic：MIPI 排线朝下，把「开关/接口的反面」也就是操作者一侧放到正上方
  var DEF_ROT = { "6mic": 90, "4mic": 180 };
  var S = {
    mic: "--", target: 0, disp: 0, has: false, trail: [], rot: 0, rotInited: false,
    lastDoaTs: 0, wakeGate: false, wakeUntil: 0
  };
  var parts = { kind: "none" };

  function initRot() {
    if (S.rotInited || S.mic === "--") return;
    S.rotInited = true;
    var v = null;
    // 和原包 audio 用同一个键，那边调好的朝向这里直接沿用
    try {
      v = localStorage.getItem("sa_rot_" + S.mic);
      if (v === null) v = localStorage.getItem("sa_all_rot_" + S.mic);  // 旧键兜底
    } catch (e) {}
    if (v === null || v === undefined || v === "") S.rot = DEF_ROT[S.mic] || 0;
    else { var n = parseInt(v, 10); if (n % 90 === 0) S.rot = ((n % 360) + 360) % 360; }
  }
  function el(name, attrs, parent) {
    var e = document.createElementNS(NS, name);
    for (var k in attrs) if (attrs[k] !== undefined && attrs[k] !== null) e.setAttribute(k, attrs[k]);
    (parent || svg).appendChild(e);
    return e;
  }
  function txt(x, y, s, size, color, anchor, parent, weight) {
    var t = el("text", {
      x: x, y: y, fill: color || "#6b7280", "font-size": size || 13,
      "text-anchor": anchor || "middle", "font-weight": weight || 400,
      "font-family": "-apple-system,Segoe UI,Noto Sans SC,sans-serif"
    }, parent);
    t.textContent = s;
    return t;
  }
  function pt(deg, r) {
    var th = -(deg + S.rot) * Math.PI / 180;
    return [parts.cx + r * Math.sin(th), parts.cy - r * Math.cos(th)];
  }
  function rotPt(x, y) {
    if (!S.rot) return [x, y];
    var t = -S.rot * Math.PI / 180, CX = 300, CY = 300;
    var dx = x - CX, dy = y - CY;
    return [CX + dx * Math.cos(t) - dy * Math.sin(t), CY + dx * Math.sin(t) + dy * Math.cos(t)];
  }
  function lpt(deg, r) {
    var a = deg * Math.PI / 180;
    return rotPt(300 - r * Math.cos(a), 474 - r * Math.sin(a));
  }

  function buildCircle() {
    svg.textContent = "";
    var cx = 300, cy = 300, R = 240;
    parts = { cx: cx, cy: cy, R: R, kind: "circle" };
    el("circle", { cx: cx, cy: cy, r: R + 22, fill: "none", stroke: "#f97316", "stroke-width": 1 });
    for (var d = 0; d < 360; d += 15) {
      var long = (d % 90 === 0), r0 = R - (long ? 16 : 8);
      var A = pt(d, r0), B = pt(d, R);
      el("line", {
        x1: A[0], y1: A[1], x2: B[0], y2: B[1],
        stroke: long ? "#f97316" : "#f97316", "stroke-width": long ? 1.6 : 1
      });
      if (long && d !== 90) {
        var L = pt(d, R + 44);
        txt(L[0], L[1] + 5, d + "°", 13, "#f97316");
      }
    }
    (function () {
      var r = R + 10, cen = 90;
      var pc = pt(cen, r), pa = pt(cen - 4, r), pb = pt(cen + 4, r);
      var dx = pb[0] - pa[0], dy = pb[1] - pa[1];
      var L = Math.sqrt(dx * dx + dy * dy);
      var ux = dx / L, uy = dy / L;
      var rx = pc[0] - cx, ry = pc[1] - cy, RL = Math.sqrt(rx * rx + ry * ry);
      var nx = rx / RL, ny = ry / RL;
      var half = 60;
      el("line", {
        x1: pc[0] - ux * half, y1: pc[1] - uy * half,
        x2: pc[0] + ux * half, y2: pc[1] + uy * half,
        stroke: "#d9cfc3", "stroke-width": 12, "stroke-linecap": "round", opacity: ".95"
      });
      var inset = 7, span = 2 * (half - inset), step = span / 29;
      for (var k = 0; k < 30; k++) {
        var t = -half + inset + k * step;
        var bx = pc[0] + ux * t, by = pc[1] + uy * t;
        el("line", {
          x1: bx - nx * 4.4, y1: by - ny * 4.4, x2: bx + nx * 4.4, y2: by + ny * 4.4,
          stroke: "#ea580c", "stroke-width": 2, opacity: ".95"
        });
      }
      var lp = pt(cen, R + 30);
      txt(lp[0], lp[1] + 4, "MIPI", 11, "#ea580c", "middle", null, 700);
    })();

    var names = ["M1", "M2", "M3", "M4", "M5", "M6"];
    for (var i = 0; i < 6; i++) {
      var deg = i * 60;
      var m = pt(deg, R + 22), l = pt(deg, R - 28);
      el("circle", { cx: m[0], cy: m[1], r: 9, fill: "#f97316", stroke: "#f97316", "stroke-width": 2 });
      txt(l[0], l[1] + 4, names[i], 12, "#f97316");
    }
    parts.trailG = el("g", {});
    var p0 = pt(0, R);
    parts.glow = el("circle", { cx: p0[0], cy: p0[1], r: 16, fill: "#f97316", opacity: 0 });
    parts.beam = el("line", {
      x1: cx, y1: cy, x2: p0[0], y2: p0[1], stroke: "#f97316", "stroke-width": 3.5,
      "stroke-linecap": "round", opacity: .95
    });
    parts.pt = el("circle", { cx: p0[0], cy: p0[1], r: 7, fill: "#f97316", stroke: "#fff", "stroke-width": 2 });
    parts.hub = el("circle", { cx: cx, cy: cy, r: 5, fill: "#f97316" });
  }

  function mipiLine() {
    var bx = 300, by = 474, half = 44;
    var p0 = rotPt(bx - half, by), p1 = rotPt(bx + half, by);
    el("line", {
      x1: p0[0], y1: p0[1], x2: p1[0], y2: p1[1],
      stroke: "#d9cfc3", "stroke-width": 9, "stroke-linecap": "round", opacity: ".95"
    });
    var inset = 7, span = 2 * (half - inset), step = span / 29;
    for (var k = 0; k < 30; k++) {
      var t = bx - half + inset + k * step;
      var a = rotPt(t, by - 3.2), b = rotPt(t, by + 3.2);
      el("line", { x1: a[0], y1: a[1], x2: b[0], y2: b[1], stroke: "#ea580c", "stroke-width": 1.6, opacity: ".95" });
    }
    var lp = rotPt(bx, by - 22);
    txt(lp[0], lp[1] + 3, "MIPI", 10, "#ea580c", "middle", null, 700);
  }

  function buildLine() {
    svg.textContent = "";
    var R = 276;
    var c = rotPt(300, 474);
    parts = { cx: c[0], cy: c[1], R: R, kind: "line" };
    var p0 = lpt(0, R), p2 = lpt(180, R), top = lpt(90, R);
    el("path", {
      d: "M " + p0[0] + " " + p0[1] + " A " + R + " " + R + " 0 0 1 " + p2[0] + " " + p2[1],
      fill: "none", stroke: "#f97316", "stroke-width": 2
    });
    el("line", { x1: p0[0], y1: p0[1], x2: p2[0], y2: p2[1], stroke: "#f97316", "stroke-width": 1 });
    for (var deg = 0; deg <= 180; deg += 15) {
      var long = (deg % 45 === 0), r0 = R - (long ? 14 : 7);
      var A = lpt(deg, r0), B = lpt(deg, R);
      el("line", {
        x1: A[0], y1: A[1], x2: B[0], y2: B[1],
        stroke: long ? "#f97316" : "#f97316", "stroke-width": long ? 1.6 : 1
      });
      if (deg % 90 === 0) {
        var L = lpt(deg, R + 6);
        txt(L[0], L[1] + 5, deg + "°", 13, "#f97316");
      }
    }
    var MX = [176, 240, 360, 424];
    for (var i = 0; i < 4; i++) {
      var q = rotPt(MX[i], 474);
      el("circle", { cx: q[0], cy: q[1], r: 9, fill: "#f97316", stroke: "#f97316", "stroke-width": 2 });
      var t = rotPt(MX[i], 504);
      txt(t[0], t[1], "M" + (i + 1), 12, "#f97316");
    }
    mipiLine();
    parts.trailG = el("g", {});
    parts.glow = el("circle", { cx: top[0], cy: top[1], r: 14, fill: "#f97316", opacity: 0 });
    parts.beam = el("line", {
      x1: c[0], y1: c[1], x2: top[0], y2: top[1], stroke: "#f97316", "stroke-width": 3.5,
      "stroke-linecap": "round", opacity: .95
    });
    parts.pt = el("circle", { cx: top[0], cy: top[1], r: 6, fill: "#f97316", stroke: "#fff", "stroke-width": 2 });
    parts.hub = el("circle", { cx: c[0], cy: c[1], r: 5, fill: "#f97316" });
  }

  function buildScene() {
    initRot();
    if (S.mic === "6mic") buildCircle();
    else if (S.mic === "4mic") buildLine();
    else { svg.textContent = ""; parts = { kind: "none" }; }
    // 按实际内容自适应视口：4mic 半圆、6mic 圆环、四种旋转角度都能铺满
    try {
      var bb = svg.getBBox();
      var pad = 34;
      var vx = bb.x - pad, vy = bb.y - pad, vw = bb.width + pad * 2, vh = bb.height + pad * 2;
      var ratio = vw / vh;
      var target = Math.min(1.45, Math.max(0.9, ratio));   /* 别太扁也别太窄 */
      if (ratio < target) { vx -= (vh * target - vw) / 2; vw = vh * target; }
      else if (ratio > target) { vy -= (vw / target - vh) / 2; vh = vw / target; }
      svg.setAttribute("viewBox", [vx, vy, vw, vh].join(" "));
      svg.style.aspectRatio = String(vw / vh);
    } catch (e) {
      svg.setAttribute("viewBox", "0 0 600 600");
      svg.style.aspectRatio = "1";
    }
    rotBtn.disabled = !(parts.kind === "circle" || parts.kind === "line");
    rotHint.textContent = parts.kind === "none" ? "" : ("视图 " + S.rot + "°");
    render();
  }
  function xyFor(deg) {
    if (parts.kind === "circle") return pt(deg, parts.R);
    return lpt(deg, parts.R);
  }
  function render() {
    if (!parts.kind || parts.kind === "none") { angleEl.textContent = "--"; return; }
    var p = xyFor(S.disp);
    parts.beam.setAttribute("x2", p[0]);
    parts.beam.setAttribute("y2", p[1]);
    parts.pt.setAttribute("cx", p[0]);
    parts.pt.setAttribute("cy", p[1]);
    var glow = 0.12 + 0.18 * (0.5 + 0.5 * Math.sin(Date.now() / 260));
    parts.glow.setAttribute("cx", p[0]);
    parts.glow.setAttribute("cy", p[1]);
    parts.glow.setAttribute("opacity", glow.toFixed(3));
    angleEl.textContent = S.has ? ((S.disp + 360) % 360).toFixed(1) : "--";
    if (parts.beam) {
      parts.beam.setAttribute("opacity", S.stale ? "0.32" : "0.95");
      parts.pt.setAttribute("opacity", S.stale ? "0.35" : "1");
    }

    var now = Date.now();
    S.trail = S.trail.filter(function (t) { return now - t.t < 6000; });
    while (parts.trailG.firstChild) parts.trailG.removeChild(parts.trailG.firstChild);
    for (var i = 0; i < S.trail.length; i++) {
      var age = (now - S.trail[i].t) / 6000, q = xyFor(S.trail[i].deg);
      el("circle", {
        cx: q[0], cy: q[1], r: 4 + 7 * (1 - age), fill: "#fdba74",
        opacity: (0.45 * (1 - age)).toFixed(3)
      }, parts.trailG);
    }
  }

  /* ================= 页面状态 ================= */
  var V = { vad: false, vadTs: 0, loudTs: 0, led: false, db: -96, smooth: null, hist: [] };
  /* 断句模式由后端上报：mode = "vad" | "energy" | "unknown"。
     旧后端没有这两个字段时保持 unknown：按默认隐藏能量相关 UI，且不猜成 VAD/能量。 */
  var EP = { mode: "unknown", overrideMs: 0 };
  var U = {
    conv: [], stream: null, busy: false, speaking: false, state: "listening",
    asrReady: false, ttsReady: false, lastMs: 0, upBase: 0, upAt: 0, voices: [],
    dac: null, ttsPhase: "", settingsKey: "", wakeUntil: 0, wakeWindow: 10,
    llmDirty: false
  };

  /* ================= 对话渲染 ================= */
  var msgsEl = $("msgs"), welcomeEl = $("welcome"), typingEl = $("typing");

  function scrollBottom(force) {
    var near = msgsEl.scrollHeight - msgsEl.scrollTop - msgsEl.clientHeight < 160;
    if (force || near) msgsEl.scrollTop = msgsEl.scrollHeight;
  }
  function hideWelcome() {
    if (welcomeEl && welcomeEl.parentNode) welcomeEl.parentNode.removeChild(welcomeEl);
    welcomeEl = null;
  }
  function addMsg(role, text, ts, id) {
    hideWelcome();
    var wrap = document.createElement("div");
    wrap.className = "msg " + role;
    if (id) wrap.dataset.id = id;
    wrap.dataset.ts = ts || "";

    var av = document.createElement("div");
    av.className = "avatar";
    av.textContent = role === "user" ? "你" : "地";

    var bubble = document.createElement("div");
    bubble.className = "bubble";
    var body = document.createElement("span");
    body.className = "body";
    body.textContent = text || "";
    var meta = document.createElement("span");
    meta.className = "meta";
    meta.textContent = ts || "";
    var timing = document.createElement("span");
    timing.className = "timing hidden";

    bubble.appendChild(body);
    bubble.appendChild(meta);
    bubble.appendChild(timing);
    wrap.appendChild(av);
    wrap.appendChild(bubble);
    msgsEl.appendChild(wrap);
    scrollBottom(true);
    wrap._timingEl = timing;
    return { wrap: wrap, bubble: bubble, body: body, meta: meta, timing: timing };
  }
  function clearMsgs(showWelcome) {
    msgsEl.innerHTML = "";
    U.stream = null;
    if (showWelcome) {
      msgsEl.innerHTML =
        '<div class="welcome" id="welcome">' +
        '<div class="welcome-orb">◉</div><h2>你好，我是小地瓜</h2>' +
        '<p>对着麦克风说一句话，我会用 <b>deepseek-flash</b> 回答并读出来。</p>' +
        '<div class="welcome-tips"><span>🎙 免唤醒识别</span><span>📍 声源定位</span><span>🔊 可调音量</span></div></div>';
      welcomeEl = $("welcome");
    }
  }

  function beginAsst(id, ts) {
    hideWelcome();
    typingEl.classList.add("hidden");
    var m = addMsg("assistant", "", ts || "", id);
    m.bubble.classList.add("streaming");
    U.stream = { id: id, el: m, text: "" };
    scrollBottom(true);
  }
  function appendAsst(id, piece) {
    if (!U.stream || (id && U.stream.id !== id)) {
      if (!id) return;
      beginAsst(id, "");
    }
    U.stream.text += piece;
    U.stream.el.body.textContent = U.stream.text;
    U.stream.el.meta.textContent = "";
    scrollBottom(false);
  }
  function finishAsst(id, fullText, ms, asrMs) {
    if (!U.stream) beginAsst(id, "");
    var el = U.stream.el;
    el.body.textContent = fullText;
    el.bubble.classList.remove("streaming");
    el.meta.textContent = el.wrap.dataset.ts || (el.meta.textContent || "");
    if (ms) setLatency(ms);
    setTiming(id || el.wrap.dataset.id, asrMs, ms, undefined);
    U.stream = null;
    scrollBottom(false);
  }

  /* ================= 状态 / VAD / 电平 ================= */
  function setConn(ok) {
    var chip = $("connChip");
    if (!chip) return;
    chip.classList.toggle("on", !!ok);
    var b = chip.querySelector("b");
    if (b) b.textContent = ok ? "已连接" : "连接断开";
    var dot = chip.querySelector(".dot");
    // 颜色显式写死：避免 class 切换与 CSS 过渡之间的时序问题（出现过“已连接”却红点）
    if (dot) {
      dot.style.background = ok ? "#16a34a" : "#dc2626";
      dot.style.boxShadow = ok ? "0 0 9px rgba(22,163,74,.8)" : "none";
      dot.style.transition = "none";
    }
  }
  /** 唤醒开关/唤醒窗口的显示：对话卡片 pill + 状态行提示 */
  function updateWakeUi() {
    var pill = $("wakePill");
    if (!pill) return;
    var left = Math.ceil((U.wakeUntil - Date.now()) / 1000);
    var t, cls;
    if (!S.wakeGate) { t = "免唤醒"; cls = "pill"; }
    else if (left > 0) { t = "已唤醒 " + left + "s"; cls = "pill ok"; }
    else { t = "待唤醒"; cls = "pill warn"; }
    if (pill.textContent !== t) pill.textContent = t;
    if (pill.className !== cls) pill.className = cls;
    var eng = $("asrEngine");
    if (eng) {
      var et = S.wakeGate ? "唤醒对话" : "免唤醒";
      if (eng.textContent !== et) eng.textContent = et;
      eng.className = "pill " + (S.wakeGate ? "ok" : "dim");
    }
    if (S.wakeGate && U.state === "listening" && U.asrReady) {
      var hint = left > 0
        ? "已唤醒 · 还可连续对话 " + left + " 秒，停顿 0.5 秒自动发送"
        : "";
      var h = $("stateHint");
      if (h.textContent !== hint) h.textContent = hint;
    }
  }

  function setBusyState(st) {
    U.state = st || "listening";
    var dot = $("stateDot"), t = $("stateTxt"), hint = $("stateHint");
    dot.className = "statedot " + (U.state === "thinking" ? "thinking" : U.state === "speaking" ? "speaking" : "");
    if (U.state === "thinking") {
      t.textContent = "思考中";
      hint.textContent = "正在请求 deepseek-flash…";
    } else if (U.state === "speaking") {
      t.textContent = "说话中";
      hint.textContent = "回复正在朗读 · 可直接打字或点“打断”";
    } else {
      t.textContent = "聆听中";
      if (!U.asrReady) hint.textContent = "ASR 初始化中，可先打字";
      else if (!S.wakeGate) hint.textContent = "直接说话，停顿 0.5 秒自动发送";
      else if (Date.now() < U.wakeUntil) {
        hint.textContent = "已唤醒 · 还可连续对话 " + Math.ceil((U.wakeUntil - Date.now()) / 1000) +
                           " 秒，停顿 0.5 秒自动发送";
      } else hint.textContent = "";
    }
    typingEl.classList.toggle("hidden", U.state !== "thinking" || !!U.stream);
  }
  function vadLabel() {
    if (V.vad) return "检测到人声";
    if (typeof V.db === "number" && V.db <= -90) return "麦克风无输入";
    return "等待人声";
  }
  function setVad(on) {
    V.vad = !!on;
    if (on) V.vadTs = Date.now();
    $("vadState").textContent = vadLabel();
  }
  /** 实时识别卡片的计量行：ASR 实际吃到的电平 + 自适应底噪（排查“没声音喂进去”） */
  // 识别音频电平条的刻度：-90 ~ -10 dB，竖线画断句门限（底噪 + 断句能量）
  var ASR_DB_MIN = -90, ASR_DB_MAX = -10;
  function asrPct(db) {
    return Math.max(0, Math.min(100, (db - ASR_DB_MIN) / (ASR_DB_MAX - ASR_DB_MIN) * 100));
  }
  function energyDbNow() {
    var el = $("energyDb");
    var v = el ? parseFloat(el.value) : 9;
    return isFinite(v) ? v : 9;
  }
  function isEnergyMode() { return EP.mode === "energy"; }
  function endpointModeLabel() {
    if (EP.mode === "vad") return "VAD";
    if (EP.mode === "energy") return "能量";
    return "未知";
  }
  function effectiveSilenceMs() {
    if (EP.overrideMs > 0) return EP.overrideMs;
    var el = $("silenceMs");
    var v = el ? parseInt(el.value, 10) : NaN;
    return isFinite(v) ? v : 500;
  }
  /** 按后端上报的断句模式刷新设置区/电平区：
      能量滑块、能量提示、ASR 门限竖线及其文字仅在 energy 模式显示；
      停顿判定两种模式都显示，若命令行覆盖则显示实际覆盖值并禁用调节。 */
  function renderEndpointUi() {
    var energy = isEnergyMode();
    var locked = EP.overrideMs > 0;

    var modeEl = $("endpointModeVal");
    if (modeEl) modeEl.textContent = endpointModeLabel();

    var enRow = $("energyField");
    if (enRow) enRow.classList.toggle("hidden", !energy);
    var enHint = $("energyHint");
    if (enHint) enHint.classList.toggle("hidden", !energy);
    /* 模式切换时立即收起门限竖线，不等下一次电平事件 */
    var gateEl = $("lvGate");
    if (gateEl && !energy) {
      gateEl.classList.add("hidden");
      gateEl.classList.remove("hot");
      gateEl.removeAttribute("title");
    }

    var sil = $("silenceMs");
    var configured = U.lastSettings && typeof U.lastSettings.asr_silence_ms === "number"
      ? U.lastSettings.asr_silence_ms : null;
    if (sil) {
      if (locked) {
        /* 覆盖值可能超出滑块常规范围，临时扩范围让位置也对得上 */
        sil.min = String(Math.min(200, EP.overrideMs));
        sil.max = String(Math.max(2000, EP.overrideMs));
        sil.value = String(EP.overrideMs);
        sil.disabled = true;
        sil.title = "命令行 --vad-eos 已覆盖停顿时长（" + EP.overrideMs + " ms），此处不可调";
      } else {
        sil.min = "200";
        sil.max = "2000";
        sil.disabled = false;
        sil.title = "";
        if (configured !== null && document.activeElement !== sil) {
          sil.value = String(configured);
        }
      }
    }
    var sv = $("silenceVal");
    if (sv) {
      sv.textContent = effectiveSilenceMs() + " ms" + (locked ? "（命令行覆盖）" : "");
    }
    var mr = document.querySelector(".meterrow");
    if (mr) {
      mr.title = energy
        ? "降噪后（识别音频）的实时电平；竖线是断句门限＝底噪＋断句能量"
        : "降噪后（识别音频）的实时电平";
    }
    setSilenceHint(effectiveSilenceMs());
    renderAsrMeter();
    renderLevelBar();
  }
  function applyEndpointState(s) {
    if (!s) return;
    if (typeof s.endpoint_mode === "string") {
      EP.mode = (s.endpoint_mode === "vad" || s.endpoint_mode === "energy")
        ? s.endpoint_mode : "unknown";
    }
    if (typeof s.vad_eos_override_ms === "number" && isFinite(s.vad_eos_override_ms)) {
      EP.overrideMs = Math.max(0, Math.round(s.vad_eos_override_ms));
    }
    renderEndpointUi();
  }
  function renderAsrMeter() {
    var m = V.asrMeter;
    var el = $("asrMeter");
    if (!m || !el) return;
    var feed = m.feed, floor = m.floor;
    var energy = isEnergyMode();
    var gate = floor + energyDbNow();
    var silent = !(feed > -95);
    var head = "信号 " + feed.toFixed(1) + " dB · 底噪 " + floor.toFixed(1) + " dB";
    if (energy) {
      /* 门限文字/门限告警只在能量模式出现 */
      el.classList.toggle("warn", silent || feed < gate);
      el.textContent = silent
        ? "没收到识别音频（开启了唤醒词时要先唤醒；否则检查麦克风/AEC）"
        : head + " · 门限 " + gate.toFixed(1) + " dB" +
          (feed >= gate ? "（高于门限，判为有人声）" : "（低于门限，不判人声）");
    } else {
      el.classList.toggle("warn", silent);
      el.textContent = silent
        ? "没收到识别音频（开启了唤醒词时要先唤醒；否则检查麦克风/AEC）"
        : head;
    }
  }
  function setAsrMeter(d) {
    if (!isFinite(d.asr_db) || !isFinite(d.floor_db)) return;
    if (!V.asrMeter) V.asrMeter = {};
    V.asrMeter.feed = d.asr_db;
    V.asrMeter.floor = d.floor_db;
    renderAsrMeter();
    renderLevelBar();
  }

  /* 左下角“音量”条：显示降噪后（识别音频）的电平。
     刻度是“相对底噪”的：0% = 底噪，100% = 底噪以上 40 dB。
     这样竖线只跟“断句能量”走（位置 = 断句能量/40），不会被底噪估值的抖动带着跑。 */
  var REL_SPAN = 40;
  function relPct(x, floor) {
    return Math.max(0, Math.min(100, (x - floor) / REL_SPAN * 100));
  }
  var LV = { target: 0, cur: 0, raf: null };
  /* 电平事件只有 ~5Hz（约每 200ms 一次），直接赋值会一顿一顿的；
     这里用 requestAnimationFrame 做平滑逼近，看起来就像连续的 VU 表 */
  function pushLevelBar(pct) {
    LV.target = pct;
    if (LV.raf === null) LV.raf = window.requestAnimationFrame(stepLevelBar);
  }
  function stepLevelBar() {
    var d = LV.target - LV.cur;
    LV.cur += d * 0.2;
    if (Math.abs(d) < 0.4) { LV.cur = LV.target; LV.raf = null; }
    else LV.raf = window.requestAnimationFrame(stepLevelBar);
    if ($("meterFill")) $("meterFill").style.width = LV.cur + "%";
  }
  function renderLevelBar() {
    var m = V.asrMeter;
    // 底噪是自适应的，会小幅抖动；这里缓存最后一次有效值，避免竖线位置被抖没
    if (m && isFinite(m.floor) && m.floor > -90) V.floorLast = m.floor;
    var floor = V.floorLast;
    var known = isFinite(floor);
    var feed = m && isFinite(m.feed) ? m.feed : V.db;
    if (!isFinite(feed)) return;
    var energy = energyDbNow();
    // -96 dB 是“没喂音频”的哨兵值（唤醒词门控/网关掉），别当真实电平画
    var live = known && feed > -90;
    var w = live ? relPct(feed, floor) : 0;
    if ($("meterFill")) pushLevelBar(w);
    if ($("meterDb")) {
      $("meterDb").textContent = live ? "+" + (feed - floor).toFixed(1) + " dB" : "—";
      $("meterDb").title = live
        ? "信号 " + feed.toFixed(1) + " dB，底噪 " + floor.toFixed(1) + " dB，高出 " +
          (feed - floor).toFixed(1) + " dB"
        : "还没拿到降噪后电平（唤醒词门控时音频不送识别）";
    }
    var gateEl = $("lvGate");
    if (gateEl) {
      // 门限竖线仅能量模式显示；VAD / 未知模式默认隐藏
      gateEl.classList.toggle("hidden", !isEnergyMode());
      if (isEnergyMode()) {
        // 竖线位置只由断句能量决定，与底噪无关，所以底噪还没估出来时也照画
        gateEl.style.left = Math.max(0, Math.min(100, energy / REL_SPAN * 100)) + "%";
        gateEl.classList.toggle("hot", live && feed >= floor + energy);
        gateEl.title = "断句门限 = 底噪 + 断句能量 " + energy + " dB（条子刻度：0 = 底噪，满格 = +40 dB）";
      } else {
        gateEl.classList.remove("hot");
        gateEl.removeAttribute("title");
      }
    }
  }

  function setLevel(db) {
    if (typeof db !== "number" || !isFinite(db)) return;
    V.db = db;
    V.hist.push(db);
    if (V.hist.length > 120) V.hist.shift();
    var w = Math.max(0, Math.min(100, (db + 66) / 52 * 100));
    if ($("lvBar")) $("lvBar").style.width = w + "%";
    if ($("dbTxt")) $("dbTxt").textContent = db.toFixed(0) + " dB";
    renderLevelBar();   // 音量条显示降噪后的识别电平（有 ASR 数据时优先用它）

    $("vadState").textContent = vadLabel();
    var sorted = V.hist.slice().sort(function (a, b) { return a - b; });
    var floor = sorted[Math.floor(sorted.length * 0.2)];
    V.smooth = V.smooth === null ? db : V.smooth * 0.72 + db * 0.28;
    if (V.smooth > floor + 10 && V.smooth > -52) V.loudTs = Date.now();
  }
  function asrPlaceholder() {
    return S.wakeGate ? "先说「" + (S.wakeText || "唤醒词") + "」唤醒"
                      : "直接说话即可，不用唤醒词";
  }
  function setAsrLive(text, final, note) {
    var el = $("asrLive");
    el.textContent = text ? (note ? text + "（" + note + "）" : text) : asrPlaceholder();
    el.classList.toggle("dim", !text);
    el.classList.toggle("active", !!text && !final);
    if (!final && text) setTimeout(function () {
      if (el.textContent === text) { /* 保留最后一句，等下一句覆盖 */ }
    }, 3000);
  }
  function setAngle(deg) {
    if (typeof deg !== "number") return;
    if (!S.has) S.disp = deg;   /* 首帧直接落位，避免从 0° 转过去 */
    S.target = deg;
    S.has = true;
    S.lastDoaTs = Date.now();
    S.trail.push({ deg: deg, t: Date.now() });
    if (S.trail.length > 24) S.trail.shift();
  }
  /* 气泡里的三段耗时：识别 / 大模型 / 语音 */
  function fmtSec(ms) {
    if (ms === null || ms === undefined || ms === "" || +ms < 0) return "—";
    return (+ms / 1000).toFixed(1) + "s";
  }
  function renderTiming(wrap) {
    if (!wrap || !wrap._timingEl) return;
    var a = wrap.dataset.asrMs, l = wrap.dataset.llmMs, t = wrap.dataset.ttsMs;
    var parts = [];
    if (a !== undefined && +a >= 0) parts.push("识别 " + fmtSec(a));
    if (l !== undefined && +l >= 0) parts.push("大模型 " + fmtSec(l));
    if (t === undefined || t === "") {
      parts.push("语音 合成中…");
    } else if (+t <= 0) {
      parts.push("语音 —");
    } else {
      parts.push("语音 " + fmtSec(t));
    }
    wrap._timingEl.textContent = parts.join(" · ");
    wrap._timingEl.classList.remove("hidden");
  }
  function findMsg(id) {
    if (!id) return null;
    var hit = null;
    var all = msgsEl.querySelectorAll(".msg");
    for (var i = 0; i < all.length; i++) {
      if (all[i].dataset.id === id) hit = all[i];
    }
    return hit;
  }
  function setTiming(id, asrMs, llmMs, ttsMs) {
    var wrap = findMsg(id);
    if (!wrap) return;
    if (asrMs !== undefined && asrMs !== null && +asrMs >= 0) wrap.dataset.asrMs = asrMs;
    if (llmMs !== undefined && llmMs !== null && +llmMs >= 0) wrap.dataset.llmMs = llmMs;
    if (ttsMs !== undefined && ttsMs !== null) wrap.dataset.ttsMs = ttsMs;
    renderTiming(wrap);
  }

  function setLatency(ms) {
    U.lastMs = ms;
    $("statLat").textContent = (ms / 1000).toFixed(1) + "s";
  }

  function tick() {
    if (V.vad && Date.now() - V.vadTs > 2500) V.vad = false;
    var on = V.vad || (Date.now() - V.loudTs < 1200);
    if (on !== V.led) {
      V.led = on;
      $("vadBig").classList.toggle("on", on);
      if ($("vadChip")) $("vadChip").classList.toggle("on", on);
    }
    /* 4mic 的角度只在唤醒/命令词命中时更新一次，隔久了别把指针藏起来
       （藏掉看起来就像“定位坏了”）：保留最后角度，只是淡化，等下次唤醒再跳。 */
    if (S.mic === "4mic" && S.has && Date.now() - S.lastDoaTs > 8000) {
      S.stale = true;
    } else if (S.has) {
      S.stale = false;
    }
    var d = S.target - S.disp;
    if (parts.kind === "circle") { while (d > 180) d -= 360; while (d < -180) d += 360; }
    S.disp += d * 0.18;
    if (Math.abs(d) < 0.05) S.disp = S.target;
    render();
    updateWakeUi();
    requestAnimationFrame(tick);
  }

  rotBtn.addEventListener("click", function () {
    if (parts.kind !== "circle" && parts.kind !== "line") return;
    S.rot = (S.rot + 90) % 360;
    try { localStorage.setItem("sa_rot_" + S.mic, String(S.rot)); } catch (e) {}
    buildScene();
  });
  window.addEventListener("keydown", function (e) {
    if (e.key === "r" || e.key === "R") {
      if (document.activeElement && /INPUT|TEXTAREA|SELECT/.test(document.activeElement.tagName)) return;
      rotBtn.click();
    }
  });

  /* ================= 事件流 ================= */
  var es = null;
  function connect() {
    if (es) try { es.close(); } catch (e) {}
    es = new EventSource("/api/events");
    es.onopen = function () { setConn(true); };
    es.onerror = function () { setConn(false); };
    es.onmessage = function (ev) {
      var d;
      try { d = JSON.parse(ev.data); } catch (e) { return; }
      handle(d);
    };
  }

  function handle(d) {
    switch (d.kind) {
      case "hello":
        setConn(true);
        applyState(d);
        renderConversation(d.conversation || []);
        break;
      case "level":
        setLevel(d.db);
        if (typeof d.asr_db === "number") setAsrMeter(d);
        break;
      case "vad": setVad(d.on); break;
      case "doa": setAngle(d.angle_deg); break;
      case "asr": setAsrLive(d.text, d.final, d.note); break;
      case "wake":
        setAsrLive("", false);
        addEvent("唤醒", d.text, d.ts, false);
        hitChip(d.text);
        flash("唤醒：" + d.text);
        if (S.wakeGate) {
          U.wakeUntil = Date.now() + S.wakeWindow * 1000;
          updateWakeUi();
          setBusyState(U.state);
        }
        break;
      case "cmd":
        addEvent("命令", d.text, d.ts, true);
        hitChip(d.text);
        flash("命令：" + d.text);
        break;
      case "user":
        addMsg("user", d.text, d.ts, d.id);
        U.conv.push({ id: d.id, role: "user", text: d.text });
        setBusyState("thinking");
        break;
      case "asst_start":
        beginAsst(d.id, d.ts);
        break;
      case "asst_delta":
        appendAsst(d.id, d.text);
        break;
      case "asst_done":
        finishAsst(d.id, d.text, d.ms, d.asr_ms);
        U.conv.push({ id: d.id, role: "assistant", text: d.text });
        break;
      case "asst_timing":
        setTiming(d.id, d.asr_ms, undefined, d.tts_ms);
        break;
      case "error":
        flash(d.message || "出错了", true);
        typingEl.classList.add("hidden");
        break;
      case "tts": handleTts(d); break;
      case "state":
        if (d.state !== "thinking" && U.stream) {
          // 被打断：把还在流式的气泡收尾
          finishAsst(U.stream.id, U.stream.text + " …（已打断）", 0);
        }
        setBusyState(d.state);
        if (d.state === "thinking") typingEl.classList.remove("hidden");
        if (d.state !== "thinking") typingEl.classList.add("hidden");
        break;
      case "settings":
        applySettings(d.settings || {});
        break;
      case "volume":
        applyDac(d);
        break;
      case "cleared":
        clearMsgs(true);
        U.conv = [];
        flash("对话已清空");
        break;
      case "error":
        // 服务端主动报错（例如连接数已满）：先标记断开，浏览器会自动重连
        setConn(false);
        if (d.message) flash(d.message, true);
        break;
      case "status":
        if (typeof d.asr_ready === "boolean") { U.asrReady = d.asr_ready; updateChips(); setBusyState(U.state); }
        if (typeof d.tts_ready === "boolean") { U.ttsReady = d.tts_ready; updateChips(); }
        break;
    }
  }

  function handleTts(d) {
    U.ttsPhase = d.phase;
    var pill = $("ttsPill");
    if (d.phase === "synth_start") { pill.textContent = "合成中"; pill.className = "pill warn"; }
    else if (d.phase === "synth_done") { pill.textContent = "已合成"; pill.className = "pill"; }
    else if (d.phase === "play_done") { pill.textContent = "就绪"; pill.className = "pill ok"; }
    else if (d.phase === "queued") { pill.textContent = "排队中"; }
    else if (d.phase === "stopped") { pill.textContent = "已停止"; pill.className = "pill"; }
    else if (d.phase === "error") { pill.textContent = "合成失败"; pill.className = "pill warn"; flash(d.text || "TTS 失败", true); }
    updateChips();
  }

  function renderConversation(conv) {
    clearMsgs(false);
    U.conv = [];
    if (!conv.length) { clearMsgs(true); return; }
    conv.forEach(function (t) {
      var m = addMsg(t.role, t.text, t.ts, t.id);
      if (t.role === "assistant") {
        setTiming(t.id, t.asr_ms, t.llm_ms, t.tts_ms);
        m.meta.textContent = t.ts || "";
      }
      U.conv.push(t);
    });
    scrollBottom(true);
  }

  function addEvent(kind, text, ts, isCmd) {
    var list = $("eventList");
    if (!list) return;  // 事件列表卡片已移除
    var empty = list.querySelector(".empty");
    if (empty) list.removeChild(empty);
    var li = document.createElement("li");
    var t = document.createElement("span"); t.className = "t";
    t.textContent = (ts || "").length > 11 ? ts.slice(11, 19) : (ts || timeNow());
    var k = document.createElement("span"); k.className = "k" + (isCmd ? " cmd" : "");
    k.textContent = kind;
    var v = document.createElement("span"); v.className = "v";
    v.textContent = text;
    li.appendChild(t); li.appendChild(k); li.appendChild(v);
    list.insertBefore(li, list.firstChild);
    while (list.children.length > 25) list.removeChild(list.lastChild);
    if ($("evCount")) $("evCount").textContent = list.children.length + " 条";
  }

  /* ================= 设置 ================= */
  function applyState(s) {
    if (s.mic_type && s.mic_type !== S.mic) {
      S.mic = s.mic_type;
      S.rotInited = false;
      $("micType").textContent = S.mic === "6mic" ? "6mic · 环形 360°" : (S.mic === "4mic" ? "4mic · 线性 180°" : s.mic_type);
      buildScene();
    }
    if (typeof s.asr_ready === "boolean") U.asrReady = s.asr_ready;
    if (typeof s.tts_ready === "boolean") U.ttsReady = s.tts_ready;
    if (typeof s.level_db === "number") setLevel(s.level_db);
    if (typeof s.angle_deg === "number") setAngle(s.angle_deg);
    if (s.vad) setVad(true);
    if (s.asr_live) setAsrLive(s.asr_live, false);
    if (s.settings) applySettings(s.settings);
    if (s.voices && s.voices.length) fillVoices(s.voices);
    if (s.dac) applyDac(s.dac);
    if (s.tts_status) applyTtsStatus(s.tts_status);
    if (typeof s.uptime_sec === "number") { U.upBase = s.uptime_sec; U.upAt = Date.now(); }
    if (s.stats) {
      $("statUser").textContent = s.stats.user || 0;
      $("statReply").textContent = s.stats.replies || 0;
      $("statErr").textContent = s.stats.errors || 0;
    }
    if (Array.isArray(s.cmd_words)) {
      var ck = JSON.stringify(s.cmd_words);
      if (ck !== U.cmdKey) { U.cmdKey = ck; fillCmdWords({ cmd_words: s.cmd_words }); }
    }
    if (s.busy || s.state) setBusyState(s.state || (s.busy ? "thinking" : "listening"));
    applyEndpointState(s);
    updateChips();
    updateUptime();
  }

  function applySettings(st) {
    if (!st || !st.voice) return;
    U.settingsKey = JSON.stringify(st);
    U.lastSettings = st;
    U.voice = st.voice;
    if (document.activeElement !== $("voice")) $("voice").value = st.voice;
    ["speed", "pitch", "volume"].forEach(function (k) {
      var el = $(k);
      if (document.activeElement !== el && typeof st[k] === "number") {
        el.value = st[k];
        $(k + "Val").textContent = st[k];
      }
    });
    if ($("silenceMs") && document.activeElement !== $("silenceMs") &&
        typeof st.asr_silence_ms === "number") {
      $("silenceMs").value = st.asr_silence_ms;
      $("silenceVal").textContent = st.asr_silence_ms + " ms";
      setSilenceHint(st.asr_silence_ms);
    }
    if ($("energyDb") && document.activeElement !== $("energyDb") &&
        typeof st.asr_energy_db === "number") {
      $("energyDb").value = st.asr_energy_db;
      $("energyVal").textContent = Number(st.asr_energy_db).toFixed(1) + " dB";
    }
    /* 大模型表单是「改了要点保存」的：用户点过输入框再点按钮（或等 15 s 兜底轮询）
       时焦点已经不在输入框上，旧逻辑会把刚填的地址/模型/提示词覆盖回服务端的旧值，
       于是点保存时提交的又是旧地址。这里用 llmDirty 锁住，直到保存成功才解锁。 */
    if (!U.llmDirty) {
      if ($("sysPrompt") && document.activeElement !== $("sysPrompt") &&
          typeof st.system_prompt === "string") {
        $("sysPrompt").value = st.system_prompt;
      }
      if ($("llmBase") && document.activeElement !== $("llmBase") && typeof st.base_url === "string") {
        $("llmBase").value = st.base_url;
      }
      if ($("llmModel") && document.activeElement !== $("llmModel") && typeof st.model === "string") {
        $("llmModel").value = st.model;
      }
    }
    if ($("keyNote")) {
      $("keyNote").textContent = st.has_key ? "（已保存，留空不改）" : "（未设置）";
    }
    $("autoSpeak").checked = !!st.auto_speak;
    $("bargeIn").checked = !!st.barge_in;
    S.wakeGate = !!st.wake_gate;
    S.wakeText = st.wake_word_text || "唤醒词";
    S.wakeWindow = st.wake_window_sec || 10;
    if ($("wakeGate")) $("wakeGate").checked = S.wakeGate;
    /* 唤醒词固定为出厂资源（土豆土豆），页面只做展示，不再支持切换 */
    if ($("wakeWord")) $("wakeWord").value = st.wake_word_text || "土豆土豆";
    $("wakeHint").textContent = S.wakeGate
      ? "先说「" + (S.wakeText || "唤醒词") + "」唤醒，之后 " + S.wakeWindow +
        " 秒内可直接连续对话；回答期间自动闭麦。"
      : "关：免唤醒，随时说话即可。开：先喊唤醒词，再连续对话。";
    updateWakeUi();
    if (typeof renderChips === "function") renderChips();
    // 占位提示跟着开关走（识别框为空时）
    var live = $("asrLive").textContent;
    if (live === "直接说话即可，不用唤醒词" ||
        live === "先说「" + (S.wakeText || "唤醒词") + "」唤醒") {
      setAsrLive("", false);
    }
    if (st.model) {
      $("chipModel").textContent = st.model;
      $("modelPill").textContent = st.model;
    }
    renderEndpointUi();
  }

  /** 浏览器（尤其 Firefox）可能恢复表单状态，页面显示后按服务端设置再同步一次开关 */
  function syncToggles() {
    var st = U.lastSettings;
    if (!st) return;
    $("autoSpeak").checked = !!st.auto_speak;
    $("bargeIn").checked = !!st.barge_in;
    $("wakeGate").checked = !!st.wake_gate;
    if ($("silenceMs") && typeof st.asr_silence_ms === "number") {
      $("silenceMs").value = st.asr_silence_ms;
      $("silenceVal").textContent = st.asr_silence_ms + " ms";
      setSilenceHint(st.asr_silence_ms);
    }
    if ($("energyDb") && typeof st.asr_energy_db === "number") {
      $("energyDb").value = st.asr_energy_db;
      $("energyVal").textContent = Number(st.asr_energy_db).toFixed(1) + " dB";
    }
    renderEndpointUi();
  }

  /* ---------------- 唤醒词 / 命令词列表 ---------------- */
  function normKey(t) {
    return String(t || "").replace(/[\s，。！？、,.!?；;：:「」“”"（）()]/g, "").toLowerCase();
  }

  function renderChips() {
    var wakeBox = $("wakeChips");
    var box = $("cmdChips");
    if (!box) return;
    if (wakeBox) wakeBox.innerHTML = "";
    box.innerHTML = "";
    // 唤醒词单独一组
    var wake = S.wakeText || "唤醒词";
    var wel = document.createElement("span");
    wel.className = "cmdchip wake";
    wel.dataset.key = normKey(wake);
    wel.appendChild(document.createTextNode(wake));
    wel.title = "唤醒词：" + wake;
    (wakeBox || box).appendChild(wel);

    var list = U.cmdWords || [];
    list.forEach(function (w, i) {
      var el = document.createElement("span");
      el.className = "cmdchip";
      el.dataset.key = normKey(w.text);
      var n = document.createElement("b");
      n.textContent = String(i + 1);
      el.appendChild(n);
      el.appendChild(document.createTextNode(w.text || ""));
      el.title = w.pinyin ? (w.text + " · " + w.pinyin) : (w.text || "");
      box.appendChild(el);
    });
    if ($("cmdCount")) $("cmdCount").textContent = (list.length + 1) + " 个";
    if ($("cmdHint")) {
      $("cmdHint").textContent = list.length
        ? "喊唤醒词或说命令词，命中的会亮一下。"
        : "还没有命令词，去 res/cmd_word/cmd_word.json 里添加。";
      $("cmdHint").title = "命令词在 res/cmd_word/cmd_word.json 里增删，重启程序生效";
    }
  }

  function fillCmdWords(data) {
    U.cmdWords = (data && data.cmd_words) || [];
    showCmdPath(data && data.path);
    renderChips();
  }

  /** 命令词文件位置：统一显示相对路径 res/...，后端给的是绝对路径就截掉前缀 */
  function showCmdPath(path) {
    var el = $("cmdPath");
    if (!el) return;
    var p = path || "res/cmd_word/cmd_word.json";
    var idx = p.lastIndexOf("/res/");
    if (idx >= 0) p = p.slice(idx + 1);   // /root/.../res/cmd_word/cmd_word.json -> res/cmd_word/cmd_word.json
    el.innerHTML = "";
    el.appendChild(document.createTextNode("增加命令词："));
    var code = document.createElement("code");
    code.textContent = p;
    el.appendChild(code);
    el.appendChild(document.createTextNode("（改完重启程序生效）"));
    el.title = p;
  }

  /** 命中某个唤醒词/命令词：对应的胶囊闪一下 */
  function hitChip(text) {
    var key = normKey(text);
    if (!key) return;
    var chips = document.querySelectorAll("#wakeChips .cmdchip, #cmdChips .cmdchip");
    for (var i = 0; i < chips.length; ++i) {
      var k = chips[i].dataset.key || "";
      if (k && (k === key || k.indexOf(key) >= 0 || key.indexOf(k) >= 0)) {
        (function (el) {
          el.classList.remove("hit");
          void el.offsetWidth;  // 重启动画
          el.classList.add("hit");
          setTimeout(function () { el.classList.remove("hit"); }, 1100);
        })(chips[i]);
      }
    }
  }

  function loadCmdWords() {
    fetch("/api/cmdwords").then(function (r) { return r.json(); })
      .then(fillCmdWords).catch(function () {});
  }

  function fillVoices(list) {
    U.voices = list.slice();
    var sel = $("voice");
    var cur = sel.value;
    sel.innerHTML = "";
    list.forEach(function (v) {
      var o = document.createElement("option");
      o.value = v; o.textContent = v;
      sel.appendChild(o);
    });
    if (U.voice) sel.value = U.voice;
    else if (cur) sel.value = cur;
  }

  function applyDac(d) {
    if (!d) return;
    U.dac = d;
    if (typeof d.value === "number") {
      $("dacVolume").min = d.min || 0;
      $("dacVolume").max = d.max || 255;
      if (document.activeElement !== $("dacVolume")) $("dacVolume").value = d.value;
      $("dacVal").textContent = d.value;
    }
    $("dacDb").textContent = d.ok ? (d.db >= 0 ? "+" : "") + d.db.toFixed(1) + " dB" : (d.err || "不可用");
  }

  function applyTtsStatus(t) {
    if (!t) return;
    U.ttsReady = !!t.ready;
    if (!t.ready) { $("ttsPill").textContent = "未启用"; $("ttsPill").className = "pill warn"; }
    updateChips();
  }

  function updateChips() {
    var mic = $("chipMic");
    mic.querySelector("b").textContent = S.mic === "--" ? "麦克风" : S.mic;
    mic.className = "chip ok";

    var asr = $("chipAsr");
    asr.className = "chip " + (U.asrReady ? "ok" : "warn");
    asr.childNodes[1].nodeValue = U.asrReady ? "ASR 就绪" : "ASR 初始化中";

    var tts = $("chipTts");
    tts.className = "chip " + (U.ttsReady ? "ok" : "warn");
    tts.childNodes[1].nodeValue = U.ttsReady ? (U.ttsPhase === "synth_start" ? "TTS 合成中" : "TTS 就绪") : "TTS 未启用";
  }

  function updateUptime() {
    if (!U.upAt) return;
    var s = Math.floor(U.upBase + (Date.now() - U.upAt) / 1000);
    var h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), sec = s % 60;
    $("upTxt").textContent = (h ? h + ":" : "") + String(m).padStart(2, "0") + ":" + String(sec).padStart(2, "0");
  }
  setInterval(updateUptime, 1000);

  /* ================= 交互 ================= */
  var toastTimer = null;
  function flash(message, bad) {
    var t = $("toast");
    t.textContent = message;
    t.className = "toast" + (bad ? " bad" : "");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { t.className = "toast hidden"; }, 2600);
  }

  function postJson(url, body) {
    return fetch(url, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body || {})
    }).then(function (r) { return r.json().catch(function () { return {}; }); })
      .then(function (j) { if (!j.ok) throw new Error(j.err || j.error || "请求失败"); return j; });
  }

  var ta = $("input");
  function autoGrow() { ta.style.height = "auto"; ta.style.height = Math.min(120, ta.scrollHeight) + "px"; }
  ta.addEventListener("input", autoGrow);
  ta.addEventListener("keydown", function (e) {
    if (e.key === "Enter" && !e.shiftKey) {
      e.preventDefault();
      $("composer").dispatchEvent(new Event("submit", { cancelable: true }));
    }
  });
  $("composer").addEventListener("submit", function (e) {
    e.preventDefault();
    var text = ta.value.trim();
    if (!text) return;
    postJson("/api/chat", { text: text }).then(function () {
      ta.value = ""; autoGrow();
      hideWelcome();
      typingEl.classList.remove("hidden");
    }).catch(function (err) { flash(err.message, true); });
  });

  $("btnInterrupt").addEventListener("click", function () {
    postJson("/api/stop", {}).then(function () { flash("已打断"); }).catch(function (e) { flash(e.message, true); });
  });
  $("btnClear").addEventListener("click", function () {
    if (!confirm("清空当前对话记录？")) return;
    postJson("/api/clear", {}).then(function () {
      clearMsgs(true); U.conv = [];
    }).catch(function (e) { flash(e.message, true); });
  });

  $("btnPreview").addEventListener("click", function () {
    postJson("/api/speak", { text: "你好，我是小地瓜。这是现在的音色和音量，合适吗？" })
      .catch(function (e) { flash(e.message, true); });
  });

  /* 右侧设置卡片：点标题栏收起/展开，状态记在 localStorage */
  function setupCollapsible() {
    var saved = {};
    try { saved = JSON.parse(localStorage.getItem("ui.collapsed") || "{}") || {}; } catch (e) {}
    var cards = document.querySelectorAll(".col.right .card, .col.left .card");
    Array.prototype.forEach.call(cards, function (card) {
      var head = null;
      for (var i = 0; i < card.children.length; ++i) {
        if (card.children[i].classList.contains("card-head")) { head = card.children[i]; break; }
      }
      if (!head) return;
      var tEl = head.querySelector(".card-title");
      var title = tEl ? tEl.textContent.trim() : "";
      if (!title) return;
      card.classList.add("collapsible");
      var chev = document.createElement("span");
      chev.className = "chev";
      chev.textContent = "\u25be";
      head.appendChild(chev);
      if (Object.prototype.hasOwnProperty.call(saved, title)) {
        if (saved[title]) card.classList.add("collapsed");
      }
      head.addEventListener("click", function (ev) {
        if (ev.target && ev.target.closest &&
            ev.target.closest("button,input,select,textarea,a")) return;
        card.dataset.touched = "1";  // 用户自己点过，自动收缩不再动它
        card.classList.toggle("collapsed");
        saved[title] = card.classList.contains("collapsed");
        try { localStorage.setItem("ui.collapsed", JSON.stringify(saved)); } catch (e2) {}
      });
    });
  }

  /* 竖向放不下时，按“越不重要越先收”的顺序自动收起整张卡，保证一屏无滚动 */
  var FIT_ORDER = ["大模型", "唤醒词 / 命令词", "统计", "实时识别"];
  function cardTitleOf(card) {
    var t = card.querySelector(".card-title");
    return t ? t.textContent.trim() : "";
  }
  function fitColumns() {
    [".col.left", ".col.right"].forEach(function (sel) {
      var col = document.querySelector(sel);
      if (!col || col.clientHeight < 80) return;  // 抽屉关着时不动
      // 先把上一轮自动收起的放回去，再按当前高度重新判断
      Array.prototype.forEach.call(col.querySelectorAll("[data-autofold]"), function (c) {
        c.classList.remove("collapsed");
        c.removeAttribute("data-autofold");
      });
      for (var guard = 0; guard < 8 && col.scrollHeight > col.clientHeight + 16; ++guard) {
        var pick = null, best = 1e9;
        Array.prototype.forEach.call(col.querySelectorAll(".card"), function (c) {
          if (!c.classList.contains("collapsible") || c.classList.contains("collapsed")) return;
          if (c.dataset.touched) return;           // 用户手动开/关的，不抢
          var rank = FIT_ORDER.indexOf(cardTitleOf(c));
          if (rank >= 0 && rank < best) { best = rank; pick = c; }
        });
        if (!pick) break;
        pick.classList.add("collapsed");
        pick.setAttribute("data-autofold", "1");
      }
    });
    // 量高度时版式可能还没定稿（雷达图按 vh 撑开、字体、命令词异步加载都会变），
    // 之后再复核几次：确实放得下就还回去，避免白收一张卡。
    setTimeout(relaxColumns, 60);
    setTimeout(relaxColumns, 300);
    setTimeout(relaxColumns, 900);
    setTimeout(relaxColumns, 1800);
  }

  /* 反向复核：自动收起的卡片，如果现在放得下就恢复 */
  function relaxColumns() {
    [".col.left", ".col.right"].forEach(function (sel) {
      var col = document.querySelector(sel);
      if (!col || col.clientHeight < 80) return;
      Array.prototype.forEach.call(col.querySelectorAll("[data-autofold]"), function (c) {
        c.classList.remove("collapsed");
        if (col.scrollHeight > col.clientHeight + 16) {
          c.classList.add("collapsed");
        } else {
          c.removeAttribute("data-autofold");
        }
      });
    });
  }
  window.__fitColumns = fitColumns;
  var fitTimer = 0;
  window.addEventListener("resize", function () {
    clearTimeout(fitTimer);
    fitTimer = setTimeout(fitColumns, 120);
  });

  function saveSettings(payload, quiet) {
    return postJson("/api/settings", payload).then(function (j) {
      if (!quiet) flash("已保存");
      if (j.settings) applySettings(j.settings);
      return j;
    }).catch(function (e) { flash(e.message, true); });
  }

  $("voice").addEventListener("change", function () {
    saveSettings({ voice: this.value });
  });
  ["speed", "pitch", "volume"].forEach(function (k) {
    var el = $(k);
    el.addEventListener("input", function () { $(k + "Val").textContent = el.value; });
    el.addEventListener("change", function () {
      var p = {}; p[k] = parseInt(el.value, 10);
      saveSettings(p, true);
    });
  });
  function setSilenceHint(ms) {
    var hint = $("asrHint");
    if (!hint) return;
    var sec = (ms / 1000).toFixed(ms % 1000 === 0 ? 1 : 2).replace(/0+$/, "").replace(/\.$/, "");
    hint.textContent = "说完停顿约 " + sec + " 秒判成一句" + (EP.overrideMs > 0 ? "（命令行覆盖）" : "");
  }
  if ($("energyDb")) {
    var enEl = $("energyDb");
    enEl.addEventListener("input", function () {
      $("energyVal").textContent = Number(enEl.value).toFixed(1) + " dB";
      renderAsrMeter();
      renderLevelBar();   // 拖动时门限竖线跟着动
    });
    enEl.addEventListener("change", function () {
      saveSettings({ asr_energy_db: parseFloat(enEl.value) }, true);
      flash("断句能量 " + Number(enEl.value).toFixed(1) + " dB（仅能量模式）");
    });
  }
  if ($("silenceMs")) {
    var silEl = $("silenceMs");
    silEl.addEventListener("input", function () {
      $("silenceVal").textContent = silEl.value + " ms";
      setSilenceHint(parseInt(silEl.value, 10));
    });
    silEl.addEventListener("change", function () {
      saveSettings({ asr_silence_ms: parseInt(silEl.value, 10) }, true);
      flash("停顿判定 " + silEl.value + " ms（空闲时应用，--vad-eos 优先）");
    });
  }
  $("autoSpeak").addEventListener("change", function () { saveSettings({ auto_speak: this.checked }); });
  $("bargeIn").addEventListener("change", function () { saveSettings({ barge_in: this.checked }); });
  $("wakeGate").addEventListener("change", function () {
    saveSettings({ wake_gate: this.checked });
    updateWakeUi();
    setBusyState(U.state);
    setAsrLive("", false);
    flash(this.checked ? "开启：先说唤醒词「" + (S.wakeText || "唤醒词") + "」"
                       : "关闭：免唤醒对话");
  });
  $("btnSaveModel").addEventListener("click", function () {
    var payload = {
      base_url: $("llmBase").value.trim(),
      model: $("llmModel").value.trim(),
      system_prompt: $("sysPrompt").value
    };
    var key = $("llmKey").value.trim();
    if (key) payload.api_key = key;
    saveSettings(payload).then(function (j) {
      if (!j) return;              // 保存失败：保留表单内容，方便改了重试
      U.llmDirty = false;          // 保存成功才重新跟服务端同步
      $("llmKey").value = "";
      flash("模型设置已保存，下一轮生效");
    });
  });

  /* 大模型表单一旦动过就算 dirty，SSE / 15 s 轮询都不能再覆盖它 */
  ["llmBase", "llmModel", "llmKey", "sysPrompt"].forEach(function (id) {
    var el = $(id);
    if (el) el.addEventListener("input", function () { U.llmDirty = true; });
  });

  /* 「测试连接」：按表单里当前的值真发一次请求（不保存），
     成功显示耗时+模型回复，失败直接把网关/网络给的错误贴出来 */
  $("btnTestModel").addEventListener("click", function () {
    var btn = this;
    var hint = $("llmTestHint");
    var old = btn.textContent;
    var payload = {
      base_url: $("llmBase").value.trim(),
      model: $("llmModel").value.trim()
    };
    var key = $("llmKey").value.trim();
    if (key) payload.api_key = key;   // 留空则由服务端沿用已保存的 Key
    btn.disabled = true;
    btn.textContent = "测试中…";
    if (hint) {
      hint.className = "asr-hint dim";
      hint.textContent = "正在连接" + (payload.base_url ? " " + payload.base_url : "已保存的接口地址") + " …";
    }
    var t0 = Date.now();
    function restore() { btn.disabled = false; btn.textContent = old; }
    fetch("/api/llm/test", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload)
    }).then(function (r) {
      return r.json().catch(function () { return { ok: false, err: "HTTP " + r.status }; });
    }).then(function (j) {
      if (!hint) return;
      function fmtMs(ms) {
        ms = Math.round(ms || 0);
        return ms >= 1000 ? (ms / 1000).toFixed(ms >= 10000 ? 0 : 1) + " s"
                          : ms + " ms";
      }
      hint.title = "";
      if (j && j.ok) {
        var line = "\u2713 连接正常 · " + fmtMs(j.ms || (Date.now() - t0));
        if (j.model) line += " · " + j.model;
        if (j.reply) line += "，回复「" + j.reply + "」";
        hint.className = "asr-hint ok";
        hint.textContent = line + (U.llmDirty ? "（还没保存，点「保存模型设置」生效）" : "");
      } else {
        var msg = (j && (j.err || j.error)) || "连接失败";
        var shown = msg.length > 160 ? msg.slice(0, 160) + "…" : msg;
        hint.className = "asr-hint bad";
        hint.textContent = "\u2717 " + shown + (j && j.ms ? "（" + fmtMs(j.ms) + "）" : "");
        hint.title = msg;   // 完整错误放到悬停提示里
      }
    }).catch(function (e) {
      if (hint) {
        hint.className = "asr-hint bad";
        hint.textContent = "\u2717 " + e.message;
      }
    }).then(restore);
  });

  var dacTimer = null;
  $("dacVolume").addEventListener("input", function () { $("dacVal").textContent = this.value; });
  $("dacVolume").addEventListener("change", function () {
    var v = parseInt(this.value, 10);
    clearTimeout(dacTimer);
    dacTimer = setTimeout(function () {
      postJson("/api/volume", { value: v, persist: true })
        .then(function (j) { applyDac(j); flash("硬件音量 " + j.value); })
        .catch(function (e) { flash(e.message, true); });
    }, 120);
  });
  $("btnDac0").addEventListener("click", function () {
    var v = U.dac ? U.dac.max : 255;
    postJson("/api/volume", { value: v, persist: true })
      .then(function (j) { applyDac(j); flash("硬件音量 " + j.value); })
      .catch(function (e) { flash(e.message, true); });
  });

  $("btnDac0").textContent = "最大";

  /** 每 15 秒兜底拉一次状态（SSE 断线时页面不至于停在旧数据） */
  setInterval(function () {
    fetch("/api/state").then(function (r) { return r.json(); }).then(function (s) {
      if (!s || s.ok !== true) return;
      applyState(s);
      setConn(true);
    }).catch(function () { setConn(false); });
  }, 15000);

  function timeNow() {
    var d = new Date();
    return [d.getHours(), d.getMinutes(), d.getSeconds()].map(function (n) {
      return String(n).padStart(2, "0");
    }).join(":");
  }

  /* ================= 启动 ================= */
  window.addEventListener("pageshow", syncToggles);
  setTimeout(syncToggles, 400);
  buildScene();
  setupCollapsible();
  loadCmdWords();
  setTimeout(fitColumns, 800);
  if (window.__BOOT__ && window.__BOOT__.ok) {
    try {
      applyState(window.__BOOT__);
      renderConversation(window.__BOOT__.conversation || []);
      if (window.__BOOT__.last_wake) addEvent("唤醒", window.__BOOT__.last_wake, "", false);
      if (window.__BOOT__.last_cmd) addEvent("命令", window.__BOOT__.last_cmd, "", true);
      setConn(true);
    } catch (e) { /* 忽略首屏数据异常，等 SSE 纠正 */ }
  }
  connect();
  tick();
  fitColumns();                   // 首屏立刻量一次高度，放不下就收卡
  window.addEventListener("load", fitColumns);
  setTimeout(fitColumns, 80);     // 首屏渲染完再算一次高度
  setTimeout(fitColumns, 500);
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(fitColumns);
  fetch("/api/state").then(function (r) { return r.json(); }).then(function (s) {
    if (s && s.ok === true) { applyState(s); renderConversation(s.conversation || []); fitColumns(); }
  }).catch(function () {});
})();

/* ================= 窄屏：设置抽屉 ================= */
(function () {
  var btn = document.getElementById("btnSettings");
  var mask = document.getElementById("drawerMask");
  function close() { document.body.classList.remove("drawer-open"); }
  if (btn) {
    btn.addEventListener("click", function (e) {
      e.stopPropagation();
      document.body.classList.toggle("drawer-open");
    });
  }
  if (mask) mask.addEventListener("click", close);
  document.addEventListener("keydown", function (e) {
    if (e.key === "Escape") close();
  });
})();
