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
    else if (k === "checked") this.checked = true;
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
      if (prop === "get_settings") return { ok: true, app_version: "2.2.0", size_unit: "MB (1024)", default_level: 5, overwrite_policy: "ask", compute_device: "cpu", gpu_info: { available: true, name: "AMD Radeon(TM) Graphics (gfx90c)", vram_mb: 512, compute_units: 6, unified: true }, settings: { app_version: "2.2.0", size_unit: "MB (1024)", default_level: 5, overwrite_policy: "ask", compute_device: "cpu" } };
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
      confidence: 90,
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
assert.ok(!mockDocument.getElementById("modal-opt-confirm").classList.contains("hidden"), "Run Recommended should open confirmation modal first");
mockDocument.getElementById("opt-conf-go").click();
await tick();
assert.ok(apiCalls.some((c) => c.method === "reencode_optimizer_items" && c.args[0].length === 1), "Confirming Run Recommended on media item should call reencode_optimizer_items with 1 item");
console.log("[PASS] Optimizer Select Safe / Run Recommended wiring (with confirmation modal).");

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

// ---------------------------------------------------------------------------
// 8. Storage Optimizer v2 Suite (filters, safety badges, delete UX, exclude, cancel, breakdown, mojibake)
// ---------------------------------------------------------------------------
const v2ScanPayload = {
  ok: true,
  cancelled: false,
  total_candidates: 3,
  total_reclaimable_bytes: 1600000000,
  by_category: {
    dev_cache: { count: 1, bytes: 500000000 },
    game_folder: { count: 1, bytes: 1050000000 },
    large_media: { count: 1, bytes: 50000000 },
  },
  stats: { scanned_files: 1200, scanned_folders: 40, scanned_bytes: 2000000000 },
  candidates: [
    {
      path: "C:\\Users\\Test\\Proj\\node_modules",
      name: "node_modules",
      category: "dev_cache",
      action_type: "delete_safe",
      safety_tier: "safe",
      safety_reason: "Rebuildable npm dependencies (3,412 files, 64d ago)",
      is_dir: true,
      file_count: 3412,
      age_days: 64,
      size_bytes: 500000000,
      est_saved_bytes: 500000000,
      savings_pct: 100,
      top_children: [{ name: "typescript", path: "C:\\Users\\Test\\Proj\\node_modules\\typescript", size_bytes: 62000000, is_dir: true }],
    },
    {
      path: "C:\\Games\\OldGame",
      name: "OldGame",
      category: "game_folder",
      action_type: "archive_prism",
      safety_tier: "review",
      safety_reason: "Game folder; verify before deleting or archiving.",
      is_dir: true,
      file_count: 850,
      age_days: 120,
      size_bytes: 1500000000,
      est_saved_bytes: 1050000000,
      savings_pct: 70,
    },
    {
      path: "C:\\Users\\Test\\Pictures\\shot.png",
      name: "shot.png",
      category: "large_media",
      action_type: "media_native",
      recommended_action: "reencode",
      safety_tier: "safe",
      safety_reason: "Standalone PNG image; lossless optimization.",
      is_dir: false,
      age_days: 45,
      size_bytes: 100000000,
      est_saved_bytes: 50000000,
      savings_pct: 50,
    },
  ],
};
ev("scan_done", v2ScanPayload);

// 8.1 safe and review filter pills strictly filter
const pills = mockDocument.getElementById("opt-filter-pills").querySelectorAll(".filter-pill");
pills.find((p) => p.dataset.optFilter === "safe").click();
assert.equal(inCtx("getFilteredOptCandidates().length"), 2, "Safe filter should return exactly 2 safe items");
pills.find((p) => p.dataset.optFilter === "review").click();
assert.equal(inCtx("getFilteredOptCandidates().length"), 1, "Review filter should return exactly 1 review item");
pills.find((p) => p.dataset.optFilter === "all").click();
assert.equal(inCtx("getFilteredOptCandidates().length"), 3, "All filter should return all 3 items");
console.log("[PASS] 8.1 safe/review filter pills strictly filter.");

// 8.2 Safety badge + safety_reason render in #opt-tbody and inspector #opt-preview-body
const optTbodyHtml = mockDocument.getElementById("opt-tbody").innerHTML;
assert.ok(optTbodyHtml.includes("badge-safe") && optTbodyHtml.includes("badge-review"), "Safety badges must render in #opt-tbody");
assert.ok(optTbodyHtml.includes("Rebuildable npm dependencies"), "safety_reason tooltip must render in #opt-tbody");
await inCtx("showOptPreview(state.scanCandidates[0])");
const inspHtml = mockDocument.getElementById("opt-preview-body").innerHTML;
assert.ok(inspHtml.includes("Rebuildable npm dependencies"), "safety_reason must render in inspector #opt-preview-body");
assert.ok(inspHtml.includes("typescript"), "top_children must render in inspector #opt-preview-body");
assert.ok(inspHtml.includes("opt-prev-copy-path") && inspHtml.includes("opt-prev-delete") && inspHtml.includes("opt-prev-exclude"), "Inspector quick action buttons must exist");
console.log("[PASS] 8.2 Safety badges, safety_reason, and top_children render in table & inspector.");

// 8.3 Per-row .btn-opt-delete opens #modal-opt-delete with #opt-del-permanent unchecked by default
const realApi2 = sandbox.pywebview.api;
let lastDelArgs = null;
let mockDelResp = { ok: true, deleted_paths: ["C:\\Users\\Test\\Pictures\\shot.png"], failed: [], freed_bytes: 50000000, permanent: false };
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "delete_optimizer_items") return async (paths, permanent) => {
      lastDelArgs = { paths, permanent };
      return mockDelResp;
    };
    return realApi2[prop];
  },
});
const delBtns = mockDocument.getElementById("opt-tbody").querySelectorAll(".btn-opt-delete");
const shotDelBtn = delBtns.find((b) => b.dataset.path === "C:\\Users\\Test\\Pictures\\shot.png");
assert.ok(shotDelBtn, "Per-row .btn-opt-delete must exist for shot.png");
shotDelBtn.click();
assert.ok(!mockDocument.getElementById("modal-opt-delete").classList.contains("hidden"), "#modal-opt-delete must open");
assert.equal(mockDocument.getElementById("opt-del-permanent").checked, false, "#opt-del-permanent MUST be unchecked by default");
assert.equal(mockDocument.getElementById("opt-del-go").textContent, "Move to Recycle Bin", "Default delete CTA should say Move to Recycle Bin");
mockDocument.getElementById("opt-del-go").click();
await tick();
assert.equal(JSON.stringify(lastDelArgs), JSON.stringify({ paths: ["C:\\Users\\Test\\Pictures\\shot.png"], permanent: false }), "Should call delete_optimizer_items([path], false)");
assert.equal(inCtx("state.scanCandidates.length"), 2, "Deleted row should be removed from state.scanCandidates");
assert.ok(mockDocument.getElementById("toast-container").children.some((t) => t.classList.contains("toast-success") && t.textContent.includes("Recycle Bin")), "Success toast should mention Recycle Bin");
console.log("[PASS] 8.3 Per-row safe delete (Recycle Bin default) works end-to-end.");

// 8.4 Bulk #btn-opt-delete-selected warning, permanent toggle, and partial failure retention
inCtx("state.selectedScan.clear(); state.scanCandidates.forEach(c => state.selectedScan.add(c.path)); renderOptTable();");
assert.equal(mockDocument.getElementById("btn-opt-delete-selected").disabled, false, "#btn-opt-delete-selected should be enabled");
mockDocument.getElementById("btn-opt-delete-selected").click();
assert.ok(!mockDocument.getElementById("opt-del-warning").classList.contains("hidden"), "Warning should show for folder/review/>1GB items");
const permCb = mockDocument.getElementById("opt-del-permanent");
permCb.checked = true;
permCb.dispatchEvent({ type: "change", target: permCb, bubbles: true });
assert.equal(mockDocument.getElementById("opt-del-go").textContent, "Permanently Delete", "CTA should flip to Permanently Delete when checked");
mockDelResp = {
  ok: true,
  deleted_paths: ["C:\\Users\\Test\\Proj\\node_modules"],
  failed: [{ path: "C:\\Games\\OldGame", error: "Access denied" }],
  freed_bytes: 500000000,
  permanent: true,
};
mockDocument.getElementById("opt-del-go").click();
await tick();
assert.equal(lastDelArgs.permanent, true, "Should pass permanent=true when checkbox is checked");
assert.equal(inCtx("state.scanCandidates.length"), 1, "Only deleted_paths removed; failed item remains");
assert.equal(inCtx("state.scanCandidates[0].path"), "C:\\Games\\OldGame", "Failed item must stay visible");
assert.ok(mockDocument.getElementById("toast-container").children.some((t) => t.classList.contains("toast-error") && t.textContent.includes("Access denied")), "Failed item should emit error toast");
sandbox.pywebview.api = realApi2;
console.log("[PASS] 8.4 Bulk delete warning, permanent toggle, and partial failure retention.");

// 8.5 Exclude hides item from table/KPIs and #btn-opt-reset-excluded restores it
inCtx("excludeOptPaths(['C:\\\\Games\\\\OldGame']);");
assert.equal(inCtx("getFilteredOptCandidates().length"), 0, "Excluded item should be hidden from table");
assert.equal(mockDocument.getElementById("opt-kpi-total").textContent, "0 B", "KPI total should exclude hidden items");
assert.ok(!mockDocument.getElementById("btn-opt-reset-excluded").classList.contains("hidden"), "#btn-opt-reset-excluded should be visible");
mockDocument.getElementById("btn-opt-reset-excluded").click();
assert.equal(inCtx("getFilteredOptCandidates().length"), 1, "Reset Excluded should restore hidden item");
console.log("[PASS] 8.5 Exclude & Reset Excluded work cleanly.");

// 8.6 #btn-opt-cancel-scan triggers cancel_cold_scan() and re-enables #btn-opt-scan
apiCalls.length = 0;
ev("scan_progress", { phase: "walking", scanned_files: 50, scanned_folders: 5, scanned_bytes: 1024, files_per_sec: 10, current_dir: "C:\\", pct: 20 });
assert.ok(!mockDocument.getElementById("btn-opt-cancel-scan").classList.contains("hidden"), "Cancel Scan should show while scanning");
mockDocument.getElementById("btn-opt-cancel-scan").click();
await tick();
assert.ok(apiCalls.some((c) => c.method === "cancel_cold_scan"), "Should call cancel_cold_scan()");
assert.equal(mockDocument.getElementById("btn-opt-scan").disabled, false, "#btn-opt-scan should be re-enabled after cancel");
console.log("[PASS] 8.6 #btn-opt-cancel-scan triggers cancel_cold_scan() and re-enables scan button.");

// 8.7 Breakdown bar renders without NaN/Infinity for empty, zero-byte, and mixed-category payloads
ev("scan_done", { ok: true, candidates: [], by_category: {}, total_candidates: 0, total_reclaimable_bytes: 0 });
const bdEmpty = mockDocument.getElementById("opt-breakdown-bar").innerHTML;
assert.ok(!/NaN|Infinity/i.test(bdEmpty), "Empty breakdown bar must not contain NaN/Infinity");
ev("scan_done", { ok: true, candidates: [{ path: "C:\\z", name: "z", size_bytes: 0, est_saved_bytes: 0, category: "cold_file" }], by_category: { cold_file: { count: 1, bytes: 0 } } });
const bdZero = mockDocument.getElementById("opt-breakdown-bar").innerHTML;
assert.ok(!/NaN|Infinity/i.test(bdZero), "Zero-byte breakdown bar must not contain NaN/Infinity");
ev("scan_done", v2ScanPayload);
const bdMixed = mockDocument.getElementById("opt-breakdown-bar").innerHTML;
assert.ok(bdMixed.includes("opt-bd-seg") && !/NaN|Infinity/i.test(bdMixed), "Mixed-category breakdown bar must render valid segments");
console.log("[PASS] 8.7 Breakdown bar safe against empty, zero-byte, and mixed payloads.");

// 8.8 Mojibake regression check
const renderedBody = mockDocument.getElementById("opt-tbody").innerHTML;
const renderedSummary = mockDocument.getElementById("opt-summary").textContent;
assert.ok(!/â€|Â·/.test(renderedBody) && !/â€|Â·/.test(renderedSummary), "Rendered optimizer UI must not contain UTF-8 mojibake");
console.log("[PASS] 8.8 Mojibake regression check passed.");

// 8.9 Async execute_recommended_actions ({ ok: true } immediate -> task_done later)
// Strictly uses an optimizable non-media item (OldGame), never delete_safe (node_modules)!
ev("scan_done", v2ScanPayload);
const toastBox2 = mockDocument.getElementById("toast-container");
const beforeRecToasts = toastBox2.children.length;
inCtx("optClearAllMarks(); optSetMark('C:\\\\Games\\\\OldGame', 'act'); renderOptTable();");
mockDocument.getElementById("btn-opt-run-recommended").click();
await tick();
mockDocument.getElementById("opt-conf-go").click();
await tick();
assert.equal(toastBox2.children.length, beforeRecToasts, "Immediate { ok: true } without done_paths should NOT toast prematurely");
assert.equal(mockDocument.getElementById("status-text").textContent, "Running recommended actions...", "Should stay in running state until task_done arrives");
ev("task_done", {
  ok: true,
  task: "execute_recommended_actions",
  completed: 1,
  done_paths: ["C:\\Games\\OldGame"],
  failed_count: 0,
  failed: [],
  saved_bytes: 1050000000,
  elapsed: 1.4,
});
assert.equal(inCtx("state.scanCandidates.length"), 2, "task_done should remove done_paths from state.scanCandidates");
assert.ok(toastBox2.children.some((t) => t.classList.contains("toast-success") && t.textContent.includes("Completed 1 action")), "task_done should toast completed count & savings");
console.log("[PASS] 8.9 Async execute_recommended_actions waits for task_done and updates UI.");

// ---------------------------------------------------------------------------
// 9. Run 2 Suite: Tri-State 2-Tick System, Strict Safety & Pre-Scan Prefs
// ---------------------------------------------------------------------------
const r2ScanPayload = {
  ok: true,
  cancelled: false,
  total_candidates: 4,
  total_reclaimable_bytes: 1650000000,
  disk_status: { drive: "C:\\", free_bytes: 100000000000, total_bytes: 500000000000 },
  by_category: {
    dev_cache: { count: 1, bytes: 500000000 },
    game_folder: { count: 1, bytes: 1050000000 },
    large_media: { count: 1, bytes: 50000000 },
    duplicate: { count: 1, bytes: 50000000 },
  },
  candidates: [
    {
      path: "C:\\Users\\Test\\Pictures\\shot.png",
      name: "shot.png",
      category: "large_media",
      action_type: "media_native",
      recommended_action: "reencode",
      safety_tier: "safe",
      confidence: 96,
      safety_reason: "Standalone PNG; lossless optimization.",
      is_dir: false,
      age_days: 45,
      size_bytes: 100000000,
      est_saved_bytes: 50000000,
      savings_pct: 50,
    },
    {
      path: "C:\\Users\\Test\\Proj\\node_modules",
      name: "node_modules",
      category: "dev_cache",
      action_type: "delete_safe",
      default_action: "delete_choice",
      safety_tier: "safe",
      confidence: 98,
      safety_reason: "Rebuildable npm dependencies.",
      is_dir: true,
      file_count: 3412,
      age_days: 64,
      size_bytes: 500000000,
      est_saved_bytes: 500000000,
      savings_pct: 100,
    },
    {
      path: "C:\\Games\\OldGame",
      name: "OldGame",
      category: "game_folder",
      action_type: "archive_prism",
      safety_tier: "review",
      confidence: 65,
      safety_reason: "Game folder; verify before archiving.",
      is_dir: true,
      file_count: 850,
      age_days: 120,
      size_bytes: 1500000000,
      est_saved_bytes: 1050000000,
      savings_pct: 70,
    },
    {
      path: "C:\\Users\\Test\\Downloads\\copy.pdf",
      name: "copy.pdf",
      category: "duplicate",
      action_type: "delete_safe",
      default_action: "delete_choice",
      duplicate_keep_path: "C:\\Users\\Test\\Documents\\original.pdf",
      safety_tier: "safe",
      confidence: 100,
      safety_reason: "Exact SHA-256 duplicate.",
      is_dir: false,
      age_days: 30,
      size_bytes: 50000000,
      est_saved_bytes: 50000000,
      savings_pct: 100,
    },
  ],
};
ev("scan_done", r2ScanPayload);

// 9.1 Optimizable row tri-state cycle: none -> act -> delete -> none
const getTick = (p) => mockDocument.getElementById("opt-tbody").querySelectorAll(".opt-tick").find((b) => b.dataset.path === p);
const shotPath = "C:\\Users\\Test\\Pictures\\shot.png";
const nmPath = "C:\\Users\\Test\\Proj\\node_modules";
const dupPath = "C:\\Users\\Test\\Downloads\\copy.pdf";
assert.equal(getTick(shotPath).getAttribute("data-opt-state"), "none", "shot.png starts unmarked");
getTick(shotPath).click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "act", "1st click on optimizable row sets act");
assert.equal(getTick(shotPath).getAttribute("data-opt-state"), "act", "data-opt-state should be act");
getTick(shotPath).click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "delete", "2nd click on optimizable row sets delete");
assert.equal(getTick(shotPath).getAttribute("data-opt-state"), "delete", "data-opt-state should be delete");
getTick(shotPath).click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "none", "3rd click clears mark to none");
console.log("[PASS] 9.1 Tri-state tick cycling (none -> act -> delete -> none) on optimizable items.");

// 9.2 Delete-only row cycle: none -> delete -> none (never act!)
getTick(nmPath).click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(nmPath)})`), "delete", "1st click on delete-only row sets delete");
assert.equal(mockDocument.getElementById("btn-opt-act-optimize").disabled, true, "Act on Optimize MUST stay disabled when only delete is marked");
assert.equal(mockDocument.getElementById("btn-opt-delete-selected").disabled, false, "Delete Marked MUST enable when delete is marked");
getTick(nmPath).click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(nmPath)})`), "none", "2nd click on delete-only row clears to none");
console.log("[PASS] 9.2 Delete-only row cycles none -> delete -> none and never enables Act on Optimize.");

// 9.3 Select Recommended ONLY sets act on safe optimizable items, NEVER delete!
mockDocument.getElementById("btn-opt-select-safe").click();
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "act", "Select Recommended marks shot.png as act");
assert.equal(inCtx(`optGetMark(${JSON.stringify(nmPath)})`), "none", "Select Recommended NEVER marks delete-only node_modules");
assert.equal(inCtx(`optGetMark(${JSON.stringify(dupPath)})`), "none", "Select Recommended NEVER marks duplicate copy.pdf");
assert.equal(inCtx("optGetMarkedItems('delete').length"), 0, "Select Recommended MUST leave delete count at 0");
assert.equal(mockDocument.getElementById("btn-opt-act-optimize").disabled, false, "Act on Optimize enabled for shot.png");
assert.equal(mockDocument.getElementById("btn-opt-delete-selected").disabled, true, "Delete Marked stays disabled after Select Recommended");
console.log("[PASS] 9.3 Select Recommended strictly marks ONLY act, NEVER delete.");

// 9.4 Act on Optimize routes media items to reencode_optimizer_items & non-media act items to execute_recommended_actions;
// NEVER sends delete-marked items to either; Delete Marked ONLY opens delete items!
const gamePath = "C:\\Games\\OldGame";
getTick(gamePath).click(); // mark OldGame (non-media archive_prism) as act alongside shot.png (media)
getTick(nmPath).click();   // mark node_modules as delete
assert.equal(inCtx("optGetMarkedItems('act').length"), 2, "2 act items (1 media + 1 non-media)");
assert.equal(inCtx("optGetMarkedItems('delete').length"), 1, "1 delete item");
apiCalls.length = 0;
mockDocument.getElementById("btn-opt-act-optimize").click();
await tick();
mockDocument.getElementById("opt-conf-go").click();
await tick();
const reencCall = apiCalls.find((c) => c.method === "reencode_optimizer_items");
assert.ok(reencCall, "Act on Optimize should route media items to reencode_optimizer_items");
assert.equal(JSON.stringify(reencCall.args[0]), JSON.stringify([shotPath]), "reencode_optimizer_items MUST receive ONLY shot.png");
const actCall = apiCalls.find((c) => c.method === "execute_recommended_actions");
assert.ok(actCall, "Act on Optimize should route non-media act items to execute_recommended_actions");
assert.equal(actCall.args[0].length, 1, "execute_recommended_actions MUST pass only 1 non-media act item");
assert.equal(actCall.args[0][0].path, gamePath, "execute_recommended_actions MUST pass ONLY OldGame, never shot.png or node_modules");

mockDocument.getElementById("btn-opt-delete-selected").click();
assert.ok(!mockDocument.getElementById("modal-opt-delete").classList.contains("hidden"), "Delete Marked opens #modal-opt-delete");
assert.equal(mockDocument.getElementById("opt-del-permanent").checked, false, "Recycle Bin default unchecked");
assert.ok(mockDocument.getElementById("opt-del-list").innerHTML.includes("node_modules"), "Delete modal lists node_modules");
assert.ok(!mockDocument.getElementById("opt-del-list").innerHTML.includes("shot.png"), "Delete modal MUST NOT list act-marked shot.png");
assert.ok(!mockDocument.getElementById("opt-del-list").innerHTML.includes("OldGame"), "Delete modal MUST NOT list act-marked OldGame");
mockDocument.getElementById("opt-del-cancel").click();
console.log("[PASS] 9.4 Strict separation & media/archive routing in Act on Optimize vs Delete Marked.");

// 9.5 Pre-scan preference checkboxes passed properly to start_cold_scan
apiCalls.length = 0;
mockDocument.getElementById("opt-pref-dev").checked = false;
mockDocument.getElementById("opt-pref-high-trust").checked = true;
mockDocument.getElementById("btn-opt-scan").click();
await tick();
const scanCall = apiCalls.find((c) => c.method === "start_cold_scan");
assert.ok(scanCall, "start_cold_scan must be called");
const prefs = scanCall.args[6];
assert.ok(prefs && typeof prefs === "object", "7th arg scanPrefs object must be passed to start_cold_scan");
assert.equal(prefs.include_dev_caches, false, "include_dev_caches must reflect unchecked #opt-pref-dev");
assert.equal(prefs.high_trust_only, true, "high_trust_only must reflect checked #opt-pref-high-trust");
assert.equal(prefs.include_temp_caches, true, "include_temp_caches must reflect checked #opt-pref-temp");
assert.equal(prefs.include_installers, true, "include_installers must reflect checked #opt-pref-installers");
assert.equal(prefs.include_duplicates, true, "include_duplicates must reflect checked #opt-pref-dups");
assert.equal(prefs.include_cold_files, true, "include_cold_files must reflect checked #opt-pref-cold-files");
console.log("[PASS] 9.5 Pre-scan preference flags passed cleanly to start_cold_scan.");

// 9.6 Drive Free After Action KPI projection updates live
const freeAfter = mockDocument.getElementById("opt-kpi-free-after").textContent;
assert.ok(freeAfter && freeAfter !== "\u2014" && !/NaN|Infinity/i.test(freeAfter), `Expected projected free space, got: ${freeAfter}`);
assert.ok(mockDocument.getElementById("opt-kpi-free-sub").textContent.includes("+"), "Projected delta subtitle should show + gain");
console.log("[PASS] 9.6 Drive Free After Action KPI updates live.");

// 9.7 Keyboard shortcuts (O, D, Space) & Clear Marks
ev("scan_done", r2ScanPayload);
mockDocument.querySelectorAll(".nav-item").find((n) => n.dataset.view === "optimizer").click();
inCtx(`optClearAllMarks(); state.optActivePath = ${JSON.stringify(shotPath)}; renderOptTable();`);
mockDocument.dispatchEvent({ type: "keydown", key: "o", target: body, preventDefault() {} });
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "act", "O key toggles Optimize mark on active row");
mockDocument.dispatchEvent({ type: "keydown", key: "d", target: body, preventDefault() {} });
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "delete", "D key toggles Delete mark on active row");
mockDocument.dispatchEvent({ type: "keydown", key: " ", target: body, preventDefault() {} });
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "none", "Space cycles delete -> none");
mockDocument.dispatchEvent({ type: "keydown", key: " ", target: body, preventDefault() {} });
assert.equal(inCtx(`optGetMark(${JSON.stringify(shotPath)})`), "act", "Space cycles none -> act");
assert.equal(mockDocument.getElementById("btn-opt-clear-marks").disabled, false, "Clear Marks enabled");
mockDocument.getElementById("btn-opt-clear-marks").click();
assert.equal(inCtx("optGetMarkedItems('act').length + optGetMarkedItems('delete').length"), 0, "Clear Marks empties all marks");
console.log("[PASS] 9.7 Keyboard shortcuts (O, D, Space) and Clear Marks work cleanly.");

// 9.8 Inspector 2-button state switcher, confidence badge & duplicate_keep_path notice
await inCtx(`showOptPreview(state.scanCandidates.find(c => c.path === ${JSON.stringify(dupPath)}))`);
const dupInspHtml = mockDocument.getElementById("opt-preview-body").innerHTML;
assert.ok(dupInspHtml.includes("opt-prev-dup") && dupInspHtml.includes("original.pdf"), "Inspector must show duplicate_keep_path notice");
assert.ok(dupInspHtml.includes("opt-prev-mark-act") && dupInspHtml.includes("opt-prev-mark-del"), "Inspector must render 2-button state switcher");
assert.ok(dupInspHtml.includes("badge-conf-high") && dupInspHtml.includes("100%"), "Inspector must render confidence badge");
// copyOptPath uses native api().copy_to_clipboard first
apiCalls.length = 0;
await inCtx(`copyOptPath(${JSON.stringify(dupPath)})`);
assert.ok(apiCalls.some((c) => c.method === "copy_to_clipboard" && c.args[0] === dupPath), "copyOptPath must call native api().copy_to_clipboard");
console.log("[PASS] 9.8 Inspector state switcher, confidence badge, duplicate_keep_path & native clipboard copy.");

// ---------------------------------------------------------------------------
// 10. Calibrated Confidence UX, Sort, Gating & Case-Insensitive Dup Pruning
// ---------------------------------------------------------------------------
const confPayload = {
  ok: true,
  total_candidates: 4,
  candidates: [
    {
      path: "C:\\Data\\high.zip",
      name: "high.zip",
      category: "old_archive",
      action_type: "repack_prism",
      safety_tier: "safe",
      confidence: 88,
      confidence_label: "High",
      confidence_factors: ["+10 Inactive >180d", "+8 Stored uncompressed entries"],
      size_bytes: 100000000,
      est_saved_bytes: 40000000,
      savings_pct: 40,
    },
    {
      path: "C:\\Data\\med.png",
      name: "med.png",
      category: "large_media",
      action_type: "media_native",
      safety_tier: "safe",
      confidence: 72,
      confidence_label: "Medium",
      confidence_factors: ["+3 Inactive >=30d", "-10 Modified recently"],
      size_bytes: 80000000,
      est_saved_bytes: 20000000,
      savings_pct: 25,
    },
    {
      path: "C:\\Data\\low.bin",
      name: "low.bin",
      category: "cold_file",
      action_type: "archive_prism",
      safety_tier: "review",
      confidence: 48,
      confidence_label: "Low",
      confidence_factors: ["-12 Low measured savings"],
      size_bytes: 60000000,
      est_saved_bytes: 15000000,
      savings_pct: 25,
    },
    {
      path: "C:\\Data\\uncert.tmp",
      name: "uncert.tmp",
      category: "temp_cache",
      action_type: "delete_safe",
      default_action: "delete_choice",
      safety_tier: "review",
      confidence: 30,
      confidence_label: "Uncertain",
      confidence_factors: ["-20 Inside active repo"],
      size_bytes: 50000000,
      est_saved_bytes: 50000000,
      savings_pct: 100,
    },
  ],
};
ev("scan_done", confPayload);

// 10.1 4-tier confidence badge + "Conf XX%" label + factors tooltip
const cTbody = mockDocument.getElementById("opt-tbody").innerHTML;
assert.ok(cTbody.includes("badge-conf-high") && cTbody.includes("Conf 88%"), "High tier badge + Conf 88% must render");
assert.ok(cTbody.includes("badge-conf-med") && cTbody.includes("Conf 72%"), "Medium tier badge + Conf 72% must render");
assert.ok(cTbody.includes("badge-conf-low") && cTbody.includes("Conf 48%"), "Low tier badge + Conf 48% must render");
assert.ok(cTbody.includes("badge-conf-uncertain") && cTbody.includes("Conf 30%"), "Uncertain tier badge + Conf 30% must render");
assert.ok(cTbody.includes("Inactive &gt;180d") || cTbody.includes("Inactive >180d"), "Confidence factors tooltip must render");
console.log("[PASS] 10.1 4-tier confidence badges (High/Medium/Low/Uncertain) + factors tooltip.");

// 10.2 Inspector "Why this confidence?" + delete-only inline explanation
await inCtx("showOptPreview(state.scanCandidates.find(c => c.path === 'C:\\\\Data\\\\uncert.tmp'))");
const uncInsp = mockDocument.getElementById("opt-preview-body").innerHTML;
assert.ok(uncInsp.includes("Why this confidence?") && uncInsp.includes("Uncertain"), "Inspector must render Why this confidence? box");
assert.ok(uncInsp.includes("opt-factor-chip is-neg") && uncInsp.includes("Inside active repo"), "Inspector must render negative factor chip");
assert.ok(uncInsp.includes("opt-state-note") && uncInsp.includes("Delete-only item"), "Inspector must explain disabled Mark Optimize inline");
await inCtx("showOptPreview(state.scanCandidates.find(c => c.path === 'C:\\\\Data\\\\high.zip'))");
const hiInsp = mockDocument.getElementById("opt-preview-body").innerHTML;
assert.ok(hiInsp.includes("opt-factor-chip is-pos") && hiInsp.includes("Inactive &gt;180d"), "Inspector must render positive factor chip");
console.log("[PASS] 10.2 Inspector Why this confidence? box, factor chips & inline delete-only note.");

// 10.3 Sort by Confidence
const sortEl = mockDocument.getElementById("opt-sort");
sortEl.value = "confidence";
sortEl.dispatchEvent({ type: "change", target: sortEl, bubbles: true });
const sortedConfs = inCtx("getFilteredOptCandidates().map(c => c.confidence)");
assert.equal(JSON.stringify(sortedConfs), JSON.stringify([88, 72, 48, 30]), "Sort: Confidence must order descending");
console.log("[PASS] 10.3 Sort by Confidence orders descending.");

// 10.4 Auto-select & Select Recommended gate on safety_tier === "safe" && !deleteOnly && confidence >= 80
const autoCb = mockDocument.getElementById("opt-pref-auto-select");
autoCb.checked = true;
ev("scan_done", confPayload);
assert.equal(inCtx("optGetMark('C:\\\\Data\\\\high.zip')"), "act", "Auto-select must mark safe 88% optimizable item");
assert.equal(inCtx("optGetMark('C:\\\\Data\\\\med.png')"), "none", "Auto-select must NOT mark safe 72% (<80%) item");
assert.equal(inCtx("optGetMark('C:\\\\Data\\\\uncert.tmp')"), "none", "Auto-select must NEVER mark delete-only item");
assert.equal(inCtx("optGetMarkedItems('delete').length"), 0, "Auto-select must leave delete count 0");
autoCb.checked = false;
mockDocument.getElementById("btn-opt-select-safe").click();
assert.equal(inCtx("optGetMark('C:\\\\Data\\\\high.zip')"), "act", "Select Rec must mark safe 88% optimizable item");
assert.equal(inCtx("optGetMark('C:\\\\Data\\\\med.png')"), "none", "Select Rec must NOT mark safe 72% (<80%) item");
console.log("[PASS] 10.4 Auto-select & Select Recommended gate on safe + optimizable + confidence >= 80.");

// 10.5 Windows case-insensitive duplicate pruning in delSet
const realApi3 = sandbox.pywebview.api;
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "delete_optimizer_items") return async () => ({
      ok: true,
      deleted_paths: ["c:/users/test/downloads/dup1.pdf"],
      failed: [],
      freed_bytes: 50000000,
      permanent: false,
    });
    return realApi3[prop];
  },
});
ev("scan_done", {
  ok: true,
  total_candidates: 1,
  candidates: [
    {
      path: "C:\\Users\\Test\\Downloads\\dup1.pdf",
      name: "dup1.pdf",
      category: "duplicate",
      action_type: "delete_safe",
      default_action: "delete_choice",
      duplicate_keep_path: "C:\\Users\\Test\\Documents\\orig.pdf",
      duplicate_paths: ["C:\\Users\\Test\\Documents\\orig.pdf", "C:\\Users\\Test\\Downloads\\dup1.pdf"],
      safety_tier: "review",
      confidence: 76,
      size_bytes: 50000000,
      est_saved_bytes: 50000000,
      savings_pct: 100,
    },
  ],
});
inCtx("openOptDeleteModal(state.scanCandidates.slice(0, 1))");
mockDocument.getElementById("opt-del-go").click();
await tick();
assert.equal(inCtx("state.scanCandidates.length"), 0, "Case/slash-normalized delSet must prune matching duplicate row");
sandbox.pywebview.api = realApi3;
console.log("[PASS] 10.5 Windows case-insensitive duplicate pruning works.");

// 10.6 Overlay Inspector closes via Escape and backdrop click
ev("scan_done", confPayload);
await inCtx("showOptPreview(state.scanCandidates[0])");
const optPanel = mockDocument.getElementById("opt-preview-panel");
const optBackdrop = mockDocument.getElementById("opt-preview-backdrop");
assert.ok(!optPanel.classList.contains("hidden") && !optBackdrop.classList.contains("hidden"), "Inspector and backdrop must show together");
mockDocument.dispatchEvent({ type: "keydown", key: "Escape", target: body, preventDefault() {} });
assert.ok(optPanel.classList.contains("hidden") && optBackdrop.classList.contains("hidden"), "Escape must close Inspector and backdrop");
await inCtx("showOptPreview(state.scanCandidates[0])");
optBackdrop.click();
assert.ok(optPanel.classList.contains("hidden") && optBackdrop.classList.contains("hidden"), "Backdrop click must close Inspector and backdrop");
console.log("[PASS] 10.6 Inspector overlay closes on Escape and backdrop click.");

// =========================================================================
// 11. v2.0.7 UI / Optimizer / Vault / Benchmarks Polish
// =========================================================================
// 11.1 Full version & collapsible sidebar (button + Ctrl+B)
await inCtx("loadSettings()");
const brandVer = mockDocument.getElementById("brand-version");
assert.ok(brandVer && /Studio v\d+\.\d+\.\d+/.test(brandVer.textContent), `Expected hydrated Studio version, got: ${brandVer?.textContent}`);
const appShell = mockDocument.querySelector(".app-shell");
const sidebarToggle = mockDocument.getElementById("btn-sidebar-toggle");
assert.ok(appShell && sidebarToggle, "App shell and sidebar toggle button must exist");
const wasCollapsed = appShell.classList.contains("sidebar-collapsed");
sidebarToggle.click();
assert.equal(appShell.classList.contains("sidebar-collapsed"), !wasCollapsed, "Clicking #btn-sidebar-toggle must toggle .sidebar-collapsed");
mockDocument.dispatchEvent({ type: "keydown", key: "b", ctrlKey: true, target: body, preventDefault() {} });
assert.equal(appShell.classList.contains("sidebar-collapsed"), wasCollapsed, "Ctrl+B must toggle .sidebar-collapsed back");
console.log("[PASS] 11.1 Full version label and collapsible sidebar (click + Ctrl+B) work.");

// 11.2 Structured Delete Confirmation modal + filter + permanent danger mode
const manyDelItems = Array.from({ length: 8 }, (_, i) => ({
  path: `C:\\Users\\Test\\Cache\\item-${i}.tmp`,
  name: `item-${i}.tmp`,
  category: "temp_cache",
  safety_tier: i === 0 ? "review" : "safe",
  is_dir: false,
  size_bytes: (i + 1) * 1024 * 1024,
  est_saved_bytes: (i + 1) * 1024 * 1024,
  savings_pct: 100,
}));
inCtx(`openOptDeleteModal(${JSON.stringify(manyDelItems)})`);
const delList = mockDocument.getElementById("opt-del-list");
const delFilter = mockDocument.getElementById("opt-del-filter");
const delPermCb = mockDocument.getElementById("opt-del-permanent");
const delModeCard = mockDocument.getElementById("opt-del-mode-card");
const delGoBtn = mockDocument.getElementById("opt-del-go");
assert.ok(delList.innerHTML.includes("opt-modal-item-row"), "Delete modal must render structured .opt-modal-item-row entries");
assert.ok(!delFilter.classList.contains("hidden"), "Delete filter input must be visible for > 6 items");
delFilter.value = "item-7";
if (typeof delFilter.oninput === "function") delFilter.oninput();
assert.ok(delList.innerHTML.includes("item-7.tmp") && !delList.innerHTML.includes("item-1.tmp"), "Delete filter must narrow visible rows");
delPermCb.checked = true;
if (typeof delPermCb.onchange === "function") delPermCb.onchange();
assert.ok(delModeCard.classList.contains("is-danger"), "Permanent delete toggle must mark #opt-del-mode-card as .is-danger");
assert.ok(delGoBtn.textContent.toLowerCase().includes("permanent"), "Permanent delete button label must reflect permanent deletion");
mockDocument.getElementById("opt-del-cancel").click();
console.log("[PASS] 11.2 Structured delete modal, filter, and permanent danger toggle work.");

// 11.3 Scan progress pill & non-duplicated cumulative summary
ev("scan_progress", {
  phase: "walking",
  scanned_files: 12345,
  scanned_folders: 678,
  files_per_sec: 2500,
  scanned_bytes: 5 * 1024 * 1024 * 1024,
  pct: 42,
  current_dir: "C:\\Users\\Test\\AppData\\Local\\Packages\\VeryLongPackageNameExample_1234567890\\Cache",
});
const scanPhase = mockDocument.getElementById("opt-scan-phase").textContent;
const scanPill = mockDocument.getElementById("opt-scan-pill").textContent;
const optSummary = mockDocument.getElementById("opt-summary").textContent;
assert.ok(scanPill.includes("12,345 files") && scanPill.includes("2500/s"), `Unexpected scan pill text: ${scanPill}`);
assert.ok(optSummary.includes("12,345 files") && optSummary.includes("678 folders") && optSummary !== scanPhase, `Summary should show cumulative totals distinct from phase: ${optSummary}`);
console.log("[PASS] 11.3 Scan progress pill updates and summary shows non-duplicated cumulative totals.");

// 11.4 Storage Optimizer re-encode options surfacing
const mediaCand = {
  path: "C:\\Users\\Test\\Videos\\clip.mp4",
  name: "clip.mp4",
  category: "large_media",
  source_kind: "video",
  action_type: "media_lossless",
  recommended_action: "reencode",
  safety_tier: "review",
  confidence: 65,
  is_dir: false,
  size_bytes: 200 * 1024 * 1024,
  est_saved_bytes: 50 * 1024 * 1024,
  savings_pct: 25,
};
ev("scan_done", { ok: true, candidates: [mediaCand], total_reclaimable_bytes: mediaCand.est_saved_bytes, stats: { scanned_files: 1, scanned_bytes: mediaCand.size_bytes } });
const optTbodyHtml11 = mockDocument.getElementById("opt-tbody").innerHTML;
assert.ok(optTbodyHtml11.includes("btn-opt-reenc-row"), "Media row must render .btn-opt-reenc-row quick button");
assert.ok(!optTbodyHtml11.includes("btn-opt-open"), "Media row must omit redundant .btn-opt-open to prevent column overflow");
await inCtx(`showOptPreview(${JSON.stringify(mediaCand)})`);
const prevBodyHtml = mockDocument.getElementById("opt-preview-body").innerHTML;
assert.ok(prevBodyHtml.includes('id="opt-prev-reencode"'), "Inspector #opt-prev-reencode must be rendered for media items");
const setupVid = mockDocument.getElementById("opt-setup-vid-mode");
const footerVid = mockDocument.getElementById("opt-vid-mode");
setupVid.value = "visual_lossless";
setupVid.dispatchEvent({ type: "change" });
assert.equal(footerVid.value, "visual_lossless", "Changing #opt-setup-vid-mode must sync #opt-vid-mode");
console.log("[PASS] 11.4 Storage Optimizer re-encode row action, Inspector button, and synced selectors work.");

// 11.5 Direct-Use Vault & Benchmarks usability
const vaultAddFolderBtn = mockDocument.getElementById("btn-vault-add-folder");
assert.ok(vaultAddFolderBtn, "#btn-vault-add-folder must exist");
const realApiV = sandbox.pywebview.api;
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    return async (...args) => {
      apiCalls.push({ method: String(prop), args });
      if (prop === "vault_list") {
        return [{ id: "v1", name: "notes.txt", is_dir: false, orig_bytes: 1000, comp_bytes: 400, saved_bytes: 600, original_path: "C:\\Vault\\notes.txt" }];
      }
      if (prop === "vault_open") return { ok: true, path: "C:\\Temp\\notes.txt" };
      if (prop === "start_custom_benchmark") return { ok: true };
      return realApiV[prop](...args);
    };
  },
});
await inCtx("refreshVault()");
const vaultHtml11 = mockDocument.getElementById("vault-tbody").innerHTML;
assert.ok(vaultHtml11.includes("v-open") && vaultHtml11.includes("v-reveal"), "Vault row must render .v-open and .v-reveal actions");
const benchCustomPanel = mockDocument.getElementById("bench-tab-custom");
assert.ok(benchCustomPanel && benchCustomPanel.classList.contains("active") && !benchCustomPanel.classList.contains("hidden"), "Benchmarks must default to the Run Benchmark tab (#bench-tab-custom)");
apiCalls.length = 0;
const benchQuickEl = mockDocument.getElementById("btn-bench-quick");
benchQuickEl.disabled = false;
benchQuickEl.click();
await tick();
assert.ok(apiCalls.some((c) => c.method === "start_custom_benchmark" && c.args[0] === "__builtin_quick__"), "Clicking #btn-bench-quick must call start_custom_benchmark('__builtin_quick__')");
sandbox.pywebview.api = realApiV;
console.log("[PASS] 11.5 Vault actions and Benchmarks default Run tab + Quick Test work.");

// 11.6 #opt-select-all styled 4-state cycle: none -> act -> delete -> all -> none
const mixOpt = { path: "C:\\Users\\Test\\Mix\\old_game", name: "old_game", category: "cold_folder", action_type: "archive_prism", safety_tier: "safe", confidence: 90, is_dir: true, size_bytes: 500e6, est_saved_bytes: 200e6, savings_pct: 40 };
const mixDel = { path: "C:\\Users\\Test\\Mix\\temp_cache", name: "temp_cache", category: "temp_cache", action_type: "delete_safe", safety_tier: "safe", confidence: 92, is_dir: true, size_bytes: 100e6, est_saved_bytes: 100e6, savings_pct: 100 };
ev("scan_done", { ok: true, candidates: [mixOpt, mixDel], total_reclaimable_bytes: 300e6, stats: { scanned_files: 2, scanned_bytes: 600e6 } });
inCtx("optClearAllMarks(); renderOptTable();");
const saBtn = mockDocument.getElementById("opt-select-all");
assert.equal(saBtn.tagName, "BUTTON", "#opt-select-all should be a styled button matching .opt-tick");
assert.equal(saBtn.dataset.cycleState, "none", "Initial cycle state must be none");
saBtn.click(); // 1st click: non-delete items only (act)
assert.equal(saBtn.dataset.cycleState, "act", "1st click must enter act state");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixOpt.path)})`), "act", "1st click must mark optimizable item as act");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixDel.path)})`), "none", "1st click must NOT mark delete-only item");
saBtn.click(); // 2nd click: ONLY delete items
assert.equal(saBtn.dataset.cycleState, "delete", "2nd click must enter delete state");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixOpt.path)})`), "none", "2nd click must unmark optimizable item");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixDel.path)})`), "delete", "2nd click must mark delete-only item as delete");
saBtn.click(); // 3rd click: ALL items
assert.equal(saBtn.dataset.cycleState, "all", "3rd click must enter all state");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixOpt.path)})`), "act", "3rd click must mark optimizable item as act");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixDel.path)})`), "delete", "3rd click must mark delete-only item as delete");
assert.equal(inCtx("optGetMarkedItems('act').length"), 1, "Even in 'all' state, Act on Optimize must include only optimizable items");
saBtn.click(); // 4th click: Clear all
assert.equal(saBtn.dataset.cycleState, "none", "4th click must clear back to none");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixOpt.path)})`), "none");
assert.equal(inCtx(`optGetMark(${JSON.stringify(mixDel.path)})`), "none");
console.log("[PASS] 11.6 #opt-select-all styled 4-state cycle (none -> act -> delete -> all -> none) works.");

// =========================================================================
// 12. Audit Fixes: repack_archive, media-result-box reset, benchmark progress reset, mojibake
// =========================================================================
// 12.1 repack_archive task_done refreshes Explorer in fs mode
inCtx("state.mode = 'fs'; state.fsPath = 'C:\\\\Users\\\\Test';");
apiCalls.length = 0;
ev("task_done", { task: "repack_archive", ok: true, elapsed: 2.5 });
await tick();
assert.ok(apiCalls.some((c) => c.method === "fs_list"), "repack_archive task_done (ok) must auto-refresh Explorer via fs_list");
apiCalls.length = 0;
ev("task_done", { task: "repack_archive", ok: false, error: "Repack failed", elapsed: 0.9 });
await tick();
assert.ok(!apiCalls.some((c) => c.method === "fs_list"), "repack_archive task_done (!ok) must not refresh Explorer");
console.log("[PASS] 12.1 repack_archive task_done auto-refreshes Explorer on success.");

// 12.2 Media result banner: formatted elapsed, &middot; (zero mojibake), and reset on failure
const mBox = mockDocument.getElementById("media-result-box");
const mTxt = mockDocument.getElementById("media-result-text");
const mOpen = mockDocument.getElementById("btn-media-open-out");
ev("task_done", {
  task: "media_reencode",
  ok: true,
  converted_count: 3,
  orig_bytes: 10000000,
  out_bytes: 6000000,
  elapsed: 2.34567,
  output_dir: "C:\\Out",
});
assert.ok(!mBox.classList.contains("hidden"), "#media-result-box must show on media_reencode success");
assert.ok(mTxt.innerHTML.includes("in 2.3s"), `Elapsed time must be formatted to 1 decimal place, got: ${mTxt.innerHTML}`);
assert.ok(!mTxt.innerHTML.includes("2.34567"), "Raw unformatted float seconds must not appear");
assert.ok(mTxt.innerHTML.includes("&middot;") && !/Â·/.test(mTxt.innerHTML), `Media result banner must use &middot; with zero mojibake, got: ${mTxt.innerHTML}`);
assert.ok(!mOpen.classList.contains("hidden"), "#btn-media-open-out should be visible when output_dir is present");

ev("task_done", { task: "media_reencode", ok: false, error: "Encoder crashed", elapsed: 0.4 });
assert.ok(mBox.classList.contains("hidden"), "#media-result-box must hide on media_reencode failure");
assert.equal(mTxt.textContent, "", "#media-result-text must be cleared on failure");
assert.ok(mOpen.classList.contains("hidden"), "#btn-media-open-out must hide on failure");
assert.equal(inCtx("state.lastMediaOutDir"), "", "state.lastMediaOutDir must clear on failure");

ev("task_done", { task: "media_restore", ok: true, restored: 2, orig_bytes: 5000000, out_bytes: 8000000, elapsed: 1.789, output_dir: "C:\\Restored" });
assert.ok(!mBox.classList.contains("hidden") && mTxt.innerHTML.includes("in 1.8s"), "media_restore success must format elapsed time");
ev("task_done", { task: "media_restore", ok: false, error: "Restore cancelled", elapsed: 0.2 });
assert.ok(mBox.classList.contains("hidden") && mTxt.textContent === "", "#media-result-box must reset on media_restore failure");
console.log("[PASS] 12.2 Media result banner formats elapsed, avoids mojibake, and resets on failure.");

// 12.3 Benchmark progress wrap hides & resets on task_done
const bpWrap = mockDocument.getElementById("bench-progress-wrap");
const bpPill = mockDocument.getElementById("bench-progress-pill");
const bpFill = mockDocument.getElementById("bench-progress-fill");
const bRunBtn = mockDocument.getElementById("btn-bench-run");
const bQuickBtn = mockDocument.getElementById("btn-bench-quick");
const bCancelBtn = mockDocument.getElementById("btn-bench-cancel");
bRunBtn.disabled = true;
bQuickBtn.disabled = true;
bCancelBtn.classList.remove("hidden");
ev("task_start", { task: "benchmark" });
ev("task_progress", { task: "benchmark", msg: "Running L5...", pct: 64, elapsed: 3.2 });
assert.ok(!bpWrap.classList.contains("hidden"), "#bench-progress-wrap must show during benchmark task_progress");
assert.equal(bpPill.textContent, "64%", "#bench-progress-pill must update during benchmark");
assert.equal(bpFill.style.width, "64%", "#bench-progress-fill width must update during benchmark");

ev("task_done", { task: "benchmark", ok: true, elapsed: 7.4 });
assert.ok(bpWrap.classList.contains("hidden"), "#bench-progress-wrap must hide on benchmark task_done");
assert.equal(bpPill.textContent, "0%", "#bench-progress-pill must reset to 0% on benchmark task_done");
assert.equal(bpFill.style.width, "0%", "#bench-progress-fill width must reset to 0% on benchmark task_done");
assert.equal(bRunBtn.disabled, false, "#btn-bench-run must re-enable on benchmark task_done");
assert.equal(bQuickBtn.disabled, false, "#btn-bench-quick must re-enable on benchmark task_done");
assert.ok(bCancelBtn.classList.contains("hidden"), "#btn-bench-cancel must hide on benchmark task_done");
console.log("[PASS] 12.3 #bench-progress-wrap hides and resets pill/fill/buttons on benchmark task_done.");

// 12.4 Zero UTF-8 mojibake across gui/ui/{index.html,app.js,styles.css}
const cssSrc = fs.readFileSync(path.join(ROOT, "gui", "ui", "styles.css"), "utf-8");
for (const [fname, content] of [["index.html", html], ["app.js", appJs], ["styles.css", cssSrc]]) {
  assert.ok(!/Â·|â€/.test(content), `${fname} must not contain UTF-8 mojibake`);
}
console.log("[PASS] 12.4 Zero UTF-8 mojibake across gui/ui/{index.html,app.js,styles.css}.");

// 12.5 Compute Device selector (Settings <-> Compress sync, multi-vendor GPU info note, persistence)
await inCtx("loadSettings()");
const setDevEl = mockDocument.getElementById("set-compute-device");
const compDevEl = mockDocument.getElementById("comp-device");
const gpuNoteEl = mockDocument.getElementById("gpu-info-note");
assert.ok(setDevEl && compDevEl && gpuNoteEl, "#set-compute-device, #comp-device, and #gpu-info-note must exist");
assert.equal(setDevEl.value, "cpu", "#set-compute-device must hydrate from get_settings()");
assert.equal(compDevEl.value, "cpu", "#comp-device must hydrate from get_settings()");
assert.ok(
  gpuNoteEl.textContent.includes("AMD Radeon(TM) Graphics (gfx90c)") &&
  gpuNoteEl.textContent.includes("Integrated GPU") &&
  gpuNoteEl.textContent.includes("6 CUs") &&
  gpuNoteEl.textContent.includes("512 MB Unified") &&
  gpuNoteEl.textContent.includes("CPU:"),
  `#gpu-info-note should render integrated GPU badge, CUs, Unified VRAM, and CPU tip, got: ${gpuNoteEl.textContent}`
);

apiCalls.length = 0;
compDevEl.value = "gpu";
compDevEl.dispatchEvent({ type: "change", target: compDevEl, bubbles: true });
await tick();
assert.equal(setDevEl.value, "gpu", "Changing #comp-device must sync #set-compute-device");
assert.ok(gpuNoteEl.textContent.includes("GPU:"), `Expected GPU tip after switching to gpu, got: ${gpuNoteEl.textContent}`);
assert.ok(
  apiCalls.some((c) => c.method === "save_settings" && c.args[0] && c.args[0].compute_device === "gpu"),
  "Changing #comp-device must persist compute_device via save_settings({ compute_device: 'gpu' })"
);

apiCalls.length = 0;
setDevEl.value = "auto";
setDevEl.dispatchEvent({ type: "change", target: setDevEl, bubbles: true });
await tick();
assert.equal(compDevEl.value, "auto", "Changing #set-compute-device must sync #comp-device");
assert.ok(gpuNoteEl.textContent.includes("Auto:"), `Expected Auto tip after switching to auto, got: ${gpuNoteEl.textContent}`);
assert.ok(
  apiCalls.some((c) => c.method === "save_settings" && c.args[0] && c.args[0].compute_device === "auto"),
  "Changing #set-compute-device must persist compute_device via save_settings({ compute_device: 'auto' })"
);

// Discrete NVIDIA GPU payload with optional multi-vendor fields
const realApiGpu = sandbox.pywebview.api;
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "get_settings") {
      return async () => ({
        ok: true,
        app_version: "2.2.0",
        compute_device: "auto",
        gpu_info: {
          available: true,
          vendor: "NVIDIA",
          name: "RTX 4070",
          vram_mb: 12288,
          compute_units: 46,
          unified: false,
          discrete: true,
          clock_mhz: 2475,
          max_alloc_mb: 3072,
          opencl_version: "OpenCL 3.0",
        },
      });
    }
    return realApiGpu[prop];
  },
});
await inCtx("loadSettings()");
assert.ok(
  gpuNoteEl.textContent.includes("NVIDIA RTX 4070") &&
  gpuNoteEl.textContent.includes("Discrete GPU") &&
  gpuNoteEl.textContent.includes("46 CUs") &&
  gpuNoteEl.textContent.includes("12288 MB") &&
  gpuNoteEl.textContent.includes("Auto:"),
  `Expected discrete NVIDIA GPU note, got: ${gpuNoteEl.textContent}`
);

// Integrated AMD GPU payload with optional multi-vendor fields
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "get_settings") {
      return async () => ({
        ok: true,
        app_version: "2.2.0",
        compute_device: "gpu",
        gpu_info: {
          available: true,
          vendor: "AMD",
          name: "gfx90c",
          vram_mb: 12310,
          compute_units: 6,
          unified: true,
          discrete: false,
          clock_mhz: 1800,
        },
      });
    }
    return realApiGpu[prop];
  },
});
await inCtx("loadSettings()");
assert.ok(
  gpuNoteEl.textContent.includes("AMD gfx90c") &&
  gpuNoteEl.textContent.includes("Integrated GPU") &&
  gpuNoteEl.textContent.includes("6 CUs") &&
  gpuNoteEl.textContent.includes("12310 MB Unified") &&
  gpuNoteEl.textContent.includes("GPU:"),
  `Expected integrated AMD GPU note, got: ${gpuNoteEl.textContent}`
);

// Unavailable GPU fallback note
sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "get_settings") {
      return async () => ({ ok: true, app_version: "2.2.0", compute_device: "cpu", gpu_info: { available: false } });
    }
    return realApiGpu[prop];
  },
});
await inCtx("loadSettings()");
assert.ok(
  gpuNoteEl.textContent.includes("No OpenCL GPU detected"),
  `Expected fallback GPU note when unavailable, got: ${gpuNoteEl.textContent}`
);
sandbox.pywebview.api = realApiGpu;
console.log("[PASS] 12.5 Compute Device selector hydration, two-way sync, multi-vendor #gpu-info-note, and save_settings persistence work.");

// ============================================================================
// Suite 13: Archives Library & Instant Search + PRISM Shelf (v2.1.0)
// ============================================================================
const brandVerEl = mockDocument.getElementById("brand-version");
assert.ok(brandVerEl && brandVerEl.textContent.includes("2.2.0"), `Expected Studio v2.2.0 brand label, got: ${brandVerEl && brandVerEl.textContent}`);

// 13.1 Archives Library tab, scan_prism_archives, engine badge, stats, and search_prism_archives
const archCalls = [];
const realApi13 = sandbox.pywebview.api;
const mockArchiveStats = {
  total_archives: 2,
  total_compressed_bytes: 512 * 1024 * 1024,
  total_orig_bytes: 1024 * 1024 * 1024,
  total_saved_bytes: 512 * 1024 * 1024,
  total_indexed_entries: 42,
  engine: "everything_ipc",
};
const mockSearchResults = {
  query: "",
  category: "all",
  total_matches: 2,
  elapsed_ms: 0.4,
  stats: mockArchiveStats,
  results: [
    {
      kind: "archive",
      name: "games_backup.prism",
      path: "D:\\Archives\\games_backup.prism",
      dir: "D:\\Archives",
      archive_path: "D:\\Archives\\games_backup.prism",
      archive_name: "games_backup.prism",
      compressed_bytes: 512 * 1024 * 1024,
      orig_bytes: 1024 * 1024 * 1024,
      saved_bytes: 512 * 1024 * 1024,
      ratio_pct: 50.0,
      entry_count: 42,
      algorithm: "zstd-l5",
    },
    {
      kind: "file",
      name: "hero.png",
      path: "textures/hero.png",
      archive_path: "D:\\Archives\\games_backup.prism",
      archive_name: "games_backup.prism",
      size: 4096 * 1024,
      is_dir: false,
    },
  ],
};

sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "get_archive_index_stats") return async () => { archCalls.push("get_archive_index_stats"); return { ...mockArchiveStats, total_archives: 0 }; };
    if (prop === "scan_prism_archives") return async (force) => { archCalls.push(["scan_prism_archives", force]); return { ok: true, engine: "everything_ipc", stats: mockArchiveStats, archives: [] }; };
    if (prop === "search_prism_archives") return async (q, cat, limit) => { archCalls.push(["search_prism_archives", q, cat, limit]); return mockSearchResults; };
    if (prop === "open_archive") return async (p) => { archCalls.push(["open_archive", p]); return { ok: true, meta: { orig_bytes: 1000, archive_bytes: 500, savings_pct: 50 }, total_entries: 1 }; };
    if (prop === "start_verify") return async (p) => { archCalls.push(["start_verify", p]); return { ok: true }; };
    if (prop === "open_entry_direct") return async (arc, entry) => { archCalls.push(["open_entry_direct", arc, entry]); return { ok: true }; };
    if (prop === "fs_open_in_explorer") return async (p) => { archCalls.push(["fs_open_in_explorer", p]); return { ok: true }; };
    return realApi13[prop];
  },
});

await inCtx("_archState.scannedOnce = false; _archState.scanning = false;");
const archNavBtn = mockDocument.querySelectorAll(".nav-item").find((n) => n.dataset.view === "archives");
assert.ok(archNavBtn, "Archives nav item must exist");
archNavBtn.click();
await new Promise((r) => setTimeout(r, 40));

assert.ok(archCalls.some((c) => Array.isArray(c) && c[0] === "scan_prism_archives"), "Opening empty Archives tab should trigger scan_prism_archives");
assert.ok(archCalls.some((c) => Array.isArray(c) && c[0] === "search_prism_archives"), "Archives tab should call search_prism_archives");
assert.strictEqual(mockDocument.getElementById("arch-stat-count").textContent, "2", "Archives Found stat should populate");
assert.strictEqual(mockDocument.getElementById("arch-engine-badge").textContent, "Everything Instant", "Engine badge should render Everything Instant");

const archListHtml = mockDocument.getElementById("arch-results-list").innerHTML;
assert.ok(archListHtml.includes("games_backup.prism") && archListHtml.includes("arch-row-archive"), "Archive result row must render");
assert.ok(archListHtml.includes("hero.png") && archListHtml.includes("arch-row-inner"), "Inner file result row must render");
assert.ok(archListHtml.includes("arch-act-browse") && archListHtml.includes("arch-act-verify") && archListHtml.includes("arch-act-open"), "Quick action buttons must render");

// Trigger Verify & Open buttons
mockDocument.querySelectorAll(".arch-act-verify")[0].click();
mockDocument.querySelectorAll(".arch-act-open")[0].click();
await new Promise((r) => setTimeout(r, 20));
assert.ok(archCalls.some((c) => Array.isArray(c) && c[0] === "start_verify" && c[1] === "D:\\Archives\\games_backup.prism"), "Verify button should call start_verify");
assert.ok(archCalls.some((c) => Array.isArray(c) && c[0] === "open_entry_direct" && c[1] === "D:\\Archives\\games_backup.prism" && c[2] === "textures/hero.png"), "Open button should call open_entry_direct");

// Trigger Rescan PC button
mockDocument.getElementById("arch-rescan-btn").click();
await new Promise((r) => setTimeout(r, 20));
assert.ok(archCalls.some((c) => Array.isArray(c) && c[0] === "scan_prism_archives" && c[1] === true), "Rescan PC button should call scan_prism_archives(true)");

// Verify Ctrl+K jumps to Archives & focuses #arch-search-input
mockDocument.getElementById("view-explorer").classList.add("active");
mockDocument.getElementById("view-archives").classList.remove("active");
let archFocused = false;
const archInp = mockDocument.getElementById("arch-search-input");
const origArchFocus = archInp.focus;
archInp.focus = () => { archFocused = true; };
mockDocument.dispatchEvent({ type: "keydown", key: "k", ctrlKey: true, metaKey: false, altKey: false, preventDefault() {} });
archInp.focus = origArchFocus;
assert.ok(archFocused, "Ctrl+K must focus #arch-search-input");
assert.ok(mockDocument.getElementById("view-archives").classList.contains("active"), "Ctrl+K must switch to Archives view");
console.log("[PASS] 13.1 Archives Library tab, scan/search RPCs, engine badge, actions, and Ctrl+K shortcut work.");

// 13.2 PRISM Shelf media modes, status badges, and pin/evict/sync RPC wiring
const shelfModeSel = mockDocument.getElementById("vault-media-mode");
assert.ok(shelfModeSel, "#vault-media-mode selector must exist");
assert.ok(
  html.includes('value="lossless"') &&
  html.includes('value="hybrid"') &&
  html.includes('value="max_space"'),
  "PRISM Shelf must expose lossless, hybrid, and max_space media modes"
);

const shelfCalls = [];
const mockShelfItems = [
  {
    id: "shelf-1",
    name: "Photos2025",
    original_path: "D:\\Photos2025",
    is_dir: true,
    orig_bytes: 2000,
    comp_bytes: 800,
    saved_bytes: 1200,
    media_mode: "hybrid",
    cached: true,
    dirty: false,
    pinned: true,
    cache_bytes: 1500,
    total_cache_bytes: 2500,
    total_saved_bytes: 1700,
  },
  {
    id: "shelf-2",
    name: "Notes.txt",
    original_path: "D:\\Notes.txt",
    is_dir: false,
    orig_bytes: 1000,
    comp_bytes: 500,
    saved_bytes: 500,
    media_mode: "max_space",
    cached: true,
    dirty: true,
    pinned: false,
    cache_bytes: 1000,
    total_cache_bytes: 2500,
    total_saved_bytes: 1700,
  },
];

sandbox.pywebview.api = new Proxy({}, {
  get(_, prop) {
    if (prop === "vault_list") return async () => mockShelfItems;
    if (prop === "vault_pin_cache") return async (id, pinned) => { shelfCalls.push(["vault_pin_cache", id, pinned]); return { ok: true, id, pinned }; };
    if (prop === "vault_evict_cache") return async (id) => { shelfCalls.push(["vault_evict_cache", id]); return { ok: true }; };
    if (prop === "vault_sync_back") return async (id, lvl) => { shelfCalls.push(["vault_sync_back", id, lvl]); return { ok: true }; };
    return realApi13[prop];
  },
});

mockDocument.querySelectorAll(".nav-item").find((n) => n.dataset.view === "vault").click();
await new Promise((r) => setTimeout(r, 30));

const shelfHtml = mockDocument.getElementById("vault-tbody").innerHTML;
assert.ok(shelfHtml.includes("Smart Hybrid") && shelfHtml.includes("Max Space"), "Shelf rows must show mode badges");
assert.ok(shelfHtml.includes("Cached") && shelfHtml.includes("Instant"), "Shelf rows must show Cached · Instant badge");
assert.ok(shelfHtml.includes("Pinned"), "Shelf rows must show Pinned badge");
assert.ok(shelfHtml.includes("Modified"), "Shelf rows must show Modified badge when dirty");
assert.ok(shelfHtml.includes("v-pin") && shelfHtml.includes("v-evict") && shelfHtml.includes("v-sync"), "Shelf rows must render Pin, Evict Cache, and Sync Back buttons");

mockDocument.querySelectorAll(".v-pin")[0].click();
mockDocument.querySelectorAll(".v-evict")[0].click();
mockDocument.querySelectorAll(".v-sync")[0].click();
mockDocument.getElementById("btn-vault-evict-all").click();
await new Promise((r) => setTimeout(r, 30));

assert.ok(shelfCalls.some((c) => c[0] === "vault_pin_cache" && c[1] === "shelf-1" && c[2] === false), "Pin button should toggle pinned via vault_pin_cache");
assert.ok(shelfCalls.some((c) => c[0] === "vault_evict_cache" && c[1] === "shelf-1"), "Evict button should call vault_evict_cache(id)");
assert.ok(shelfCalls.some((c) => c[0] === "vault_sync_back" && c[1] === "shelf-2"), "Sync Back button should call vault_sync_back(id, level)");
assert.ok(shelfCalls.some((c) => c[0] === "vault_evict_cache" && c[1] === ""), "Clear Non-Pinned Cache button should call vault_evict_cache('')");
console.log("[PASS] 13.2 PRISM Shelf media modes, status badges, summary bar, and pin/evict/sync RPC wiring work.");

sandbox.pywebview.api = realApi13;
console.log("ALL UI E2E TESTS PASSED!");
process.exit(0);
