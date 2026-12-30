"use strict";

const $ = (s) => document.querySelector(s);
const esc = (s) => String(s ?? "").replace(/[&<>"']/g, c => ({
  "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
})[c]);
const fmt = n => Number(n || 0).toLocaleString("en-US");
const basename = s => s.split("/").filter(Boolean).pop() || "/";
const stamp = ms => ms ? new Date(ms).toLocaleString("zh-CN", {
  month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", hour12: false
}) : "";
const icons = {
  grid: "M3 3h7v7H3zM14 3h7v7h-7zM3 14h7v7H3zM14 14h7v7h-7z",
  search: "M18 10.5A7.5 7.5 0 1 1 3 10.5a7.5 7.5 0 0 1 15 0ZM16 16l5 5",
  help: "M22 12a10 10 0 1 1-20 0 10 10 0 0 1 20 0ZM9 9a3 3 0 1 1 5 2c-1 1-2 1-2 3m0 3h.01",
  terminal: "M3 4h18v16H3zM7 9l3 3-3 3m6 0h4",
  commander: "M12 2 3 7v10l9 5 9-5V7Zm-4 9 4-2 4 2m-8 4 4-2 4 2",
  unit: "M6 5h12a2 2 0 0 1 2 2v11H4V7a2 2 0 0 1 2-2ZM12 2v3M8 11v2m8-2v2M2 10v4m20-4v4M8 21h8",
  folder: "M2 7V5a1 1 0 0 1 1-1h6l3 3h9a1 1 0 0 1 1 1v10a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2ZM2 10h20",
  menu: "M3 5h18M3 12h18M3 19h18",
  refresh: "M20 11a8 8 0 0 0-14-5L3 9m0-5v5h5M4 13a8 8 0 0 0 14 5l3-3m0 5v-5h-5",
  shield: "M12 2 4 5v6c0 5 4 9 8 11 4-2 8-6 8-11V5Zm-3 9 2 2 4-4",
  diagram: "M9 3h6v5H9zM3 16h6v5H3zM15 16h6v5h-6zM12 8v4m-6 4v-4h12v4",
  pause: "M8 4v16m8-16v16",
  play: "M6 4v16l13-8z",
  stop: "M5 5h14v14H5z",
  close: "M5 5l14 14M19 5 5 19",
  route: "M3 7h6m4 0h8M3 17h10m4 0h4M13 7a2 2 0 1 1-4 0 2 2 0 0 1 4 0Zm4 10a2 2 0 1 1-4 0 2 2 0 0 1 4 0Z",
  meter: "M3 18a10 10 0 1 1 18 0M12 15l5-6M7 11 6 10m6-2V6",
  message: "M21 5a2 2 0 0 0-2-2H5a2 2 0 0 0-2 2v16l5-4h11a2 2 0 0 0 2-2ZM7 8h10M7 12h6",
  send: "M21 3 3 10l8 3 3 8 7-18ZM11 13 21 3",
  file: "M14 2H5v20h14V7Zm0 0v5h5M8 12h8m-8 4h5",
  alert: "M12 3 2 21h20ZM12 9v5m0 3v.1",
  chevron: "m6 9 6 6 6-6",
};
function icon(id, size = 17) {
  return `<svg aria-hidden="true" viewBox="0 0 24 24" width="${size}" height="${size}" fill="none" stroke="currentColor" stroke-width="1.75" stroke-linecap="round" stroke-linejoin="round"><path d="${icons[id]}"/></svg>`;
}
document.querySelectorAll("[data-icon]").forEach(e => e.innerHTML = icon(e.dataset.icon));

const token = location.hash.slice(1) || sessionStorage.getItem("kiln-token") || "";
if (location.hash) {
  sessionStorage.setItem("kiln-token", token);
  history.replaceState(null, "", location.pathname);
}
function shortHash(s) {
  if (!s) return "";
  let h1 = 0x811c9dc5, h2 = 0x9e3779b9;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
    h2 = Math.imul(h2 ^ c, 0x85ebca6b) >>> 0;
  }
  return h1.toString(16).padStart(8, "0") + h2.toString(16).padStart(8, "0");
}
const tokenHash = shortHash(token);
const labels = {
  idle: "待命", thinking: "推理中", tool_running: "执行中", auditing: "审核中",
  paused: "已暂停", halted: "已停机", assigned: "已派发", awaiting_approval: "待审批",
  done: "已完成", offline: "已离线", error: "失败", interrupted: "已中断", not_started: "未启动"
};
const tone = s => (["halted","interrupted","error"].includes(s) ? "error"
  : ["auditing","awaiting_approval","paused"].includes(s) ? "waiting"
  : s === "idle" ? "idle" : ["offline","not_started","assigned"].includes(s) ? "" : "running");
const status = c => !c.online && c.status !== "halted" ? "offline" : c.status;
const chip = s => `<span class="state ${tone(s)}"><i class="dot"></i>${esc(labels[s] ?? s)}</span>`;
let root, corps = [], selected, scope = "all", section = "tail_turns", refreshSeq = 0;
let frameId, feedKey, lastLogKey = "", activeDialog, activeToast, lastLog = null, lastFeed = "";
let pollTimer = null, refreshDebounceTimer = null, authFailed = false, reviewCursor = 0;
const sseChannel = typeof BroadcastChannel !== "undefined" ? new BroadcastChannel("kiln-events:" + location.host) : null;
const dismissed = new Set(), openDiffs = new Set(), events = new Map(), deltas = new Map(), drafts = new Map(), busyActions = new Map();
const sessionKey = c => JSON.stringify([c.corps_id, c.session_id]);
const current = () => corps.find(r => r.corps_id === selected);
const visible = () => corps.filter(c => scope === "all" || c.root === root);
const byRecent = (a,b) => Number(b.online) - Number(a.online) || (b.updated_ms - a.updated_ms);
function notice(text) {
  const el = $("#notice");
  el.textContent = text;
  el.hidden = false;
  clearTimeout(activeToast);
  activeToast = setTimeout(() => el.hidden = true, 3600);
}
function scheduleRefresh(delay = 120) {
  if (authFailed) return;
  clearTimeout(refreshDebounceTimer);
  refreshDebounceTimer = setTimeout(() => {
    refreshDebounceTimer = null;
    refresh();
  }, delay);
}
function stopAuth(fromBroadcast = false) {
  if (authFailed) return;
  authFailed = true;
  if (pollTimer != null) { clearInterval(pollTimer); pollTimer = null; }
  if (refreshDebounceTimer != null) { clearTimeout(refreshDebounceTimer); refreshDebounceTimer = null; }
  connection(false);
  if (!fromBroadcast && sseChannel && token && tokenHash) {
    sseChannel.postMessage({kind: "auth_failed", tokenHash});
  }
}
if (sseChannel) {
  sseChannel.onmessage = (ev) => {
    const msg = ev.data;
    if (!msg) return;
    if (msg.kind === "event") event(msg.data);
    else if (msg.kind === "connection") connection(Boolean(msg.online));
    else if (msg.kind === "auth_failed") {
      if (msg.tokenHash && tokenHash && msg.tokenHash === tokenHash) stopAuth(true);
    }
  };
}
async function request(url, data) {
  const res = await fetch(url, {
    method: data ? "POST" : "GET",
    headers: {"X-Kiln-Token": token || "", ...(data ? {"Content-Type":"application/json"} : {})},
    body: data ? JSON.stringify(data) : undefined
  });
  if (res.status === 403) {
    stopAuth();
    throw Error("连接凭据已失效，请重新打开终端中显示的完整地址。");
  }
  const json = await res.json();
  if (!res.ok || json.ok === false) throw Error(json.error || "操作失败");
  return json;
}
const rpc = (c, op, data = {}) => request("/api/corps/" + encodeURIComponent(c.corps_id),
  {op, ...data, target_session_id:c.session_id});
function setHTML(el, html) {
  if (el && el._content !== html) { el.innerHTML = html; el._content = html; }
}
function renderList() {
  const q = $("#filter").value.trim().toLowerCase();
  const rows = visible().filter(c => [c.corps_id,c.label,c.root,c.task].join(" ").toLowerCase().includes(q));
  const online = rows.filter(r => r.online);
  $(".overview").classList.toggle("selected", selected === null);
  $("#scope").innerHTML = (scope === "all" ? "所有项目" : "当前项目") + icon("chevron",13);
  $("#online-count").textContent = visible().filter(r => r.online).length;
  const group = (title, list) => list.length ? `<div class="group">${title}<span>${list.length}</span></div>` + list.map(c =>
    `<button class="peer ${!c.online?"off":""} ${selected===c.corps_id?"selected":""}" data-peer="${esc(c.corps_id)}"
        title="${esc(c.root)} · ${esc(c.task || "等待任务")}">
      <em>${icon("commander",18)}</em>
      <span class="text"><strong>${esc(c.corps_id)}</strong><small>${esc(c.label || basename(c.root))}</small></span>
      ${c.pending_approvals.length ? '<span class="badge">审批</span>' : ""}
      <i class="dot ${tone(status(c))}" title="${esc(labels[status(c)] || status(c))}"></i></button>`).join("") : "";
  setHTML($("#list"), group("在线", online) + group("历史", rows.filter(r => !r.online))
    || `<p class="empty">${q ? "没有匹配的兵团" : "尚无兵团"}</p>`);
}
function select(id) {
  selected = id;
  section = "tail_turns";
  frameId = undefined;
  document.body.classList.remove("open");
  render();
  window.scrollTo(0,0);
}
function overview() {
  const rows = visible();
  const projects = new Map();
  for (const c of rows) {
    if (!projects.has(c.root)) projects.set(c.root,[]);
    projects.get(c.root).push(c);
  }
  setHTML($("#crumbs"), icon("grid") + "全局概览");
  if (!rows.length) {
    setHTML($("#view"), `<div class="card onboarding"><div class="glyph">${icon("terminal",29)}</div>
      <h2 style="justify-content:center">在终端启动第一个兵团</h2>
      <p>进入项目目录运行以下命令，兵团会自动出现在这里。</p><code>kilncode</code></div>`);
    return;
  }
  const amount = rows.reduce((n,c) => n + runningCount(c), 0);
  let out = `<div class="title"><div class="title-main"><h1 class="normal">全局概览</h1>
    <p>${projects.size} 个项目 · ${rows.filter(r => r.online).length} 个在线兵团 · ${amount} 名活跃执行者</p></div></div>`;
  for (const [path,list] of projects) {
    out += `<h2 class="project">${icon("folder")}${esc(basename(path))}<small class="clip">${esc(path)}</small></h2>
      <div class="tiles">${list.map(c => `<button class="card tile" data-peer="${esc(c.corps_id)}">
        <span class="row"><span class="glyph">${icon("commander",20)}</span>
        <strong class="clip">${esc(c.corps_id)}</strong>${chip(status(c))}</span>
        <p>${esc(c.task || "等待第一条任务")}</p>
        <span class="foot"><code>${esc(c.routing?.commander?.model || c.routing?.commander?.profile || "尚未配置模型")}</code><span>活跃 ${runningCount(c)} · 改动 ${c.changes.length}</span></span>
      </button>`).join("")}</div>`;
  }
  setHTML($("#view"), out);
}
function frame(c) {
  $("#view")._content = undefined;
  frameId = sessionKey(c);
  feedKey = lastFeed = lastLogKey = "";
  lastLog = null;
  const draft = drafts.get(frameId) || {};
  $("#view").innerHTML = `<div id="title"></div><div id="alerts"></div>
    <div class="layout">
      <div class="stack">
        <section id="topology" class="card"></section>
        <section id="activity" class="card">
          <div class="tabs" role="tablist"></div>
          <div class="feed" role="tabpanel"></div>
        </section>
      </div>
      <div class="stack">
        <section id="model-box" class="card">
          <div class="heading"><h2>${icon("route")}模型与推理</h2></div>
          <div class="routed"><div class="route" id="commander"></div><div class="route" id="executor"></div></div>
        </section>
        <section id="ctx-box" class="card"></section>
        <section id="send-box" class="card">
          <div class="heading"><h2>${icon("message")}下达任务</h2></div>
          <form id="composer">
            <textarea id="task" rows="3" maxlength="8192" required aria-label="任务内容" placeholder="发送给 ${esc(c.corps_id)}…">${esc(draft.text)}</textarea>
            <div class="row"><label><input type="checkbox" id="urgent" ${draft.urgent?"checked":""}>紧急提醒</label>
              <button class="btn primary" type="submit">${icon("send",15)}发送</button></div>
          </form>
        </section>
      </div>
    </div>`;
}
function renderTitle(c) {
  setHTML($("#crumbs"), `${icon("folder",16)}<span title="${esc(c.root)}" class="clip">${esc(basename(c.root))}</span>
    <b>/</b><strong class="clip">${esc(c.corps_id)}</strong>`);
  const busy = busyActions.get(sessionKey(c));
  const actBtn = (act, glyph, text, cls = "") =>
    `<button data-action="${act}" class="btn ${cls}" ${busy === act ? "disabled" : ""}>${icon(glyph,15)}${text}</button>`;
  let actions = "";
  if (!c.online) actions = actBtn("resume-history","play","续接兵团","primary");
  else {
    actions = c.status === "paused" ? actBtn("resume","play","继续") : actBtn("pause","pause","暂停");
    if (["thinking","tool_running","auditing","awaiting_approval"].includes(c.status))
      actions += actBtn("abort_tool","stop","中止","danger");
    if (c.headless) actions += actBtn("shutdown","close","关闭兵团","danger");
  }
  setHTML($("#title"), `<div class="title"><div class="title-main">
    <div class="identity"><h1>${esc(c.corps_id)}</h1>${chip(status(c))}
      <span class="mode" title="${c.permission_mode==="auto"?"白名单与独立审核":"完全权限，命令会直接执行"}">
        ${icon("shield",15)}${esc(c.permission_mode.toUpperCase())}
      </span></div>
    <p title="${esc(c.task)}">${esc(c.task || "兵团已登记，等待第一条任务。")}</p></div>
    <div class="controls">${actions}</div></div>`);
  let alerts = "";
  if (c.last_error) alerts = `<div class="alert error"><span>${esc(c.last_error)}</span></div>`;
  if (c.pending_approvals.length) alerts += `<div class="alert waiting">${c.pending_approvals.length} 项操作等待你裁决
    <button data-action="review">查看审批</button></div>`;
  setHTML($("#alerts"), alerts);
}
function runningCount(c) {
  return c.active_units.filter(u => u.started && !["done","error","interrupted","not_started"].includes(u.status)).length;
}
function waveMembers(c) {
  return [...(c.last_units || []), ...c.active_units];
}
const phaseLabels = {
  connecting: "连接中", thinking: "思考中", responding: "输出中",
  tool: "执行工具", retrying: "等待重试"
};
function unitLive(u) {
  if (["done","error","interrupted","not_started","assigned","paused"].includes(u.status)) return "";
  const parts = [];
  let cls = "unit-live";
  if (u.phase === "retrying" || (typeof u.retry_sec === "number" && u.retry_sec > 0)) {
    cls += " retry";
    parts.push(u.retry_sec > 0 ? `重试倒计时 ${fmt(u.retry_sec)}s` : "等待重试");
  } else if (u.tool && (u.status === "tool_running" || u.phase === "tool" || !u.phase)) {
    parts.push(u.path ? `${u.tool} · ${u.path}` : u.tool);
  } else if (u.phase) {
    parts.push(phaseLabels[u.phase] || u.phase);
  }
  const metrics = [];
  if (typeof u.output_tokens === "number" && u.output_tokens > 0) metrics.push(`↓${fmt(u.output_tokens)}`);
  if (typeof u.tok_s === "number" && u.tok_s >= 0.5 && u.phase !== "retrying" && !(u.retry_sec > 0))
    metrics.push(`~${Math.round(u.tok_s)} tok/s`);
  if (typeof u.cache_pct === "number" && u.cache_pct >= 0) metrics.push(`缓存 ${u.cache_pct}%`);
  if (!parts.length && !metrics.length) return "";
  const text = [...parts, ...metrics].join(" · ");
  return `<small class="${cls}" title="${esc(text)}">${esc(text)}</small>`;
}
function graph(c) {
  const units = waveMembers(c);
  const n = units.length, cols = Math.min(n, 3);
  const m = c.routing?.commander;
  const state = status(c);
  const leader = `<button class="node lead" data-action="inspect">
    <span class="glyph">${icon("commander",22)}</span>
    <span class="ntext"><b>${esc(c.corps_id)}</b>
    <small>指挥官 · ${esc(m?.model || m?.profile || "尚未配置模型")}${m?.reasoning_level ? " / "+esc(m.reasoning_level):""}</small></span>
    <i class="dot ${tone(state)}"></i></button>`;
  const children = n ? `<div class="children ${n > 3 ? "multi" : ""}" style="--count:${cols};--inset:calc(${50/cols}% - ${6-6/cols}px)">
    ${units.map((u,i) => `<button class="node ${tone(u.status)}" data-unit="${i}" title="${esc(u.task)}">
      <span class="glyph">${icon("unit",18)}</span><span class="ntext">
        <b>${esc(u.name)}</b><small>${esc(labels[u.status] || u.status)} · ${esc(u.model || u.profile)}</small>${unitLive(u)}
      </span><i class="dot"></i></button>`).join("")}</div>` :
      `<div class="solo-msg">${c.online?"当前由指挥官独立处理，派工后将在这里显示执行者。":"这个兵团暂无执行者记录。"}</div>`;
  const count = runningCount(c);
  return `<div class="heading"><h2>${icon("diagram",18)}蜂群拓扑</h2><div class="hrow">
      ${n?"第 "+fmt(c.wave)+" 波 · ":""}<code>${count} / ${fmt(c.max_concurrent_units)}</code> 活跃</div></div>
    <div class="map ${n?"":"solo"}">${leader}${children}</div>
    <div class="summarybar"><span>${icon("shield",15)}<span class="clip" title="${esc(c.territory.join(", "))}">${esc(c.territory.join(" · ")||"未声明防区")}</span></span>
    <span>${icon("file",15)}改动 <b>${c.changes.length}</b> 个文件</span></div>`;
}
function renderRoutes(c) {
  for (const role of ["commander","executor"]) {
    const title = role === "commander" ? "指挥官" : "执行者";
    const route = c.routing?.[role], choices = c.candidates?.[role] || [];
    const routeEl = $("#"+role);
    if (!route) {
      routeEl._routeSig = JSON.stringify({online: c.online, configured: false});
      setHTML(routeEl, `<div class="row"><label>${title}</label><small>未配置</small></div>
        <div class="model clip" title="尚未配置模型">尚未配置模型</div>`);
      continue;
    }
    const profile = choices.find(p => p.profile === route.profile);
    const levels = profile?.levels ?? route.available_levels ?? [];
    const authTag = route.auth_kind === "sprite_connector" ? "Sprite"
      : route.auth_kind === "none" ? "Local"
      : (route.auth_source || "Key");
    const option = (value, label, chosen) =>
      `<option value="${esc(value)}" ${chosen?"selected":""}>${esc(label)}</option>`;
    const routeSig = JSON.stringify({
      online: c.online,
      profile: route.profile,
      level: route.reasoning_level,
      levels,
      choices: choices.map(p => [p.profile, p.model, p.provider, p.levels])
    });
    const activeInRoute = routeEl && routeEl.contains(document.activeElement) && document.activeElement.tagName === "SELECT";
    if (!activeInRoute || routeEl._routeSig !== routeSig) {
      routeEl._routeSig = routeSig;
      setHTML(routeEl, `<div class="row"><label for="${role}-profile">${title}</label>
        <small>${route.protocol === "openai_responses"?"Responses":"Messages"} · ${esc(authTag)}</small></div>
        <div class="selects">
          <select data-expected-profile="${esc(route.profile)}" data-role="${role}" data-field="profile" id="${role}-profile" aria-label="${title}模型" ${c.online?"":"disabled"}>
            ${choices.map(p => option(p.profile,[p.model,p.provider,p.profile].filter((v,i,a)=>v && a.indexOf(v)===i).join(" · "),p.profile===route.profile)).join("")}
          </select>
          <select data-expected-profile="${esc(route.profile)}" data-role="${role}" data-field="reasoning_level" id="${role}-effort" aria-label="${title}思考等级"
            title="${levels.length===1?"上游锁定此档位":levels.length?"思考等级":"上游未声明推理档位"}" ${c.online&&levels.length>1?"":"disabled"}>
            ${levels.length?levels.map(id => option(id,(profile?.labels?.[id] || id)
              + (levels.length===1?" · 固定":""),id===route.reasoning_level)).join(""):option("","无档位",true)}
          </select>
        </div><div class="model clip" title="${esc(route.model)}">${esc(route.model)}</div>`);
    }
  }
  const {used = 0, limit = 0, compact_ratio = 0.8} = c.context || {};
  const ratio = limit > 0 ? (Math.round(used/limit*1000)/10 || 0) : 0, threshold = Math.round(compact_ratio*100);
  setHTML($("#ctx-box"), `<div class="heading"><h2>${icon("meter",18)}上下文用量</h2><code>${ratio}%</code></div>
    <div class="meter"><div class="value"><b>${fmt(used)}</b> / ${fmt(limit)} tokens</div>
    <div class="track" role="meter" aria-label="上下文用量" aria-valuemin="0" aria-valuemax="100" aria-valuenow="${Math.min(ratio,100)}">
      <i style="width:${Math.min(ratio,100)}%"></i><span style="left:${threshold}%"></span></div>
    <span class="small">达到 ${threshold}% 时自动压缩</span></div>`);
  $("#task").placeholder = c.online ? "发送给 " + c.corps_id + "…" : "续接兵团后可发送任务";
  $("#composer").querySelectorAll("button,textarea,input").forEach(el => el.disabled = !c.online);
}
function diff(patch) {
  return patch.split("\n").map(line => `<span class="${line[0]==="+"?"add":line[0]==="-"?"del":line[0]==="@"?"hunk":""}">${esc(line)}</span>`).join("\n");
}
function drawFeed(c, log) {
  let html = "";
  const latest = deltas.get(c.corps_id);
  if (latest && latest.text && c.status==="thinking" && (section==="events" || section==="tail_turns"))
    html += `<article class="stream"><small>正在输出</small><p>${esc(latest.text)}</p></article>`;
  if (section === "tail_turns") {
    html += (log.turns||[]).slice().reverse().map(t => `<article>
      <div class="row"><span class="eyebrow">#${fmt(t.seq)}</span><time>${stamp(t.ts_ms)}</time></div>
      <div class="task">${esc(t.full_task || t.task)}</div><p>${esc(t.full_text || t.summary || (t.seq===c.turn_id?labels[status(c)]:"无文本结果"))}</p>
      </article>`).join("");
  } else if (section === "journal") {
    const sk = sessionKey(c);
    html += (log.changes||[]).slice().reverse().map((ch, idx) => {
      const dk = sk + ":" + (ch.seq != null ? String(ch.seq) : [ch.path, ch.actor, ch.via, idx].join(":"));
      return `<details data-diff-key="${esc(dk)}"${openDiffs.has(dk) ? " open" : ""}><summary><strong>${esc(ch.path)}</strong>${esc(ch.actor)} · ${esc(ch.via)}</summary><pre>${diff(ch.patch)}</pre></details>`;
    }).join("");
  } else if (section === "board") {
    html += (log.entries||[]).slice().reverse().map(e => `<article><div class="row"><strong>@${esc(e.actor)}</strong>
      <time>${stamp(e.ts_ms)}</time></div><p>${esc(e.content)}</p></article>`).join("");
  } else {
    html += (events.get(selected)||[]).map(e => `<article><div class="row"><code>${esc(e.type)}</code>
      <time>${stamp(e.ts_ms)}</time></div><p>${esc(e.label)}</p></article>`).join("");
  }
  const empty = {tail_turns:"还没有任务记录",journal:"暂无文件变更",board:"本项目的战情板暂无消息",events:"保持连接后，这里会显示新的工具调用与兵团事件"};
  const panel = $(".feed");
  if (section === "journal") {
    panel.querySelectorAll("details[data-diff-key]").forEach(d => {
      if (d.open) openDiffs.add(d.dataset.diffKey);
      else openDiffs.delete(d.dataset.diffKey);
    });
  }
  if (lastFeed !== html+section) {
    lastFeed = html+section;
    panel.innerHTML = html || `<p class="empty">${empty[section]}</p>`;
  }
}
async function feed(c, force = false) {
  const tabs = {tail_turns:"最近对话",journal:"文件变更",board:"战情板",events:"实时事件"};
  setHTML($(".tabs"), Object.entries(tabs).map(([key,label]) =>
    `<button role="tab" data-tab="${key}" aria-selected="${section===key}">${label}</button>`).join(""));
  if (section === "events") { drawFeed(c, {}); return; }
  const logScope = [c.corps_id, c.session_id, section].join(":");
  if (lastLogKey !== logScope) {
    lastLogKey = logScope;
    lastLog = null;
  }
  const key = [c.corps_id,c.session_id,section,c.seq,c.revision,c.status].join(":");
  if (!force && feedKey===key) {
    if (lastLog) drawFeed(c, lastLog);
    return;
  }
  feedKey = key;
  try {
    const data = await rpc(c,section);
    if (feedKey!==key || !current()) return;
    lastLog = data;
    drawFeed(current(), data);
  } catch (e) {
    if (feedKey!==key || !current()) return;
    feedKey = lastFeed = "";
    $(".feed").innerHTML = `<p class="empty">${esc(e.message)}</p>`;
  }
}
function renderEditDiff(args) {
  const hasOld = typeof args.old_str === "string" && args.old_str.length > 0;
  const hasNew = typeof args.new_str === "string" && args.new_str.length > 0;
  if (!hasOld && !hasNew) {
    return (typeof args.old_str === "string" || typeof args.new_str === "string")
      ? '<pre class="edit-diff"><span class="diff-empty">（空内容）</span></pre>'
      : "";
  }
  const limit = 60;
  const oldLines = hasOld ? args.old_str.split("\n") : [];
  const newLines = hasNew ? args.new_str.split("\n") : [];
  const maxOld = hasNew
    ? Math.min(oldLines.length, Math.max(limit - newLines.length, Math.floor(limit / 2)))
    : Math.min(oldLines.length, limit);
  const maxNew = Math.min(newLines.length, limit - maxOld);
  const parts = [];
  for (let i = 0; i < maxOld; i++) parts.push(`<span class="diff-del">- ${esc(oldLines[i])}</span>`);
  for (let i = 0; i < maxNew; i++) parts.push(`<span class="diff-add">+ ${esc(newLines[i])}</span>`);
  const extra = oldLines.length - maxOld + newLines.length - maxNew;
  if (extra > 0) parts.push(`<span class="diff-more">… +${extra} 行</span>`);
  return `<pre class="edit-diff">${parts.join("")}</pre>`;
}
function approvals(force, stepNext = false) {
  const dialog = $("#decision");
  const waiting = corps.flatMap(c => c.pending_approvals.map(req => ({id:c.corps_id,req,target:c})));
  const active = waiting.find(w => w.req.approval_id === activeDialog);
  if (active && dialog.open && !stepNext) return;
  if (dialog.open) dialog.close();
  dialog._target = undefined;
  activeDialog = undefined;
  let next;
  let peerWaiting = [];
  if (force || stepNext) {
    peerWaiting = waiting.filter(w => w.id === selected);
    if (!peerWaiting.length) peerWaiting = waiting;
    if (peerWaiting.length) {
      const idx = reviewCursor % peerWaiting.length;
      next = peerWaiting[idx];
      reviewCursor = (idx + 1) % peerWaiting.length;
    }
  } else {
    next = waiting.find(w => !dismissed.has(w.req.approval_id));
    if (next) peerWaiting = waiting.filter(w => w.id === next.id);
  }
  if (!next) return;
  const {req} = next;
  const pos = Math.max(0, peerWaiting.findIndex(w => w.req.approval_id === req.approval_id));
  const isEditFile = req.tool_name === "edit_file" && req.arguments && typeof req.arguments === "object" && !Array.isArray(req.arguments);
  const editFlags = isEditFile ? [
    req.arguments.delete === true ? '<span class="badge danger">删除文件</span>' : "",
    req.arguments.replace_all === true ? '<span class="badge warning">整文件替换</span>' : ""
  ].filter(Boolean).join("") : "";
  const bodyHtml = isEditFile
    ? `<div class="row edit-meta"><strong class="mono clip" title="${esc(req.arguments.path || "")}">${esc(req.arguments.path || "")}</strong>${editFlags ? `<span class="badges">${editFlags}</span>` : ""}</div>${renderEditDiff(req.arguments)}<details class="raw-args"><summary class="small">原始参数 JSON</summary><pre>${esc(JSON.stringify(req.arguments, null, 2))}</pre></details>`
    : `<pre>${esc(JSON.stringify(req.arguments,null,2))}</pre>`;
  const noWhitelist = req.allow_whitelist === false;
  activeDialog = req.approval_id;
  dialog._target = next.target;
  dialog.innerHTML = `<div class="dialog-title"><h2 id="approval-title">${icon("alert",20)}需要你裁决${peerWaiting.length > 1 ? ` (${pos + 1}/${peerWaiting.length})` : ""}</h2>
      <div class="row">${peerWaiting.length > 1 ? '<button class="btn" data-action="next-approval">下一项</button>' : ""}<button class="icon" aria-label="稍后处理" data-action="later">${icon("close")}</button></div></div>
    <div class="alert waiting">${esc(req.audit_reason)}</div>
    <div class="row"><strong class="mono">${esc(req.actor)}</strong><code>${esc(req.tool_name)}</code></div>
    ${bodyHtml}
    <span class="small">${esc(req.approval_id)}</span>
    <label for="note" class="label">补充说明（可选）</label><textarea id="note" rows="2" maxlength="512"></textarea>
    <div id="decision-error" role="alert"></div>
    <div class="controls"><button class="btn danger" data-verdict="reject">拒绝</button>
      <button class="btn" data-verdict="allow_and_whitelist"${noWhitelist ? ' disabled data-locked="1" title="参数已截断、脱敏或受策略限制，不可加入白名单"' : ""}>放行并加入白名单</button>
      <button class="btn primary" data-verdict="allow_once">放行本次</button></div>`;
  dialog.showModal();
}
function later() {
  dismissed.add(activeDialog);
  $("#decision").close();
  approvals(false);
}
function render(force = false) {
  renderList();
  const c = current();
  if (c) {
    if (frameId !== sessionKey(c)) frame(c);
    renderTitle(c);
    setHTML($("#topology"),graph(c));
    renderRoutes(c);
    feed(c,force);
  } else {
    frameId = undefined;
    feedKey = "";
    overview();
  }
  approvals(false);
}
function connection(online) {
  $("#live").className = "state " + (online ? "running" : "error");
  $("#live").innerHTML = '<i class="dot"></i>' + (online ? "已连接" : "连接中断");
}
// List responses establish membership. Within a session, both transports use
// the persisted revision, including state changes with no new log event.
function mergeSnapshot(previous, incoming, fromList) {
  if (!previous) return incoming;
  if (previous.session_id !== incoming.session_id) {
    if (!fromList) return previous;
    events.delete(incoming.corps_id);
    deltas.delete(incoming.corps_id);
    return incoming;
  }
  const newer = previous.revision != null && incoming.revision != null
    ? incoming.revision - previous.revision : incoming.updated_ms - previous.updated_ms;
  return newer > 0 || (newer === 0 && fromList) ? incoming : previous;
}
async function refresh(force = false) {
  if (authFailed) return;
  const seq = ++refreshSeq;
  try {
    const data = await request("/api/corps");
    if (seq !== refreshSeq) return;
    connection(true);
    root = data.root;
    const previous = new Map(corps.map(row => [row.corps_id, row]));
    corps = data.corps.map(row => mergeSnapshot(previous.get(row.corps_id), row, true)).sort(byRecent);
    const liveIds = new Set(corps.map(c => c.corps_id));
    const liveApprovals = new Set(corps.flatMap(c => c.pending_approvals.map(a => a.approval_id)));
    for (const k of events.keys()) if (!liveIds.has(k)) events.delete(k);
    for (const k of deltas.keys()) if (!liveIds.has(k)) deltas.delete(k);
    const liveSessions = new Set(corps.map(sessionKey));
    for (const k of drafts.keys()) if (!liveSessions.has(k)) drafts.delete(k);
    for (const dk of openDiffs) {
      let alive = false;
      for (const sk of liveSessions) {
        if (dk.startsWith(sk + ":")) { alive = true; break; }
      }
      if (!alive) openDiffs.delete(dk);
    }
    for (const a of dismissed) if (!liveApprovals.has(a)) dismissed.delete(a);
    if (selected === undefined || (selected !== null && !current())) {
      const first = corps.find(c => c.online && c.root === root) || corps[0];
      selected = first ? first.corps_id : null;
    }
    render(force || section==="board");
  } catch (err) {
    if (seq !== refreshSeq) return;
    connection(false);
    if (!root) $("#view").innerHTML = `<div class="alert error">${esc(err.message)}</div>`;
    else if (force) notice(err.message);
  }
}
function event(e) {
  const id = e.corps_id;
  if (e.type === "state") {
    const i = corps.findIndex(c => c.corps_id === id);
    if (i === -1 || mergeSnapshot(corps[i], e.snapshot, false) !== e.snapshot) return;
    corps[i] = e.snapshot;
    if (e.status !== "thinking") deltas.delete(id);
    render();
  } else if (e.type === "text_delta") {
    const turnId = e.turn_id ?? null;
    const attempt = e.attempt ?? 1;
    const prev = deltas.get(id);
    let nextText = e.text || "";
    if (prev) {
      if (turnId != null && prev.turn_id != null && turnId < prev.turn_id) return;
      const sameTurn = turnId == null || prev.turn_id == null || prev.turn_id === turnId;
      if (sameTurn) {
        if (attempt < prev.attempt) return;
        if (attempt === prev.attempt) nextText = (prev.text + nextText).slice(-3000);
      }
    }
    deltas.set(id, {turn_id: turnId ?? prev?.turn_id ?? null, attempt, text: nextText.slice(-3000)});
    if (id===selected && current()) drawFeed(current(),lastLog||{});
  } else if (e.type === "offline") {
    refresh();
  } else if (e.type === "subscribed") {
    scheduleRefresh(120);
  } else if (e.type === "unit_state") {
    const c = corps.find(row => row.corps_id === id);
    if (!c || !Array.isArray(c.active_units)) return;
    const u = c.active_units.find(item => item && e.actor && item.actor === e.actor)
      || c.active_units.find(item => item && (
        (e.actor && item.name === e.actor) ||
        (e.name && (item.name === e.name || item.actor === e.name))
      ));
    if (!u) return;
    if (typeof e.status === "string" && e.status) u.status = e.status;
    if (typeof e.phase === "string" && e.phase) u.phase = e.phase;
    if (typeof e.tool === "string") {
      const changedTool = u.tool !== e.tool;
      u.tool = e.tool;
      if (typeof e.path === "string") u.path = e.path;
      else if (changedTool) u.path = "";
    } else if (typeof e.path === "string") {
      u.path = e.path;
    }
    if (typeof e.output_tokens === "number" && Number.isFinite(e.output_tokens)) u.output_tokens = e.output_tokens;
    if (typeof e.tok_s === "number" && Number.isFinite(e.tok_s)) u.tok_s = e.tok_s;
    if (typeof e.cache_pct === "number" && Number.isFinite(e.cache_pct)) u.cache_pct = e.cache_pct;
    if (typeof e.retry_sec === "number" && Number.isFinite(e.retry_sec)) u.retry_sec = e.retry_sec;
    if (id === selected && current()) setHTML($("#topology"), graph(current()));
  } else {
    if (e.type==="model_request" || e.type==="user_input" ||
        (e.type==="upstream_retry" && e.actor===id)) {
      if (deltas.delete(id) && id===selected && current()) drawFeed(current(),lastLog||{});
    }
    if (e.type==="model_request" || e.type==="session_meta") return;
    const p = e.payload || {};
    const label = [e.actor, p.name || p.tool_name, p.path, p.status, p.decision, p.text || p.summary || p.reason || p.content]
      .filter(Boolean).join(" · ").slice(0,320);
    const list = events.get(id) || [];
    list.unshift({label, type:e.type, ts_ms:e.ts_ms || Date.now()});
    events.set(id, list.slice(0,60));
    if (id===selected && section==="events" && current()) drawFeed(current(),{});
    if (e.type==="approval_requested" || e.type==="approval_resolved" ||
        (e.type==="blackboard" && section==="board")) refresh();
  }
}
async function subscribeLoop() {
  let backoff = 200;
  for (;;) {
    if (authFailed) return;
    const startedAt = Date.now();
    let sawEvent = false;
    let delay = backoff;
    try {
      const res = await fetch("/api/events", {headers:{"X-Kiln-Token":token || ""}});
      if (res.status===403) { stopAuth(); return; }
      if (!res.ok) throw Error();
      connection(true);
      if (sseChannel) sseChannel.postMessage({kind: "connection", online: true});
      const reader = res.body.pipeThrough(new TextDecoderStream()).getReader();
      let pending = "";
      for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        const chunks = (pending+value).split("\n\n");
        pending = chunks.pop();
        for (const chunk of chunks) {
          if (!chunk.startsWith("data: ")) continue;
          let parsed;
          try { parsed = JSON.parse(chunk.slice(6)); } catch { continue; }
          sawEvent = true;
          event(parsed);
          if (sseChannel) sseChannel.postMessage({kind: "event", data: parsed});
        }
      }
      if (Date.now() - startedAt >= 5000 || sawEvent) {
        backoff = 200;
        delay = 200;
      } else {
        delay = Math.round(backoff * (0.8 + Math.random() * 0.4));
        backoff = Math.min(backoff * 2, 10000);
      }
    } catch {
      if (authFailed) return;
      connection(false);
      if (sseChannel) sseChannel.postMessage({kind: "connection", online: false});
      delay = Math.round(Math.max(backoff, 500) * (0.8 + Math.random() * 0.4));
      backoff = Math.min(Math.max(backoff, 500) * 2, 10000);
    }
    await new Promise(r => setTimeout(r, delay));
  }
}
function subscribe() {
  if (navigator.locks && navigator.locks.request) {
    navigator.locks.request("kiln-sse:" + location.host, () => subscribeLoop());
  } else {
    subscribeLoop();
  }
}
function detail(title, html) {
  const d = $("#detail");
  d.innerHTML = `<div class="dialog-title"><h2 id="detail-title">${esc(title)}</h2>
    <button data-action="close" class="icon" aria-label="关闭">${icon("close")}</button></div>${html}`;
  d.showModal();
}
function inspect(c, index) {
  if (!c) return;
  const u = index != null ? waveMembers(c)[index] : c;
  if (!u) return;
  const m = index != null ? u : (u.routing?.commander || {});
  const state = u === c ? status(c) : u.status;
  detail(u.actor || u.corps_id, `${chip(state)} <code>${esc(m.model || m.profile || "尚未配置模型")} / ${esc(m.reasoning_level || "无档位")}</code>
    ${u.route_source === "user_executor" ? `<span class="label">第 ${fmt(u.wave_index)} 波 · 用户选择的执行模型</span><p>${esc(u.provider)}</p>` : ""}
    <span class="label">任务</span><p>${esc(u.task || "尚未接到任务")}</p>
    <span class="label">${u === c?"项目路径":"文件分配"}</span><p>${esc(u.root || u.files?.join("、") || "无指定路径")}</p>
    <span class="label">改动文件</span><p>${esc(u.changes?.join("\n") || "无")}</p>
    ${u.summary ? `<span class="label">交付摘要</span><p>${esc(u.summary)}</p>`:""}`);
}
document.addEventListener("click", async ev => {
  const b = ev.target.closest("button,[data-action]");
  if (!b || b.disabled) return;
  const {action,peer,tab,unit,verdict} = b.dataset;
  const c = current();
  if (peer) return select(peer);
  if (tab) {
    if (!c) return;
    section = tab;
    feedKey = "";
    return feed(c);
  }
  if (unit != null) return inspect(c,unit);
  if (verdict) {
    const id = activeDialog;
    const d = $("#decision");
    const buttons = d.querySelectorAll("button");
    buttons.forEach(el => el.disabled = true);
    try {
      await rpc(d._target,"resolve_approval",{approval_id:id,decision:verdict,note:$("#note").value});
      dismissed.add(id);
      if (id === activeDialog) {
        d.close();
        notice("已提交裁决");
      }
    } catch (err) {
      if (id === activeDialog) $("#decision-error").textContent = err.message;
      buttons.forEach(el => { if (el.dataset.locked !== "1") el.disabled = false; });
    }
    return refresh(true);
  }
  switch (action) {
    case "refresh": return refresh(true);
    case "inspect": return inspect(c);
    case "overview": return select(null);
    case "close": return $("#detail").close();
    case "review": return approvals(true);
    case "next-approval": return approvals(true, true);
    case "later": return later();
    case "show-rail": return document.body.classList.add("open");
    case "hide-rail": return document.body.classList.remove("open");
    case "scope":
      scope = scope === "all" ? "project" : "all";
      if (scope==="project" && c?.root!==root) selected=null;
      return render();
    case "help":
      return detail("本机控制台", `<p>在不同项目运行 <code>kilncode --name ci</code> 和 <code>kilncode --name cd</code>，两个兵团会出现在左侧。</p>
        <p>在终端输入 <code>@ci 构建结果如何？</code> 发起协作。输入 <code>/swarm 任务</code> 让一个指挥官并行派工。</p>
        <p>查看状态与切换配置不会发起推理。发送任务会调用模型，FULL 模式允许直接执行命令和写文件。</p>
        <p>从网页续接的兵团在后台运行。完成后可点击「关闭兵团」保留历史并释放进程。</p>`);
    case "abort_tool":
    case "shutdown":
      if (!confirm(action==="shutdown"?"关闭这个后台兵团并保留历史？":"中止当前任务及活跃执行者？")) return;
      break;
    case "pause": case "resume": case "resume-history": break;
    default: return;
  }
  if (!c || frameId !== sessionKey(c)) return;
  const key = frameId;
  b.disabled = true;
  busyActions.set(key, action);
  try {
    if (action === "resume-history") {
      await rpc(c,"resume");
      if (frameId === key) notice("已续接历史兵团");
    } else await rpc(c,"control",{action});
  } catch (err) { if (frameId === key) notice(err.message); }
  finally { busyActions.delete(key); b.disabled=false; await refresh(true); }
});

$("#decision").addEventListener("cancel", ev => {ev.preventDefault();later();});
document.addEventListener("toggle", ev => {
  const d = ev.target;
  if (d && d.matches && d.matches("details[data-diff-key]")) {
    if (d.open) openDiffs.add(d.dataset.diffKey);
    else openDiffs.delete(d.dataset.diffKey);
  }
}, true);
$("#filter").addEventListener("input", renderList);
document.addEventListener("input", ev => {
  if (ev.target.closest("#composer"))
    drafts.set(frameId, {text:$("#task").value, urgent:$("#urgent").checked});
});
document.addEventListener("keydown", ev => {
  if (ev.key==="Escape") document.body.classList.remove("open");
  if (ev.key==="/" && !ev.target.matches("input,textarea,select") && !$("dialog[open]")) {
    ev.preventDefault();
    document.body.classList.add("open");
    $("#filter").focus();
  }
  if (ev.key==="Enter" && (ev.ctrlKey || ev.metaKey) && ev.target.id==="task")
    $("#composer").requestSubmit();
});
document.addEventListener("change", async ev => {
  if (!ev.target.matches("select[data-role]")) return;
  const c = current(), key = frameId;
  if (!c || key !== sessionKey(c)) return;
  const select = ev.target, {role, field} = select.dataset;
  const op = field==="profile" ? "switch_model" : "set_reasoning";
  const row = select.closest(".route");
  select.disabled = true;
  try {
    const result = await rpc(c,op,{role,expected_profile:select.dataset.expectedProfile,[field]:select.value});
    if (frameId === key) notice(result.adjusted ? "已自动对齐思考等级 · "+(result.reasoning_level||"无档位") : "配置已更新，将在下一次请求生效");
  } catch (err) { if (frameId === key) notice(err.message); }
  finally { select.disabled = false; row._content = ""; row._routeSig = ""; await refresh(true); }
});
document.addEventListener("submit", async ev => {
  ev.preventDefault();
  if (ev.target.id !== "composer") return;
  const c = current(), key = frameId;
  if (!c || key !== sessionKey(c) || ev.target !== $("#composer")) return;
  const id = c.corps_id, input = $("#task"), urgent = $("#urgent"), content = input.value.trim();
  if (!content || input.readOnly) return;
  input.readOnly = true;
  try {
    await rpc(c,"send_msg",{content,priority:urgent.checked?"urgent":"normal",kind:"instruction"});
    if (drafts.get(key)?.text?.trim() === content) drafts.delete(key);
    if (frameId !== key || !input.isConnected) return;
    input.value = "";
    urgent.checked = false;
    notice("已发送给 "+id);
  } catch (err) { if (frameId === key) notice(err.message); }
  finally { input.readOnly = false; }
});
refresh();
subscribe();
pollTimer = setInterval(() => { if (!authFailed) refresh(); }, 3000);
