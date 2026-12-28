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
    const later = refresh();
    release({...first,session_id:"replacement",revision:1});
    await later;
    push(thinking);
    return {afterList,afterEvent,cleared,delta,replacement:current().session_id};
  });
  await page.close();
  assert.deepEqual(observed, {afterList:["已暂停","已暂停"],afterEvent:"thinking",
                              cleared:true,delta:"valid",replacement:"replacement"});
}

async function run() {
  const errors = [];
  const browser = await chromium.launch({
    executablePath: resolveBrowserExecutable(),
    args: ["--disable-dev-shm-usage"]
  });
  try {
    await streamOrdering(browser);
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
    await click('[data-unit="0"]');
    await ready("构建命令行程序");
    await click('[data-action="close"]');
    await click('[data-tab="journal"]');
    await click("details summary");
    await page.getByText("+1.0.0",{exact:true}).waitFor();
    await click('[data-tab="board"]');
    await ready("单元测试与发布清单需同时通过。");
    await click('[data-tab="tail_turns"]');
    await $("#task").fill("留在草稿中");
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
