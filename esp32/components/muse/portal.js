"use strict";
const $ = s => document.querySelector(s);
const actions = ["开机", "默认", "收音", "等待", "播报", "错误", "关机", "开心"];
const serviceId = "4d757365-0001-4000-8000-6a6f6c6c7900";
let token = "", ble = null, busy = false, expiry = 0, config = null;
let previewUrl = "";
let touchTimer = 0;
let bleQueue = Promise.resolve();
let httpQueue = Promise.resolve();
const sleep = ms => new Promise(r => setTimeout(r, ms));
function message(text, error = false) { $("#message").textContent = text; $("#message").classList.toggle("error", error); }
function unlock() { $("#workspace").hidden = false; $("#login").hidden = true; $("#close").hidden = false; }
function locked(text) { clearTimeout(touchTimer); touchTimer = 0; token = ""; expiry = 0; $("#workspace").hidden = true; $("#login").hidden = false; $("#close").hidden = true; message(text, true); }
function touchSoon() {
  if (!token || touchTimer) return;
  touchTimer = setTimeout(async () => {
    touchTimer = 0;
    try { await api("touch"); } catch (_) { locked("配置窗口已到期"); }
  }, 1000);
}
async function bleExchange(ble, body) {
  const prior = await ble.reply.readValue();
  const seq = prior.getUint32(0, true);
  const raw = new TextEncoder().encode(JSON.stringify(body));
  if (raw.length > 512) throw new Error("蓝牙配置项过长");
  await ble.cmd.writeValueWithResponse(raw);
  let frame, deadline = Date.now() + 10000;
  do { await sleep(40); frame = await ble.reply.readValue(); } while (frame.getUint32(0, true) === seq && Date.now() < deadline);
  if (frame.getUint32(0, true) === seq) throw new Error("蓝牙响应超时");
  const total = frame.getUint32(4, true);
  if (!total || total > 8192) throw new Error("配置窗口已关闭");
  const bytes = new Uint8Array(total); let offset = 0;
  while (offset < total) {
    if (frame.getUint32(8, true) !== offset) throw new Error("蓝牙响应顺序错误");
    const chunk = new Uint8Array(frame.buffer, frame.byteOffset + 12, frame.byteLength - 12);
    bytes.set(chunk, offset); offset += chunk.length;
    if (offset < total) {
      await ble.cmd.writeValueWithResponse(new TextEncoder().encode(JSON.stringify({op:"fetch",token:body.token,offset})));
      deadline = Date.now() + 5000;
      do { await sleep(30); frame = await ble.reply.readValue(); } while (frame.getUint32(8,true) !== offset && Date.now() < deadline);
    }
  }
  return JSON.parse(new TextDecoder().decode(bytes));
}
async function api(op, data = {}) {
  const body = {op,...data}; if (token) body.token = token;
  let result;
  if (ble) {
    const connection = ble;
    const request = bleQueue.then(() => {
      if (connection !== ble) throw new Error("蓝牙已断开");
      return bleExchange(connection, body);
    });
    bleQueue = request.catch(() => {});
    result = await request;
  }
  else {
    const request = httpQueue.then(async () => {
      const response = await fetch("/api", {method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify(body), cache:"no-store", credentials:"omit"});
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      return response.json();
    });
    httpQueue = request.catch(() => {});
    result = await request;
  }
  if (!result.ok) {
    if (result.error === "ESP_ERR_INVALID_STATE") locked("配对码、会话无效或配置窗口已关闭");
    throw new Error(result.error || "请求失败");
  }
  expiry = Date.now() + 60000;
  return result;
}
async function task(fn) {
  if (busy) return;
  busy = true;
  document.querySelectorAll("button").forEach(b => b.disabled = true);
  try { message(""); await fn(); } catch (e) { message(e.message, true); }
  finally {
    busy = false;
    document.querySelectorAll("button").forEach(b => b.disabled = false);
    if (config) capabilities();
  }
}
function fields(form, values) {
  for (const [name,value] of Object.entries(values)) {
    const el = form.elements.namedItem(name); if (!el) continue;
    if (el.type === "checkbox") el.checked = !!value; else el.value = String(value);
  }
}
function slotOptions(select, fallback) {
  select.replaceChildren();
  if (fallback) select.add(new Option("默认形象", "-1"));
  for (let i=0;i<16;i++) select.add(new Option(`${i+1}${config.files[i]?" · 已上传":" · 空"}`,String(i)));
}
function imageOptions(select) {
  select.replaceChildren(new Option("原生图像", "0"), new Option("小聆内置图像", "1"), new Option("DIY 图像", "2"));
}
function extrasMask() {
  let mask = 0;
  for (const input of $("#extras").querySelectorAll("input:checked")) mask |= 1 << Number(input.value);
  return mask;
}
function renderExtras(mask) {
  const builtin = $("#extrasSource").value === "1";
  $("#extras").replaceChildren();
  for (let i=0;i<(builtin?8:16);i++) {
    const label = document.createElement("label"), input = document.createElement("input");
    label.className = "check"; input.type = "checkbox"; input.name = `extra${i}`; input.value = String(i); input.checked = !!(mask & (1 << i));
    label.append(input,document.createTextNode(`${builtin?"小聆":"DIY"} ${i+1}`)); $("#extras").append(label);
  }
}
function supports(feature) { return config?.capabilities?.[feature] === true; }
function selectTab(button) {
  if (!button || (button.dataset.requires && !supports(button.dataset.requires))) return;
  document.querySelectorAll("[data-tab]").forEach(b => {
    b.setAttribute("aria-selected", b === button ? "true" : "false");
    $(`#${b.dataset.tab}`).hidden = b !== button || (b.dataset.requires && !supports(b.dataset.requires));
  });
}
function capabilities() {
  document.querySelectorAll("[data-requires]").forEach(el => {
    const available = supports(el.dataset.requires);
    if (el.matches("[data-tab]")) el.hidden = !available;
    else if (!available) el.hidden = true;
    el.querySelectorAll("input,select,button").forEach(input => input.disabled = !available);
  });
  const selected = $("[data-tab][aria-selected=true]");
  if (selected?.hidden) selectTab($("[data-tab=general]"));
  $("#board").textContent = config.board || "Muse Device";
  const limit = Number(config.capabilities?.max_segment_chars);
  $("#speechLimit").hidden = !supports("tts") || !Number.isInteger(limit) || limit <= 0;
  $("#speechLimit").textContent = config.config.chinese
    ? `设备实际每段最多 ${limit} 字；当前保存 ${config.config.segment_chars} 字。`
    : `Effective limit: ${limit} characters per segment; saved setting: ${config.config.segment_chars}.`;
}
async function reload() {
  config = await api("get");
  capabilities();
  fields($("#generalForm"), config.config); fields($("#speechForm"),config.config); fields($("#proxyForm"),config.proxy);
  $("#proxySaved").textContent = `设备已保存：${config.proxy.on ? "开启" : "关闭"} · ${config.proxy.host || "未配置地址"}:${config.proxy.port} · ${config.proxy.auth ? "已启用认证" : "无认证"}；新连接生效`;
  $("#wifiForm").elements.ssid.value = config.wifi.ssid;
  $("#speechForm").elements.api_key.value = "";
  $("#speechForm").elements.api_key.placeholder = config.config.api_key_set ? "已配置，留空保留；固件密钥优先" : "未配置；仅固件未配置时生效";
  $("#proxyForm").elements.password.value = "";
  $("#proxyForm").elements.password.placeholder = config.proxy.password_set ? "已配置，留空保留" : "未配置";
  if (!supports("images")) {
    $("#uploadForm").hidden = true;
    $("#mappings").replaceChildren(); $("#extras").replaceChildren();
    return;
  }
  $("#diyEnabled").checked = config.config.diy_enabled; $("#uploadForm").hidden = !supports("diy") || !config.config.diy_enabled;
  slotOptions($("#uploadSlot"),false);
  $("#mappings").replaceChildren(); $("#extras").replaceChildren();
  actions.forEach((name,i) => {
    const label = document.createElement("label"), source = document.createElement("select"), slot = document.createElement("select");
    label.textContent = name; source.name = `source${i}`; imageOptions(source); source.value = String(config.config.image_sources?.[i] ?? 1);
    slot.name = `action${i}`; slotOptions(slot,true); slot.value = config.config.actions[i];
    slot.setAttribute("aria-label", `${name} DIY 图片位置`);
    const updateSlot = () => { slot.hidden = source.value !== "2"; slot.disabled = !config.config.diy_enabled; };
    source.addEventListener("change", updateSlot); updateSlot();
    label.append(source, slot);
    $("#mappings").append(label);
  });
  $("#extrasSource").value = String(config.config.extras_source ?? 1);
  renderExtras(config.config.extras);
}
async function patch(op, data) {
  // Small independent writes also fit BLE's 512-byte attribute limit.
  if (!ble) { await api(op,data); return; }
  for (const [key,value] of Object.entries(data)) await api(op,{[key]:value});
}
$("#loginForm").addEventListener("submit", e => {e.preventDefault(); task(async () => {
  ble = null; const r = await api("login",{pin:$("#pin").value}); token=r.token; $("#pin").value="";
  await reload(); unlock(); $("#connection").textContent = location.host || "HTTPS";
});});
$("#bluetooth").addEventListener("click", () => task(async () => {
  if (!navigator.bluetooth) throw new Error("此浏览器不支持 Web Bluetooth，请使用桌面或 Android Chrome");
  const device = await navigator.bluetooth.requestDevice({filters:[{namePrefix:"MuseGadget"}],optionalServices:[serviceId]});
  const server = await device.gatt.connect(), svc = await server.getPrimaryService(serviceId);
  ble = {cmd:await svc.getCharacteristic(serviceId.replace("0001","0004")),reply:await svc.getCharacteristic(serviceId.replace("0001","0005"))};
  device.addEventListener("gattserverdisconnected", () => {ble=null;locked("蓝牙已断开");});
  const r = await api("login",{pin:$("#pin").value}); token=r.token; $("#pin").value="";
  await reload(); unlock(); $("#connection").textContent = device.name;
}));
document.querySelectorAll("[data-tab]").forEach(button => button.addEventListener("click", () => selectTab(button)));
$("#workspace").addEventListener("input", touchSoon);
$("#workspace").addEventListener("change", touchSoon);
$("#workspace").addEventListener("click", e => { if (e.target.closest("button")) touchSoon(); });
$("#generalForm").addEventListener("submit", e => {e.preventDefault();task(async()=>{await api("set",{chinese:e.target.elements.chinese.value==="true"});message("语言已保存");});});
$("#wifiForm").addEventListener("submit",e=>{e.preventDefault();task(async()=>{await api("wifi",{ssid:e.target.elements.ssid.value,password:e.target.elements.password.value});e.target.elements.password.value="";message("网络配置已提交");});});
$("#proxyForm").addEventListener("submit",e=>{e.preventDefault();task(async()=>{
  const f=e.target.elements; const data={host:f.host.value,port:Number(f.port.value),username:f.username.value};
  if(f.password.value) data.password=f.password.value;
  if(ble) await api("proxy",{on:false,auth:false});
  await patch("proxy",data);await api("proxy",{auth:f.auth.checked,on:f.on.checked});await reload();message("代理已保存，新连接生效");
});});
$("#speechForm").addEventListener("submit",e=>{e.preventDefault();task(async()=>{
  const f=e.target.elements;const data={endpoint:f.endpoint.value,model:f.model.value,voice:f.voice.value,segment_chars:Number(f.segment_chars.value),triggered:f.triggered.value==="true"};
  if(f.api_key.value) data.api_key=f.api_key.value;
  await patch("set",data);await api("set",{tts_enabled:f.tts_enabled.checked});await reload();message("语音配置已保存");
});});
$("#diyEnabled").addEventListener("change",e=>task(async()=>{await api("set",{diy_enabled:e.target.checked});await reload();message("DIY 设置已保存");}));
$("#mappingForm").addEventListener("submit",e=>{e.preventDefault();task(async()=>{
  const mapping=actions.map((_,i)=>Number(e.target.elements[`action${i}`].value));
  const sources=actions.map((_,i)=>Number(e.target.elements[`source${i}`].value)), extras=extrasMask();
  await api("set",{actions:mapping,image_sources:sources,extras_source:Number($("#extrasSource").value),extras});message("图片关联已保存");
});});
$("#file").addEventListener("change",()=>{
  if(previewUrl)URL.revokeObjectURL(previewUrl);const f=$("#file").files[0];$("#preview").hidden=!f;
  if(f){previewUrl=URL.createObjectURL(f);$("#preview").src=previewUrl;}
});
$("#extrasSource").addEventListener("change", () => renderExtras(extrasMask()));
$("#uploadForm").addEventListener("submit",e=>{e.preventDefault();task(async()=>{
  const file=$("#file").files[0];if(!file||file.size>512*1024)throw new Error("图片不能超过 512 KiB");
  const bytes=new Uint8Array(await file.arrayBuffer());
  const hash=new Uint8Array(await crypto.subtle.digest("SHA-256",bytes));const sha256=Array.from(hash,b=>b.toString(16).padStart(2,"0")).join("");
  await api("upload.begin",{slot:Number($("#uploadSlot").value),bytes:bytes.length,sha256});
  $("#progress").hidden=false;$("#progress").value=0;
  try{
    const chunk=ble?192:1536;
    for(let offset=0;offset<bytes.length;offset+=chunk){const part=bytes.subarray(offset,offset+chunk);await api("upload.chunk",{offset,data:btoa(String.fromCharCode(...part))});$("#progress").value=(offset+part.length)/bytes.length;}
    await api("upload.finish");await reload();message("图片上传完成");
  }catch(error){try{await api("upload.abort");}catch(_){}throw error;}
  finally{$("#progress").hidden=true;}
});});
$("#deleteImage").addEventListener("click",()=>task(async()=>{if(!confirm("删除选中的图片？"))return;await api("delete",{slot:Number($("#uploadSlot").value)});await reload();message("图片已删除");}));
$("#close").addEventListener("click",()=>task(async()=>{await api("close");locked("配置平台已关闭");}));
setInterval(()=>{if(!expiry)return;const left=Math.max(0,Math.ceil((expiry-Date.now())/1000));$("#timer").textContent=`${left}s`;if(!left)locked("配置窗口已到期");},1000);
