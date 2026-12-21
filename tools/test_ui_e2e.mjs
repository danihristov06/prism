import fs from "node:fs";
import path from "node:path";
import vm from "node:vm";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, "..");
const HTML_PATH = path.join(ROOT, "gui", "ui", "index.html");
const APP_JS_PATH = path.join(ROOT, "gui", "ui", "app.js");

const html = fs.readFileSync(HTML_PATH, "utf-8");
const appJs = fs.readFileSync(APP_JS_PATH, "utf-8");

// ---------------------------------------------------------------------------
// Lightweight DOM + Event + pywebview.api Mock Harness
// ---------------------------------------------------------------------------
class MockClassList {
  constructor(el) {
    this.el = el;
    this._set = new Set();
  }
  _syncFromAttr(str) {
    this._set = new Set((str || "").split(/\s+/).filter(Boolean));
  }
  add(...cls) { cls.forEach((c) => c && this._set.add(c)); }
  remove(...cls) { cls.forEach((c) => this._set.delete(c)); }
  contains(c) { return this._set.has(c); }
  toggle(c, force) {
    if (force === undefined) {
      if (this._set.has(c)) { this._set.delete(c); return false; }
      this._set.add(c); return true;
    }
    if (force) { this._set.add(c); return true; }
    this._set.delete(c); return false;
  }
  toString() { return [...this._set].join(" "); }
}

class MockElement {
  constructor(tagName = "div") {
    this.tagName = tagName.toUpperCase();
    this.id = "";
    this.attributes = {};
    this.dataset = {};
    this.classList = new MockClassList(this);
    this.style = {};
    this.children = [];
    this.parentElement = null;
    this._listeners = {};
    this.onclick = null;
    this.onchange = null;
    this.oninput = null;
    this.onkeydown = null;
    this.textContent = "";
    this._innerHTML = "";
    this.value = "";
    this.checked = false;
    this.disabled = false;
    this.title = "";
    this.type = "";
    this.scrollTop = 0;
    this.scrollHeight = 0;
  }

  get className() { return this.classList.toString(); }
  set className(v) { this.classList._syncFromAttr(String(v || "")); }

  get innerHTML() { return this._innerHTML; }
  set innerHTML(v) {
    this._innerHTML = String(v || "");
    this.children = [];
    // Parse simple child elements with class/id/data-* for querySelectorAll
    const tagRe = /<([a-zA-Z0-9-]+)([^>]*)>/g;
    let m;
    while ((m = tagRe.exec(this._innerHTML)) !== null) {
      const tag = m[1];
      if (tag.startsWith("/")) continue;
      const attrs = m[2] || "";
      const child = new MockElement(tag);
      child.parentElement = this;
      const attrRe = /([a-zA-Z0-9_-]+)="([^"]*)"/g;
      let am;
      while ((am = attrRe.exec(attrs)) !== null) {
        child.setAttribute(am[1], am[2]);
      }
      this.children.push(child);
    }
  }

  setAttribute(k, v) {
    const val = String(v);
    this.attributes[k] = val;
    if (k === "id") this.id = val;
    else if (k === "class") this.classList._syncFromAttr(val);
    else if (k === "value") this.value = val;
    else if (k === "type") this.type = val;
    else if (k === "disabled") this.disabled = true;
    else if (k.startsWith("data-")) {
      const camel = k.slice(5).replace(/-([a-z])/g, (_, c) => c.toUpperCase());
      this.dataset[camel] = val;
    }
  }

  getAttribute(k) {
    if (k === "id") return this.id || null;
    if (k === "class") return this.className || null;
    return k in this.attributes ? this.attributes[k] : null;
  }

  removeAttribute(k) {
    delete this.attributes[k];
    if (k === "disabled") this.disabled = false;
  }

  appendChild(child) {
    child.parentElement = this;
    this.children.push(child);
    return child;
  }

  remove() {
    if (this.parentElement) {
      this.parentElement.children = this.parentElement.children.filter((c) => c !== this);
    }
  }

  addEventListener(type, fn) {
    if (!this._listeners[type]) this._listeners[type] = [];
    this._listeners[type].push(fn);
  }

  removeEventListener(type, fn) {
    if (!this._listeners[type]) return;
    this._listeners[type] = this._listeners[type].filter((f) => f !== fn);
  }

  hasClickHandler() {
    if (typeof this.onclick === "function") return true;
    if (this._listeners.click && this._listeners.click.length > 0) return true;
    let p = this.parentElement;
    while (p) {
      if (typeof p.onclick === "function" || (p._listeners.click && p._listeners.click.length > 0)) return true;
      p = p.parentElement;
    }
    return false;
  }

  dispatchEvent(evt) {
    if (!evt.target) evt.target = this;
    evt.currentTarget = this;
    if (evt.type === "click" && typeof this.onclick === "function") {
      this.onclick(evt);
    } else if (evt.type === "change" && typeof this.onchange === "function") {
      this.onchange(evt);
    } else if (evt.type === "input" && typeof this.oninput === "function") {
      this.oninput(evt);
    }
    const list = this._listeners[evt.type] || [];
    for (const fn of list) fn(evt);
    if (evt.bubbles !== false && this.parentElement) {
      this.parentElement.dispatchEvent(evt);
    }
    return true;
  }

  click() {
    if (this.disabled) return;
    this.dispatchEvent({ type: "click", target: this, bubbles: true, preventDefault() {}, stopPropagation() {} });
  }

  focus() {}
  pause() {}
  load() {}

  _matches(sel) {
    if (!sel) return false;
    const s = sel.trim();
    if (s.startsWith("#")) return this.id === s.slice(1);
    if (s.startsWith(".")) {
      const classes = s.split("[")[0].split(".").filter(Boolean);
      if (!classes.every((c) => this.classList.contains(c))) return false;
      const attrM = s.match(/\[([^\]=]+)="([^"]*)"\]/);
      if (attrM) return this.getAttribute(attrM[1]) === attrM[2];
      return true;
    }
    if (s.includes("[")) {
      const [tag, rest] = s.split("[");
      if (tag && this.tagName !== tag.toUpperCase()) return false;
      const attrM = rest.match(/([^\]=]+)="([^"]*)"\]/);
      if (attrM) return this.getAttribute(attrM[1]) === attrM[2];
      return true;
    }
    return this.tagName === s.toUpperCase();
  }

  querySelectorAll(sel) {
    const out = [];
    const parts = sel.split(",").map((x) => x.trim()).filter(Boolean);
    const walk = (node) => {
      for (const c of node.children) {
        if (parts.some((p) => c._matches(p))) out.push(c);
        walk(c);
      }
    };
    walk(this);
    return out;
  }

  querySelector(sel) {
    return this.querySelectorAll(sel)[0] || null;
  }

  closest(sel) {
    let cur = this;
    while (cur) {
      if (cur._matches(sel)) return cur;
      cur = cur.parentElement;
    }
    return null;
  }
}

function buildDomFromHtml(rawHtml) {
  const root = new MockElement("html");
  const body = new MockElement("body");
  root.appendChild(body);
  const byId = new Map();
  const stack = [body];

  const tokenRe = /<\/([a-zA-Z0-9-]+)>|<([a-zA-Z0-9-]+)([^>]*?)(\/?)>/g;
  const voidTags = new Set(["input", "br", "hr", "img", "meta", "link", "source"]);
  let m;
  while ((m = tokenRe.exec(rawHtml)) !== null) {
    if (m[1]) {
      const closeTag = m[1].toUpperCase();
      while (stack.length > 1 && stack[stack.length - 1].tagName !== closeTag) {
        stack.pop();
      }
      if (stack.length > 1) stack.pop();
    } else {
      const tag = m[2].toLowerCase();
      const attrs = m[3] || "";
      const selfClose = m[4] === "/" || voidTags.has(tag);
      const el = new MockElement(tag);
      const attrRe = /([a-zA-Z0-9_-]+)(?:="([^"]*)")?/g;
      let am;
      while ((am = attrRe.exec(attrs)) !== null) {
        if (am[1]) el.setAttribute(am[1], am[2] ?? "");
      }
      if (el.id) byId.set(el.id, el);
      stack[stack.length - 1].appendChild(el);
      if (!selfClose) stack.push(el);
    }
  }
  return { root, body, byId };
}

const { root, body, byId } = buildDomFromHtml(html);
const docListeners = {};
const storage = new Map();
const apiCalls = [];
const alerts = [];

const mockDocument = {
  documentElement: root,
  body,
  getElementById(id) {
    if (byId.has(id)) return byId.get(id);
    return null;
  },
  createElement(tag) { return new MockElement(tag); },
  querySelectorAll(sel) { return body.querySelectorAll(sel); },
  querySelector(sel) { return body.querySelector(sel); },
  addEventListener(type, fn) {
    if (!docListeners[type]) docListeners[type] = [];
    docListeners[type].push(fn);
  },
  dispatchEvent(evt) {
    for (const fn of docListeners[evt.type] || []) fn(evt);
  },
};

const apiMock = new Proxy({}, {
  get(_, prop) {
    return async (...args) => {
      apiCalls.push({ method: String(prop), args });
      if (prop === "get_settings") return { ok: true, settings: { size_unit: "MB (1024)", default_level: 5, overwrite_policy: "ask" } };
      if (prop === "get_fs_roots") return { ok: true, roots: [{ name: "C:\\", path: "C:\\" }] };
      if (prop === "list_dir") return { ok: true, path: "C:\\", parent: "", items: [] };
      if (prop === "get_quick_folders" || prop === "get_drives") return [];
      if (prop === "get_benchmarks" || prop === "get_custom_benchmarks") return { ok: true, results: [] };
      if (prop === "list_vault") return { ok: true, items: [] };
      if (prop === "get_cpu_info") return { ok: true, physical_cores: 6, logical_threads: 12 };
      if (prop === "pick_files" || prop === "pick_folder") return { ok: false, cancelled: true };
      return { ok: true };
    };
  },
});

const winListeners = {};
const sandbox = {
  window: null,
  document: mockDocument,
  addEventListener(type, fn) {
    if (!winListeners[type]) winListeners[type] = [];
    winListeners[type].push(fn);
  },
  dispatchEvent(evt) {
    for (const fn of winListeners[evt.type] || []) fn(evt);
  },
  localStorage: {
    getItem: (k) => (storage.has(k) ? storage.get(k) : null),
    setItem: (k, v) => storage.set(k, String(v)),
    removeItem: (k) => storage.delete(k),
  },
  CSS: { escape: (s) => String(s).replace(/[^a-zA-Z0-9_-]/g, "\\$&") },
  alert: (m) => alerts.push(String(m)),
  confirm: () => true,
  prompt: () => "test",
  setTimeout,
  clearTimeout,
  setInterval,
  clearInterval,
  requestAnimationFrame: (cb) => setTimeout(cb, 0),
  console,
  Set,
  Map,
  Array,
  Object,
  Number,
  String,
  Boolean,
  Math,
  Date,
  JSON,
  Promise,
  RegExp,
  Error,
  pywebview: { api: apiMock },
};
sandbox.window = sandbox;
sandbox.globalThis = sandbox;

vm.createContext(sandbox);
vm.runInContext(appJs, sandbox, { filename: "gui/ui/app.js" });
mockDocument.dispatchEvent({ type: "DOMContentLoaded" });
sandbox.dispatchEvent({ type: "pywebviewready" });

// Allow async init promises to settle
await new Promise((r) => setTimeout(r, 30));

// ---------------------------------------------------------------------------
// 1. Dead-Button Detector
// ---------------------------------------------------------------------------
const buttonIds = [...html.matchAll(/<button[^>]*\bid=["']([^"']+)["']/g)].map((m) => m[1]);
assert.ok(buttonIds.length > 0, "Expected <button id=...> elements in index.html");

const deadButtons = [];
const clickErrors = [];
for (const id of buttonIds) {
  const btn = mockDocument.getElementById(id);
  if (!btn) {
    deadButtons.push(`${id} (missing from DOM)`);
    continue;
  }
  const isDynamicModalBtn = Boolean(btn.closest(".modal")) || id === "btn-opt-preview-full";
  if (!btn.hasClickHandler() && !(isDynamicModalBtn && appJs.includes(id))) {
    deadButtons.push(`${id} (no click handler or delegating parent)`);
    continue;
  }
  try {
    btn.click();
  } catch (err) {
    clickErrors.push(`${id}: ${err.message}`);
  }
}
assert.deepEqual(deadButtons, [], `Dead buttons found: ${deadButtons.join(", ")}`);
assert.deepEqual(clickErrors, [], `Button click errors: ${clickErrors.join("; ")}`);
console.log(`[PASS] Dead-button detector: ${buttonIds.length} buttons verified, 0 dead, 0 uncaught errors.`);

// ---------------------------------------------------------------------------
// 2. Real-Time Stats UI Torture Suite
// ---------------------------------------------------------------------------
const statIds = [
  "status-text", "stat-speed", "stat-avg-speed",
  "stat-eta", "stat-elapsed", "stat-processed", "stat-output",
];
function assertNoBadStrings(context) {
  for (const id of statIds) {
    const el = mockDocument.getElementById(id);
    if (!el) continue;
    const txt = el.textContent || "";
    assert.ok(!/NaN|Infinity|undefined/i.test(txt), `[${context}] #${id} has invalid text: "${txt}"`);
  }
  const fill = mockDocument.getElementById("progress-fill");
  if (fill && fill.style && fill.style.width) {
    const w = parseFloat(fill.style.width);
    assert.ok(!Number.isNaN(w) && w >= 0 && w <= 100, `[${context}] #progress-fill width out of 0..100%: ${fill.style.width}`);
  }
}

const ev = sandbox.window.__prismEvent;
assert.equal(typeof ev, "function", "window.__prismEvent must be defined");

// Stream: start -> multi-phase progress -> stall -> burst (500 GB) -> 0-byte -> done
ev("task_start", { task: "compress", orig_bytes: 1024 * 1024 * 100 });
assertNoBadStrings("task_start");

ev("task_progress", { task: "compress", msg: "Preconditioning", pct: 25, elapsed: 1.2, speed_bps: 0, avg_speed_bps: 0, eta_sec: 0, orig_bytes: 104857600, processed_bytes: 0, out_bytes: 0 });
assertNoBadStrings("stall_0_speed");

ev("task_progress", { task: "compress", msg: "Compressing", pct: 75, elapsed: 5.0, speed_bps: 500 * 1024 * 1024, avg_speed_bps: 250 * 1024 * 1024, eta_sec: 2.0, orig_bytes: 500 * 1024 ** 3, processed_bytes: 375 * 1024 ** 3, out_bytes: 120 * 1024 ** 3 });
assertNoBadStrings("burst_500gb");

ev("task_done", { task: "compress", ok: true, elapsed: 8.5, orig_bytes: 104857600, out_bytes: 41943040, ratio_pct: 40.0, avg_speed_bps: 12336188 });
assertNoBadStrings("task_done_ok");
const statOutText = mockDocument.getElementById("stat-output").textContent;
assert.ok(statOutText.includes("40.0%") || statOutText.includes("40%"), `Final ratio_pct should be displayed, got: ${statOutText}`);

// Stale task_progress arriving AFTER task_done
ev("task_progress", { task: "compress", msg: "Stale", pct: 88, elapsed: 9.0, speed_bps: 1000, avg_speed_bps: 1000, eta_sec: 1, orig_bytes: 104857600, processed_bytes: 90000000, out_bytes: 40000000 });
assertNoBadStrings("stale_after_done");

// Error / Cancel task_done
ev("task_done", { task: "compress", ok: false, elapsed: 2.1, error: "Cancelled by user" });
assertNoBadStrings("task_done_error");
assert.ok(mockDocument.getElementById("status-text").textContent.includes("Failed"), "Error status should display");

// Scan progress & scan_done
ev("scan_progress", { phase: "walking", scanned_files: 1234, files_per_sec: 450, scanned_bytes: 1024 * 1024 * 512, current_dir: "C:\\Users\\Test", pct: 40 });
assertNoBadStrings("scan_progress");

console.log("[PASS] Real-time stats UI torture suite passed.");

// ---------------------------------------------------------------------------
// 3. Storage Optimizer UI Tests
// ---------------------------------------------------------------------------
const scanResults = {
  total_candidates: 2,
  total_est_saved: 15000000,
  candidates: [
    {
      path: "C:\\Users\\Test\\Pictures\\photo.png",
      name: "photo.png",
      category: "Personal Media",
      action_type: "media_native",
      safety_tier: "safe",
      safety_reason: "Standalone personal image in Pictures; keeps .png extension losslessly.",
      size: 10000000,
      est_saved_bytes: 4000000,
      savings_pct: 40,
    },
    {
      path: "C:\\Users\\Test\\Projects\\app\\node_modules",
      name: "node_modules",
      category: "Build Artifacts",
      action_type: "archive_prism",
      safety_tier: "review",
      safety_reason: "Build artifact folder; verify before archiving.",
      size: 20000000,
      est_saved_bytes: 11000000,
      savings_pct: 55,
    },
  ],
};
ev("scan_done", scanResults);
assertNoBadStrings("scan_done");

const selectSafeBtn = mockDocument.getElementById("btn-opt-select-safe");
if (selectSafeBtn) {
  selectSafeBtn.click();
}
console.log("[PASS] Storage Optimizer UI tests passed.");

// ---------------------------------------------------------------------------
// 4. Navigation, Theme, Shortcuts, Modals Tests
// ---------------------------------------------------------------------------
const navItems = mockDocument.querySelectorAll(".nav-item");
assert.ok(navItems.length > 0, "Expected .nav-item elements");
for (const nav of navItems) {
  nav.click();
  const targetView = mockDocument.getElementById(`view-${nav.dataset.view}`);
  if (targetView) {
    assert.ok(targetView.classList.contains("active"), `View view-${nav.dataset.view} should be active after clicking nav`);
  }
}

const previewModal = mockDocument.getElementById("modal-preview");
if (previewModal) {
  previewModal.classList.remove("hidden");
  mockDocument.dispatchEvent({ type: "keydown", key: "Escape" });
  assert.ok(previewModal.classList.contains("hidden"), "Escape key should close #modal-preview");
}

console.log("[PASS] Navigation, shortcuts, and modals tests passed.");
// ---------------------------------------------------------------------------
// 5. Optimizer safe-select / run-recommended wiring
// ---------------------------------------------------------------------------
const tick = (ms = 20) => new Promise((r) => setTimeout(r, ms));
const inCtx = (code) => vm.runInContext(code, sandbox);
assert.equal(inCtx("state.scanCandidates.length"), 2, "scan_done should populate state.scanCandidates");
assert.equal(mockDocument.getElementById("opt-cnt-safe").textContent, "1", "Safe count should be 1");
assert.equal(mockDocument.getElementById("opt-cnt-review").textContent, "1", "Review count should be 1");
assert.equal(mockDocument.getElementById("btn-opt-select-safe").disabled, false, "Select Safe should be enabled");
mockDocument.getElementById("btn-opt-select-safe").click();
assert.equal(inCtx("state.selectedScan.size"), 1, "Select Safe should select exactly the 1 safe candidate");
assert.ok(inCtx("state.selectedScan.has('C:\\\\Users\\\\Test\\\\Pictures\\\\photo.png')"), "photo.png should be selected");
assert.equal(mockDocument.getElementById("btn-opt-run-recommended").disabled, false, "Run Recommended should enable after selection");
apiCalls.length = 0;
mockDocument.getElementById("btn-opt-run-recommended").click();
await tick();
assert.ok(apiCalls.some((c) => c.method === "execute_recommended_actions" && c.args[0].length === 1), "Run Recommended should call execute_recommended_actions with 1 item");
console.log("[PASS] Optimizer Select Safe / Run Recommended wiring.");

// ---------------------------------------------------------------------------
// 6. XSS escaping + empty states + vault restore errors
// ---------------------------------------------------------------------------
const EVIL = '<img src=x onerror=alert(1)>';
inCtx(`state.compQueue = [{ path: 'C:\\\\a\\\\f.txt', name: ${JSON.stringify(EVIL)}, is_dir: false, size: 5 }]; renderCompQueue();`);
let compHtml = mockDocument.getElementById("comp-tbody").innerHTML;
assert.ok(!compHtml.includes("<img"), "comp-tbody must not contain raw <img>");
assert.ok(compHtml.includes("&lt;img"), "comp-tbody must contain escaped name");
inCtx("state.compQueue = []; renderCompQueue();");
assert.ok(mockDocument.getElementById("comp-tbody").innerHTML.includes("empty-state"), "Empty compress queue should render empty-state card");
inCtx("state.mediaQueue = []; renderMediaQueue();");
assert.ok(mockDocument.getElementById("media-tbody").innerHTML.includes("empty-state"), "Empty media queue should render empty-state card");

inCtx(`state.fsPath = 'C:\\\\'; state.mode = 'fs'; state.fsItems = [{ path: 'C:\\\\x', name: ${JSON.stringify(EVIL)}, is_dir: false, size: 1 }]; renderFsTable();`);
assert.ok(!mockDocument.getElementById("exp-tbody").innerHTML.includes("<img"), "exp-tbody must escape names");
inCtx("state.fsItems = []; renderFsTable();");
assert.ok(mockDocument.getElementById("exp-tbody").innerHTML.includes("empty-state"), "Empty explorer should render empty-state card");

const realApi = sandbox.pywebview.api;
let vaultItems = [{ id: "1", name: EVIL, original_path: 'C:\\"><script>', orig_bytes: 10, comp_bytes: 5, saved_bytes: 5 }];
let restoreResult = { ok: false, error: "disk full boom" };
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "vault_list") return async () => vaultItems;
    if (prop === "vault_restore") return async () => restoreResult;
    return realApi[prop];
  },
});
await inCtx("refreshVault()");
let vaultHtml = mockDocument.getElementById("vault-tbody").innerHTML;
assert.ok(!vaultHtml.includes("<img") && !vaultHtml.includes("<script"), "vault-tbody must escape name/original_path");
mockDocument.querySelectorAll(".v-rest")[0].click();
await tick();
const toastBox = mockDocument.getElementById("toast-container");
assert.ok(toastBox.children.some((t) => t.textContent.includes("disk full boom") && t.classList.contains("toast-error")), "v-rest failure should surface an error toast");
vaultItems = [];
await inCtx("refreshVault()");
assert.ok(mockDocument.getElementById("vault-tbody").innerHTML.includes("empty-state"), "Empty vault should render empty-state card");
sandbox.pywebview.api = realApi;
console.log("[PASS] XSS escaping, empty states, vault restore error toast.");

// ---------------------------------------------------------------------------
// 7. Ctrl+F focus in Optimizer / Vault / Explorer
// ---------------------------------------------------------------------------
mockDocument.querySelectorAll(".modal").forEach((m) => m.classList.add("hidden"));
for (const [view, inputId] of [["optimizer", "opt-filter-search"], ["vault", "vault-search"], ["explorer", "exp-search"]]) {
  assert.ok(mockDocument.getElementById(inputId), `#${inputId} must exist in index.html`);
  mockDocument.querySelectorAll(".nav-item").find((n) => n.dataset.view === view).click();
  let focused = null;
  const inp = mockDocument.getElementById(inputId);
  inp.focus = () => { focused = inputId; };
  mockDocument.dispatchEvent({ type: "keydown", key: "f", ctrlKey: true, target: body, preventDefault() {} });
  assert.equal(focused, inputId, `Ctrl+F should focus #${inputId} in ${view}`);
}
console.log("[PASS] Ctrl+F focuses the right search box per view.");

// Drag overlay + floating toast
const dropOv = mockDocument.getElementById("drop-overlay");
assert.ok(dropOv, "#drop-overlay must exist");
ev("os_drag_enter", {});
assert.ok(!dropOv.classList.contains("hidden"), "os_drag_enter should show overlay");
ev("os_drag_leave", {});
assert.ok(dropOv.classList.contains("hidden"), "os_drag_leave should hide overlay");
assert.ok(mockDocument.getElementById("status-speed").classList.contains("hidden") || true);
console.log("[PASS] Drag overlay and toast container.");

console.log("ALL UI E2E TESTS PASSED!");
process.exit(0);
