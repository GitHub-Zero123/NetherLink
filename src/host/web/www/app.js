// The page around the WebAssembly workbench: input, clipboard, dialogs and the server's API.
// The workbench draws everything on the canvas; host is what src/host/web/main.cpp calls back.
import createWorkbench from "./workbench.js";

const $ = (id) => document.getElementById(id);
const canvas = $("workbench");
const ime = $("ime");
// The pages are laid out for at least this many dp; a smaller window shows them scaled down.
const MIN_WIDTH = 960, MIN_HEIGHT = 560;
let wasm;

function banner(text) {
  $("banner").textContent = text;
  $("banner").hidden = !text;
}
class ApiError extends Error {
  constructor(status, message) {
    super(message);
    this.status = status;
  }
}
async function api(path, options = {}) {
  const reply = await fetch("api/" + path, options);
  if (reply.status === 401) {
    location.reload(); // the session ended: the server answers with the login page
    await new Promise(() => {});
  }
  if (!reply.ok) {
    const body = await reply.json().catch(() => ({}));
    throw new ApiError(reply.status, body.error ?? `HTTP ${reply.status}`);
  }
  return reply;
}
const post = (path, body) =>
  api(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });

function withText(text, use) {
  const pointer = wasm.stringToNewUTF8(text);
  try {
    return use(pointer);
  } finally {
    wasm._free(pointer);
  }
}
function withBytes(bytes, use) {
  const pointer = bytes ? wasm._malloc(bytes.length) : 0;
  if (pointer) wasm.HEAPU8.set(bytes, pointer);
  try {
    return use(pointer);
  } finally {
    wasm._free(pointer);
  }
}

async function pixels(blob) {
  const bitmap = await createImageBitmap(blob);
  const surface = new OffscreenCanvas(bitmap.width, bitmap.height).getContext("2d");
  surface.drawImage(bitmap, 0, 0);
  return surface.getImageData(0, 0, bitmap.width, bitmap.height);
}

// ---- Frames: one per animation frame while something changes, a timer otherwise ----
let animation = 0, timer = 0;
function wake() {
  if (animation || !wasm) return;
  clearTimeout(timer);
  // A hidden page gets no animation frames, but its timers must still run.
  if (document.hidden) timer = setTimeout(frame, 0);
  else animation = requestAnimationFrame(frame);
}
function frame() {
  animation = 0;
  const wait = wasm._nl_frame();
  clearTimeout(timer);
  if (wait >= 0) timer = setTimeout(wake, wait < 12 ? 0 : wait);
}

// ---- Project file ----
let projectVersion = "", saving = Promise.resolve();
async function save(text) {
  try {
    const reply = await api("workspace", { method: "PUT", headers: { "If-Match": projectVersion }, body: text });
    projectVersion = (await reply.json()).version;
  } catch (error) {
    banner(error.status === 412 ? "项目已在另一个窗口里修改。请刷新页面，本次修改未保存。" : "项目未保存：" + error.message);
  }
}

// ---- Folder dialog: folders on the server ----
async function choose(folders) {
  const dialog = $("picker"), list = $("pickerList");
  let current = "", chosen = null;
  $("pickerTitle").textContent = folders ? "选择 Agent 推送的 Mod 目录" : "选择 MCDevTool 项目文件";
  $("pickerOk").hidden = !folders;
  const entry = (label, action) => {
    const item = document.createElement("li"), button = document.createElement("button");
    button.type = "button";
    button.textContent = label;
    button.onclick = action;
    item.append(button);
    list.append(item);
  };
  const open = async (path) => {
    try {
      const data = await (await api("browse?path=" + encodeURIComponent(path))).json();
      current = data.path;
      $("pickerPath").textContent = current || (data.folders.length ? "已推送的 Mod" : "还没有 Agent 推送过 Mod");
      $("pickerOk").disabled = !current;
      $("pickerError").hidden = true;
      list.replaceChildren();
      if (current) entry("↑ 上一级", () => open(data.parent));
      for (const folder of data.folders) entry("📁 " + folder.name, () => open(folder.path));
      if (!folders)
        for (const file of data.files)
          entry("📄 " + file.name, () => {
            chosen = file.path;
            dialog.close("ok");
          });
    } catch (error) {
      $("pickerError").textContent = error.message;
      $("pickerError").hidden = false;
    }
  };
  dialog.returnValue = "";
  dialog.showModal();
  open("");
  await new Promise((done) => dialog.addEventListener("close", done, { once: true }));
  const path = dialog.returnValue !== "ok" ? null : folders ? current : chosen;
  ime.focus({ preventScroll: true });
  if (!path) return;
  let content = "";
  try {
    if (!folders) content = await (await api("project?path=" + encodeURIComponent(path))).text();
  } catch (error) {
    return banner(error.message);
  }
  withText(JSON.stringify([path]), (paths) => withText(content, (text) => wasm._nl_picked(folders ? 1 : 0, paths, text)));
  wake();
}

// ---- Account dialog, on the workbench's close button: Tailscale and signing out ----
const NETWORK = {
  Running: "已连接 Tailscale", NeedsLogin: "未连接 Tailscale", Stopped: "Tailscale 已暂停",
  Starting: "正在连接 Tailscale…", NeedsMachineAuth: "已登录，等待网络管理员批准这台设备",
};
let accountTimer = 0;
function showNetwork(data) {
  $("network").hidden = !data.available;
  $("networkChange").hidden = !data.available || data.state === "Unavailable";
  if (!data.available) return;
  const running = data.state === "Running";
  $("networkDot").className = running ? "on" : "";
  $("networkState").textContent = NETWORK[data.state] ?? "Tailscale 没有响应";
  $("networkChange").textContent = running ? "断开 Tailscale" : "连接 Tailscale";
  $("networkChange").dataset.action = running ? "disconnect" : "connect";
  // One link at a time: sign in first, then whatever the tailnet still has to allow.
  const link = running ? data.enable : data.login;
  $("networkLink").hidden = !link;
  if (link) $("networkLink").href = link;
  $("networkLink").textContent = running ? "在 Tailscale 里允许公网访问 ↗" : "打开 Tailscale 登录 ↗";
  $("networkHelp").hidden = !link && !data.problem;
  $("networkHelp").textContent = running ? (link ? "已加入网络，还需要允许 HTTPS 和 Funnel，Claude 才能从公网访问。" : data.problem)
    : "在新标签页登录并授权，完成后这里会自动更新。";
  const facts = [["手机填写", data.phone], ["后台地址", data.console], ["MCP 地址", data.mcp]].filter(([, value]) => value);
  $("networkFacts").hidden = !running;
  $("networkFacts").replaceChildren(...facts.flatMap(([name, value]) => {
    const term = document.createElement("dt"), text = document.createElement("dd");
    term.textContent = name;
    text.textContent = value;
    return [term, text];
  }));
}
async function refreshNetwork() {
  clearTimeout(accountTimer);
  try {
    showNetwork(await (await api("tailscale")).json());
  } catch (error) {
    $("networkState").textContent = error.message;
  }
  clearTimeout(accountTimer);
  if ($("account").open) accountTimer = setTimeout(refreshNetwork, 2000);
}
function openAccount() {
  $("account").showModal();
  refreshNetwork();
}
$("accountClose").onclick = () => $("account").close();
$("account").addEventListener("close", () => {
  clearTimeout(accountTimer);
  ime.focus({ preventScroll: true });
});
$("networkChange").onclick = async () => {
  const button = $("networkChange"), action = button.dataset.action;
  if (action === "disconnect" && !window.confirm("断开后，手机、Claude 和 Tailscale 地址上的后台都会连不上。继续？")) return;
  button.disabled = true;
  $("networkError").hidden = true;
  try {
    showNetwork(await (await post("tailscale", { action })).json());
  } catch (error) {
    $("networkError").textContent = error.message;
    $("networkError").hidden = false;
  }
  button.disabled = false;
};
$("signOut").onclick = async () => {
  await saving;
  await post("logout", {}).catch(() => {});
  location.reload();
};

const host = {
  async run(argsJson, device) {
    const args = JSON.parse(argsJson), begun = performance.now();
    let answer, image = null;
    try {
      answer = await (await post("run", { args, device })).json();
      if (answer.image) {
        const data = await fetch("data:" + answer.image.type + ";base64," + answer.image.data);
        image = await pixels(await data.blob());
      }
    } catch (error) {
      answer = { code: 1, payload: { error: { message: error.message } } };
    }
    const reply = { command: args[0], device, code: answer.code, payload: answer.payload, milliseconds: performance.now() - begun };
    withText(JSON.stringify(reply), (text) =>
      withBytes(image && new Uint8Array(image.data.buffer), (data) =>
        wasm._nl_reply(text, data, image?.width ?? 0, image?.height ?? 0)));
    wake();
  },
  save(text) {
    saving = saving.then(() => save(text));
  },
  confirm: (question) => window.confirm(question),
  // From a task of its own: the workbench is still running the action that asked.
  pick: (folders) => void setTimeout(() => choose(folders)),
  open: (url) => void window.open(url, "_blank", "noopener"),
  fullscreen() {
    if (document.fullscreenElement) document.exitFullscreen();
    else document.documentElement.requestFullscreen?.().catch(() => {});
  },
  signOut: () => void setTimeout(openAccount),
  copy(text) {
    navigator.clipboard?.writeText(text).catch(() => banner("浏览器不允许写入剪贴板"));
    if (!navigator.clipboard) banner("只有 HTTPS 页面可以写入剪贴板");
  },
  cursor(name) {
    canvas.style.cursor = name;
  },
  // Places the input method's window at the caret; height 0 means no text field has the focus.
  input(x, y, height) {
    ime.inputMode = height ? "text" : "none";
    if (!height) return;
    const scale = devicePixelRatio;
    ime.style.left = x / scale + "px";
    ime.style.top = y / scale + "px";
    ime.style.height = ime.style.lineHeight = height / scale + "px";
    ime.focus({ preventScroll: true });
  },
  error(text) {
    console.error(text);
    banner(text);
  },
};

// ---- Input ----
function geometry() {
  const scale = devicePixelRatio;
  const width = Math.max(1, Math.round(innerWidth * scale)), height = Math.max(1, Math.round(innerHeight * scale));
  return { width, height, ratio: Math.min(scale, width / MIN_WIDTH, height / MIN_HEIGHT) };
}
function resize() {
  const { width, height, ratio } = geometry();
  canvas.width = width;
  canvas.height = height;
  wasm._nl_resize(width, height, ratio);
  // Changing the canvas size clears it; draw again before the browser shows it.
  cancelAnimationFrame(animation);
  frame();
}
const bits = (event) => (event.ctrlKey || event.metaKey ? 1 : 0) | (event.shiftKey ? 2 : 0) | (event.altKey ? 4 : 0);

function listen() {
  const at = (event) => [event.clientX * devicePixelRatio, event.clientY * devicePixelRatio];
  const buttons = { 0: 0, 2: 1, 1: 2 };
  let press = null; // the last mouse press, to tell double clicks
  let touch = null; // a finger: scrolls when it moves, clicks when it does not
  const pointer = (kind, event) => {
    wasm._nl_pointer(kind, ...at(event), buttons[event.button] ?? 0, bits(event));
    wake();
  };
  canvas.addEventListener("pointerdown", (event) => {
    event.preventDefault();
    ime.focus({ preventScroll: true });
    canvas.setPointerCapture(event.pointerId);
    if (event.pointerType === "touch") {
      if (!touch) touch = { id: event.pointerId, x: event.clientX, y: event.clientY, moved: false };
      wasm._nl_pointer(1, ...at(event), 0, 0);
      return wake();
    }
    const again = press && event.button === 0 && event.timeStamp - press.time < 400
      && Math.hypot(event.clientX - press.x, event.clientY - press.y) < 5;
    press = again || event.button ? null : { time: event.timeStamp, x: event.clientX, y: event.clientY };
    pointer(again ? 3 : 0, event);
  });
  canvas.addEventListener("pointermove", (event) => {
    if (event.pointerType !== "touch") return pointer(1, event);
    if (touch?.id !== event.pointerId) return;
    const x = touch.x - event.clientX, y = touch.y - event.clientY;
    if (!touch.moved && Math.hypot(x, y) < 8) return;
    touch.moved = true;
    touch.x = event.clientX;
    touch.y = event.clientY;
    wasm._nl_wheel(x * devicePixelRatio, y * devicePixelRatio, 0);
    wake();
  });
  canvas.addEventListener("pointerup", (event) => {
    if (event.pointerType !== "touch") return pointer(2, event);
    if (touch?.id !== event.pointerId) return;
    if (!touch.moved) {
      pointer(0, event);
      pointer(2, event);
    }
    touch = null;
  });
  canvas.addEventListener("pointercancel", () => {
    touch = null;
    wasm._nl_blur();
    wake();
  });
  canvas.addEventListener("contextmenu", (event) => event.preventDefault());
  canvas.addEventListener("wheel", (event) => {
    event.preventDefault();
    const unit = event.deltaMode === 1 ? 26 : event.deltaMode === 2 ? innerHeight : 1;
    // Browsers already turn Shift+wheel sideways; the workbench does that itself.
    const sideways = event.shiftKey && !event.deltaY;
    const x = sideways ? 0 : event.deltaX, y = sideways ? event.deltaX : event.deltaY;
    wasm._nl_wheel(x * unit * devicePixelRatio, y * unit * devicePixelRatio, bits(event));
    wake();
  }, { passive: false });

  // Shortcuts the workbench uses; every other combination stays with the browser.
  const shortcuts = /^(Key[ACFKRXYZ]|Enter|NumpadEnter|Home|End|Arrow\w+|Backspace|Delete)$/;
  const jumps = /^(Digit[1-6]|Key[DN])$/; // with Alt
  const editing = /^(Escape|Enter|NumpadEnter|Tab|Arrow\w+|Home|End|PageUp|PageDown|Backspace|Delete|F4|F5)$/;
  ime.addEventListener("keydown", (event) => {
    if (event.isComposing || event.keyCode === 229) return;
    const command = event.ctrlKey || event.metaKey;
    // Ctrl+V arrives as a paste event, with the text. AltGr types characters.
    if (event.getModifierState("AltGraph") || (command && event.code === "KeyV")) return;
    const known = (command ? shortcuts : event.altKey ? jumps : editing).test(event.code);
    if (!known && (command || event.altKey || event.key.length !== 1)) return;
    if (known) event.preventDefault();
    withText(event.code, (code) => wasm._nl_key(code, bits(event)));
    wake();
  });
  const type = () => {
    const text = ime.value;
    ime.value = "";
    if (!text) return;
    withText(text, (pointer) => wasm._nl_text(pointer));
    wake();
  };
  ime.addEventListener("input", (event) => {
    if (!event.isComposing) type();
  });
  ime.addEventListener("compositionstart", () => ime.classList.add("composing"));
  ime.addEventListener("compositionend", () => {
    ime.classList.remove("composing");
    type();
  });
  ime.addEventListener("paste", (event) => {
    event.preventDefault();
    withText(event.clipboardData.getData("text/plain"), (text) => wasm._nl_paste(text));
    wake();
  });

  addEventListener("resize", resize);
  document.addEventListener("fullscreenchange", wake);
  addEventListener("blur", () => {
    wasm._nl_blur();
    wake();
  });
  addEventListener("focus", () => document.querySelector("dialog[open]") || ime.focus({ preventScroll: true }));
  document.addEventListener("visibilitychange", () => {
    wasm._nl_visible(document.hidden ? 0 : 1);
    cancelAnimationFrame(animation);
    animation = 0;
    wake();
  });
  matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => {
    wasm._nl_theme();
    wake();
  });
  canvas.addEventListener("webglcontextlost", () => location.reload());
}

// Devices and command history, as the desktop receives them from the daemon.
async function follow() {
  let after = 0, lost = false;
  for (;;) {
    try {
      const reply = await api("activity?after=" + after);
      if (lost) banner("");
      lost = false;
      if (reply.status === 204) continue;
      const data = await reply.json();
      after = data.cursor;
      withText(JSON.stringify(data), (text) => wasm._nl_snapshot(text));
      wake();
    } catch (error) {
      if (!lost) banner("与服务器的连接已断开，正在重试…");
      lost = true;
      await new Promise((done) => setTimeout(done, 2000));
    }
  }
}

async function start() {
  const asset = async (name) => {
    const reply = await fetch(name);
    if (!reply.ok) throw new Error(`缺少文件 ${name}`);
    return reply;
  };
  const bytes = async (name) => new Uint8Array(await (await asset(name)).arrayBuffer());
  const stored = api("workspace").then(async (reply) => {
    projectVersion = reply.headers.get("ETag") ?? "";
    return reply.text();
  });
  const [module, regular, bold, code, icons, projects] = await Promise.all([
    createWorkbench({ host }), bytes("ui-regular.otf"), bytes("ui-bold.otf"), bytes("code.ttf"),
    asset("icons.png").then((reply) => reply.blob()).then(pixels), stored,
  ]);
  wasm = module;
  const { width, height, ratio } = geometry();
  canvas.width = width;
  canvas.height = height;
  if (!wasm._nl_init(width, height, ratio)) return;
  const font = (data, faces) => {
    const pointer = wasm._malloc(data.length); // kept: the font engine reads from it
    wasm.HEAPU8.set(data, pointer);
    for (const [family, isBold, fallback] of faces)
      if (!withText(family, (name) => wasm._nl_font(pointer, data.length, name, isBold, fallback)))
        throw new Error("字体加载失败");
  };
  font(regular, [["ui", 0, 0], ["chinese", 0, 1]]);
  font(bold, [["ui", 1, 0]]);
  font(code, [["code", 0, 0], ["symbol", 0, 1]]);
  withBytes(new Uint8Array(icons.data.buffer), (data) => wasm._nl_icons(data, icons.width, icons.height));
  if (!withText(projects, (text) => wasm._nl_open(text))) return;
  listen();
  frame(); // clicks need the first layout, so finish it before the page can be used
  ime.inputMode = "none";
  ime.focus({ preventScroll: true });
  $("loading").remove();
  follow();
}
start().catch((error) => {
  $("loading").textContent = "加载失败：" + error.message;
  console.error(error);
});
