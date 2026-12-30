"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const {chromium} = require("playwright");

function resolveBrowserExecutable() {
  if (process.env.CHROMIUM_BIN) return process.env.CHROMIUM_BIN;
  if (process.platform === "darwin") {
    for (const candidate of [
      "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
      "/Applications/Chromium.app/Contents/MacOS/Chromium",
      "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
    ]) {
      if (fs.existsSync(candidate)) return candidate;
    }
  }
  return undefined;
}

// Use a real embedded page and snapshot, controlling only the arrival order.
async function streamOrdering(browser) {
  const page = await browser.newPage();
  await page.addInitScript(() => {
    const request = window.fetch;
    window.fetch = (url, init) => url === "/api/events" ? new Promise(() => {}) : request(url, init);
    window.setInterval = () => 0;
  });
  await page.goto(process.env.DASHBOARD_URL);
  await page.waitForSelector("#title .state");
  const observed = await page.evaluate(async () => {
    const first = {...current(), status:"idle", revision:(current().revision || 0) + 10};
    const id = first.corps_id;
    const push = row => event({type:"state",corps_id:id,status:row.status,snapshot:row});
    const stream = e => event({corps_id:id,actor:id,...e});
    const list = row => new Response(JSON.stringify({root:row.root,corps:[row]}));
    const get = window.fetch;
    let release;
    window.fetch = (url, init) => url === "/api/corps"
      ? new Promise(resolve => { release = row => resolve(list(row)); }) : get(url,init);
    // Several transitions within the same millisecond and without new log rows.
    const paused = {...first, status:"paused", revision:first.revision + 1};
    const thinking = {...first, status:"thinking", revision:first.revision + 2};
    const initial = refresh();
    release(first);
    await initial;
    const pending = refresh();
    push(paused);
    release(first);
    await pending;
    const afterList = [document.querySelector("#title .state").textContent,
                       document.querySelector(".peer i.dot").title];
    push(thinking);
    push(paused);
    const afterEvent = current().status;
    push(thinking);
    stream({type:"text_delta",attempt:1,text:"discarded"});
    stream({type:"upstream_retry",payload:{attempt:1}});
    const cleared = !document.querySelector(".stream");
    stream({type:"text_delta",attempt:2,text:"valid"});
    const delta = document.querySelector(".stream p").textContent;
    const task = document.querySelector("#task");
    task.value = "do not carry this draft";
    document.querySelector("#urgent").checked = true;
    task.dispatchEvent(new Event("input", {bubbles:true}));
    let posted, finish;
    const addressedControls = {};
    const captured = window.fetch;
    window.fetch = (url, init) => {
      const body = init?.body && JSON.parse(init.body);
      if (body?.op === "send_msg") {
        posted = body;
        return new Promise(resolve => {finish = () => resolve(new Response("{}"));});
      }
      if (["control","switch_model","set_reasoning"].includes(body?.op)) {
        addressedControls[body.op] = body.target_session_id === first.session_id &&
          (body.op === "control" || body.expected_profile === first.routing.commander.profile);
        return new Promise(() => {}); // delayed past the replacement
      }
      return captured(url, init);
    };
    document.querySelector('[data-action="pause"]').click();
    for (const field of ["profile", "effort"])
      document.querySelector("#commander-" + field).dispatchEvent(new Event("change", {bubbles:true}));
    document.querySelector("#composer").requestSubmit();
    const later = refresh();
    release({...first,session_id:"replacement",revision:1});
    await later;
    push(thinking);
    const fresh = document.querySelector("#task");
    const clean = !fresh.value && !fresh.readOnly && !document.querySelector("#urgent").checked;
    fresh.value = "new session";
    fresh.dispatchEvent(new Event("input", {bubbles:true}));
    finish();
    await new Promise(r => setTimeout(r,0));
    const canPause = !document.querySelector('[data-action="pause"]').disabled;
    return {afterList,afterEvent,cleared,delta,replacement:current().session_id,clean,canPause,addressedControls,
            addressed:posted?.target_session_id === first.session_id,kept:fresh.value};
  });
  await page.close();
  assert.deepEqual(observed, {afterList:["已暂停","已暂停"],afterEvent:"thinking",
                              cleared:true,delta:"valid",replacement:"replacement",clean:true,canPause:true,
                              addressedControls:{control:true,switch_model:true,set_reasoning:true},
                              addressed:true,kept:"new session"});
}

async function authChannelAndStateHygiene(browser) {
  const ctx = await browser.newContext();
  try {
    const authed = await ctx.newPage();
    await authed.addInitScript(() => {
      const request = window.fetch;
      window.fetch = (url, init) => url === "/api/events" ? new Promise(() => {}) : request(url, init);
      window.setInterval = () => 0;
    });
    await authed.goto(process.env.DASHBOARD_URL);
    await authed.waitForSelector("#title .state");

    // F-23: Opening an unauthenticated tab (bare URL without #token) triggers 403 there,
    // but must NOT poison the healthy authenticated tab via BroadcastChannel.
    const bareUrl = process.env.DASHBOARD_URL.split("#")[0];
    const unauth = await ctx.newPage();
    await unauth.goto(bareUrl);
    await unauth.waitForFunction(() => authFailed === true);
    await authed.waitForTimeout(100);
    const afterUnauth = await authed.evaluate(() => {
      // Also test a forged auth_failed with a mismatched tokenHash.
      const ch = new BroadcastChannel("kiln-events:" + location.host);
      ch.postMessage({kind: "auth_failed", tokenHash: "deadbeef00000000"});
      ch.close();
      return {authFailed, liveText: document.querySelector("#live").textContent};
    });
    await authed.waitForTimeout(50);
    const stillHealthy = await authed.evaluate(() => ({authFailed, liveText: document.querySelector("#live").textContent}));
    assert.equal(afterUnauth.authFailed, false);
    assert.equal(stillHealthy.authFailed, false);
    assert.equal(stillHealthy.liveText, "已连接");
    await unauth.close();

    // F-45 & F-54: preserve lastLog during streaming, enforce monotonic turnId,
    // multi-approval reachability, and stale Map/Set pruning on refresh().
    const hygiene = await authed.evaluate(async () => {
      const snap = {...current(), status: "thinking", revision: (current().revision || 0) + 50};
      const id = snap.corps_id;
      corps = [snap];
      selected = id;
      render(true);
      // Seed lastLog and start an in-flight feed RPC so we can verify streaming does not clear lastLog.
      lastLog = {turns: [{seq: 1, ts_ms: Date.now(), task: "kept-task", full_task: "kept-task", summary: "kept-answer", full_text: "kept-answer"}]};
      lastLogKey = [id, snap.session_id, "tail_turns"].join(":");
      const origFetch = window.fetch;
      let releaseFeed;
      window.fetch = (url, init) => {
        if (url.startsWith("/api/corps/")) return new Promise(r => { releaseFeed = r; });
        return origFetch(url, init);
      };
      const inflight = feed({...snap, revision: snap.revision + 1});
      event({type: "text_delta", corps_id: id, turn_id: 2, attempt: 1, text: "turn2"});
      // Out-of-order older turn_id=1 must be ignored (F-54).
      event({type: "text_delta", corps_id: id, turn_id: 1, attempt: 1, text: "stale-turn1"});
      const duringInflightHtml = document.querySelector(".feed").textContent;
      releaseFeed(new Response(JSON.stringify(lastLog)));
      await inflight;

      // Multi-approval reachability after dismissing both approvals (F-54).
      const twoApprovals = [
        {approval_id: "ap_1", actor: id, tool_name: "shell", audit_reason: "r1", arguments: {}},
        {approval_id: "ap_2", actor: id, tool_name: "edit_file", audit_reason: "r2", arguments: {}},
      ];
      corps = [{...snap, pending_approvals: twoApprovals}];
      dismissed.add("ap_1");
      dismissed.add("ap_2");
      approvals(true);
      const firstOpen = activeDialog;
      approvals(true, true);
      const secondOpen = activeDialog;
      document.querySelector("#decision").close();

      // Stale Map/Set pruning on refresh() (F-54).
      events.set("ghost-corps", [{type: "x", label: "x", ts_ms: 1}]);
      deltas.set("ghost-corps", {turn_id: 1, attempt: 1, text: "x"});
      drafts.set("ghost-corps", {text: "x", urgent: false});
      dismissed.add("stale_ap");
      window.fetch = (url, init) => url === "/api/corps"
        ? Promise.resolve(new Response(JSON.stringify({root: snap.root, corps: [{...snap, pending_approvals: []}]})))
        : origFetch(url, init);
      await refresh();
      return {
        keptHistoryDuringStream: duringInflightHtml.includes("kept-answer"),
        streamKeptNewTurn: duringInflightHtml.includes("turn2") && !duringInflightHtml.includes("stale-turn1"),
        firstOpen,
        secondOpen,
        prunedEvents: !events.has("ghost-corps"),
        prunedDeltas: !deltas.has("ghost-corps"),
        prunedDrafts: !drafts.has("ghost-corps"),
        prunedDismissed: !dismissed.has("stale_ap"),
      };
    });
    assert.deepEqual(hygiene, {
      keptHistoryDuringStream: true,
      streamKeptNewTurn: true,
      firstOpen: "ap_1",
      secondOpen: "ap_2",
      prunedEvents: true,
      prunedDeltas: true,
      prunedDrafts: true,
      prunedDismissed: true,
    });

    // F-29: Unconfigured online corps (routing: {}, candidates: {commander:[], executor:[]})
    // must render "尚未配置模型" in detail, graph, inspect, and overview views without TypeError.
    const unconfigured = await authed.evaluate(async () => {
      const base = current();
      const emptyCorps = {
        ...base,
        corps_id: "unconf-corps",
        session_id: "unconf-session-1",
        online: true,
        status: "idle",
        routing: {},
        candidates: {commander: [], executor: []},
        active_units: [],
        last_units: [],
        pending_approvals: [],
        changes: [],
        territory: [],
      };
      const origFetch = window.fetch;
      window.fetch = (url, init) => {
        if (url === "/api/corps") {
          return Promise.resolve(new Response(JSON.stringify({root: emptyCorps.root, corps: [emptyCorps]})));
        }
        if (url.startsWith("/api/corps/")) {
          return Promise.resolve(new Response(JSON.stringify({turns: []})));
        }
        return origFetch(url, init);
      };
      selected = "unconf-corps";
      await refresh(true);
      const liveText = document.querySelector("#live").textContent;
      const topoText = document.querySelector("#topology").textContent;
      const cmdText = document.querySelector("#commander").textContent;
      const execText = document.querySelector("#executor").textContent;
      inspect(current());
      const detailText = document.querySelector("#detail").textContent;
      document.querySelector("#detail").close();
      select(null);
      const overviewText = document.querySelector("#view").textContent;
      return {
        liveText,
        topoHasPlaceholder: topoText.includes("尚未配置模型"),
        cmdHasPlaceholder: cmdText.includes("尚未配置模型"),
        execHasPlaceholder: execText.includes("尚未配置模型"),
        detailHasPlaceholder: detailText.includes("尚未配置模型"),
        overviewHasPlaceholder: overviewText.includes("尚未配置模型"),
      };
    });
    assert.deepEqual(unconfigured, {
      liveText: "已连接",
      topoHasPlaceholder: true,
      cmdHasPlaceholder: true,
      execHasPlaceholder: true,
      detailHasPlaceholder: true,
      overviewHasPlaceholder: true,
    });
  } finally {
    await ctx.close();
  }
}

async function approvalCardAndUnitStateLive(browser) {
  const page = await browser.newPage({viewport: {width: 1280, height: 900}});
  await page.addInitScript(() => {
    const request = window.fetch;
    window.fetch = (url, init) => url === "/api/events" ? new Promise(() => {}) : request(url, init);
    window.setInterval = () => 0;
  });
  await page.goto(process.env.DASHBOARD_URL);
  await page.waitForSelector("#title .state");
  const result = await page.evaluate(() => {
    const base = current();
    const id = base.corps_id;
    const unit = {
      name: "worker-a",
      actor: id + "/wave-01/worker-a",
      status: "thinking",
      started: true,
      task: "update foo",
      model: "mock-model",
      files: ["src/foo.cpp"],
    };
    const editApproval = {
      approval_id: "ap_edit_danger",
      actor: id,
      tool_name: "edit_file",
      audit_reason: "dangerous edit requires review",
      allow_whitelist: false,
      arguments: {
        path: "src/foo.cpp",
        delete: true,
        replace_all: true,
        old_str: "old line 1\nold line 2",
        new_str: "new line 1\nnew line 2",
      },
    };
    corps = [{...base, online: true, status: "awaiting_approval", active_units: [unit],
      pending_approvals: [editApproval]}];
    selected = id;
    dismissed.clear();
    render(true);
    const d = document.querySelector("#decision");
    const delLines = [...d.querySelectorAll(".edit-diff .diff-del")].map(el => el.textContent);
    const addLines = [...d.querySelectorAll(".edit-diff .diff-add")].map(el => el.textContent);
    const hasDeleteBadge = Boolean(d.querySelector(".badge.danger")?.textContent.includes("删除文件"));
    const hasReplaceBadge = Boolean(d.querySelector(".badge.warning")?.textContent.includes("整文件替换"));
    const wlBtn = d.querySelector('[data-verdict="allow_and_whitelist"]');
    const wlDisabled = Boolean(wlBtn && wlBtn.disabled && wlBtn.dataset.locked === "1");
    d.close();

    // Positive control: allow_whitelist omitted keeps whitelist button enabled.
    const {allow_whitelist: _, ...defaultApproval} = editApproval;
    corps = [{...base, online: true, status: "awaiting_approval", active_units: [unit],
      pending_approvals: [{...defaultApproval, approval_id: "ap_edit_ok"}]}];
    approvals(true);
    const wlEnabledWhenAllowed = !d.querySelector('[data-verdict="allow_and_whitelist"]').disabled;
    d.close();

    // Live unit_state updates #topology without full snapshot refresh.
    corps = [{...base, online: true, status: "thinking", active_units: [unit], pending_approvals: []}];
    render(true);
    event({type: "unit_state", corps_id: id, actor: unit.actor, status: "tool_running",
      phase: "tool", tool: "edit_file", path: "src/foo.cpp", output_tokens: 420, tok_s: 35, cache_pct: 80});
    const liveTool = document.querySelector("#topology .unit-live")?.textContent || "";
    event({type: "unit_state", corps_id: id, actor: unit.actor, phase: "retrying", retry_sec: 5});
    const retryEl = document.querySelector("#topology .unit-live.retry");
    const liveRetry = retryEl ? retryEl.textContent : "";
    // Unknown actor must be ignored safely.
    event({type: "unit_state", corps_id: id, actor: "nonexistent/worker", status: "error", tool: "bad"});
    const stillRetry = document.querySelector("#topology .unit-live.retry")?.textContent || "";
    event({type: "unit_state", corps_id: id, actor: unit.actor, status: "done", retry_sec: 0});
    const clearedOnDone = !document.querySelector("#topology .unit-live");
    return {delLines, addLines, hasDeleteBadge, hasReplaceBadge, wlDisabled, wlEnabledWhenAllowed,
      liveTool, liveRetry, stillRetry, clearedOnDone};
  });
  await page.close();
  assert.deepEqual(result.delLines, ["- old line 1", "- old line 2"]);
  assert.deepEqual(result.addLines, ["+ new line 1", "+ new line 2"]);
  assert.equal(result.hasDeleteBadge, true);
  assert.equal(result.hasReplaceBadge, true);
  assert.equal(result.wlDisabled, true);
  assert.equal(result.wlEnabledWhenAllowed, true);
  assert.match(result.liveTool, /edit_file · src\/foo\.cpp/);
  assert.match(result.liveTool, /↓420/);
  assert.match(result.liveTool, /~35 tok\/s/);
  assert.match(result.liveTool, /缓存 80%/);
  assert.match(result.liveRetry, /重试倒计时 5s/);
  assert.equal(result.stillRetry, result.liveRetry);
  assert.equal(result.clearedOnDone, true);
}

async function run() {
  const errors = [];
  const browser = await chromium.launch({
    executablePath: resolveBrowserExecutable(),
    args: ["--disable-dev-shm-usage"]
  });
  try {
    await streamOrdering(browser);
    await authChannelAndStateHygiene(browser);
    await approvalCardAndUnitStateLive(browser);
    const page = await browser.newPage({viewport: {width: 1450, height: 960}});
    page.setDefaultTimeout(5000);
    page.on("pageerror", error => errors.push(error.message));
    page.on("console", msg => { if (msg.type() === "error") errors.push(msg.text()); });
    page.on("dialog", dialog => dialog.accept());
    const $ = locator => page.locator(locator).first();
    const click = locator => $(locator).click();
    const ready = text => page.getByText(text,{exact:true}).first().waitFor();
    const shot = async name => {
      if (process.env.KILNCODE_SHOTS) {
        await page.mouse.move(1,1);
        await page.evaluate(() => document.fonts.ready);
        await page.screenshot({path:path.join(process.env.KILNCODE_SHOTS,name+".png"),animations:"disabled"});
      }
    };
    await page.goto(process.env.DASHBOARD_URL,{waitUntil:"domcontentloaded"});
    await click('[data-peer="iron-fox"]');
    await ready("builder");
    await ready("更新项目版本号，并检查发布前的准备工作。");
    await shot("corps");
    assert.equal(await page.locator("[data-unit]").count(), 3);
    const multiWave = await page.evaluate(() => {
      const c = current(), unit = c.active_units[0];
      const preview = document.createElement("div");
      preview.innerHTML = graph({...c, active_units:[{...unit, status:"assigned", started:false}],
        last_units:[{...unit, status:"not_started", started:false}]});
      return [preview.querySelectorAll("[data-unit]").length,
              preview.textContent.includes("未启动"), preview.querySelector(".hrow code").textContent];
    });
    assert.deepEqual(multiWave, [2, true, "0 / 4"]);
    await click('[data-unit="0"]');
    await ready("构建命令行程序");
    await click('[data-action="close"]');
    await click('[data-tab="journal"]');
    await click("details summary");
    await page.getByText("+1.0.0",{exact:true}).waitFor();
    // Open <details> diff must stay expanded across forced journal re-renders.
    const diffStillOpen = await page.evaluate(async () => {
      lastFeed = "";
      await feed(current(), true);
      const d = document.querySelector(".feed details[data-diff-key]");
      return Boolean(d && d.open);
    });
    assert.equal(diffStillOpen, true, "open journal diff details must stay open across status refresh");
    await page.emulateMedia({colorScheme: "dark"});
    const darkBase = await page.evaluate(() => getComputedStyle(document.documentElement).backgroundColor);
    assert.notEqual(darkBase, "rgb(246, 247, 249)", "dashboard dark mode must override light background");
    await page.emulateMedia({colorScheme: "light"});
    await click('[data-tab="board"]');
    await ready("单元测试与发布清单需同时通过。");
    await click('[data-tab="tail_turns"]');
    await $("#task").fill("留在草稿中");
    assert.match(await $('#commander-profile option[value="pair"]').textContent(), /two/);
    await $("#commander-profile").selectOption("pair");
    await page.waitForFunction(() => document.querySelector("#commander-effort").options.length===2);
    await $("#commander-effort").selectOption("max");
    await page.waitForFunction(() => !document.querySelector("#commander-effort").disabled);
    await $("#commander-profile").selectOption("locked");
    await page.waitForFunction(() => document.querySelector("#commander-effort").disabled);
    assert.equal(await $("#commander-effort").inputValue(), "high");
    await $("#commander-profile").selectOption("fast");
    await page.waitForFunction(() => document.querySelector("#commander-effort").value==="");
    assert(await $("#commander-effort").isDisabled());
    await $("#commander-profile").selectOption("flash");
    await page.waitForFunction(() => document.querySelector("#commander-effort").options.length===4);
    assert.equal(await $("#task").inputValue(), "留在草稿中");
    await click('[data-peer="review"]');
    await $("#task").fill("请检查当前发布分支");
    await click("#composer button");
    await ready("需要你裁决");
    await shot("approval");
    await click('[data-verdict="allow_once"]');
    await ready("已收到任务");
    await click('[data-peer="red-hawk"]');
    await click('[data-action="resume-history"]');
    await click('[data-action="shutdown"]');
    await ready("续接兵团");
    await click('[data-action="overview"]');
    await shot("overview");
    await click('.peer[data-peer="iron-fox"]');
    await click('[data-action="overview"]');
    await $(".tiles").waitFor();
    await click('.peer[data-peer="iron-fox"]');
    assert.equal(await $("#task").inputValue(), "留在草稿中");
    await page.setViewportSize({width:390,height:844});
    await shot("phone");
    assert(await page.evaluate(() => document.body.scrollWidth <= innerWidth));
    await click('[data-action="show-rail"]');
    await $("#filter").fill("ci-run");
    assert.equal(await page.locator(".peer").count(),1);
    assert.deepEqual(errors,[]);
  } finally {
    await browser.close();
  }
}
run().catch(error => { console.error(error); process.exitCode=1; });
