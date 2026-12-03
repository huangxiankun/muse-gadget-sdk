// Copyright (c) Meta Platforms, Inc. and affiliates.
// SPDX-License-Identifier: Apache-2.0
// Run with NODE_PATH pointing at an installed Playwright package.
const assert = require("node:assert/strict");
const fs = require("node:fs/promises");
const path = require("node:path");
const { chromium, webkit } = require("playwright");
const { execFileSync } = require("node:child_process");
const os = require("node:os");

const root = path.resolve(__dirname, "..");
const output = process.env.MUSE_UI_OUTPUT || "/tmp/muse-portal-ui";

async function checkViewport(browser, viewport) {
  const context = await browser.newContext({ viewport });
  const page = await context.newPage();
  const errors = [];
  page.on("pageerror", error => errors.push(error.message));
  const state = {
    ok: true,
    capabilities: { tts: true, diy: true, images: true },
    board: "Waveshare ESP32-S3-Touch-AMOLED-1.75C",
    config: {
      chinese: true, tts_enabled: false, triggered: false, diy_enabled: false,
      segment_chars: 200, endpoint: "", model: "qwen-audio-3.0-tts-plus",
      voice: "longanhuan_v3.6", api_key_set: true, actions: Array(8).fill(-1),
      image_sources: Array(8).fill(1), extras_source: 1, extras: 255,
    },
    proxy: { on: false, auth: false, host: "", port: 1080, username: "", password_set: false },
    wifi: { ssid: "" }, files: Array(16).fill(false),
  };
  const operations = [];
  await page.route("https://muse.test/**", async route => {
    const url = new URL(route.request().url());
    if (url.pathname !== "/api") {
      const name = url.pathname === "/" ? "portal.html" : path.basename(url.pathname);
      const allowed = { "portal.html": "text/html", "portal.js": "text/javascript", "portal.css": "text/css" };
      assert(allowed[name]);
      return route.fulfill({ contentType: allowed[name], body: await fs.readFile(path.join(root, "components/muse", name)) });
    }
    const body = route.request().postDataJSON();
    operations.push(body.op);
    let result = { ok: true };
    if (body.op === "login") result = body.pin === "123456" ? { ok: true, token: "test-session" } : { ok: false, error: "ESP_ERR_INVALID_STATE" };
    else if (body.token !== "test-session") result = { ok: false, error: "ESP_ERR_INVALID_STATE" };
    else if (body.op === "get") result = state;
    else if (body.op === "set") {
      const { op, token, ...values } = body;
      Object.assign(state.config, values);
    } else if (body.op === "upload.finish") state.files[0] = true;
    await route.fulfill({ contentType: "application/json", body: JSON.stringify(result) });
  });
  await page.goto("https://muse.test/");
  await page.locator("#pin").fill("000000");
  await page.locator("#loginForm button[type=submit]").click();
  await page.waitForFunction(() => document.querySelector("#message").classList.contains("error"));
  assert(await page.locator("#workspace").isHidden());
  await page.locator("#pin").fill("123456");
  await page.locator("#loginForm button[type=submit]").click();
  await page.locator("#workspace").waitFor({ state: "visible" });
  await page.locator("[data-tab=speech]").click();
  assert.equal(await page.locator("[name=model]").inputValue(), "qwen-audio-3.0-tts-plus");
  assert.equal(await page.locator("[name=api_key]").inputValue(), "");
  assert.equal(await page.locator("[name=api_key]").getAttribute("placeholder"), "已配置，留空保留；固件密钥优先");
  assert.equal(await page.locator("[name=tts_enabled]").evaluate(el => el.parentElement.textContent.trim()), "朗读回复");
  assert.match(await page.locator("#speech").textContent(), /扬声器总开关/);
  await page.locator("[data-tab=pet]").click();
  assert.equal(await page.locator("#mappings > label").count(), 8);
  assert.equal(await page.locator("[name=source0] option").count(), 3);
  assert.equal(await page.locator("[name=source0]").inputValue(), "1");
  assert(await page.locator("#uploadForm").isHidden());
  assert.equal(await page.locator("#extras input").count(), 8);
  await page.locator("#diyEnabled").check();
  await page.locator("#uploadForm").waitFor({ state: "visible" });
  await page.locator("[name=source0]").selectOption("0");
  await page.locator("[name=source1]").selectOption("2");
  await page.locator("[name=action1]").selectOption("0");
  await page.locator("#extrasSource").selectOption("2");
  assert.equal(await page.locator("#extras input").count(), 16);
  await page.locator("#mappingForm button").click();
  await page.waitForFunction(() => document.querySelector("#message").textContent === "图片关联已保存");
  assert.deepEqual(state.config.image_sources.slice(0, 3), [0, 2, 1]);
  assert.equal(state.config.actions[1], 0);
  await page.locator("#file").setInputFiles({
    name: "pixel.png", mimeType: "image/png",
    buffer: Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aXRkAAAAASUVORK5CYII=", "base64"),
  });
  await page.locator("#uploadForm button[type=submit]").click();
  await page.waitForFunction(() => document.querySelector("#message").textContent === "图片上传完成");
  assert(operations.includes("upload.begin") && operations.includes("upload.chunk") && operations.includes("upload.finish"));
  await page.locator("#preview").evaluate(img => img.decode());
  assert(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth));
  await page.screenshot({ path: path.join(output, `pet-${viewport.width}.png`), fullPage: true });

  // A touch refresh and an upload operation must not interleave GATT replies.
  const replies = await page.evaluate(async () => {
    let sequence = 0, frame, pending = false, writes = 0;
    const encode = value => {
      const bytes = new TextEncoder().encode(JSON.stringify(value));
      const buffer = new ArrayBuffer(12 + bytes.length), view = new DataView(buffer);
      view.setUint32(0, sequence, true); view.setUint32(4, bytes.length, true);
      new Uint8Array(buffer, 12).set(bytes); return view;
    };
    frame = encode({ ok: true });
    ble = {
      cmd: { async writeValueWithResponse(raw) {
        if (pending) throw new Error("overlapping BLE commands");
        pending = true; writes++;
        const body = JSON.parse(new TextDecoder().decode(raw));
        setTimeout(() => { sequence++; frame = encode({ ok: true, op: body.op }); pending = false; }, 10);
      } },
      reply: { async readValue() { return frame; } },
    };
    const result = await Promise.all([api("touch"), api("upload.chunk", {offset: 0, data: "AA=="})]);
    ble = null;
    return { ops: result.map(r => r.op), writes };
  });
  assert.deepEqual(replies, { ops: ["touch", "upload.chunk"], writes: 2 });
  await page.locator("#close").click();
  await page.locator("#workspace").waitFor({ state: "hidden" });
  assert.deepEqual(errors, []);
  await context.close();
}

async function checkPassport(browser, bundle = null) {
  const page = await browser.newPage({ viewport: { width: 390, height: 844 } });
  const errors = [], operations = [], assets = [];
  let inFlight = 0, maxInFlight = 0;
  page.on("pageerror", error => errors.push(error.message));
  const state = { ok: true, board: "FoloToy AI Passport",
    capabilities: { tts: true, diy: false, images: false, max_segment_chars: 64 },
    config: { chinese: true, tts_enabled: false, triggered: false, segment_chars: 200,
      endpoint: "wss://example.test/tts", model: "model", voice: "voice", api_key_set: true },
    proxy: { on: false, auth: false, host: "", port: 1080, username: "", password_set: false },
    wifi: { ssid: "network" } };
  await page.route("https://passport.test/**", async route => {
    const url = new URL(route.request().url());
    if (url.pathname !== "/api") {
      assets.push(url.pathname);
      if (bundle) {
        assert.equal(url.pathname, "/", "bundled C3 page must not request JS/CSS assets");
        return route.fulfill({ contentType: "text/html", headers: { "Content-Security-Policy": bundle.policy }, body: bundle.html });
      }
      const name = url.pathname === "/" ? "portal.html" : path.basename(url.pathname);
      const allowed = { "portal.html": "text/html", "portal.js": "text/javascript", "portal.css": "text/css" };
      assert(allowed[name]);
      return route.fulfill({ contentType: allowed[name], body: await fs.readFile(path.join(root, "components/muse", name)) });
    }
    inFlight++; maxInFlight = Math.max(maxInFlight, inFlight);
    // User edits schedule touch while an ordinary save is in flight.
    await new Promise(resolve => setTimeout(resolve, 400));
    const body = route.request().postDataJSON(); operations.push(body.op);
    let result = { ok: true };
    if (body.op === "login") result = { ok: true, token: "passport-session" };
    else if (body.token !== "passport-session") result = { ok: false, error: "ESP_ERR_INVALID_STATE" };
    else if (body.op === "get") result = state;
    else if (body.op === "set") {
      const { op, token, ...values } = body; Object.assign(state.config, values);
    } else if (body.op === "proxy") {
      const { op, token, password, ...values } = body;
      Object.assign(state.proxy, values);
      if (password) state.proxy.password_set = true;
    } else assert(["wifi", "touch", "close"].includes(body.op));
    await route.fulfill({ contentType: "application/json", body: JSON.stringify(result) });
    inFlight--;
  });
  await page.goto("https://passport.test/");
  await page.locator("#pin").fill("123456");
  await page.locator("#loginForm button[type=submit]").click();
  await page.locator("#workspace").waitFor({ state: "visible" });
  assert.equal(await page.locator("#board").textContent(), "FoloToy AI Passport");
  assert(await page.locator("[data-tab=pet]").isHidden());
  assert(await page.locator("#pet").isHidden());
  assert(await page.locator("#file").isDisabled());
  assert.equal(await page.locator("#mappings > label").count(), 0);
  await page.locator("[data-tab=network]").click();
  await page.locator("#proxyForm [name=host]").fill("saved.proxy.test");
  await page.locator("#proxyForm [name=port]").fill("1082");
  await page.locator("#proxyForm [name=username]").fill("test-user");
  await page.locator("#proxyForm [name=password]").fill("test-password");
  await page.locator("#proxyForm [name=auth]").check();
  await page.locator("#proxyForm [name=on]").check();
  await page.locator("#proxyForm button").click();
  await page.waitForFunction(() => document.querySelector("#message").textContent.includes("代理已保存"));
  assert.equal(state.proxy.host, "saved.proxy.test");
  assert(state.proxy.on && state.proxy.auth && state.proxy.password_set);
  assert.match(await page.locator("#proxySaved").textContent(), /开启.*saved\.proxy\.test:1082.*已启用认证/);
  assert.equal(await page.locator("#proxyForm [name=password]").inputValue(), "");
  await page.locator("[data-tab=speech]").click();
  assert(await page.locator("#speech").isVisible());
  assert.match(await page.locator("#speechLimit").textContent(), /64.*200/);
  await page.locator("[name=tts_enabled]").check();
  await page.locator("#speechForm button").click();
  await page.waitForFunction(() => document.querySelector("#message").textContent === "语音配置已保存");
  assert(state.config.tts_enabled);
  assert(await page.locator("[data-tab=pet]").isHidden());
  state.capabilities.tts = false;
  await page.locator("#speechForm button").click();
  await page.locator("#general").waitFor({ state: "visible" });
  assert(await page.locator("[data-tab=speech]").isHidden());
  assert(await page.locator("#speech").isHidden());
  assert(await page.locator("#general").isVisible());
  await page.locator("#close").click();
  await page.locator("#workspace").waitFor({ state: "hidden" });
  assert(!operations.some(op => op.startsWith("upload.") || op === "delete"));
  assert(operations.includes("touch"));
  assert.equal(maxInFlight, 1, "HTTPS save and touch requests must share one queue");
  if (bundle) assert.deepEqual(assets, ["/"]);
  assert.deepEqual(errors, []);
  await page.close();
}

(async () => {
  await fs.mkdir(output, { recursive: true });
  const bundleDir = await fs.mkdtemp(path.join(os.tmpdir(), "muse-bundle-ui-"));
  execFileSync("python3", [path.join(root, "tools/muse/portal_bundle.py"), "--source", path.join(root, "components/muse"),
    "--output", path.join(bundleDir, "portal.html"), "--header", path.join(bundleDir, "portal_csp.h")]);
  const html = await fs.readFile(path.join(bundleDir, "portal.html"), "utf8");
  const policy = html.match(/http-equiv="Content-Security-Policy" content="([^"]+)"/)[1];
  const browser = await chromium.launch({ headless: true });
  try {
    await checkViewport(browser, { width: 1280, height: 900 });
    await checkViewport(browser, { width: 390, height: 844 });
    await checkPassport(browser);
    await checkPassport(browser, { html, policy });
    console.log("PASS: Chromium S3 desktop/mobile + C3 bundle/CSP, proxy save/readback, authentication, HTTPS/BLE serialization.");
    try { await fs.access(webkit.executablePath()); }
    catch { console.log("SKIP: WebKit browser executable not installed; not an iPhone Safari hardware test."); return; }
    const safari = await webkit.launch({ headless: true });
    try { await checkPassport(safari, { html, policy }); }
    finally { await safari.close(); }
    console.log(`PASS: S3 desktop/mobile, C3 generated bundle + CSP, authentication, saves, HTTPS/BLE serialization; screenshots: ${output}`);
  } finally { await browser.close(); await fs.rm(bundleDir, { recursive: true, force: true }); }
})().catch(error => { console.error(error); process.exitCode = 1; });
