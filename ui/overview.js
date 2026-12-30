"use strict";

const $ = (sel) => document.querySelector(sel);
const SVG_NS = "http://www.w3.org/2000/svg";

const ICON_PATHS = {
  lock: "M7 11V7a5 5 0 0 1 10 0v4M5 11h14v9H5z",
  refresh: "M20 11a8 8 0 0 0-14-5L3 9m0-5v5h5M4 13a8 8 0 0 0 14 5l3-3m0 5v-5h-5",
  commander: "M12 2 3 7v10l9 5 9-5V7Zm-4 9 4-2 4 2m-8 4 4-2 4 2",
  swarm: "M12 3a2.5 2.5 0 1 0 0 5 2.5 2.5 0 0 0 0-5ZM5 15a2.5 2.5 0 1 0 0 5 2.5 2.5 0 0 0 0-5Zm14 0a2.5 2.5 0 1 0 0 5 2.5 2.5 0 0 0 0-5ZM10.4 7.4 6.6 15.1m7-7.7 3.8 7.7M7.5 17.5h9",
  workers: "M16 11a3 3 0 1 0 0-6 3 3 0 0 0 0 6ZM8 11a3 3 0 1 0 0-6 3 3 0 0 0 0 6ZM3 20a5 5 0 0 1 10 0m1-5.5a5 5 0 0 1 7 5.5",
  search: "M18 10.5A7.5 7.5 0 1 1 3 10.5a7.5 7.5 0 0 1 15 0ZM16 16l5 5",
  folder: "M2 7V5a1 1 0 0 1 1-1h6l3 3h9a1 1 0 0 1 1 1v10a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2ZM2 10h20",
  shield: "M12 2 4 5v6c0 5 4 9 8 11 4-2 8-6 8-11V5Zm-3 9 2 2 4-4",
  alert: "M12 3 2 21h20ZM12 9v5m0 3v.1",
  chevron: "m6 9 6 6 6-6",
  radar: "M12 12m-9 0a9 9 0 1 0 18 0 9 9 0 1 0-18 0M12 12m-4.5 0a4.5 4.5 0 1 0 9 0 4.5 4.5 0 1 0-9 0M12 12l6-4",
  file: "M14 2H5v20h14V7Zm0 0v5h5M8 12h8m-8 4h5",
  user: "M12 12a4 4 0 1 0 0-8 4 4 0 0 0 0 8ZM4 20a8 8 0 0 1 16 0",
  tool: "M14.7 6.3a4 4 0 0 0-5.4 5.4l-5.6 5.6a1.5 1.5 0 0 0 2.1 2.1l5.6-5.6a4 4 0 0 0 5.4-5.4l-2.2 2.2-2.1-2.1Z",
};

function makeIcon(name, size = 15, extraClass = "") {
  const svg = document.createElementNS(SVG_NS, "svg");
  svg.setAttribute("aria-hidden", "true");
  svg.setAttribute("viewBox", "0 0 24 24");
  svg.setAttribute("width", String(size));
  svg.setAttribute("height", String(size));
  svg.setAttribute("fill", "none");
  svg.setAttribute("stroke", "currentColor");
  svg.setAttribute("stroke-width", "1.75");
  svg.setAttribute("stroke-linecap", "round");
  svg.setAttribute("stroke-linejoin", "round");
  if (extraClass) svg.setAttribute("class", extraClass);
  const path = document.createElementNS(SVG_NS, "path");
  path.setAttribute("d", ICON_PATHS[name] || ICON_PATHS.radar);
  svg.appendChild(path);
  return svg;
}

function hydrateStaticIcons() {
  document.querySelectorAll("[data-icon]").forEach((el) => {
    const size = el.classList.contains("empty-icon") ? 26
      : el.classList.contains("kpi-icon") ? 16
      : el.closest("#readonly-badge") ? 13 : 15;
    el.replaceChildren(makeIcon(el.dataset.icon, size));
  });
}

function el(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined && text !== null) node.textContent = String(text);
  return node;
}

const fmt = (n) => Number(n || 0).toLocaleString("en-US");
const basename = (p) => String(p || "").split("/").filter(Boolean).pop() || "/";
const formatClock = (ms) => {
  if (!ms) return "尚未同步";
  return new Date(ms).toLocaleTimeString("zh-CN", {
    hour: "2-digit", minute: "2-digit", second: "2-digit", hour12: false,
  });
};
const formatStamp = (ms) => {
  if (!ms) return "";
  return new Date(ms).toLocaleString("zh-CN", {
    month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", hour12: false,
  });
};

// Token handling: read from URL fragment, move to isolated sessionStorage key, scrub hash.
const token = location.hash.slice(1) || sessionStorage.getItem("kiln-overview-token") || "";
if (location.hash) {
  sessionStorage.setItem("kiln-overview-token", token);
  history.replaceState(null, "", location.pathname + location.search);
}

function shortHash(s) {
  if (!s) return "";
  let h1 = 0x811c9dc5;
  let h2 = 0x9e3779b9;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
    h2 = Math.imul(h2 ^ c, 0x85ebca6b) >>> 0;
  }
  return h1.toString(16).padStart(8, "0") + h2.toString(16).padStart(8, "0");
}
const tokenHash = shortHash(token);

const CORPS_LABELS = {
  idle: "待命",
  thinking: "推理中",
  tool_running: "执行中",
  auditing: "审核中",
  paused: "已暂停",
  halted: "已停机",
  assigned: "已派发",
  running: "执行中",
  awaiting_approval: "待审批",
  done: "已完成",
  offline: "已离线",
  error: "失败",
  interrupted: "已中断",
  not_started: "未启动",
};

const SWARM_STATE_LABELS = {
  open: "待接管",
  running: "接管运行",
  stopped: "已停跑",
  closed: "已关闭",
};

function corpsTone(s) {
  if (["halted", "interrupted", "error"].includes(s)) return "error";
  if (["auditing", "awaiting_approval", "paused"].includes(s)) return "waiting";
  if (s === "idle") return "idle";
  if (["offline", "not_started", "assigned"].includes(s)) return "muted";
  return "running";
}

function swarmTone(state) {
  if (state === "running") return "running";
  if (state === "open") return "idle";
  return "muted";
}

function makeStateChip(label, toneName) {
  const chip = el("span", "state " + (toneName || "muted"));
  chip.appendChild(el("i", "dot"));
  chip.appendChild(document.createTextNode(label));
  return chip;
}

// Client-side-only view state (strictly read-only, zero mutations).
let lastData = null;
let lastRevision = -1;
let lastGeneratedMs = 0;
let lastRenderedSig = "";
let refreshPending = null;
let refreshQueued = false;
let lastReceived = 0;
let filterMode = "all";
let activeOnly = false;
let searchQuery = "";
let authFailed = false;
let sseOnline = false;
let httpOnline = false;
let pollTimer = null;
let refreshDebounceTimer = null;

const expandedSwarms = new Set();
const sseChannel = typeof BroadcastChannel !== "undefined"
  ? new BroadcastChannel("kiln-overview-events:" + location.host)
  : null;

function updateConnectionBadge() {
  const liveEl = $("#live");
  const textEl = $("#live-text");
  if (!liveEl || !textEl) return;
  if (authFailed) {
    liveEl.className = "state error";
    textEl.textContent = "凭据失效";
  } else if (lastData && (!httpOnline || Date.now() - lastReceived > 8000)) {
    liveEl.className = "state waiting";
    textEl.textContent = "同步延迟";
  } else if (sseOnline) {
    liveEl.className = "state running";
    textEl.textContent = "实时推送";
  } else if (httpOnline) {
    liveEl.className = "state waiting";
    textEl.textContent = "轮询兜底";
  } else {
    liveEl.className = "state error";
    textEl.textContent = "连接中断";
  }
}

function showBanner(message) {
  const banner = $("#banner");
  if (!banner) return;
  if (!message) {
    banner.hidden = true;
    banner.textContent = "";
    return;
  }
  banner.textContent = message;
  banner.hidden = false;
}

function stopAuth(fromBroadcast = false) {
  if (authFailed) return;
  authFailed = true;
  sseOnline = false;
  httpOnline = false;
  if (pollTimer != null) {
    clearInterval(pollTimer);
    pollTimer = null;
  }
  if (refreshDebounceTimer != null) {
    clearTimeout(refreshDebounceTimer);
    refreshDebounceTimer = null;
  }
  refreshQueued = false;
  updateConnectionBadge();
  showBanner("连接凭据已失效，请重新打开终端中显示的完整只读总览地址。");
  if (!fromBroadcast && sseChannel && token && tokenHash) {
    sseChannel.postMessage({kind: "auth_failed", tokenHash});
  }
}

function scheduleRefresh(delay = 120) {
  if (authFailed) return;
  clearTimeout(refreshDebounceTimer);
  refreshDebounceTimer = setTimeout(() => {
    refreshDebounceTimer = null;
    refresh(true);
  }, delay);
}

if (sseChannel) {
  sseChannel.onmessage = (ev) => {
    const msg = ev.data;
    if (!msg || typeof msg !== "object") return;
    if (msg.kind === "event") {
      handleEvent(msg.data);
    } else if (msg.kind === "connection") {
      sseOnline = Boolean(msg.online);
      updateConnectionBadge();
    } else if (msg.kind === "auth_failed") {
      if (msg.tokenHash && tokenHash && msg.tokenHash === tokenHash) {
        stopAuth(true);
      }
    }
  };
}

function normalizeOverview(raw) {
  const corps = Array.isArray(raw?.corps) ? raw.corps : [];
  const swarms = Array.isArray(raw?.swarms) ? raw.swarms : [];

  const activeCorpsRoots = new Set();
  const activeSwarmRoots = new Set();
  let computedActiveCorps = 0;
  let computedCorpsWorkers = 0;
  for (const c of corps) {
    if (c && c.online) {
      computedActiveCorps += 1;
      if (c.root) activeCorpsRoots.add(c.root);
    }
    computedCorpsWorkers += Number(c?.active_workers || 0);
  }

  let computedRunningSwarms = 0;
  let computedOpenSwarms = 0;
  let computedStoppedSwarms = 0;
  let computedClosedSwarms = 0;
  let computedSwarmWorkers = 0;
  for (const s of swarms) {
    const st = String(s?.state || "closed");
    const isActive = Boolean(s?.active ?? (st === "open" || st === "running"));
    if (st === "running") computedRunningSwarms += 1;
    else if (st === "open") computedOpenSwarms += 1;
    else if (st === "stopped") computedStoppedSwarms += 1;
    else computedClosedSwarms += 1;
    if (isActive && s?.root) activeSwarmRoots.add(s.root);
    computedSwarmWorkers += Number(s?.active_workers || 0);
  }

  const coexistingRoots = new Set();
  for (const r of activeCorpsRoots) {
    if (activeSwarmRoots.has(r)) coexistingRoots.add(r);
  }
  const activeProjectRoots = new Set([...activeCorpsRoots, ...activeSwarmRoots]);

  const rawSummary = raw?.summary && typeof raw.summary === "object" ? raw.summary : {};
  const active_corps = rawSummary.active_corps ?? computedActiveCorps;
  const total_corps = rawSummary.total_corps ?? corps.length;
  const running_swarms = rawSummary.running_swarms ?? computedRunningSwarms;
  const open_swarms = rawSummary.open_swarms ?? computedOpenSwarms;
  const stopped_swarms = rawSummary.stopped_swarms ?? computedStoppedSwarms;
  const closed_swarms = rawSummary.closed_swarms ?? computedClosedSwarms;
  const active_swarms = rawSummary.active_swarms ?? (running_swarms + open_swarms);
  const total_swarms = rawSummary.total_swarms ?? swarms.length;
  const active_corps_workers = rawSummary.active_corps_workers ?? computedCorpsWorkers;
  const active_swarm_workers = rawSummary.active_swarm_workers ?? computedSwarmWorkers;
  const active_projects = rawSummary.active_projects ?? activeProjectRoots.size;
  const coexisting_projects = rawSummary.coexisting_projects ?? coexistingRoots.size;
  const rawModes = rawSummary.modes && typeof rawSummary.modes === "object" ? rawSummary.modes : {};
  const modes = {
    corps_active: Boolean(rawModes.corps_active ?? (active_corps >= 1)),
    multi_corps_active: Boolean(rawModes.multi_corps_active ?? (active_corps >= 2)),
    commanderless_swarm_active: Boolean(rawModes.commanderless_swarm_active ?? (active_swarms >= 1)),
  };

  return {
    generated_ms: Number(raw?.generated_ms || Date.now()),
    revision: raw?.revision != null ? Number(raw.revision) : null,
    summary: {
      omitted_records: Number(rawSummary.omitted_records || 0),
      active_corps,
      total_corps,
      active_swarms,
      running_swarms,
      open_swarms,
      stopped_swarms,
      closed_swarms,
      total_swarms,
      active_corps_workers,
      active_swarm_workers,
      active_projects,
      coexisting_projects,
      modes,
    },
    corps,
    swarms,
    coexistingRoots,
  };
}

function isSwarmActive(s) {
  return Boolean(s?.active ?? (s?.state === "open" || s?.state === "running"));
}

function isCorpsMulti(c, summary) {
  if (typeof c?.multi_corps === "boolean") return c.multi_corps;
  return Boolean(c?.online && summary.active_corps >= 2);
}

function corpsStatus(c) {
  if (!c?.online && c?.status !== "halted") return "offline";
  return c?.status || "idle";
}

function renderHero(data) {
  const s = data.summary;
  $("#count-active-corps").textContent = fmt(s.active_corps);
  $("#count-total-corps").textContent = "/ " + fmt(s.total_corps) + " 总计";
  const corpsModeEl = $("#hero-corps-mode");
  if (s.modes.multi_corps_active) {
    corpsModeEl.className = "mode-chip multi";
    corpsModeEl.textContent = "多战团协作";
  } else if (s.modes.corps_active) {
    corpsModeEl.className = "mode-chip corps";
    corpsModeEl.textContent = "默认/兵团模式";
  } else {
    corpsModeEl.className = "mode-chip muted";
    corpsModeEl.textContent = "暂无在线兵团";
  }
  const offlineCorps = Math.max(0, s.total_corps - s.active_corps);
  $("#hero-corps-foot").textContent =
    "在线指挥官 " + fmt(s.active_corps) +
    " · 活跃执行者 " + fmt(s.active_corps_workers) +
    (offlineCorps > 0 ? " · 离线历史 " + fmt(offlineCorps) : "");

  $("#count-active-swarms").textContent = fmt(s.active_swarms);
  $("#count-total-swarms").textContent = "/ " + fmt(s.total_swarms) + " 总计";
  const swarmModeEl = $("#hero-swarms-mode");
  swarmModeEl.className = "mode-chip " + (s.modes.commanderless_swarm_active ? "swarm" : "muted");
  swarmModeEl.textContent = "纯蜂群·无指挥官";
  $("#count-running-swarms").textContent = fmt(s.running_swarms);
  $("#count-open-swarms").textContent = fmt(s.open_swarms);
  $("#count-archived-swarms").textContent = fmt(s.stopped_swarms + s.closed_swarms);

  const totalWorkers = s.active_corps_workers + s.active_swarm_workers;
  $("#count-active-workers").textContent = fmt(totalWorkers);
  $("#workers-breakdown").textContent =
    "兵团 " + fmt(s.active_corps_workers) + " · 纯蜂群 " + fmt(s.active_swarm_workers);
  $("#count-active-projects").textContent = fmt(s.active_projects);

  const coexistHero = $("#hero-coexist-chip");
  coexistHero.className = "mode-chip " + (s.coexisting_projects > 0 ? "coexist" : "muted");
  coexistHero.textContent = "同仓共存 " + fmt(s.coexisting_projects);

  const setModeBadge = (key, active, countText) => {
    const badge = document.querySelector('[data-mode-badge="' + key + '"]');
    if (!badge) return;
    badge.dataset.active = active ? "true" : "false";
    const countNode = badge.querySelector(".pill-count");
    if (countNode) countNode.textContent = countText;
  };
  setModeBadge("corps", s.modes.corps_active, fmt(s.active_corps));
  setModeBadge("multi-corps", s.modes.multi_corps_active, s.modes.multi_corps_active ? fmt(s.active_corps) : "0");
  setModeBadge("pure-swarm", s.modes.commanderless_swarm_active, fmt(s.active_swarms));
  setModeBadge("coexisting", s.coexisting_projects > 0, fmt(s.coexisting_projects));

  const corpsSeg = $("#dist-corps");
  const swarmSeg = $("#dist-swarm");
  const totalActive = s.active_corps + s.active_swarms;
  if (totalActive > 0) {
    corpsSeg.style.flexGrow = String(s.active_corps);
    swarmSeg.style.flexGrow = String(s.active_swarms);
    corpsSeg.hidden = s.active_corps <= 0;
    swarmSeg.hidden = s.active_swarms <= 0;
  } else {
    corpsSeg.style.flexGrow = "0";
    swarmSeg.style.flexGrow = "0";
    corpsSeg.hidden = true;
    swarmSeg.hidden = true;
  }

  $("#updated-at").textContent = "更新于 " + formatClock(data.generated_ms);
}

function makeTag(className, iconName, text, titleText) {
  const tag = el("span", "tag " + className);
  if (titleText) tag.title = titleText;
  if (iconName) tag.appendChild(makeIcon(iconName, 12));
  const span = el("span", "tag-clip", text);
  tag.appendChild(span);
  return tag;
}

function appendUnits(card, source, units, title) {
  if (!Array.isArray(units)) return;
  if (units.length > 0) {
    const unitsBox = el("div", "units-box");
    const uHead = el("div", "units-head");
    uHead.appendChild(el("span", null, title));
    uHead.appendChild(el("span", "mono", fmt(source.active_workers) + " / " + fmt(source.max_concurrent_units || 0) + " 活跃"));
    unitsBox.appendChild(uHead);

    const uList = el("div", "units-list");
    for (const u of units) {
      const uCard = el("div", "unit-card");
      if (u.unit_id) uCard.title = u.unit_id;
      const uTop = el("div", "unit-top");
      uTop.appendChild(el("span", "unit-name", u?.name || "unit"));
      const uStatus = u?.status || "assigned";
      uTop.appendChild(makeStateChip(CORPS_LABELS[uStatus] || uStatus, corpsTone(uStatus)));
      uCard.appendChild(uTop);

      const info = [u.wave_index ? "第 " + fmt(u.wave_index) + " 波" : "", u.model].filter(Boolean);
      if (info.length) uCard.appendChild(el("div", "unit-meta", info.join(" · ")));
      const toolPart = [u?.tool, u?.path].filter(Boolean).join(" · ");
      if (toolPart) {
        const tEl = el("div", "unit-tool", toolPart);
        tEl.title = toolPart;
        uCard.appendChild(tEl);
      }
      if (u?.task || u?.summary) {
        uCard.appendChild(el("div", "unit-task", u.summary || u.task));
      }
      uList.appendChild(uCard);
    }
    unitsBox.appendChild(uList);
    if (source.units_omitted)
      unitsBox.appendChild(el("p", "unit-meta", "另有 " + fmt(source.units_omitted) + " 条历史记录未显示"));
    card.appendChild(unitsBox);
  }
}

function unitSearch(units) {
  return Array.isArray(units)
    ? units.map(u => [u?.unit_id, u?.name, u?.task, u?.tool, u?.path, u?.model, u?.summary].join(" ")).join(" ")
    : "";
}

function buildSwarmCard(s, coexistingRoots) {
  const state = String(s.state || "closed");
  const card = el("article", "board-card swarm-card is-" + state);
  card.dataset.swarmId = String(s.session_id || "");

  const header = el("div", "card-header");
  const titleBlock = el("div", "card-title-block");
  const glyph = el("span", "card-glyph swarm-tint");
  glyph.appendChild(makeIcon("swarm", 17));
  const nameWrap = el("div", "card-name-wrap");
  nameWrap.appendChild(el("strong", "card-name", s.name || s.session_id || "未命名蜂群"));
  nameWrap.appendChild(el("code", "session-id", s.session_id || ""));
  titleBlock.append(glyph, nameWrap);

  const badges = el("div", "card-badges");
  badges.appendChild(el("span", "mode-chip swarm", "纯蜂群·无指挥官"));
  badges.appendChild(makeStateChip(SWARM_STATE_LABELS[state] || state, swarmTone(state)));
  header.append(titleBlock, badges);
  card.appendChild(header);

  const meta = el("div", "meta-row");
  if (s.root) {
    meta.appendChild(makeTag("repo", "folder", basename(s.root), s.root));
  }
  const isCoexisting = typeof s.coexisting === "boolean"
    ? s.coexisting
    : Boolean(isSwarmActive(s) && s.root && coexistingRoots.has(s.root));
  if (isCoexisting) {
    const cTag = el("span", "tag coexist", "同仓共存");
    cTag.dataset.coexisting = "true";
    cTag.title = "该仓库同时运行普通兵团与纯蜂群，文件版本锁与回滚账本共享防护";
    meta.appendChild(cTag);
  }

  const ctrl = s.controller && typeof s.controller === "object" ? s.controller : {};
  if (ctrl.taken_over) {
    const ownerLabel = "接管者 · " + (ctrl.owner || "外部总指挥") + (ctrl.lease_active ? " (租约活跃)" : "");
    meta.appendChild(makeTag("owner", "user", ownerLabel, ownerLabel));
  } else if (state === "open") {
    meta.appendChild(makeTag("owner-free", "user", "未接管 · 等待总指挥官"));
  } else if (ctrl.owner || s.last_controller) {
    meta.appendChild(makeTag("", "user", "上次接管 · " + (ctrl.owner || s.last_controller)));
  }

  const perm = String(s.permission_mode || "full").toLowerCase();
  meta.appendChild(makeTag(perm === "auto" ? "perm-auto" : "perm-full", "shield", perm.toUpperCase()));
  if (s.executor_model) {
    meta.appendChild(makeTag("model", null, s.executor_model, "执行模型: " + s.executor_model));
  }
  card.appendChild(meta);

  const goalBlock = el("div", "goal-block");
  goalBlock.appendChild(el("p", "goal-text", s.goal || "暂未设置任务目标"));
  if (s.wave) {
    const progress = "第 " + fmt(s.wave) + " 波  ·  执行中 " + fmt(s.active_workers) +
      "  ·  已完成 " + fmt(s.completed_workers) + "  ·  失败 " + fmt(s.failed_workers);
    goalBlock.appendChild(el("p", "progress-line", progress));
  }
  card.appendChild(goalBlock);

  if (Number(s.pending_approvals_count || 0) > 0) {
    const notice = el("div", "readonly-alert waiting");
    notice.appendChild(makeIcon("alert", 15));
    notice.appendChild(el("span", null,
      "待审批 · " + fmt(s.pending_approvals_count) + " 项操作等待裁决（请在终端运行 kilncode board approve 处理）"));
    card.appendChild(notice);
  }

  appendUnits(card, s, s.active_units, "当前成员" +
    (s.queued_workers ? " · " + fmt(s.queued_workers) + " 等待中" : ""));
  const reports = Array.isArray(s.reports) ? s.reports : [];
  if (reports.length > 0) {
    const sid = String(s.session_id || "");
    const failedReports = reports.filter((r) => r && (r.ok === false || r.status === "error" || (Array.isArray(r.risks) && r.risks.length > 0)));
    const details = el("details", "reports-details");
    details.dataset.reportsId = sid;
    if (expandedSwarms.has(sid)) details.open = true;
    details.addEventListener("toggle", () => {
      if (!sid) return;
      if (details.open) expandedSwarms.add(sid);
      else expandedSwarms.delete(sid);
    });

    const summary = document.createElement("summary");
    const left = el("span", "reports-summary-left");
    left.appendChild(makeIcon("file", 14));
    left.appendChild(el("span", null, "成员结构化汇报 (" + fmt(reports.length) + ")"));
    const right = el("span", "reports-summary-right");
    if (failedReports.length > 0) {
      right.appendChild(makeStateChip(fmt(failedReports.length) + " 项失败/风险", "error"));
    }
    right.appendChild(makeIcon("chevron", 15, "chevron-icon"));
    summary.append(left, right);
    details.appendChild(summary);

    const list = el("div", "reports-list");
    for (const r of reports) {
      const hasRisks = Array.isArray(r?.risks) && r.risks.length > 0;
      const isFail = r?.ok === false || r?.status === "error";
      const item = el("div", "report-item" + (isFail || hasRisks ? " failed" : ""));

      const top = el("div", "report-top");
      const idBox = el("div", "report-id");
      idBox.appendChild(el("span", "report-name", r?.name || r?.unit_id || "worker"));
      if (r?.unit_id && r.unit_id !== r.name) {
        idBox.appendChild(el("span", "report-unit-id", r.unit_id));
      }
      const rStatus = r?.status || (r?.ok === false ? "error" : "done");
      const rLabel = isFail ? "失败" : (CORPS_LABELS[rStatus] || rStatus);
      idBox.appendChild(makeStateChip(rLabel, isFail ? "error" : corpsTone(rStatus)));
      top.appendChild(idBox);
      if (r?.finished_ms) {
        top.appendChild(el("span", "card-time", formatStamp(r.finished_ms)));
      }
      item.appendChild(top);

      if (r?.task) item.appendChild(el("div", "report-task", r.task));
      if (r?.summary) item.appendChild(el("div", "report-summary", r.summary));

      if (Array.isArray(r?.changes) && r.changes.length > 0) {
        const filesRow = el("div", "report-files");
        for (const ch of r.changes) {
          filesRow.appendChild(el("code", "file-chip", ch));
        }
        item.appendChild(filesRow);
      }

      if (hasRisks) {
        const riskBox = el("div", "risk-box");
        riskBox.appendChild(el("span", "risk-title", "失败原因与风险："));
        for (const risk of r.risks) {
          riskBox.appendChild(el("span", null, "• " + String(risk)));
        }
        item.appendChild(riskBox);
      }
      list.appendChild(item);
    }
    details.appendChild(list);
    card.appendChild(details);
  }

  const stats = el("div", "stats-row");
  const statItems = el("div", "stats-items");
  const addStat = (label, value, extraClass = "") => {
    const span = el("span", "stat-item" + (extraClass ? " " + extraClass : ""));
    span.appendChild(document.createTextNode(label + " "));
    span.appendChild(el("b", null, value));
    statItems.appendChild(span);
  };
  addStat("活跃", fmt(s.active_workers) + " / " + fmt(s.max_concurrent_units || 0));
  addStat("完成", fmt(s.completed_workers));
  addStat("失败", fmt(s.failed_workers), Number(s.failed_workers || 0) > 0 ? "has-fail" : "");
  addStat("改动", fmt(s.changes_count) + " 文件");
  stats.appendChild(statItems);
  if (s.updated_ms) {
    stats.appendChild(el("span", "card-time", formatStamp(s.updated_ms)));
  }
  card.appendChild(stats);

  return card;
}

function buildCorpsCard(c, summary, coexistingRoots) {
  const st = corpsStatus(c);
  const multi = isCorpsMulti(c, summary);
  const cardClass = "board-card corps-card " + (c.online ? (multi ? "is-multi" : "is-online") : "is-offline");
  const card = el("article", cardClass);
  card.dataset.corpsId = String(c.corps_id || "");

  const header = el("div", "card-header");
  const titleBlock = el("div", "card-title-block");
  const glyph = el("span", "card-glyph corps-tint");
  glyph.appendChild(makeIcon("commander", 17));
  const nameWrap = el("div", "card-name-wrap");
  nameWrap.appendChild(el("strong", "card-name", c.corps_id || "unknown"));
  const subId = [c.label, c.session_id].filter(Boolean).join(" · ");
  if (subId) nameWrap.appendChild(el("code", "session-id", subId));
  titleBlock.append(glyph, nameWrap);

  const badges = el("div", "card-badges");
  if (c.online) {
    badges.appendChild(el("span", "mode-chip " + (multi ? "multi" : "corps"), multi ? "多战团协作" : "默认/兵团模式"));
  } else {
    badges.appendChild(el("span", "mode-chip muted", "默认/兵团模式"));
  }
  badges.appendChild(makeStateChip(CORPS_LABELS[st] || st, corpsTone(st)));
  header.append(titleBlock, badges);
  card.appendChild(header);

  const meta = el("div", "meta-row");
  if (c.root) {
    meta.appendChild(makeTag("repo", "folder", basename(c.root), c.root));
  }
  const isCoexisting = typeof c.coexisting === "boolean"
    ? c.coexisting
    : Boolean(c.online && c.root && coexistingRoots.has(c.root));
  if (isCoexisting) {
    const cTag = el("span", "tag coexist", "同仓共存");
    cTag.dataset.coexisting = "true";
    cTag.title = "该仓库同时运行普通兵团与纯蜂群，文件版本锁与回滚账本共享防护";
    meta.appendChild(cTag);
  }
  const perm = String(c.permission_mode || "full").toLowerCase();
  meta.appendChild(makeTag(perm === "auto" ? "perm-auto" : "perm-full", "shield", perm.toUpperCase()));
  if (c.commander_model) {
    meta.appendChild(makeTag("model", null, "指挥 " + c.commander_model, "指挥官模型: " + c.commander_model));
  }
  if (c.executor_model) {
    meta.appendChild(makeTag("model", null, "执行 " + c.executor_model, "执行者模型: " + c.executor_model));
  }
  if (Array.isArray(c.territory) && c.territory.length > 0) {
    const territoryStr = c.territory.join(" · ");
    meta.appendChild(makeTag("", null, "防区 " + territoryStr, "防区: " + territoryStr));
  }
  card.appendChild(meta);

  const goalBlock = el("div", "goal-block");
  goalBlock.appendChild(el("p", "goal-text", c.task || "兵团已就绪，等待第一条任务。"));
  if (c.summary) {
    goalBlock.appendChild(el("p", "progress-line", c.summary));
  }
  if (c.tool || c.path) {
    const toolLine = el("div", "live-tool-line");
    toolLine.appendChild(makeIcon("tool", 13));
    toolLine.appendChild(el("span", null, [c.tool, c.path].filter(Boolean).join(" · ")));
    goalBlock.appendChild(toolLine);
  }
  card.appendChild(goalBlock);

  if (c.last_error) {
    const errBox = el("div", "readonly-alert error");
    errBox.appendChild(makeIcon("alert", 15));
    errBox.appendChild(el("span", null, c.last_error));
    card.appendChild(errBox);
  }

  if (Number(c.pending_approvals_count || 0) > 0) {
    const notice = el("div", "readonly-alert waiting");
    notice.appendChild(makeIcon("alert", 15));
    notice.appendChild(el("span", null,
      "待审批 · " + fmt(c.pending_approvals_count) + " 项操作等待裁决（请在终端或 kilncode ui 中处理）"));
    card.appendChild(notice);
  }

  appendUnits(card, c, c.units, "执行者与历史波次");

  const stats = el("div", "stats-row");
  const statItems = el("div", "stats-items");
  const addStat = (label, value) => {
    const span = el("span", "stat-item");
    span.appendChild(document.createTextNode(label + " "));
    span.appendChild(el("b", null, value));
    statItems.appendChild(span);
  };
  addStat("活跃执行者", fmt(c.active_workers) + " / " + fmt(c.max_concurrent_units || 0));
  if (Number(c.wave || 0) > 0) addStat("波次", "#" + fmt(c.wave));
  addStat("改动", fmt(c.changes_count) + " 文件");
  stats.appendChild(statItems);
  if (c.updated_ms) {
    stats.appendChild(el("span", "card-time", formatStamp(c.updated_ms)));
  }
  card.appendChild(stats);

  return card;
}

function matchesSearch(parts, q) {
  if (!q) return true;
  return parts.filter(Boolean).join(" ").toLowerCase().includes(q);
}

function renderFilterCounts(data) {
  const multiCount = data.corps.filter((c) => isCorpsMulti(c, data.summary)).length;
  $("#fc-all").textContent = fmt(data.corps.length + data.swarms.length);
  $("#fc-corps").textContent = fmt(data.corps.length);
  $("#fc-multi").textContent = fmt(multiCount);
  $("#fc-swarm").textContent = fmt(data.swarms.length);

  document.querySelectorAll("[data-filter]").forEach((btn) => {
    btn.setAttribute("aria-pressed", String(btn.dataset.filter === filterMode));
  });
  const activeBtn = document.querySelector('[data-filter-active="toggle"]');
  if (activeBtn) activeBtn.setAttribute("aria-pressed", String(activeOnly));
}

function render(force = false) {
  if (!lastData) return;
  const data = lastData;
  const sig = JSON.stringify([
    filterMode,
    activeOnly,
    searchQuery,
    data.summary,
    data.corps,
    data.swarms,
  ]);
  if (!force && sig === lastRenderedSig) {
    $("#updated-at").textContent = "更新于 " + formatClock(data.generated_ms);
    return;
  }
  lastRenderedSig = sig;
  renderHero(data);
  renderFilterCounts(data);

  const q = searchQuery.trim().toLowerCase();
  const hasAnything = data.corps.length > 0 || data.swarms.length > 0;
  $("#empty-global").hidden = hasAnything;

  const showSwarmsSection = hasAnything && (filterMode === "all" || filterMode === "swarm");
  const showCorpsSection = hasAnything && (filterMode === "all" || filterMode === "corps" || filterMode === "multi-corps");

  const swarmsSec = $("#swarms-section");
  const corpsSec = $("#corps-section");
  swarmsSec.hidden = !showSwarmsSection;
  corpsSec.hidden = !showCorpsSection;

  if (showSwarmsSection) {
    const sortedSwarms = data.swarms
      .filter((s) => {
        if (activeOnly && !isSwarmActive(s)) return false;
        const reportText = Array.isArray(s.reports)
          ? s.reports.map((r) => [r?.name, r?.task, r?.summary, ...(r?.risks || [])].join(" ")).join(" ")
          : "";
        return matchesSearch([
          s.name, s.session_id, s.root, s.goal, s.progress_summary,
          s.executor_model, s.controller?.owner, s.state, reportText, unitSearch(s.active_units),
        ], q);
      })
      .sort((a, b) => Number(isSwarmActive(b)) - Number(isSwarmActive(a)) || Number(b.updated_ms || 0) - Number(a.updated_ms || 0));

    $("#swarms-section-count").textContent = fmt(sortedSwarms.length);
    const grid = $("#swarms-grid");
    const empty = $("#swarms-empty");
    const frag = document.createDocumentFragment();
    for (const s of sortedSwarms) frag.appendChild(buildSwarmCard(s, data.coexistingRoots));
    grid.replaceChildren(frag);
    empty.hidden = sortedSwarms.length > 0;
    if (sortedSwarms.length === 0) {
      empty.textContent = q || activeOnly ? "当前筛选条件下没有匹配的纯蜂群看板。" : "暂无公开纯蜂群看板。";
    }
  }

  if (showCorpsSection) {
    const sortedCorps = data.corps
      .filter((c) => {
        if (filterMode === "multi-corps" && !isCorpsMulti(c, data.summary)) return false;
        if (activeOnly && !c.online) return false;
        return matchesSearch([
          c.corps_id, c.session_id, c.label, c.root, c.task, c.summary,
          c.commander_model, c.executor_model, c.status, unitSearch(c.units),
        ], q);
      })
      .sort((a, b) => Number(Boolean(b.online)) - Number(Boolean(a.online)) || Number(b.updated_ms || 0) - Number(a.updated_ms || 0));

    $("#corps-section-count").textContent = fmt(sortedCorps.length);
    const grid = $("#corps-grid");
    const empty = $("#corps-empty");
    const frag = document.createDocumentFragment();
    for (const c of sortedCorps) frag.appendChild(buildCorpsCard(c, data.summary, data.coexistingRoots));
    grid.replaceChildren(frag);
    empty.hidden = sortedCorps.length > 0;
    if (sortedCorps.length === 0) {
      empty.textContent = q || activeOnly || filterMode === "multi-corps"
        ? "当前筛选条件下没有匹配的军团 / 兵团。"
        : "暂无军团 / 兵团记录。";
    }
  }
}

function applyOverview(raw) {
  const next = normalizeOverview(raw);
  if (lastData) {
    if (next.revision != null && next.revision < lastRevision) return;
    if ((next.revision == null || next.revision === lastRevision) && next.generated_ms < lastGeneratedMs) return;
  }
  if (next.revision != null) lastRevision = next.revision;
  lastGeneratedMs = next.generated_ms;
  lastReceived = Date.now();
  lastData = next;
  httpOnline = true;
  const skipped = next.summary.omitted_records;
  showBanner(skipped ? "已跳过 " + fmt(skipped) + " 条异常记录，其余会话正常显示。" : "");
  updateConnectionBadge();

  // Prune stale expanded state for removed swarm sessions (F-54 state hygiene).
  const liveSwarmIds = new Set(next.swarms.map((s) => String(s?.session_id || "")));
  for (const id of expandedSwarms) {
    if (!liveSwarmIds.has(id)) expandedSwarms.delete(id);
  }
  render();
}

async function fetchOverview() {
  const res = await fetch("/api/overview", {
    signal: AbortSignal.timeout(15000),
    method: "GET",
    headers: {"X-Kiln-Token": token || ""},
  });
  if (res.status === 403) {
    stopAuth();
    throw new Error("连接凭据已失效，请重新打开终端中显示的完整只读总览地址。");
  }
  const json = await res.json();
  if (!res.ok || json.ok === false) {
    throw new Error(json.error || "获取只读总览失败");
  }
  return json;
}

function refresh(queue = false) {
  if (authFailed) return null;
  if (refreshPending) {
    if (queue) refreshQueued = true;
    return refreshPending;
  }
  const before = lastData;
  refreshPending = fetchOverview().then(raw => {
    if (!authFailed) applyOverview(raw);
  }).catch(err => {
    if (authFailed || lastData !== before) return;
    httpOnline = false;
    updateConnectionBadge();
    showBanner(err.message || "无法连接本机只读总览服务");
  }).finally(() => {
    refreshPending = null;
    if (refreshQueued && !authFailed) {
      refreshQueued = false;
      refresh();
    }
  });
  return refreshPending;
}

function handleEvent(msg) {
  if (!msg || typeof msg !== "object" || authFailed) return;
  const data = msg.snapshot || msg;
  if (Array.isArray(data.corps) || Array.isArray(data.swarms)) {
    applyOverview(data);
    return;
  }
  scheduleRefresh(120);
}

async function subscribeLoop() {
  let backoff = 200;
  for (;;) {
    if (authFailed) return;
    const startedAt = Date.now();
    let sawEvent = false;
    let delay = backoff;
    try {
      const res = await fetch("/api/overview/events", {
        method: "GET",
        headers: {"X-Kiln-Token": token || ""},
      });
      if (res.status === 403) {
        stopAuth();
        return;
      }
      if (!res.ok || !res.body) throw new Error("SSE HTTP " + res.status);
      sseOnline = true;
      updateConnectionBadge();
      if (sseChannel) sseChannel.postMessage({kind: "connection", online: true});
      scheduleRefresh(80);

      const reader = res.body.pipeThrough(new TextDecoderStream()).getReader();
      let pending = "";
      for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        pending += value.replace(/\r\n/g, "\n");
        const blocks = pending.split("\n\n");
        pending = blocks.pop() || "";
        for (const block of blocks) {
          const dataLines = block
            .split("\n")
            .filter((line) => line.startsWith("data:"))
            .map((line) => line.slice(5).trimStart());
          if (dataLines.length === 0) continue;
          let parsed;
          try {
            parsed = JSON.parse(dataLines.join("\n"));
          } catch {
            continue;
          }
          sawEvent = true;
          handleEvent(parsed);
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
      sseOnline = false;
      updateConnectionBadge();
      if (sseChannel) sseChannel.postMessage({kind: "connection", online: false});
      delay = Math.round(Math.max(backoff, 500) * (0.8 + Math.random() * 0.4));
      backoff = Math.min(Math.max(backoff, 500) * 2, 10000);
    }
    await new Promise((r) => setTimeout(r, delay));
  }
}

function subscribe() {
  if (navigator.locks && navigator.locks.request) {
    navigator.locks.request("kiln-overview-sse:" + location.host, () => subscribeLoop());
  } else {
    subscribeLoop();
  }
}

document.addEventListener("click", (ev) => {
  const btn = ev.target.closest("button");
  if (!btn) return;
  if (btn.dataset.action === "refresh") {
    refresh(true);
    return;
  }
  if (btn.dataset.filter) {
    filterMode = btn.dataset.filter;
    render();
    return;
  }
  if (btn.dataset.filterActive === "toggle") {
    activeOnly = !activeOnly;
    render();
  }
});

$("#search").addEventListener("input", (ev) => {
  searchQuery = ev.target.value;
  render();
});

document.addEventListener("keydown", (ev) => {
  const searchInput = $("#search");
  if (ev.key === "/" && document.activeElement !== searchInput) {
    ev.preventDefault();
    searchInput.focus();
  } else if (ev.key === "Escape" && document.activeElement === searchInput) {
    if (searchInput.value) {
      searchInput.value = "";
      searchQuery = "";
      render();
    } else {
      searchInput.blur();
    }
  }
});

hydrateStaticIcons();
updateConnectionBadge();
refresh();
subscribe();
pollTimer = setInterval(() => {
  updateConnectionBadge();
  if (!authFailed) refresh();
}, 3000);
