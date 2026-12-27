"use strict";
const assert = require("node:assert/strict");
const path = require("node:path");
const {chromium} = require("playwright");

async function run() {
  const errors = [];
  const browser = await chromium.launch({
    executablePath: process.env.CHROMIUM_BIN || undefined,
    args: ["--disable-dev-shm-usage"]
  });
  try {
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
