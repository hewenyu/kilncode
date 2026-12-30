"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const http = require("node:http");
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

function parseOverviewUrl() {
  const raw = process.env.OVERVIEW_URL;
  assert.ok(raw, "OVERVIEW_URL environment variable is required");
  const u = new URL(raw);
  const token = u.hash.slice(1);
  assert.ok(token.length >= 16, "OVERVIEW_URL must contain #token fragment");
  return {
    fullUrl: raw,
    bareUrl: `${u.origin}${u.pathname}${u.search}`,
    origin: u.origin,
    hostname: u.hostname,
    port: Number(u.port || 80),
    token,
  };
}

function httpGetJson(target, reqPath) {
  return new Promise((resolve, reject) => {
    const req = http.request({
      hostname: target.hostname,
      port: target.port,
      path: reqPath,
      method: "GET",
      headers: {"X-Kiln-Token": target.token},
    }, (res) => {
      let body = "";
      res.setEncoding("utf8");
      res.on("data", (chunk) => { body += chunk; });
      res.on("end", () => {
        try {
          resolve({status: res.statusCode, headers: res.headers, json: JSON.parse(body)});
        } catch (err) {
          reject(new Error(`invalid JSON from ${reqPath} (HTTP ${res.statusCode}): ${body}`));
        }
      });
    });
    req.on("error", reject);
    req.end();
  });
}

async function authChannelAndHygiene(browser, target) {
  const ctx = await browser.newContext();
  try {
    const authed = await ctx.newPage();
    await authed.addInitScript(() => {
      const origFetch = window.fetch;
      window.fetch = (url, init) => url === "/api/overview/events"
        ? new Promise(() => {}) : origFetch(url, init);
      window.setInterval = () => 0;
    });
    await authed.goto(target.fullUrl, {waitUntil: "domcontentloaded"});
    await authed.waitForFunction(() => lastData !== null);

    // Token hash must be scrubbed from URL and stored only in isolated overview sessionStorage key.
    const tokenHygiene = await authed.evaluate((expectedToken) => ({
      hash: location.hash,
      overviewToken: sessionStorage.getItem("kiln-overview-token"),
      uiToken: sessionStorage.getItem("kiln-token"),
      matched: sessionStorage.getItem("kiln-overview-token") === expectedToken,
    }), target.token);
    assert.deepEqual(tokenHygiene, {
      hash: "",
      overviewToken: target.token,
      uiToken: null,
      matched: true,
    });

    // F-23: Opening an unauthenticated tab without #token triggers 403 there,
    // but must NOT poison the healthy authenticated tab via BroadcastChannel.
    const unauth = await ctx.newPage();
    await unauth.goto(target.bareUrl, {waitUntil: "domcontentloaded"});
    await unauth.waitForFunction(() => authFailed === true);
    await authed.waitForTimeout(120);

    const afterUnauth = await authed.evaluate(() => {
      // Forged auth_failed on overview BroadcastChannel with mismatched tokenHash must be ignored.
      const ch = new BroadcastChannel("kiln-overview-events:" + location.host);
      ch.postMessage({kind: "auth_failed", tokenHash: "deadbeef00000000"});
      ch.postMessage({kind: "auth_failed", tokenHash: ""});
      ch.close();
      return {authFailed, httpOnline};
    });
    await authed.waitForTimeout(60);
    const stillHealthy = await authed.evaluate(() => ({
      authFailed,
      httpOnline,
      liveText: document.querySelector("#live-text").textContent,
    }));
    assert.equal(afterUnauth.authFailed, false);
    assert.equal(stillHealthy.authFailed, false);
    assert.equal(stillHealthy.httpOnline, true);
    assert.notEqual(stillHealthy.liveText, "凭据失效");
    await unauth.close();

    // F-54 state hygiene & monotonic SSE snapshot guard.
    const hygiene = await authed.evaluate(async () => {
      expandedSwarms.add("ghost-removed-swarm-id");
      await refresh();
      const prunedGhost = !expandedSwarms.has("ghost-removed-swarm-id");

      const baseRev = Math.max(10, Number(lastData.revision || 0) + 10);
      const newer = {
        ...lastData,
        revision: baseRev + 1,
        generated_ms: Date.now() + 5000,
        summary: {...lastData.summary, active_swarms: 7},
      };
      const stale = {
        ...lastData,
        revision: baseRev,
        generated_ms: Date.now(),
        summary: {...lastData.summary, active_swarms: 1},
      };
      handleEvent({type: "overview_update", snapshot: newer});
      const afterNewer = document.querySelector("#count-active-swarms").textContent;
      handleEvent({type: "overview_update", snapshot: stale});
      const afterStale = document.querySelector("#count-active-swarms").textContent;
      return {prunedGhost, afterNewer, afterStale};
    });
    assert.deepEqual(hygiene, {
      prunedGhost: true,
      afterNewer: "7",
      afterStale: "7",
    });
    // Hold a snapshot across repeated refresh requests. An SSE update must survive
    // the older HTTP response and the UI must expose incomplete snapshots.
    const observations = await authed.evaluate(async () => {
      const current = lastData;
      const frame = (revision, count) => ({
        ...current, revision, generated_ms: current.generated_ms + revision,
        summary: {...current.summary, active_swarms: count, omitted_records: 1},
        swarms: [{name: "pending", state: "running", active_workers: 1, session_id: "open-1",
          active_units: [{name: "api-worker", status: "running", wave_index: 3, task: "validate",
            tool: "edit_file", path: "src/unique-path.py"}]}],
        corps: [{corps_id: "waves", units_omitted: 2, active_workers: 1, units: [
          {name: "tester", status: "running", wave_index: 2, active: true, unit_id: "a-2"},
          {name: "tester", status: "done", wave_index: 1, active: false, unit_id: "a-1"},
        ]}],
      });
      const rev = current.revision + 100;
      let unblock;
      const pending = new Promise(resolve => { unblock = resolve; });
      let calls = 0;
      window.fetch = async () => {
        calls++;
        await pending;
        return {ok: true, status: 200, json: async () => frame(rev, 2)};
      };
      const requests = [refresh(), refresh(), refresh()];
      const inFlight = calls;
      handleEvent({snapshot: frame(rev + 1, 3)});
      unblock();
      await Promise.all(requests);
      const selector = s => document.querySelector(s)?.textContent || "";
      const swarm = selector(".swarm-card");
      const corps = selector(".corps-card");
      const count = selector("#count-active-swarms");
      const banner = selector("#banner");
      const search = document.querySelector("#search");
      search.value = "unique-path";
      search.dispatchEvent(new Event("input"));
      const matches = document.querySelectorAll(".swarm-card").length;
      search.value = "";
      search.dispatchEvent(new Event("input"));
      handleEvent({snapshot: {...frame(rev + 2, 1), summary: {omitted_records: 0}}});
      const cleared = document.querySelector("#banner").hidden;
      window.fetch = async () => { throw new Error("connection unavailable"); };
      sseOnline = true;
      await refresh();
      const state = selector("#live-text");
      return {inFlight, count, matches, cleared, visible: swarm.includes("api-worker") &&
          swarm.includes("edit_file") && swarm.includes("unique-path"),
        waves: corps.includes("第 1 波") && corps.includes("第 2 波") && corps.includes("另有 2"),
        omitted: banner.includes("1") && banner.includes("记录"), stale: state.includes("延迟")};
    });
    assert.deepEqual(observations, {
      inFlight: 1, count: "3", matches: 1, cleared: true, visible: true,
      waves: true, omitted: true, stale: true,
    });

    // F-68: An SSE overview_update arriving while a GET /api/overview is in flight
    // must queue a follow-up refresh in .finally() instead of being dropped.
    const queued = await authed.evaluate(async () => {
      const base = lastData;
      const baseRev = Number(base.revision || 0) + 200;
      let releaseFirst;
      let fetchCalls = 0;
      window.fetch = async () => {
        const n = ++fetchCalls;
        if (n === 1) {
          await new Promise(resolve => { releaseFirst = resolve; });
          return {
            ok: true,
            status: 200,
            json: async () => ({
              ...base,
              revision: baseRev + 1,
              generated_ms: base.generated_ms + 1000,
              summary: {...base.summary, active_swarms: 4},
            }),
          };
        }
        return {
          ok: true,
          status: 200,
          json: async () => ({
            ...base,
            revision: baseRev + 2,
            generated_ms: base.generated_ms + 2000,
            summary: {...base.summary, active_swarms: 9},
          }),
        };
      };
      const first = refresh();
      // Simulate SSE overview_update push arriving mid-GET.
      handleEvent({type: "overview_update", revision: baseRev + 2, ts_ms: Date.now()});
      await new Promise(r => setTimeout(r, 180));
      releaseFirst();
      await first;
      await new Promise(r => setTimeout(r, 50));
      if (refreshPending) await refreshPending;
      return {
        fetchCalls,
        activeSwarms: document.querySelector("#count-active-swarms").textContent,
      };
    });
    assert.deepEqual(queued, {fetchCalls: 2, activeSwarms: "9"});

    // Keyed DOM reconciliation: unchanged cards preserve exact DOM node identity (===)
    // across live refreshes while modified sibling cards update in place.
    const keyed = await authed.evaluate(() => {
      const rev = Math.max(500, Number(lastData.revision || 0) + 500);
      const makeSnap = (r, secondTask) => ({
        ...lastData,
        revision: r,
        generated_ms: Date.now() + r,
        swarms: [
          {name: "keep-swarm", session_id: "sw-keep", state: "running", active: true, active_workers: 1, goal: "stay stable"},
          {name: "edit-swarm", session_id: "sw-edit", state: "running", active: true, active_workers: 1, goal: secondTask},
        ],
        corps: [
          {corps_id: "keep-corps", session_id: "cp-keep", online: true, status: "idle", task: "unchanged"},
          {corps_id: "edit-corps", session_id: "cp-edit", online: true, status: "thinking", task: secondTask},
        ],
      });
      handleEvent({type: "overview_update", snapshot: makeSnap(rev, "task-v1")});
      const swKeepBefore = document.querySelector('[data-swarm-id="sw-keep"]');
      const swEditBefore = document.querySelector('[data-swarm-id="sw-edit"]');
      const cpKeepBefore = document.querySelector('[data-corps-id="keep-corps"]');
      const cpEditBefore = document.querySelector('[data-corps-id="edit-corps"]');
      handleEvent({type: "overview_update", snapshot: makeSnap(rev + 1, "task-v2")});
      const swKeepAfter = document.querySelector('[data-swarm-id="sw-keep"]');
      const swEditAfter = document.querySelector('[data-swarm-id="sw-edit"]');
      const cpKeepAfter = document.querySelector('[data-corps-id="keep-corps"]');
      const cpEditAfter = document.querySelector('[data-corps-id="edit-corps"]');
      return {
        swarmKeptIdentity: swKeepBefore === swKeepAfter,
        swarmUpdatedText: swEditAfter.textContent.includes("task-v2") && swEditBefore !== swEditAfter,
        corpsKeptIdentity: cpKeepBefore === cpKeepAfter,
        corpsUpdatedText: cpEditAfter.textContent.includes("task-v2") && cpEditBefore !== cpEditAfter,
      };
    });
    assert.deepEqual(keyed, {
      swarmKeptIdentity: true,
      swarmUpdatedText: true,
      corpsKeptIdentity: true,
      corpsUpdatedText: true,
    });
  } finally {
    await ctx.close();
  }
}

async function run() {
  const target = parseOverviewUrl();
  const initialRes = await httpGetJson(target, "/api/overview");
  assert.equal(initialRes.status, 200, "GET /api/overview must return 200");
  assert.equal(initialRes.headers["cache-control"], "no-store");
  const snapshot = initialRes.json;
  assert.ok(snapshot && snapshot.summary && Array.isArray(snapshot.corps) && Array.isArray(snapshot.swarms));

  const consoleErrors = [];
  const pageErrors = [];
  const observedRequests = [];
  let recordRequests = true;

  const browser = await chromium.launch({
    executablePath: resolveBrowserExecutable(),
    args: ["--disable-dev-shm-usage"],
  });
  try {
    await authChannelAndHygiene(browser, target);

    const page = await browser.newPage({viewport: {width: 1440, height: 900}});
    page.setDefaultTimeout(8000);
    page.on("pageerror", (err) => pageErrors.push(err.message));
    page.on("console", (msg) => {
      if (msg.type() === "error" && recordRequests) consoleErrors.push(msg.text());
    });
    page.on("request", (req) => {
      if (recordRequests) observedRequests.push({method: req.method(), url: req.url()});
    });

    await page.goto(target.fullUrl, {waitUntil: "domcontentloaded"});
    await page.waitForFunction(() => lastData !== null && document.querySelector("#updated-at").textContent.startsWith("更新于 "));
    await page.waitForFunction(() => document.querySelector("#live-text").textContent === "实时推送");

    // 1. Negative controls: strict read-only DOM guarantee.
    const domAudit = await page.evaluate(() => {
      const forbiddenTags = document.querySelectorAll("form, textarea, select").length;
      const forbiddenActionNames = new Set([
        "pause", "resume", "abort_tool", "shutdown", "resolve_approval",
        "resume-history", "send_msg", "switch_model", "set_reasoning",
        "approve", "reject", "stop", "close", "takeover", "dispatch",
      ]);
      const forbiddenTextRe = /(暂停|继续|中止|关闭兵团|续接兵团|发送|放行|拒绝|裁决|接管|派发|执行命令)/;
      const badButtons = [];
      for (const btn of document.querySelectorAll("button, [data-action]")) {
        const act = btn.dataset.action || "";
        const txt = (btn.textContent || "").trim();
        if (forbiddenActionNames.has(act) || forbiddenTextRe.test(txt)) {
          badButtons.push({act, txt});
        }
      }
      return {
        forbiddenTags,
        badButtons,
        readonlyPill: document.querySelector("#readonly-badge")?.textContent?.trim() || "",
        hash: location.hash,
      };
    });
    assert.equal(domAudit.forbiddenTags, 0, "overview DOM must contain zero form, textarea, or select elements");
    assert.deepEqual(domAudit.badButtons, [], "overview DOM must contain zero write/CLI control buttons");
    assert.match(domAudit.readonlyPill, /只读视图.*无写控制/);
    assert.equal(domAudit.hash, "", "URL #token fragment must be scrubbed");

    // 1b. Read-only copy button updates label to 已复制 and captures target ID cleanly.
    const firstCopyBtn = page.locator('[data-action="copy-id"]').first();
    if (await firstCopyBtn.count() > 0) {
      const expectedCopy = await firstCopyBtn.getAttribute("data-copy-text");
      await firstCopyBtn.click();
      await page.waitForFunction(() => document.querySelector('[data-action="copy-id"] .copy-label')?.textContent === "已复制");
      const copiedVal = await page.evaluate(() => lastCopiedText);
      assert.equal(copiedVal, expectedCopy);
    }

    // 2. Hero Strip counts & Mode Distribution badges.
    const s = snapshot.summary;
    const hero = await page.evaluate(() => ({
      activeCorps: document.querySelector("#count-active-corps").textContent.trim(),
      activeSwarms: document.querySelector("#count-active-swarms").textContent.trim(),
      runningSwarms: document.querySelector("#count-running-swarms").textContent.trim(),
      openSwarms: document.querySelector("#count-open-swarms").textContent.trim(),
      archivedSwarms: document.querySelector("#count-archived-swarms").textContent.trim(),
      activeWorkers: document.querySelector("#count-active-workers").textContent.trim(),
      activeProjects: document.querySelector("#count-active-projects").textContent.trim(),
      corpsBadge: document.querySelector('[data-mode-badge="corps"]').dataset.active,
      multiBadge: document.querySelector('[data-mode-badge="multi-corps"]').dataset.active,
      swarmBadge: document.querySelector('[data-mode-badge="pure-swarm"]').dataset.active,
      coexistBadge: document.querySelector('[data-mode-badge="coexisting"]').dataset.active,
      coexistHeroText: document.querySelector("#hero-coexist-chip").textContent.trim(),
    }));
    assert.equal(hero.activeCorps, String(s.active_corps));
    assert.equal(hero.activeSwarms, String(s.active_swarms));
    assert.equal(hero.runningSwarms, String(s.running_swarms));
    assert.equal(hero.openSwarms, String(s.open_swarms));
    assert.equal(hero.archivedSwarms, String(s.stopped_swarms + s.closed_swarms));
    assert.equal(hero.activeWorkers, String(s.active_corps_workers + s.active_swarm_workers));
    assert.equal(hero.activeProjects, String(s.active_projects));
    assert.equal(hero.corpsBadge, String(Boolean(s.modes.corps_active)));
    assert.equal(hero.multiBadge, String(Boolean(s.modes.multi_corps_active)));
    assert.equal(hero.swarmBadge, String(Boolean(s.modes.commanderless_swarm_active)));
    assert.equal(hero.coexistBadge, String(s.coexisting_projects > 0));
    assert.match(hero.coexistHeroText, new RegExp(`同仓共存\\s+${s.coexisting_projects}`));

    if (process.env.OVERVIEW_REQUIRE_ALL_MODES !== "0") {
      assert.equal(hero.corpsBadge, "true", "expected 默认/兵团模式 active");
      assert.equal(hero.multiBadge, "true", "expected 多战团协作 active");
      assert.equal(hero.swarmBadge, "true", "expected 纯蜂群·无指挥官 active");
      assert.equal(hero.coexistBadge, "true", "expected 同仓共存 active");
      assert.ok(await page.locator('[data-coexisting="true"]').count() >= 2,
        "expected 同仓共存 badge on coexisting swarm and corps cards");
    }

    // 3. Public pure swarm boards & expandable concise structured reports (including preserved failure reasons/risks).
    assert.equal(await page.locator("[data-swarm-id]").count(), snapshot.swarms.length);
    for (const sw of snapshot.swarms) {
      const card = page.locator(`[data-swarm-id="${sw.session_id}"]`);
      const hasBadge = (await card.locator('[data-coexisting="true"]').count()) > 0;
      const expectedCoexist = Boolean(sw.coexisting);
      assert.equal(hasBadge, expectedCoexist,
        `swarm ${sw.name} (${sw.state}) coexistence badge mismatch: expected ${expectedCoexist}, got ${hasBadge}`);
      if (!sw.active) {
        assert.equal(hasBadge, false, `inactive swarm ${sw.name} (${sw.state}) must not show 同仓共存`);
      }
    }
    const swarmWithReports = snapshot.swarms.find((item) => Array.isArray(item.reports) && item.reports.length > 0);
    if (swarmWithReports) {
      const card = page.locator(`[data-swarm-id="${swarmWithReports.session_id}"]`);
      const summaryToggle = card.locator("details.reports-details > summary");
      await summaryToggle.click();
      await card.locator("details.reports-details[open]").waitFor();
      const reportText = await card.locator(".reports-list").textContent();
      for (const rep of swarmWithReports.reports) {
        if (rep.name) assert.ok(reportText.includes(rep.name), `missing report name ${rep.name}`);
        if (rep.summary) assert.ok(reportText.includes(rep.summary), `missing report summary`);
        for (const risk of (rep.risks || [])) {
          assert.ok(reportText.includes(risk), `missing preserved failure/risk: ${risk}`);
        }
      }
    }

    // 4. Corps / Commander live activity & read-only approval notice.
    assert.equal(await page.locator("[data-corps-id]").count(), snapshot.corps.length);
    for (const c of snapshot.corps) {
      const card = page.locator(`[data-corps-id="${c.corps_id}"]`);
      const hasBadge = (await card.locator('[data-coexisting="true"]').count()) > 0;
      const expectedCoexist = Boolean(c.coexisting);
      assert.equal(hasBadge, expectedCoexist,
        `corps ${c.corps_id} coexistence badge mismatch: expected ${expectedCoexist}, got ${hasBadge}`);
      if (!c.online) {
        assert.equal(hasBadge, false, `offline corps ${c.corps_id} must not show 同仓共存`);
      }
    }
    const approvalCorps = snapshot.corps.find((c) => Number(c.pending_approvals_count || 0) > 0);
    if (approvalCorps) {
      const card = page.locator(`[data-corps-id="${approvalCorps.corps_id}"]`);
      const notice = card.locator(".readonly-alert.waiting");
      await notice.waitFor();
      const noticeText = await notice.textContent();
      assert.match(noticeText, /待审批/);
      assert.match(noticeText, /kilncode ui/);
      assert.equal(await notice.locator("button").count(), 0, "approval notice must be strictly read-only");
    }

    // Save desktop full-window screenshot before filtering/narrowing.
    const shotPath = process.env.OVERVIEW_SCREENSHOT_PATH || process.env.OVERVIEW_SCREENSHOT;
    if (shotPath) {
      await page.mouse.move(1, 1);
      await page.evaluate(() => document.fonts.ready);
      await page.screenshot({path: shotPath, fullPage: true, animations: "disabled"});
    } else if (process.env.KILNCODE_SHOTS) {
      await page.mouse.move(1, 1);
      await page.evaluate(() => document.fonts.ready);
      await page.screenshot({
        path: path.join(process.env.KILNCODE_SHOTS, "overview-desktop.png"),
        fullPage: true,
        animations: "disabled",
      });
    }

    // 5. Client-side-only filters & search (must emit zero extra mutations / network calls).
    const reqCountBeforeFilter = observedRequests.length;
    await page.locator('[data-filter="swarm"]').click();
    assert.equal(await page.locator("#swarms-section").isVisible(), true);
    assert.equal(await page.locator("#corps-section").isVisible(), false);

    await page.locator('[data-filter="multi-corps"]').click();
    assert.equal(await page.locator("#corps-section").isVisible(), true);
    assert.equal(await page.locator("#swarms-section").isVisible(), false);

    await page.locator('[data-filter="all"]').click();
    await page.locator('[data-filter-active="toggle"]').click();
    const activeSwarmCount = snapshot.swarms.filter((x) => x.active || x.state === "open" || x.state === "running").length;
    const activeCorpsCount = snapshot.corps.filter((x) => x.online).length;
    assert.equal(await page.locator("[data-swarm-id]").count(), activeSwarmCount);
    assert.equal(await page.locator("[data-corps-id]").count(), activeCorpsCount);
    await page.locator('[data-filter-active="toggle"]').click();

    const searchSample = snapshot.swarms[0]?.session_id || snapshot.corps[0]?.corps_id || "";
    if (searchSample) {
      await page.locator("#search").fill(searchSample);
      const visibleTotal = await page.locator("[data-swarm-id], [data-corps-id]").count();
      assert.ok(visibleTotal >= 1, "search should match target card");
      await page.locator("#search").press("Escape");
      assert.equal(await page.locator("#search").inputValue(), "");
    }
    const postFilterReqs = observedRequests.slice(reqCountBeforeFilter);
    assert.ok(postFilterReqs.every((r) => r.method === "GET"), "all background requests during filter must remain GET");

    // 6. Real live SSE update check (when harness provides OVERVIEW_SSE_READY_FILE + OVERVIEW_SSE_EXPECT_TEXT).
    if (process.env.OVERVIEW_SSE_READY_FILE && process.env.OVERVIEW_SSE_EXPECT_TEXT) {
      await page.evaluate(() => {
        if (pollTimer != null) { clearInterval(pollTimer); pollTimer = null; }
      });
      fs.writeFileSync(process.env.OVERVIEW_SSE_READY_FILE, "ready\n", "utf8");
      await page.getByText(process.env.OVERVIEW_SSE_EXPECT_TEXT).first().waitFor({timeout: 8000});
    }

    // 7. Narrow viewport 390x844 responsive check + dark-mode colorScheme verification.
    await page.emulateMedia({colorScheme: "dark"});
    const darkBg = await page.evaluate(() => getComputedStyle(document.documentElement).backgroundColor);
    assert.notEqual(darkBg, "rgb(245, 247, 250)", "dark mode must override light base background");
    await page.emulateMedia({colorScheme: "light"});

    await page.setViewportSize({width: 390, height: 844});
    const overflow = await page.evaluate(() => ({
      docScroll: document.documentElement.scrollWidth,
      bodyScroll: document.body.scrollWidth,
      innerWidth: window.innerWidth,
    }));
    assert.ok(
      overflow.docScroll <= overflow.innerWidth && overflow.bodyScroll <= overflow.innerWidth,
      `horizontal overflow at 390x844: ${JSON.stringify(overflow)}`
    );
    if (process.env.KILNCODE_SHOTS) {
      await page.screenshot({
        path: path.join(process.env.KILNCODE_SHOTS, "overview-mobile.png"),
        fullPage: true,
        animations: "disabled",
      });
    }

    // Verify 100% GET requests and zero pageerror / console.error across the entire normal user session.
    const nonGet = observedRequests.filter((r) => r.method !== "GET");
    assert.deepEqual(nonGet, [], `unexpected non-GET requests: ${JSON.stringify(nonGet)}`);
    assert.deepEqual(consoleErrors, [], `unexpected console errors: ${JSON.stringify(consoleErrors)}`);
    assert.deepEqual(pageErrors, [], `unexpected page errors: ${JSON.stringify(pageErrors)}`);

    // 8. Explicit negative control: in-page POST/PUT/DELETE with valid token MUST return 405 and mutate nothing.
    recordRequests = false;
    const beforeMutation = await httpGetJson(target, "/api/overview");
    const targetCorpsId = process.env.OVERVIEW_CORPS_ID || beforeMutation.json.corps[0]?.corps_id || "iron-fox";
    const beforeCorps = beforeMutation.json.corps.find((c) => c.corps_id === targetCorpsId);
    const mutationProbe = await page.evaluate(async ({corpsId, tok}) => {
      const hdrs = {"X-Kiln-Token": tok, "Content-Type": "application/json"};
      const postCorps = await fetch("/api/corps/" + encodeURIComponent(corpsId), {
        method: "POST",
        headers: hdrs,
        body: JSON.stringify({op: "control", action: "pause"}),
      });
      const postOverview = await fetch("/api/overview", {
        method: "POST",
        headers: hdrs,
        body: "{}",
      });
      const putOverview = await fetch("/api/overview", {
        method: "PUT",
        headers: hdrs,
        body: "{}",
      });
      const deleteOverview = await fetch("/api/overview", {
        method: "DELETE",
        headers: {"X-Kiln-Token": tok},
      });
      return {
        postCorpsStatus: postCorps.status,
        postCorpsAllow: postCorps.headers.get("allow") || "",
        postOverviewStatus: postOverview.status,
        putOverviewStatus: putOverview.status,
        deleteOverviewStatus: deleteOverview.status,
      };
    }, {corpsId: targetCorpsId, tok: target.token});

    assert.equal(mutationProbe.postCorpsStatus, 405, "POST /api/corps/<id> with valid token must return 405");
    assert.equal(mutationProbe.postOverviewStatus, 405, "POST /api/overview with valid token must return 405");
    assert.equal(mutationProbe.putOverviewStatus, 405, "PUT /api/overview with valid token must return 405");
    assert.equal(mutationProbe.deleteOverviewStatus, 405, "DELETE /api/overview with valid token must return 405");
    assert.match(mutationProbe.postCorpsAllow, /GET/);

    if (beforeCorps) {
      const afterRes = await httpGetJson(target, "/api/overview");
      const afterCorps = afterRes.json.corps.find((c) => c.corps_id === targetCorpsId);
      assert.ok(afterCorps, "target corps must still exist after rejected POST");
      assert.equal(afterCorps.status, beforeCorps.status, "rejected POST must not mutate corps status");
      assert.equal(afterCorps.revision, beforeCorps.revision, "rejected POST must not mutate corps revision");
    }
    assert.deepEqual(pageErrors, [], `unexpected page errors during 405 probe: ${JSON.stringify(pageErrors)}`);
  } finally {
    await browser.close();
  }
}

run().catch((err) => {
  console.error(err);
  process.exitCode = 1;
});
