// Concatenated after ui/overview_render.js into /overview.js.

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
let lastCopiedText = "";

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
  renderFilterCounts(data, filterMode, activeOnly);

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
    reconcileCards(
      grid,
      sortedSwarms,
      (s) => "swarm:" + String(s.session_id || s.name || ""),
      (s) => JSON.stringify([s, Boolean(isSwarmActive(s) && s.root && data.coexistingRoots.has(s.root))]),
      (s) => buildSwarmCard(s, data.coexistingRoots, expandedSwarms)
    );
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
    reconcileCards(
      grid,
      sortedCorps,
      (c) => "corps:" + String(c.corps_id || "") + ":" + String(c.session_id || ""),
      (c) => JSON.stringify([c, isCorpsMulti(c, data.summary), Boolean(c.online && c.root && data.coexistingRoots.has(c.root))]),
      (c) => buildCorpsCard(c, data.summary, data.coexistingRoots)
    );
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

function copyTextToClipboard(text, btn) {
  lastCopiedText = String(text || "");
  if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
    navigator.clipboard.writeText(lastCopiedText).catch(() => {});
  }
  const labelNode = btn.querySelector(".copy-label");
  if (labelNode) labelNode.textContent = "已复制";
  btn.classList.add("copied");
  clearTimeout(btn._copyTimer);
  btn._copyTimer = setTimeout(() => {
    if (labelNode) labelNode.textContent = btn.dataset.defaultLabel || "复制 ID";
    btn.classList.remove("copied");
  }, 1500);
}

document.addEventListener("click", (ev) => {
  const btn = ev.target.closest("button");
  if (!btn) return;
  if (btn.dataset.action === "copy-id" || btn.dataset.action === "copy-cmd") {
    copyTextToClipboard(btn.dataset.copyText || "", btn);
    return;
  }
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
