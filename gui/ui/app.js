const api = () => window.pywebview.api;

let state = {
  mode: "fs", // "fs" | "archive"
  fsPath: "",
  fsParent: "",
  fsItems: [],
  fsSelected: new Set(),
  fsHistory: [""],
  fsHistIdx: 0,
  fsSort: { key: "name", dir: 1 },
  folderReqId: 0,
  archive: null,
  prefix: "",
  arcItems: [],
  selectedEntries: new Set(),
  compQueue: [], // [{path, name, is_dir, size}]
  mediaQueue: [], // [{path, name, is_dir, size}]
  lastMediaOutDir: "",
  optRoots: [],
  optFilter: "all",
  optSort: "saved",
  optSearch: "",
  optQuickLoaded: false,
  optActivePath: "",
  optDrillStack: [],
  previewGallery: [],
  previewIdx: -1,
  previewCurrentPath: "",
  scanCandidates: [],
  selectedScan: new Set(),
  corpusBench: [],
  settings: { size_unit: "MB (1024)", default_level: 5, overwrite_policy: "ask" },
};

function isPreviewableFile(path) {
  return /\.(jpe?g|png|webp|jxl|gif|bmp|mp4|mov|mkv|avi|m4v|webm)$/i.test(path || "");
}

function closeMediaLightbox() {
  const modal = document.getElementById("modal-preview");
  const stage = document.getElementById("prev-stage");
  if (stage) {
    stage.querySelectorAll("video").forEach((v) => {
      v.pause();
      v.removeAttribute("src");
      v.load();
    });
    stage.innerHTML = "";
  }
  if (modal) modal.classList.add("hidden");
}

async function openMediaLightbox(path, galleryList = null) {
  if (!path) return;
  const modal = document.getElementById("modal-preview");
  const stage = document.getElementById("prev-stage");
  const titleEl = document.getElementById("prev-title");
  const metaEl = document.getElementById("prev-meta");
  if (Array.isArray(galleryList) && galleryList.length) {
    state.previewGallery = galleryList;
    state.previewIdx = galleryList.indexOf(path);
  } else if (!state.previewGallery.includes(path)) {
    state.previewGallery = [path];
    state.previewIdx = 0;
  } else {
    state.previewIdx = state.previewGallery.indexOf(path);
  }
  state.previewCurrentPath = path;
  document.getElementById("prev-prev").disabled = state.previewIdx <= 0;
  document.getElementById("prev-next").disabled = state.previewIdx < 0 || state.previewIdx >= state.previewGallery.length - 1;
  titleEl.textContent = path.split(/[\\/]/).pop() || "Media Preview";
  metaEl.textContent = "Loading preview...";
  stage.innerHTML = `<div class="subtitle" style="padding:24px">Loading...</div>`;
  modal.classList.remove("hidden");

  const res = await api().get_media_preview(path, 1280);
  if (!res || !res.ok) {
    metaEl.textContent = res?.error || "Preview unavailable";
    stage.innerHTML = `<div class="subtitle" style="padding:24px">Preview unavailable</div>`;
    return;
  }
  if (res.kind === "image" && res.data_url) {
    metaEl.textContent = `${fmtBytes(res.size_bytes)} · ${res.path}`;
    stage.innerHTML = `<img src="${res.data_url}" alt="${escHtml(res.name)}" />`;
  } else if (res.kind === "video") {
    const dims = res.width && res.height ? `${res.width}x${res.height}` : "";
    const dur = res.duration ? `${res.duration}s` : "";
    const info = [fmtBytes(res.size_bytes), dims, res.codec, dur].filter(Boolean).join(" · ");
    metaEl.textContent = info;
    if (res.video_url) {
      stage.innerHTML = `<video controls autoplay playsinline ${res.poster_data_url ? `poster="${res.poster_data_url}"` : ""} src="${res.video_url}"></video>`;
    } else if (res.poster_data_url) {
      stage.innerHTML = `<img src="${res.poster_data_url}" alt="${escHtml(res.name)}" />`;
    } else {
      stage.innerHTML = `<div class="subtitle" style="padding:24px">Video preview unavailable — click Open in OS</div>`;
    }
  } else {
    metaEl.textContent = `${fmtBytes(res.size_bytes || 0)} · ${res.path}`;
    stage.innerHTML = `<div class="subtitle" style="padding:24px">No inline preview for this file type.</div>`;
  }
}

function escHtml(s) {
  return String(s ?? "")
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function getUnitSpec() {
  const u = (state.settings && state.settings.size_unit) || "MB (1024)";
  if (u === "MB (SI 1000)") return { base: 1000, units: ["B", "KB", "MB", "GB", "TB"], speed: "MB/s", mDiv: 1000000 };
  if (u === "MiB (IEC 1024)") return { base: 1024, units: ["B", "KiB", "MiB", "GiB", "TiB"], speed: "MiB/s", mDiv: 1048576 };
  return { base: 1024, units: ["B", "KB", "MB", "GB", "TB"], speed: "MB/s", mDiv: 1048576 };
}

function num(x, d = 0) {
  const n = Number(x);
  return Number.isFinite(n) ? n : d;
}

function fmtBytes(b) {
  if (b === null || b === undefined || b === "") return "—";
  const n = Number(b);
  if (!Number.isFinite(n) || n < 0) return "—";
  if (n === 0) return "0 B";
  const { base, units } = getUnitSpec();
  let i = 0, v = n;
  while (v >= base && i < units.length - 1) { v /= base; i++; }
  return `${v.toFixed(i === 0 ? 0 : 2)} ${units[i]}`;
}

function fmtSpeed(bps) {
  const { mDiv, speed } = getUnitSpec();
  const n = Number(bps);
  if (!Number.isFinite(n) || n <= 0) return `0.00 ${speed}`;
  return `${(n / mDiv).toFixed(2)} ${speed}`;
}

function fmtSpeedMibs(mibs) {
  const { mDiv, speed } = getUnitSpec();
  const m = Number(mibs);
  if (!Number.isFinite(m) || m <= 0) return `0.00 ${speed}`;
  const val = (m * 1048576) / mDiv;
  return `${val.toFixed(2)} ${speed}`;
}

function fmtDuration(sec) {
  const s = Math.max(0, Math.round(num(sec)));
  if (s >= 3600) {
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    return `${h}h ${m}m`;
  }
  if (s >= 60) {
    const m = Math.floor(s / 60);
    const rem = s % 60;
    return `${m}m ${rem}s`;
  }
  return `${s}s`;
}

function appendLog(line) {
  const el = document.getElementById("status-log");
  if (!el) return;
  const div = document.createElement("div");
  div.textContent = `[${new Date().toLocaleTimeString()}] ${line}`;
  el.appendChild(div);
  el.scrollTop = el.scrollHeight;
}

function setText(id, v) {
  const el = document.getElementById(id);
  if (el) el.textContent = v;
}

let _lastSpeedBps = 0, _lastPct = 0;
function setStatus(text, pct = null, stats = null) {
  document.getElementById("status-text").textContent = String(text == null ? "" : text).replace(/\b(NaN|undefined|Infinity)\b/g, "—");
  const track = document.getElementById("progress-track");
  const fill = document.getElementById("progress-fill");
  const pctEl = document.getElementById("status-pct");
  const cancelBtn = document.getElementById("btn-cancel-task");
  const spd = document.getElementById("status-speed");
  if (pct === null) {
    track.classList.add("hidden");
    cancelBtn.classList.add("hidden");
    pctEl.textContent = "";
    if (spd) spd.classList.add("hidden");
    fill.classList.remove("indeterminate");
    _lastSpeedBps = 0;
  } else {
    if (spd) spd.classList.remove("hidden");
    track.classList.remove("hidden");
    cancelBtn.classList.remove("hidden");
    const pp = Math.min(100, Math.max(0, Math.round(num(pct))));
    fill.style.width = `${pp}%`;
    pctEl.textContent = `${pp}%`;
    _lastPct = pp;
    if (stats && stats.speed_bps !== undefined) _lastSpeedBps = num(stats.speed_bps);
    fill.classList.toggle("indeterminate", pp <= 5 || _lastSpeedBps === 0);
  }
  if (stats) {
    if (stats.task !== undefined) setText("stat-task", stats.phase ? `${stats.task} · ${stats.phase}` : String(stats.task));
    const pill = document.getElementById("phase-pill");
    if (pill) { pill.textContent = stats.phase || ""; pill.classList.toggle("hidden", !stats.phase); }
    if (stats.speed_bps !== undefined) {
      const sp = fmtSpeed(stats.speed_bps);
      document.getElementById("status-speed").textContent = sp;
      document.getElementById("stat-speed").textContent = sp;
    }
    if (stats.avg_speed_bps !== undefined) {
      const elAvg = document.getElementById("stat-avg-speed");
      if (elAvg) elAvg.textContent = fmtSpeed(stats.avg_speed_bps);
    }
    if (stats.elapsed !== undefined) {
      const totEl = stats.total_elapsed !== undefined ? stats.total_elapsed : stats.elapsed;
      const totEta = stats.total_eta_sec !== undefined ? stats.total_eta_sec : stats.eta_sec;
      const etaStr = num(totEta) > 0 ? ` / ETA ${fmtDuration(totEta)}` : "";
      document.getElementById("status-elapsed").textContent = `${fmtDuration(totEl)}${etaStr}`;
      if (num(stats.step_elapsed) > 0) {
        const sEta = num(stats.step_eta_sec) > 0 ? ` (ETA ${fmtDuration(stats.step_eta_sec)})` : "";
        document.getElementById("stat-elapsed").textContent = `Step ${fmtDuration(stats.step_elapsed)}${sEta} · Total ${fmtDuration(totEl)}${etaStr}`;
      } else {
        document.getElementById("stat-elapsed").textContent = `${fmtDuration(totEl)}${etaStr}`;
      }
    }
    if (stats.orig_bytes !== undefined) {
      document.getElementById("stat-processed").textContent = num(stats.orig_bytes) > 0
        ? `${fmtBytes(Math.min(num(stats.processed_bytes), num(stats.orig_bytes)))} / ${fmtBytes(stats.orig_bytes)}`
        : "—";
    }
    if (stats.out_bytes !== undefined) {
      const rat = num(stats.ratio_pct) > 0 ? ` (${num(stats.ratio_pct).toFixed(1)}%)` : "";
      document.getElementById("stat-output").textContent = num(stats.out_bytes) > 0 ? `${fmtBytes(stats.out_bytes)}${rat}` : "—";
    }
  }
}

state.activeSeq = null;
state.lastSeq = null;
state.taskFinished = false;

window.__prismEvent = (event, data) => {
  data = data || {};
  const seq = data.task_seq !== undefined && Number.isFinite(Number(data.task_seq)) ? Number(data.task_seq) : null;
  if (event === "task_progress") {
    if (state.taskFinished) return;
    if (state.activeSeq !== null && seq !== null && seq !== state.activeSeq) return;
  }
  if (event === "log") {
    appendLog(data.line || "");
  } else if (event === "task_start") {
    state.activeSeq = seq;
    state.lastSeq = seq;
    state.taskFinished = false;
    hideDoneBanner();
    appendLog(`Started ${data.task}`);
    setStatus(`Running ${data.task}...`, 5, {
      task: data.task, speed_bps: 0, avg_speed_bps: 0, elapsed: 0, eta_sec: 0,
      orig_bytes: data.orig_bytes || 0, processed_bytes: 0, out_bytes: 0,
    });
  } else if (event === "task_progress") {
    setStatus(`${data.msg || data.task} (${num(data.elapsed).toFixed(1)}s)`, data.pct, data);
  } else if (event === "task_done") {
    state.activeSeq = null;
    state.taskFinished = true;
    const msg = data.ok ? `Done (${num(data.elapsed).toFixed(1)}s)` : `Failed: ${data.error || (data.cancelled ? "Cancelled" : "Unknown error")}`;
    appendLog(`${data.task}: ${msg}`);
    setStatus(msg, null, {
      task: data.ok ? "Idle" : "Failed",
      speed_bps: data.avg_speed_bps || 0,
      avg_speed_bps: data.avg_speed_bps || 0,
      elapsed: data.elapsed || 0,
      eta_sec: 0,
      orig_bytes: data.orig_bytes || 0,
      processed_bytes: data.orig_bytes || 0,
      out_bytes: data.out_bytes || 0,
      ratio_pct: data.ratio_pct || 0,
    });
    showDoneBanner(data);
    if (data.task === "compress" && data.ok && data.output_archive) {
      loadArchive(data.output_archive);
    } else if ((data.task === "extract" || data.task === "repack") && data.ok && state.mode === "fs") {
      refreshFsFolder();
    } else if ((data.task === "media_reencode" || data.task === "media_restore") && data.ok) {
      const box = document.getElementById("media-result-box");
      const txt = document.getElementById("media-result-text");
      const openBtn = document.getElementById("btn-media-open-out");
      if (box && txt) {
        const cnt = data.task === "media_reencode" ? (data.converted_count || 0) : (data.restored || 0);
        const verb = data.task === "media_reencode" ? "Re-encoded" : "Restored";
        const saved = (data.orig_bytes || 0) - (data.out_bytes || 0);
        const savedStr = data.orig_bytes > 0
          ? ` · ${fmtBytes(data.orig_bytes)} &rarr; ${fmtBytes(data.out_bytes)} (${saved >= 0 ? "-" : "+"}${fmtBytes(Math.abs(saved))})`
          : "";
        txt.innerHTML = `<strong>${verb} ${cnt} file(s)</strong> in ${data.elapsed || 0}s${savedStr}`;
        box.classList.remove("hidden");
        state.lastMediaOutDir = data.output_dir || "";
        if (openBtn) openBtn.classList.toggle("hidden", !state.lastMediaOutDir);
      }
    }
  } else if (event === "folder_size") {
    const qItem = state.compQueue.find((x) => x.path === data.path);
    if (qItem) {
      qItem.size = data.size;
      renderCompQueue();
    }
    const mItem = state.mediaQueue.find((x) => x.path === data.path);
    if (mItem) {
      mItem.size = data.size;
      renderMediaQueue();
    }
    if (data.request_id !== state.folderReqId) return;
    const item = state.fsItems.find((x) => x.path === data.path);
    if (item) {
      item.size = data.size;
      item.size_source = data.source || "";
      const cell = document.querySelector(`.fs-size-cell[data-path="${CSS.escape(data.path)}"]`);
      if (cell) {
        cell.textContent = fmtBytes(data.size);
        cell.title = data.source === "everything" ? "Size via Everything" : "Size via Native Fast Scan";
      }
    }
  } else if (event === "scan_progress") {
    const sf = (data.scanned_files || 0).toLocaleString();
    const msg = data.phase === "probing"
      ? `Probing compressibility ${data.probed || 0}/${data.total_to_probe || 0}... (${data.found || 0} compressible found)`
      : `Walking drive... ${sf} files (${data.files_per_sec || 0}/s, ${fmtBytes(data.scanned_bytes)}) — ${data.current_dir || ""}`;
    document.getElementById("opt-summary").textContent = msg;
    setStatus(msg, data.pct || 25);
  } else if (event === "scan_done") {
    document.getElementById("btn-opt-scan").disabled = false;
    state.scanCandidates = data.candidates || [];
    state.selectedScan.clear();
    renderScanResults(data);
    appendLog(`Scan complete: ${data.total_candidates || 0} candidates`);
    setStatus("Scan complete", null);
  } else if (event === "bench_done") {
    document.getElementById("btn-bench-run").disabled = false;
    loadCustomBenchmarks();
    if (!data.ok && data.error) notify(data.error);
  }
};

function switchView(name) {
  document.querySelectorAll(".nav-item").forEach((b) => b.classList.toggle("active", b.dataset.view === name));
  document.querySelectorAll(".view").forEach((v) => v.classList.toggle("active", v.id === `view-${name}`));
  if (name === "vault") refreshVault();
  if (name === "benchmarks") { loadBenchmarks(); loadCustomBenchmarks(); }
  if (name === "settings") loadSettings();
  if (name === "compress") renderCompQueue();
  if (name === "media" && typeof renderMediaQueue === "function") renderMediaQueue();
  if (name === "optimizer" && !state.optQuickLoaded) loadOptQuickFolders();
}

function updateNavButtons() {
  document.getElementById("btn-exp-hist-back").disabled = state.fsHistIdx <= 0;
  document.getElementById("btn-exp-hist-fwd").disabled = state.fsHistIdx >= state.fsHistory.length - 1;
}

async function loadFsFolder(path = "", pushHistory = true) {
  state.mode = "fs";
  setArchiveActionsVisible(false);
  state.fsPath = path;
  state.fsSelected.clear();
  if (pushHistory && state.fsHistory[state.fsHistIdx] !== path) {
    state.fsHistory = state.fsHistory.slice(0, state.fsHistIdx + 1);
    state.fsHistory.push(path);
    state.fsHistIdx = state.fsHistory.length - 1;
  }
  updateNavButtons();
  document.getElementById("exp-address").value = path;
  document.getElementById("btn-exp-back-fs").classList.add("hidden");
  document.getElementById("exp-inspector").classList.add("hidden");
  document.getElementById("exp-loaded").classList.remove("with-inspector");
  ["btn-exp-verify", "btn-exp-extract-sel", "btn-exp-extract-all"].forEach((id) =>
    document.getElementById(id).classList.add("hidden")
  );
  ["btn-exp-send-queue", "btn-exp-send-bench", "btn-exp-extract-fs", "btn-exp-repack", "btn-exp-compress-sel", "btn-exp-compress-tog"].forEach((id) => {
    const el = document.getElementById(id);
    el.classList.remove("hidden");
    el.disabled = true;
  });
  document.getElementById("exp-subtitle").textContent = path || "Local Drives";
  await refreshFsFolder();
}

function sortFsItems(items) {
  const { key, dir } = state.fsSort;
  return [...items].sort((a, b) => {
    if (key !== "size" && a.is_dir !== b.is_dir) return a.is_dir ? -1 : 1;
    if (key === "size") return ((a.size || 0) - (b.size || 0)) * dir;
    if (key === "type") {
      const ta = a.is_dir ? "Folder" : (a.is_prism ? "PRISM" : "File");
      const tb = b.is_dir ? "Folder" : (b.is_prism ? "PRISM" : "File");
      return ta.localeCompare(tb) * dir;
    }
    return a.name.localeCompare(b.name) * dir;
  });
}

function renderFsTable() {
  const items = sortFsItems(state.fsItems);
  const tbody = document.getElementById("exp-tbody");
  setExpCount(items.length);
  tbody.innerHTML = !items.length ? emptyRow(5, "\u{1F4C2}", "This folder is empty", "Nothing matches here. Drop files anywhere to add them to the Compress queue.", [["btn-comp-add-files", "+ Add Files to Compress"]]) : items.map((it) => {
    const sizeText = it.is_dir && state.fsPath
      ? (it.size >= 0 ? fmtBytes(it.size) : "...")
      : fmtBytes(it.size);
    let actions = "";
    if (it.is_dir) {
      actions = `<button class="btn-secondary btn-sm btn-fs-open" data-path="${escHtml(it.path)}">Open</button>`;
      if (state.fsPath) {
        actions += `<button class="btn-secondary btn-sm btn-fs-queue" data-path="${escHtml(it.path)}">+ Queue</button>`;
        actions += `<button class="btn-secondary btn-sm btn-fs-bench" data-path="${escHtml(it.path)}">Bench</button>`;
      }
    } else if (it.is_prism) {
      actions = `<button class="btn-secondary btn-sm btn-open-arc" data-path="${escHtml(it.path)}">Inspect</button>
                 <button class="btn-secondary btn-sm btn-arc-ext" data-path="${escHtml(it.path)}">Extract</button>`;
    } else {
      actions = `<button class="btn-secondary btn-sm btn-fs-open-file" data-path="${escHtml(it.path)}">Open</button>
                 ${isPreviewableFile(it.path) ? `<button class="btn-secondary btn-sm btn-fs-preview" data-path="${escHtml(it.path)}">Preview</button>` : ""}
                 <button class="btn-secondary btn-sm btn-fs-queue" data-path="${escHtml(it.path)}">+ Queue</button>
                 <button class="btn-secondary btn-sm btn-fs-bench" data-path="${escHtml(it.path)}">Bench</button>`;
    }
    return `
      <tr>
        <td><input type="checkbox" class="fs-cb" data-path="${escHtml(it.path)}" ${state.fsSelected.has(it.path) ? "checked" : ""} /></td>
        <td class="row-link" data-dir="${it.is_dir}" data-prism="${it.is_prism}" data-path="${escHtml(it.path)}">
          ${it.is_dir ? "📁" : (it.is_prism ? "📦" : "📄")} ${escHtml(it.name)}
        </td>
        <td class="fs-size-cell" data-path="${escHtml(it.path)}" title="${escHtml(it.size_source || "")}">${sizeText}</td>
        <td>${it.is_dir ? "Folder" : (it.is_prism ? "PRISM Archive" : "File")}</td>
        <td><div class="action-cell">${actions}</div></td>
      </tr>
    `;
  }).join("");

  tbody.querySelectorAll(".row-link").forEach((el) => {
    el.ondblclick = () => {
      if (el.dataset.dir === "true") loadFsFolder(el.dataset.path);
      else if (el.dataset.prism === "true") loadArchive(el.dataset.path);
      else api().fs_open_os(el.dataset.path);
    };
  });
  tbody.querySelectorAll(".btn-fs-open").forEach((b) => (b.onclick = () => loadFsFolder(b.dataset.path)));
  tbody.querySelectorAll(".btn-fs-open-file").forEach((b) => (b.onclick = () => api().fs_open_os(b.dataset.path)));
  tbody.querySelectorAll(".btn-fs-preview").forEach((b) => (b.onclick = () => {
    const gallery = items.filter((x) => !x.is_dir && !x.is_prism && isPreviewableFile(x.path)).map((x) => x.path);
    openMediaLightbox(b.dataset.path, gallery);
  }));
  tbody.querySelectorAll(".btn-open-arc").forEach((b) => (b.onclick = () => loadArchive(b.dataset.path)));
  tbody.querySelectorAll(".btn-arc-ext").forEach((b) => (b.onclick = () => openExtractModal(b.dataset.path, null)));
  tbody.querySelectorAll(".btn-fs-queue").forEach((b) => (b.onclick = () => addPathsToQueue([b.dataset.path])));
  tbody.querySelectorAll(".btn-fs-bench").forEach((b) => (b.onclick = () => sendToBenchmark(b.dataset.path)));
  tbody.querySelectorAll(".fs-cb").forEach((cb) => {
    cb.onchange = () => {
      if (cb.checked) state.fsSelected.add(cb.dataset.path);
      else state.fsSelected.delete(cb.dataset.path);
      const dis = state.fsSelected.size === 0;
      const hasPrism = Array.from(state.fsSelected).some((p) => p.toLowerCase().endsWith(".prism"));
      const hasRepackArc = Array.from(state.fsSelected).some((p) => /\.(7z|zip|tar|gz|tgz|xz|rar|prism)$/i.test(p));
      document.getElementById("btn-exp-send-queue").disabled = dis;
      document.getElementById("btn-exp-send-bench").disabled = dis;
      document.getElementById("btn-exp-extract-fs").disabled = !hasPrism;
      document.getElementById("btn-exp-repack").disabled = !hasRepackArc;
      document.getElementById("btn-exp-compress-sel").disabled = dis;
      document.getElementById("btn-exp-compress-tog").disabled = dis;
      updateSelBar();
    };
  });
  bindEmptyCtas(tbody);
  updateSelBar();
}

async function refreshFsFolder() {
  const query = document.getElementById("exp-search").value || "";
  const res = await api().fs_list(state.fsPath, query);
  state.fsParent = res.parent || "";
  state.fsItems = res.items || [];
  document.getElementById("exp-select-all").checked = false;

  const bc = document.getElementById("exp-breadcrumbs");
  let bcHtml = `<span class="crumb" data-path="">Drives</span>`;
  if (state.fsPath) {
    const raw = state.fsPath.replace(/[\\/]+$/, "");
    const crumbs = [];
    if (state.fsPath.startsWith("\\\\")) {
      const parts = state.fsPath.slice(2).split(/[\\/]+/).filter(Boolean);
      if (parts.length >= 2) {
        let acc = `\\\\${parts[0]}\\${parts[1]}`;
        crumbs.push({ label: acc, path: acc });
        for (let i = 2; i < parts.length; i++) {
          acc += `\\${parts[i]}`;
          crumbs.push({ label: parts[i], path: acc });
        }
      } else if (parts.length === 1) {
        const acc = `\\\\${parts[0]}`;
        crumbs.push({ label: acc, path: acc });
      }
    } else {
      const parts = (raw || state.fsPath).split(/[\\/]+/).filter(Boolean);
      let acc = "";
      for (let i = 0; i < parts.length; i++) {
        const p = parts[i];
        if (i === 0 && /^[A-Za-z]:$/.test(p)) {
          acc = `${p}\\`;
          crumbs.push({ label: acc, path: acc });
        } else {
          acc = acc ? (acc.endsWith("\\") ? `${acc}${p}` : `${acc}\\${p}`) : p;
          crumbs.push({ label: p, path: acc });
        }
      }
    }
    for (const c of crumbs) {
      bcHtml += ` / <span class="crumb" data-path="${escHtml(c.path)}">${escHtml(c.label)}</span>`;
    }
  }
  bc.innerHTML = bcHtml;
  bc.querySelectorAll(".crumb").forEach((el) => (el.onclick = () => loadFsFolder(el.dataset.path)));

  renderFsTable();

  if (state.fsPath) {
    const unresolvedDirs = state.fsItems.filter((it) => it.is_dir && it.size < 0).map((it) => it.path);
    if (unresolvedDirs.length) {
      state.folderReqId += 1;
      api().fs_folder_sizes(state.folderReqId, unresolvedDirs);
    }
  }
}

async function loadArchive(path) {
  setStatus("Loading archive...", 15);
  const res = await api().open_archive(path);
  setStatus("Ready", null);
  if (!res.ok) return notify(res.error);

  state.mode = "archive";
  setArchiveActionsVisible(true);
  state.archive = path;
  state.prefix = "";
  state.selectedEntries.clear();
  document.getElementById("exp-address").value = path;
  document.getElementById("btn-exp-back-fs").classList.remove("hidden");
  document.getElementById("exp-inspector").classList.remove("hidden");
  document.getElementById("exp-loaded").classList.add("with-inspector");
  ["btn-exp-send-queue", "btn-exp-send-bench", "btn-exp-extract-fs", "btn-exp-repack", "btn-exp-compress-sel", "btn-exp-compress-tog"].forEach((id) =>
    document.getElementById(id).classList.add("hidden")
  );
  ["btn-exp-verify", "btn-exp-extract-sel", "btn-exp-extract-all"].forEach((id) =>
    document.getElementById(id).classList.remove("hidden")
  );
  document.getElementById("exp-subtitle").textContent = path;
  ["btn-exp-verify", "btn-exp-extract-all"].forEach((id) => (document.getElementById(id).disabled = false));

  const m = res.meta;
  const sav = Math.max(0, Math.min(100, m.savings_pct || 0));
  document.getElementById("exp-savings-pct").textContent = `${sav.toFixed(1)}%`;
  document.getElementById("exp-ring-fg").style.strokeDashoffset = String(314 - (314 * sav) / 100);
  document.getElementById("exp-meta-kv").innerHTML = `
    <div class="kv-row"><span>Original</span><strong>${fmtBytes(m.orig_bytes)}</strong></div>
    <div class="kv-row"><span>Archive</span><strong>${fmtBytes(m.archive_bytes)}</strong></div>
    <div class="kv-row"><span>Saved Bytes</span><strong>${fmtBytes(Math.max(0, num(m.orig_bytes) - num(m.archive_bytes)))}</strong></div>
    <div class="kv-row"><span>Compression Ratio</span><strong>${num(m.archive_bytes) > 0 ? (num(m.orig_bytes) / num(m.archive_bytes)).toFixed(2) + "\u00d7" : "\u2014"}</strong></div>
    <div class="kv-row"><span>Entries</span><strong>${escHtml(res.total_entries)}</strong></div>
    <div class="kv-row"><span>Algorithm</span><strong>${escHtml(m.algorithm)}</strong></div>
  `;
  await refreshFolder();
}

async function refreshFolder() {
  const query = document.getElementById("exp-search").value || "";
  const res = await api().list_folder(state.prefix, query, 0, 300);
  state.arcItems = res.items || [];
  document.getElementById("exp-select-all").checked = false;
  const bc = document.getElementById("exp-breadcrumbs");
  const parts = state.prefix.split("/").filter(Boolean);
  let html = `<span class="crumb" data-prefix="">root</span>`;
  let acc = "";
  for (const p of parts) {
    acc += `${p}/`;
    html += ` / <span class="crumb" data-prefix="${escHtml(acc)}">${escHtml(p)}</span>`;
  }
  bc.innerHTML = html;
  bc.querySelectorAll(".crumb").forEach((el) => {
    el.onclick = () => { state.prefix = el.dataset.prefix; refreshFolder(); };
  });

  const tbody = document.getElementById("exp-tbody");
  setExpCount(state.arcItems.length);
  tbody.innerHTML = !state.arcItems.length ? emptyRow(5, "\u{1F4ED}", "No entries here", "This folder has no entries matching your filter.", []) : state.arcItems.map((it) => `
    <tr>
      <td><input type="checkbox" class="exp-cb" data-path="${escHtml(it.path)}" ${state.selectedEntries.has(it.path) ? "checked" : ""} /></td>
      <td class="row-link" data-dir="${it.is_dir}" data-path="${escHtml(it.path)}">${it.is_dir ? "📁" : "📄"} ${escHtml(it.name)}</td>
      <td>${fmtBytes(it.size)}</td>
      <td>${escHtml(it.is_dir ? "Folder" : (it.kind || "File"))}</td>
      <td><div class="action-cell">${it.is_dir
        ? `<button class="btn-secondary btn-sm btn-arc-dir" data-path="${escHtml(it.path)}">Open</button>`
        : `<button class="btn-secondary btn-sm btn-open-direct" data-path="${escHtml(it.path)}">Open</button>`}</div></td>
    </tr>
  `).join("");

  tbody.querySelectorAll(".row-link").forEach((el) => {
    el.ondblclick = () => {
      if (el.dataset.dir === "true") { state.prefix = el.dataset.path; refreshFolder(); }
      else api().open_entry_direct(state.archive, el.dataset.path, true);
    };
  });
  tbody.querySelectorAll(".btn-arc-dir").forEach((b) => (b.onclick = () => { state.prefix = b.dataset.path; refreshFolder(); }));
  tbody.querySelectorAll(".btn-open-direct").forEach((b) => (b.onclick = () => api().open_entry_direct(state.archive, b.dataset.path, true)));
  tbody.querySelectorAll(".exp-cb").forEach((cb) => {
    cb.onchange = () => {
      if (cb.checked) state.selectedEntries.add(cb.dataset.path);
      else state.selectedEntries.delete(cb.dataset.path);
      document.getElementById("btn-exp-extract-sel").disabled = state.selectedEntries.size === 0;
      updateSelBar();
    };
  });
  updateSelBar();
}

function askOverwriteModal(conflicts, totalCount) {
  return new Promise((resolve) => {
    const modal = document.getElementById("modal-overwrite");
    const cnt = totalCount || conflicts.length;
    document.getElementById("modal-ow-msg").textContent = `${cnt} existing file(s) would be overwritten. Review below:`;
    document.getElementById("modal-ow-list").innerHTML = conflicts.map((c) =>
      typeof c === "string" ? `<div>${escHtml(c)}</div>` : `<div>${escHtml(c.rel)} (existing: ${fmtBytes(c.existing_bytes)} &rarr; archive: ${fmtBytes(c.archive_bytes)})</div>`
    ).join("");
    modal.classList.remove("hidden");
    const done = (val) => { modal.classList.add("hidden"); resolve(val); };
    document.getElementById("ow-cancel").onclick = () => done(null);
    document.getElementById("ow-skip").onclick = () => done("skip");
    document.getElementById("ow-yes").onclick = () => done("overwrite");
  });
}

async function resolveOverwrite(paths, policy) {
  if (policy !== "ask") return policy;
  const chk = await api().check_conflicts(paths);
  if (!chk.has_conflicts) return "overwrite";
  return await askOverwriteModal(chk.conflicts, chk.total_conflicts);
}

async function resolveExtractOverwrite(archivePath, outDir, entries, policy, createSub = false) {
  if (policy !== "ask") return policy;
  const chk = await api().check_extract_conflicts(archivePath, outDir, entries, createSub);
  if (!chk.has_conflicts) return "overwrite";
  return await askOverwriteModal(chk.conflicts, chk.total_conflicts);
}

async function openRepackModal(archivePath, opts = {}) {
  const modal = document.getElementById("modal-repack");
  const sumEl = document.getElementById("rp-summary");
  const resBanner = document.getElementById("rp-resume-banner");
  const modeSel = document.getElementById("rp-mode");
  const outEl = document.getElementById("rp-out-dir");
  const lvlEl = document.getElementById("rp-level");
  const thEl = document.getElementById("rp-threads");
  const natEl = document.getElementById("rp-native-img");
  const imgEl = document.getElementById("rp-img-mode");
  const vidEl = document.getElementById("rp-vid-mode");
  const audEl = document.getElementById("rp-aud-mode");
  const polEl = document.getElementById("rp-orig-policy");

  sumEl.textContent = "Inspecting archive...";
  resBanner.classList.add("hidden");
  lvlEl.value = String(opts.level || (state.settings && state.settings.default_level) || 5);
  if (thEl) thEl.value = String((state.settings && state.settings.default_threads) || 0);
  natEl.checked = (state.settings && state.settings.media_image_mode === "native" && state.settings.media_video_mode === "native" && state.settings.media_audio_mode === "native");
  imgEl.value = (state.settings && state.settings.media_image_mode) || "off";
  vidEl.value = (state.settings && state.settings.media_video_mode) || "off";
  if (audEl) audEl.value = (state.settings && state.settings.media_audio_mode) || "off";
  polEl.value = "keep";

  const _syncBitBtn = () => {
    const nat = !!natEl.checked;
    for (const el of [imgEl, vidEl, audEl]) {
      if (el) {
        el.disabled = nat;
        el.style.opacity = nat ? "0.45" : "1";
      }
    }
  };
  natEl.onchange = _syncBitBtn;
  _syncBitBtn();
  modal.classList.remove("hidden");

  let info = null;
  try {
    info = await api().inspect_repack_archive(archivePath, opts.outDir || "");
  } catch (err) {
    sumEl.textContent = `Inspection failed: ${err}`;
    appendLog(`Repack inspect error: ${err}`);
    return;
  }
  if (!info || !info.ok) {
    sumEl.textContent = `Inspection failed: ${(info && info.error) || "Unknown error"}`;
    appendLog(`Repack inspect error: ${(info && info.error) || "Unknown error"}`);
    return;
  }
  outEl.value = opts.outDir || info.output_dir || "";
  modeSel.value = info.recommended_mode || "single_streaming";
  const dupNote = info.prescan_dup_bytes > 0 ? ` | Cross-folder dups: ${fmtBytes(info.prescan_dup_bytes)}` : "";
  sumEl.textContent = `Archive: ${fmtBytes(info.orig_archive_bytes)} | Uncompressed: ${fmtBytes(info.total_uncompressed_bytes)} (${info.folder_count} folders, largest ${fmtBytes(info.max_item_bytes)})${dupNote} | Free: ${fmtBytes(info.free_bytes)}`;
  if (info.resumable_done_count > 0) {
    resBanner.textContent = `Resumable checkpoint found: ${info.resumable_done_count} of ${info.folder_count} folders already verified and will be skipped.`;
    resBanner.classList.remove("hidden");
  }

  document.getElementById("btn-rp-browse").onclick = async () => {
    const d = await api().pick_folder();
    if (d) outEl.value = d;
  };
  document.getElementById("rp-cancel").onclick = () => modal.classList.add("hidden");
  const _launchRepack = async (effImg, effVid, effAud) => {
    modal.classList.add("hidden");
    try {
      const th = thEl ? Number(thEl.value || 0) : 0;
      const r = await api().start_repack_archive(archivePath, outEl.value.trim(), modeSel.value, Number(lvlEl.value || 5), effImg, effVid, polEl.value, th, effAud);
      if (!r || !r.ok) {
        const msg = `Repack failed: ${(r && r.error) || "Unknown error"}`;
        appendLog(msg);
        setStatus(msg, null);
        notify(msg);
      }
    } catch (err) {
      const msg = `Repack error: ${err}`;
      appendLog(msg);
      setStatus(msg, null);
      notify(msg);
    }
  };
  document.getElementById("rp-go").onclick = () => {
    const nat = !!natEl.checked;
    _launchRepack(
      nat ? "native" : imgEl.value,
      nat ? "native" : vidEl.value,
      nat ? "native" : (audEl ? audEl.value : "off")
    );
  };
}

function openExtractModal(archivePath, entries = null) {
  if (!archivePath) return;
  const modal = document.getElementById("modal-extract");
  const destEl = document.getElementById("ext-dest");
  const subEl = document.getElementById("ext-create-sub");
  const owEl = document.getElementById("ext-overwrite");
  const prevEl = document.getElementById("ext-preview");

  const arcName = archivePath.split(/[\\/]/).pop() || "archive.prism";
  const stem = arcName.replace(/\.prism$/i, "") || "extracted";
  const parentDir = archivePath.replace(/[\\/][^\\/]+$/, "") || state.fsPath || "";
  const singleDir = (entries && entries.length === 1 && entries[0].endsWith("/")) ? entries[0] : "";
  const subName = singleDir ? singleDir.replace(/\/+$/, "").split("/").pop() : stem;

  document.getElementById("ext-arc-label").textContent = entries && entries.length
    ? `${arcName} (${entries.length} selected item(s))`
    : arcName;
  destEl.value = parentDir;
  subEl.checked = !(entries && entries.length) || !!singleDir;
  if (subEl.parentElement) {
    subEl.parentElement.lastChild.textContent = ` Create subfolder (${subName})`;
  }
  owEl.value = (state.settings && state.settings.overwrite_policy) || "ask";

  const updatePreview = () => {
    const base = destEl.value.trim().replace(/[\\/]+$/, "");
    const target = subEl.checked ? (base ? `${base}\\${subName}` : subName) : (base || "(choose folder)");
    prevEl.textContent = `Target: ${target}`;
  };
  updatePreview();
  destEl.oninput = updatePreview;
  subEl.onchange = updatePreview;

  document.getElementById("btn-ext-browse").onclick = async () => {
    const picked = await api().pick_folder();
    if (picked) { destEl.value = picked; updatePreview(); }
  };
  document.getElementById("ext-cancel").onclick = () => modal.classList.add("hidden");

  const mediaStatus = document.getElementById("ext-media-status");
  const imgRow = document.getElementById("ext-media-img-row");
  const vidRow = document.getElementById("ext-media-vid-row");
  document.getElementById("ext-restore-img").value = (state.settings && state.settings.extract_restore_images) || "restore";
  document.getElementById("ext-restore-vid").value = (state.settings && state.settings.extract_restore_videos) || "modern";
  if (mediaStatus) mediaStatus.textContent = "Checking archive for optimized media...";
  imgRow.classList.add("hidden");
  vidRow.classList.add("hidden");
  api().inspect_archive_media(archivePath).then((m) => {
    if (!m || (!m.has_media_manifest && !m.has_restorable_images)) {
      if (mediaStatus) mediaStatus.textContent = "No re-encoded media detected — extracts 100% bit-exact original files.";
      return;
    }
    if (mediaStatus) mediaStatus.textContent = "Optimized media detected — choose extraction format:";
    if (m.image_count > 0) {
      document.getElementById("ext-media-img-label").textContent = `Images (${m.image_count} ${m.image_codecs.join("/")})`;
      imgRow.classList.remove("hidden");
    }
    if (m.video_count > 0) {
      document.getElementById("ext-media-vid-label").textContent = `Videos (${m.video_count} ${m.video_codecs.join("/")})`;
      vidRow.classList.remove("hidden");
    }
  });

  const runExtract = async (useSub) => {
    const dest = destEl.value.trim();
    if (!dest) return notify("Choose a destination folder.");
    const restoreImg = !imgRow.classList.contains("hidden") && document.getElementById("ext-restore-img").value === "restore";
    const restoreVid = !vidRow.classList.contains("hidden") && document.getElementById("ext-restore-vid").value === "restore";
    modal.classList.add("hidden");
    const pol = await resolveExtractOverwrite(archivePath, dest, entries, owEl.value, useSub);
    if (pol) api().start_extract(archivePath, dest, entries, pol, useSub, restoreImg, restoreVid);
  };
  document.getElementById("ext-go").onclick = () => runExtract(subEl.checked);
  modal.classList.remove("hidden");
}

async function addPathsToQueue(paths) {
  const existing = new Set(state.compQueue.map((x) => x.path));
  const fresh = paths.filter((p) => p && !existing.has(p));
  if (!fresh.length) {
    setStatus("Item(s) already in Compress Queue", null);
    return;
  }
  const fromFs = [];
  const needInspect = [];
  for (const p of fresh) {
    const hit = state.fsItems.find((x) => x.path === p);
    if (hit) fromFs.push({ path: hit.path, name: hit.name, is_dir: !!hit.is_dir, size: hit.size ?? -1 });
    else needInspect.push(p);
  }
  const inspected = needInspect.length ? await api().inspect_paths(needInspect) : [];
  const added = [...fromFs, ...(Array.isArray(inspected) ? inspected : [])];
  state.compQueue.push(...added);
  renderCompQueue(); // output auto-naming is handled solely by afterCompQueueRender
  setStatus(`Added ${added.length} item(s) to Compress Queue`, null);
  const unresolved = added.filter((x) => x.is_dir && x.size < 0).map((x) => x.path);
  if (unresolved.length) {
    state.folderReqId += 1;
    api().fs_folder_sizes(state.folderReqId, unresolved);
  }
}

function sendToBenchmark(path) {
  if (!path) return;
  document.getElementById("bench-target").value = path;
  switchView("benchmarks");
  document.querySelectorAll(".subtab-btn").forEach((x) => x.classList.toggle("active", x.dataset.benchTab === "custom"));
  document.getElementById("bench-tab-corpus").classList.add("hidden");
  document.getElementById("bench-tab-custom").classList.remove("hidden");
  setStatus(`Ready to benchmark: ${path}`, null);
}

function renderCompQueue() {
  const badge = document.getElementById("nav-comp-badge");
  if (state.compQueue.length > 0) {
    badge.textContent = String(state.compQueue.length);
    badge.classList.remove("hidden");
  } else {
    badge.classList.add("hidden");
  }
  const totalBytes = state.compQueue.reduce((a, x) => a + (x.size || 0), 0);
  document.getElementById("comp-queue-summary").textContent = `${state.compQueue.length} item(s) · ${fmtBytes(totalBytes)}`;
  const isArcItem = (it) => !it.is_dir && /\.(7z|zip|tar|gz|tgz|xz|rar|prism)$/i.test(it.path);
  document.getElementById("comp-tbody").innerHTML = !state.compQueue.length ? emptyRow(4, "\u{1F5DC}", "Compress queue is empty", "Drop files or folders anywhere in this window, or add them below.", [["btn-comp-add-files", "+ Add Files"], ["btn-comp-add-folder", "+ Add Folder"]]) : state.compQueue.map((it, idx) => `
    <tr>
      <td title="${escHtml(it.path)}">${escHtml(it.name)}<br><small style="color:var(--text-muted)">${escHtml(it.path)}</small></td>
      <td>${it.is_dir ? "Folder" : (isArcItem(it) ? "Archive" : "File")}</td>
      <td>${fmtBytes(it.size)}</td>
      <td class="action-cell">
        ${isArcItem(it) ? `<button class="btn-secondary btn-sm btn-comp-repack" data-path="${escHtml(it.path)}">Recompress</button>` : ""}
        <button class="btn-ghost btn-sm btn-comp-rm" data-idx="${idx}">&times; Remove</button>
      </td>
    </tr>
  `).join("");
  bindEmptyCtas(document.getElementById("comp-tbody"));
  const startBtn = document.getElementById("btn-comp-start");
  if (startBtn) {
    const allArcs = state.compQueue.length > 0 && state.compQueue.every(isArcItem);
    startBtn.textContent = allArcs ? "Start Recompress" : "Start Compression";
  }
  document.querySelectorAll(".btn-comp-repack").forEach((b) => {
    b.onclick = () => openRepackModal(b.dataset.path, { level: Number(document.getElementById("comp-level").value || 5) });
  });
  document.querySelectorAll(".btn-comp-rm").forEach((b) => {
    b.onclick = () => {
      state.compQueue.splice(Number(b.dataset.idx), 1);
      renderCompQueue();
    };
  });
}

function updateOptActionButtons() {
  const dis = state.selectedScan.size === 0;
  ["btn-opt-reencode", "btn-opt-compress", "btn-opt-compress-together", "btn-opt-vault", "btn-opt-run-recommended"].forEach((id) => {
    const el = document.getElementById(id);
    if (el) el.disabled = dis;
  });
}

function renderOptKpis() {
  let mediaSav = 0;
  let compSav = 0;
  let selSav = 0;
  for (const c of state.scanCandidates) {
    const sav = c.est_saved_bytes || 0;
    if (c.recommended_action === "reencode") mediaSav += sav;
    else compSav += sav;
    if (state.selectedScan.has(c.path)) selSav += sav;
  }
  document.getElementById("opt-kpi-total").textContent = fmtBytes(mediaSav + compSav);
  document.getElementById("opt-kpi-media").textContent = fmtBytes(mediaSav);
  document.getElementById("opt-kpi-comp").textContent = fmtBytes(compSav);
  document.getElementById("opt-kpi-sel").textContent = fmtBytes(selSav);
}

function getFilteredOptCandidates() {
  const q = (state.optSearch || "").trim().toLowerCase();
  const f = state.optFilter || "all";
  let list = state.scanCandidates.filter((c) => {
    if (f === "media" && c.source_kind !== "media_folder" && c.source_kind !== "media_file") return false;
    if (f === "folder" && c.source_kind !== "folder" && c.source_kind !== "media_folder") return false;
    if (f === "archive" && c.source_kind !== "archive") return false;
    if (f === "file" && c.source_kind !== "file" && c.source_kind !== "media_file") return false;
    if (q && !c.name.toLowerCase().includes(q) && !c.path.toLowerCase().includes(q)) return false;
    return true;
  });
  const s = state.optSort || "saved";
  list = [...list].sort((a, b) => {
    if (s === "size") return (b.size_bytes || 0) - (a.size_bytes || 0);
    if (s === "pct") return (b.est_savings_pct || 0) - (a.est_savings_pct || 0);
    if (s === "age") return (b.age_days || 0) - (a.age_days || 0);
    if (s === "name") return (a.name || "").localeCompare(b.name || "");
    return (b.est_saved_bytes || 0) - (a.est_saved_bytes || 0);
  });
  return list;
}

async function showOptPreview(c) {
  if (!c) return;
  state.optActivePath = c.path;
  document.querySelectorAll("#opt-tbody tr").forEach((tr) => {
    tr.classList.toggle("row-active", tr.dataset.path === c.path);
  });
  const body = document.getElementById("opt-preview-body");
  const fullBtn = document.getElementById("btn-opt-preview-full");
  if (!body) return;
  fullBtn.classList.add("hidden");
  body.innerHTML = `<p class="subtitle">Loading preview for ${escHtml(c.name)}...</p>`;

  const res = await api().get_media_preview(c.path, 640);
  if (state.optActivePath !== c.path) return;

  let mediaHtml = "";
  if (res && res.ok) {
    if (res.kind === "image" && res.data_url) {
      mediaHtml = `<div class="preview-media-stage"><img id="opt-prev-img" src="${res.data_url}" alt="${escHtml(c.name)}" /></div>`;
      fullBtn.classList.remove("hidden");
      fullBtn.onclick = () => openMediaLightbox(c.path, [c.path]);
    } else if (res.kind === "video") {
      if (res.video_url) {
        mediaHtml = `<div class="preview-media-stage"><video controls playsinline ${res.poster_data_url ? `poster="${res.poster_data_url}"` : ""} src="${res.video_url}"></video></div>`;
      } else if (res.poster_data_url) {
        mediaHtml = `<div class="preview-media-stage"><img id="opt-prev-img" src="${res.poster_data_url}" alt="${escHtml(c.name)}" /></div>`;
      }
      fullBtn.classList.remove("hidden");
      fullBtn.onclick = () => openMediaLightbox(c.path, [c.path]);
    } else if (res.kind === "folder") {
      const samples = res.samples || [];
      if (samples.length) {
        const gallery = samples.map((s) => s.path);
        mediaHtml = `<div class="preview-thumb-grid">${samples.map((s) => `
          <div class="preview-thumb" data-path="${escHtml(s.path)}" title="${escHtml(s.name)}">
            ${s.thumb_data_url ? `<img src="${s.thumb_data_url}" alt="${escHtml(s.name)}" />` : ""}
            <span>${escHtml(s.name)}</span>
          </div>
        `).join("")}</div>`;
        setTimeout(() => {
          body.querySelectorAll(".preview-thumb").forEach((el) => {
            el.onclick = () => openMediaLightbox(el.dataset.path, gallery);
          });
        }, 0);
      } else {
        mediaHtml = `<p class="subtitle">No image/video thumbnails found in top levels.</p>`;
      }
    }
  }

  const mc = c.media_counts || {};
  const mediaDesc = (mc.jpg || mc.png || mc.video)
    ? `${(mc.jpg || 0) + (mc.png || 0)} img, ${mc.video || 0} vid`
    : "—";
  body.innerHTML = `
    ${mediaHtml}
    <div class="kv-list">
      <div class="kv-row"><span>Name</span><strong>${escHtml(c.name)}</strong></div>
      <div class="kv-row"><span>Size</span><strong>${fmtBytes(c.size_bytes)}</strong></div>
      <div class="kv-row"><span>Est. Savings</span><strong>${fmtBytes(c.est_saved_bytes)} (${c.est_savings_pct}%)</strong></div>
      <div class="kv-row"><span>Age</span><strong>${c.age_days} days</strong></div>
      <div class="kv-row"><span>Media</span><strong>${mediaDesc}</strong></div>
    </div>
    <div class="input-row" style="flex-wrap:wrap;margin-top:4px">
      <button class="btn-secondary btn-sm" id="opt-prev-open">Open in Explorer</button>
      ${c.is_dir ? `<button class="btn-secondary btn-sm" id="opt-prev-drill">Drill In</button>` : ""}
      ${c.recommended_action === "reencode" ? `<button class="btn-secondary btn-sm" id="opt-prev-media">Media Tab</button>` : ""}
    </div>
  `;
  const imgEl = document.getElementById("opt-prev-img");
  if (imgEl) imgEl.onclick = () => openMediaLightbox(c.path, [c.path]);
  document.getElementById("opt-prev-open").onclick = () => api().fs_open_in_explorer(c.path);
  const drillBtn = document.getElementById("opt-prev-drill");
  if (drillBtn) drillBtn.onclick = () => { if (window.__drillIntoOptFolder) window.__drillIntoOptFolder(c.path); };
  const medBtn = document.getElementById("opt-prev-media");
  if (medBtn) medBtn.onclick = () => {
    if (window.__addPathsToMediaQueue) {
      window.__addPathsToMediaQueue([c.path]);
      switchView("media");
    }
  };
}

function renderOptTable() {
  const filtered = getFilteredOptCandidates();
  const tbody = document.getElementById("opt-tbody");
  tbody.innerHTML = !filtered.length ? emptyRow(6, "\u{1F50D}", state.scanCandidates.length ? "No results match this filter" : "No scan results yet", state.scanCandidates.length ? "Try another category tab or clear the filter box." : "Pick folders on the left and scan to find reclaimable space.", state.scanCandidates.length ? [] : [["btn-opt-scan", "Scan Now"]]) : filtered.map((c) => {
    let badge = "";
    if (c.source_kind === "media_folder") {
      const mc = c.media_counts || {};
      const imgCnt = (mc.jpg || 0) + (mc.png || 0);
      const vidCnt = mc.video || 0;
      badge = `[Media · ${imgCnt} img, ${vidCnt} vid]`;
    } else if (c.source_kind === "media_file") {
      badge = `[Media File]`;
    } else if (c.source_kind === "folder") {
      badge = `[Folder · ${c.file_count || 0} files]`;
    } else if (c.source_kind === "archive") {
      badge = `[Archive Verified]`;
    }
    const stratBadge = c.recommended_action === "reencode"
      ? `<span class="badge-pill badge-media">Re-encode</span>`
      : (c.source_kind === "archive"
          ? `<span class="badge-pill badge-archive">Repack</span>`
          : `<span class="badge-pill badge-compress">Compress</span>`);
    const parentDir = c.path.replace(/[\\/][^\\/]+$/, "");
    const checked = state.selectedScan.has(c.path) ? "checked" : "";
    return `
      <tr data-path="${escHtml(c.path)}" class="${state.optActivePath === c.path ? "row-active" : ""}">
        <td><input type="checkbox" class="opt-cb" data-path="${escHtml(c.path)}" ${checked} /></td>
        <td title="${escHtml(c.path)}" class="opt-row-click" style="cursor:pointer">
          <div>${escHtml(c.name)} <small style="color:var(--text-muted)">${badge}</small></div>
          <small style="color:var(--text-muted)">${escHtml(parentDir)}</small>
        </td>
        <td>${stratBadge}</td>
        <td>${fmtBytes(c.size_bytes)}</td>
        <td>${fmtBytes(c.est_saved_bytes)} (${c.est_savings_pct}%)</td>
        <td>
          <div class="action-cell">
            <button class="btn-secondary btn-sm btn-opt-preview" data-path="${escHtml(c.path)}">Preview</button>
            <button class="btn-ghost btn-sm btn-opt-open" data-path="${escHtml(c.path)}" title="Open in Explorer">Open</button>
            ${c.is_dir ? `<button class="btn-secondary btn-sm btn-opt-drill" data-path="${escHtml(c.path)}">Drill</button>` : ""}
          </div>
        </td>
      </tr>
    `;
  }).join("");

  bindEmptyCtas(tbody);
  const selAll = document.getElementById("opt-select-all");
  if (selAll) {
    selAll.checked = filtered.length > 0 && filtered.every((c) => state.selectedScan.has(c.path));
  }
  tbody.querySelectorAll(".btn-opt-preview").forEach((b) => {
    b.onclick = () => {
      const cand = filtered.find((x) => x.path === b.dataset.path);
      if (cand) showOptPreview(cand);
    };
  });
  tbody.querySelectorAll(".opt-row-click").forEach((td) => {
    td.onclick = () => {
      const p = td.closest("tr")?.dataset.path;
      const cand = filtered.find((x) => x.path === p);
      if (cand) showOptPreview(cand);
    };
  });
  tbody.querySelectorAll(".btn-opt-open").forEach((b) => {
    b.onclick = () => api().fs_open_in_explorer(b.dataset.path);
  });
  tbody.querySelectorAll(".btn-opt-drill").forEach((b) => {
    b.onclick = () => {
      if (window.__drillIntoOptFolder) window.__drillIntoOptFolder(b.dataset.path);
    };
  });
  tbody.querySelectorAll(".btn-opt-to-media").forEach((b) => {
    b.onclick = () => {
      if (window.__addPathsToMediaQueue) {
        window.__addPathsToMediaQueue([b.dataset.path]);
        switchView("media");
      }
    };
  });
  tbody.querySelectorAll(".opt-cb").forEach((cb) => {
    cb.onchange = () => {
      if (cb.checked) state.selectedScan.add(cb.dataset.path);
      else state.selectedScan.delete(cb.dataset.path);
      renderOptKpis();
      updateOptActionButtons();
    };
  });
  renderOptKpis();
  updateOptActionButtons();
}

function renderScanResults(data) {
  const sf = data.scanned_folders ? `${data.scanned_folders} folders, ` : "";
  const sysSk = data.skipped_system_dirs ? `, ${data.skipped_system_dirs} system dirs` : "";
  const denSk = data.skipped_access_denied ? `, ${data.skipped_access_denied} access denied` : "";
  const optSk = data.skipped_already_optimized ? `, ${data.skipped_already_optimized} already optimized` : "";
  document.getElementById("opt-summary").textContent =
    `Scanned ${sf}${data.scanned_files} files (${fmtBytes(data.scanned_bytes)}) in ${data.elapsed_sec || 0}s · ` +
    `Found ${data.total_candidates} optimizable (${fmtBytes(data.total_est_saved_bytes)} reclaimable) · ` +
    `Skipped: ${data.skipped_too_new || 0} too new, ${data.skipped_too_small || 0} too small, ${data.skipped_incompressible || 0} incompressible${sysSk}${denSk}${optSk}` +
    (data.archives_probed ? `, ${data.archives_rejected || 0}/${data.archives_probed} archives rejected.` : ".");

  const notesEl = document.getElementById("opt-notes");
  const notesBtn = document.getElementById("btn-opt-toggle-notes");
  notesEl.classList.add("hidden");
  if (data.notes && data.notes.length) {
    notesEl.innerHTML = data.notes.map((n) => `<div>${escHtml(n)}</div>`).join("");
    if (notesBtn) {
      notesBtn.textContent = `Scan Log (${data.notes.length})`;
      notesBtn.classList.remove("hidden");
    }
  } else {
    notesEl.innerHTML = "";
    if (notesBtn) notesBtn.classList.add("hidden");
  }

  const cntAll = state.scanCandidates.length;
  const cntMedia = state.scanCandidates.filter((c) => c.source_kind === "media_folder" || c.source_kind === "media_file").length;
  const cntFolder = state.scanCandidates.filter((c) => c.source_kind === "folder" || c.source_kind === "media_folder").length;
  const cntArc = state.scanCandidates.filter((c) => c.source_kind === "archive").length;
  const cntFile = state.scanCandidates.filter((c) => c.source_kind === "file" || c.source_kind === "media_file").length;
  document.getElementById("opt-cnt-all").textContent = String(cntAll);
  document.getElementById("opt-cnt-media").textContent = String(cntMedia);
  document.getElementById("opt-cnt-folder").textContent = String(cntFolder);
  document.getElementById("opt-cnt-archive").textContent = String(cntArc);
  document.getElementById("opt-cnt-file").textContent = String(cntFile);
  const cntSafe = (state.scanCandidates || []).filter((it) => it.safety_tier === "safe").length;
  const cntReview = (state.scanCandidates || []).filter((it) => it.safety_tier === "review").length;
  const elCntSafe = document.getElementById("opt-cnt-safe");
  if (elCntSafe) elCntSafe.textContent = String(cntSafe);
  const elCntRev = document.getElementById("opt-cnt-review");
  if (elCntRev) elCntRev.textContent = String(cntReview);
  const btnSafe = document.getElementById("btn-opt-select-safe");
  if (btnSafe) btnSafe.disabled = cntSafe === 0;
  document.getElementById("btn-opt-select-media").disabled = cntMedia === 0;

  renderOptTable();
}

async function refreshVault() {
  const rawItems = await api().vault_list();
  const items = Array.isArray(rawItems) ? rawItems : [];
  const orig = items.reduce((a, x) => a + x.orig_bytes, 0);
  const comp = items.reduce((a, x) => a + x.comp_bytes, 0);
  document.getElementById("vault-kpis").innerHTML = `
    <div class="kpi-card"><small>Vault Items</small><strong>${items.length}</strong></div>
    <div class="kpi-card"><small>Original Size</small><strong>${fmtBytes(orig)}</strong></div>
    <div class="kpi-card"><small>Space Saved</small><strong>${fmtBytes(orig - comp)}</strong></div>
  `;
  const vq = ((document.getElementById("vault-search") || {}).value || "").trim().toLowerCase();
  const shown = vq ? items.filter((it) => `${it.name || ""} ${it.original_path || ""}`.toLowerCase().includes(vq)) : items;
  document.getElementById("vault-tbody").innerHTML = !shown.length ? emptyRow(5, "\u{1F512}", vq ? "No vault items match" : "Your Vault is empty", vq ? "Try a different search term." : "Add files you want kept compressed but openable with one click.", vq ? [] : [["btn-vault-add", "+ Add File to Vault"]]) : shown.map((it) => `
    <tr>
      <td title="${escHtml(it.original_path)}">${escHtml(it.name)}</td>
      <td>${fmtBytes(it.orig_bytes)}</td>
      <td>${fmtBytes(it.comp_bytes)}</td>
      <td>${fmtBytes(it.saved_bytes)}</td>
      <td>
        <button class="btn-primary btn-sm v-open" data-id="${escHtml(it.id)}">Open</button>
        <button class="btn-secondary btn-sm v-rest" data-id="${escHtml(it.id)}">Restore</button>
        <button class="btn-ghost btn-sm v-del" data-id="${escHtml(it.id)}">Remove</button>
      </td>
    </tr>
  `).join("");
  document.querySelectorAll(".v-open").forEach((b) => (b.onclick = () => api().vault_open(b.dataset.id, true)));
  document.querySelectorAll(".v-rest").forEach((b) => (b.onclick = async () => {
    try {
      const r = await api().vault_restore(b.dataset.id, true);
      if (r && r.ok === false) { toast(`Vault restore failed: ${r.error || "unknown error"}`, "error"); return; }
      setStatus("Restored from Vault", null);
      toast("Restored from Vault", "success");
    } catch (err) {
      toast(`Vault restore failed: ${err && err.message ? err.message : err}`, "error");
    }
  }));
  bindEmptyCtas(document.getElementById("vault-tbody"));
  document.querySelectorAll(".v-del").forEach((b) => (b.onclick = async () => {
    await api().vault_remove(b.dataset.id);
    refreshVault();
  }));
}

function renderBenchChart() {
  const rows = state.corpusBench;
  const metric = document.getElementById("bench-metric").value;
  const chart = document.getElementById("bench-chart");
  if (!rows.length) { chart.innerHTML = "<div class='subtitle'>No corpus data</div>"; return; }
  const getVal = (obj) => {
    if (metric === "ratio") return obj.ratio_pct || 0;
    if (metric === "size") return obj.size || 0;
    if (metric === "enc") return obj.enc_mib_s || 0;
    if (metric === "dec") return obj.dec_mib_s || 0;
    return obj.peak_ram_bytes || 0;
  };
  const fmtVal = (v) => {
    if (metric === "ratio") return `${v.toFixed(2)}%`;
    if (metric === "size" || metric === "ram") return fmtBytes(v);
    return fmtSpeedMibs(v);
  };
  const maxV = Math.max(1, ...rows.flatMap((r) => [getVal(r.prism), getVal(r.lzma2)]));
  chart.innerHTML = rows.map((r) => {
    const pv = getVal(r.prism), lv = getVal(r.lzma2);
    return `
      <div class="chart-row">
        <div title="${r.target}">${r.target}</div>
        <div class="chart-bars">
          <div class="bar-line"><div class="bar-fill bar-prism" style="width:${(pv / maxV * 75).toFixed(1)}%"></div><span>PRISM ${fmtVal(pv)}</span></div>
          <div class="bar-line"><div class="bar-fill bar-lzma2" style="width:${(lv / maxV * 75).toFixed(1)}%"></div><span>LZMA2 ${fmtVal(lv)}</span></div>
        </div>
      </div>
    `;
  }).join("");
}

async function loadBenchmarks() {
  const res = await api().get_benchmark_data();
  if (!res.ok) return;
  state.corpusBench = res.data || [];
  const rows = state.corpusBench;
  if (rows.length) {
    const avgSizeDelta = rows.reduce((a, r) => a + (r.lzma2.size ? (r.prism.size - r.lzma2.size) / r.lzma2.size * 100 : 0), 0) / rows.length;
    const avgEnc = rows.reduce((a, r) => a + (r.lzma2.enc_mib_s ? r.prism.enc_mib_s / r.lzma2.enc_mib_s : 1), 0) / rows.length;
    const avgDec = rows.reduce((a, r) => a + (r.lzma2.dec_mib_s ? r.prism.dec_mib_s / r.lzma2.dec_mib_s : 1), 0) / rows.length;
    document.getElementById("bench-kpis").innerHTML = `
      <div class="kpi-card"><small>Avg Size vs LZMA2</small><strong>${avgSizeDelta.toFixed(2)}%</strong></div>
      <div class="kpi-card"><small>Avg Encode Speedup</small><strong>${avgEnc.toFixed(2)}x</strong></div>
      <div class="kpi-card"><small>Avg Decode Speedup</small><strong>${avgDec.toFixed(2)}x</strong></div>
    `;
  }
  renderBenchChart();
  document.getElementById("bench-tbody").innerHTML = rows.map((r) => `
    <tr>
      <td>${r.target}</td>
      <td>${fmtBytes(r.orig_bytes)}</td>
      <td>${fmtBytes(r.prism.size)} (${r.prism.ratio_pct.toFixed(2)}%)</td>
      <td>${fmtBytes(r.lzma2.size)} (${r.lzma2.ratio_pct.toFixed(2)}%)</td>
      <td>${fmtSpeedMibs(r.prism.enc_mib_s)}</td>
      <td>${fmtSpeedMibs(r.prism.dec_mib_s)}</td>
    </tr>
  `).join("");
}

async function loadCustomBenchmarks() {
  const items = await api().get_custom_benchmarks();
  const _bc = Array.isArray(items) ? items : [];
  document.getElementById("bench-custom-tbody").innerHTML = !_bc.length ? emptyRow(8, "\u{1F4CA}", "No custom benchmarks yet", "Run a benchmark on a file or folder from Explorer (Benchmark) to compare against LZMA2.", []) : _bc.map((r) => `
    <tr>
      <td title="${escHtml(r.path)}">${escHtml(r.target)}<br><small style="color:var(--text-muted)">${escHtml(r.timestamp)}</small></td>
      <td>L${escHtml(r.level)}</td>
      <td>${fmtBytes(r.orig_bytes)}</td>
      <td>${fmtBytes(r.prism_bytes)} (${r.prism_ratio}%)</td>
      <td>${r.lzma2_bytes ? `${fmtBytes(r.lzma2_bytes)} (${r.lzma2_ratio}%)` : "—"}</td>
      <td>${r.lzma2_bytes ? `${r.delta_pct > 0 ? "+" : ""}${r.delta_pct}%` : "—"}</td>
      <td>${fmtSpeedMibs(r.prism_enc_mibs)} / ${fmtSpeedMibs(r.prism_dec_mibs)}</td>
      <td><button class="btn-ghost btn-sm btn-del-bench" data-id="${escHtml(r.id)}">&times;</button></td>
    </tr>
  `).join("");
  document.querySelectorAll(".btn-del-bench").forEach((b) => {
    b.onclick = async () => { await api().delete_custom_benchmark(b.dataset.id); loadCustomBenchmarks(); };
  });
}

function syncPresetCards(level) {
  const lvlStr = String(level);
  document.querySelectorAll(".preset-card").forEach((c) => {
    c.classList.toggle("active", c.dataset.level === lvlStr);
  });
}

function populateThreadSelect(el, cpuInfo, selectedVal) {
  if (!el) return;
  const logical = Math.max(1, Number((cpuInfo && cpuInfo.logical_threads) || 1));
  const physical = Math.max(1, Math.min(logical, Number((cpuInfo && cpuInfo.physical_cores) || logical)));
  const vals = new Set();
  if (logical <= 16) {
    for (let i = 1; i <= logical; i++) vals.add(i);
  } else {
    for (const v of [1, 2, 4, 6, 8, 10, 12, 14, 16]) {
      if (v <= logical) vals.add(v);
    }
    for (let v = 20; v <= logical; v += 4) vals.add(v);
    vals.add(physical);
    vals.add(logical);
  }
  const sorted = Array.from(vals).sort((a, b) => a - b);
        const autoThreads = logical >= 4 ? logical - 2 : Math.max(1, logical - 1);
  const autoLabel = `Auto (${autoThreads} of ${logical} threads)`;
  let html = `<option value="0">${autoLabel}</option>`;
  for (const v of sorted) {
    let tag = "";
    if (v === physical && physical < logical) tag = " (Physical Cores)";
    else if (v === logical && logical > 1) tag = " (Max)";
    html += `<option value="${v}">${v} ${v === 1 ? "Thread" : "Threads"}${tag}</option>`;
  }
  el.innerHTML = html;
  const cur = Number(selectedVal || 0);
  const clamped = cur <= 0 ? 0 : Math.min(cur, logical);
  el.value = String(vals.has(clamped) ? clamped : 0);
}

async function loadSettings() {
  const s = await api().get_settings();
  state.settings = s;
  document.documentElement.setAttribute("data-theme", s.theme || "dark");
  document.getElementById("set-theme").value = s.theme || "dark";
  document.getElementById("set-unit").value = s.size_unit || "MB (1024)";
  document.getElementById("set-level").value = String(s.default_level || 9);
  const cpu = s.cpu_info || { physical_cores: 1, logical_threads: 1 };
  populateThreadSelect(document.getElementById("set-threads"), cpu, s.default_threads || 0);
  populateThreadSelect(document.getElementById("comp-threads"), cpu, s.default_threads || 0);
  populateThreadSelect(document.getElementById("rp-threads"), cpu, s.default_threads || 0);
  const cpuNote = document.getElementById("cpu-info-note");
  if (cpuNote) {
    cpuNote.textContent = `Detected CPU: ${cpu.physical_cores} physical cores, ${cpu.logical_threads} logical threads`;
  }
  document.getElementById("set-overwrite").value = s.overwrite_policy || "ask";
  document.getElementById("set-out-dir").value = s.default_output_dir || "";
  document.getElementById("set-meta").checked = s.embed_meta !== false;
  document.getElementById("set-verify").checked = s.auto_verify !== false;
  const setPtns = document.getElementById("set-ptns");
  if (setPtns) setPtns.checked = s.enable_ptns !== false;
  document.getElementById("set-drawer-default").checked = !!s.show_stats_drawer;
  document.getElementById("set-folder-size-mode").value = s.folder_size_mode || "auto";
  document.getElementById("set-everything-path").value = s.everything_path || "";
  document.getElementById("set-media-prompt").checked = s.media_prompt_on_compress !== false;
  document.getElementById("set-media-img-mode").value = s.media_image_mode || "native";
  document.getElementById("set-media-vid-mode").value = s.media_video_mode || "native";
  const setAudEl = document.getElementById("set-media-aud-mode");
  if (setAudEl) setAudEl.value = s.media_audio_mode || "native";
  document.getElementById("set-ext-restore-img").value = s.extract_restore_images || "restore";
  document.getElementById("set-ext-restore-vid").value = s.extract_restore_videos || "modern";
  const mc = s.media_capabilities || {};
  const nt = mc.native_tools || {};
  const nativeParts = [];
  if (nt.ect && nt.ect.installed) nativeParts.push("ECT");
  if (mc.pillow_available) nativeParts.push("Pillow");
  const capText = `Video: ${mc.best_video_encoder || "none"}${mc.hw_accel ? " (Hardware)" : ""} | JXL: ${mc.jxl_available ? "Yes" : "No (WebP PNG fallback)"} | WebP: ${mc.webp_available ? "Yes" : "No"} | Native: ${nativeParts.join(", ") || "None"}`;
  document.getElementById("media-cap-status").textContent = capText;
  const mediaTabCap = document.getElementById("media-tab-cap");
  if (mediaTabCap) mediaTabCap.textContent = capText;
  const ntStatus = document.getElementById("native-tools-status");
  if (ntStatus) {
    const ectOk = !!(nt.ect && nt.ect.installed);
    ntStatus.textContent = `ECT (PNG + JPEG): ${ectOk ? "Installed" : "Not installed"} (Built-in Pillow fallback active)`;
    document.getElementById("btn-inst-ect").classList.toggle("hidden", ectOk);
    document.getElementById("btn-uninst-ect").classList.toggle("hidden", !ectOk || !(nt.ect && nt.ect.managed));
  }
  document.getElementById("comp-overwrite").value = s.overwrite_policy || "ask";
  document.getElementById("comp-meta").checked = s.embed_meta !== false;
  document.getElementById("comp-verify").checked = s.auto_verify !== false;
  document.getElementById("comp-level").value = String(s.default_level || 9);
  document.getElementById("comp-level-val").textContent = String(s.default_level || 9);
  const optLvlEl = document.getElementById("opt-comp-level");
  if (optLvlEl) optLvlEl.value = String(s.default_level || 9);
  syncPresetCards(s.default_level || 9);
  const assocCb = document.getElementById("set-prism-assoc");
  if (assocCb) assocCb.checked = !!s.prism_associated;
  const assocStatus = document.getElementById("prism-assoc-status");
  if (assocStatus) {
    assocStatus.textContent = s.prism_associated
      ? "Active \u2014 Double-clicking .prism files opens directly in PRISM Studio"
      : "Not associated";
  }
  document.getElementById("shell-status").textContent = s.shell_registered ? "Registered (Context Menu + .prism)" : "Not registered";
  const ev = s.everything_status || {};
  document.getElementById("everything-status").textContent = ev.available
    ? (ev.method === "ipc"
        ? (ev.ipc_ok
            ? (ev.folder_sizes_indexed === false
                ? "Connected to Everything (Native IPC), but 'Index folder size' is off in Everything Options \u2192 Indexes"
                : `Connected to Everything (Native IPC \u00b7 ${ev.latency_ms ?? 0} ms \u2014 instant folder sizes active)`)
            : "Everything is running, but IPC reply was blocked (e.g., elevation mismatch) \u2014 using Native Fast Parallel fallback")
        : `Detected (${ev.method.toUpperCase()}): ${ev.path} \u2014 ${ev.running ? "Running" : "Not running (will use Native fallback)"}`)
    : ev.exe_found
      ? "Everything is installed but not running \u2014 start Everything for instant sizes (currently using Native Fast Parallel mode)"
      : "Everything not running \u2014 using Native Fast Parallel mode";
  if (s.show_stats_drawer) {
    document.getElementById("status-drawer").classList.remove("hidden");
    document.getElementById("btn-toggle-drawer").innerHTML = "&#9660; Stats";
  }
}

window.addEventListener("pywebviewready", async () => {
  await loadSettings();
  const startup = await api().get_startup_action();
  if (startup && startup.action === "open" && startup.path) {
    await loadArchive(startup.path);
  } else if (startup && startup.action === "pack" && startup.path) {
    await loadFsFolder("");
    await addPathsToQueue([startup.path]);
    switchView("compress");
  } else {
    await loadFsFolder("");
  }
  document.querySelectorAll(".nav-item").forEach((b) => (b.onclick = () => switchView(b.dataset.view)));
  document.getElementById("btn-theme-quick").onclick = async () => {
    const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
    await api().save_settings({ theme: next });
    document.documentElement.setAttribute("data-theme", next);
  };
  document.getElementById("btn-cancel-task").onclick = () => api().cancel_task();
  document.getElementById("btn-toggle-drawer").onclick = () => {
    const d = document.getElementById("status-drawer");
    const open = d.classList.toggle("hidden");
    document.getElementById("btn-toggle-drawer").innerHTML = open ? "&#9650; Stats" : "&#9660; Stats";
  };
  document.getElementById("btn-log-clear").onclick = () => { document.getElementById("status-log").innerHTML = ""; };
  document.getElementById("btn-log-copy").onclick = async () => {
    await api().copy_to_clipboard(document.getElementById("status-log").innerText || "");
    setStatus("Log copied to clipboard", null);
  };
  const _bindNativeToolBtn = (id, action, toolId, label) => {
    const el = document.getElementById(id);
    if (!el) return;
    el.onclick = async () => {
      el.disabled = true;
      setStatus(`${label}...`, null);
      const r = action === "install"
        ? await api().install_native_media_tool(toolId)
        : await api().uninstall_native_media_tool(toolId);
      el.disabled = false;
      if (r && r.ok) {
        await loadSettings();
        setStatus(`${label} complete`, null);
      } else {
        setStatus(`${label} failed: ${(r && r.error) || "Unknown error"}`, null);
      }
    };
  };
  _bindNativeToolBtn("btn-inst-ect", "install", "ect", "Installing ECT");
  _bindNativeToolBtn("btn-uninst-ect", "uninstall", "ect", "Uninstalling ECT");

  // Explorer navigation & actions
  document.getElementById("btn-exp-back-fs").onclick = () => loadFsFolder(state.fsPath);
  document.getElementById("btn-exp-hist-back").onclick = () => {
    if (state.fsHistIdx > 0) { state.fsHistIdx -= 1; loadFsFolder(state.fsHistory[state.fsHistIdx], false); }
  };
  document.getElementById("btn-exp-hist-fwd").onclick = () => {
    if (state.fsHistIdx < state.fsHistory.length - 1) { state.fsHistIdx += 1; loadFsFolder(state.fsHistory[state.fsHistIdx], false); }
  };
  document.getElementById("btn-exp-up").onclick = () => {
    if (state.mode === "fs") loadFsFolder(state.fsParent);
    else if (state.prefix) {
      const parts = state.prefix.split("/").filter(Boolean);
      parts.pop();
      state.prefix = parts.length ? parts.join("/") + "/" : "";
      refreshFolder();
    }
  };
  document.getElementById("btn-exp-refresh").onclick = () => (state.mode === "fs" ? refreshFsFolder() : refreshFolder());
  document.getElementById("btn-exp-drives").onclick = () => loadFsFolder("");
  const goAddress = async () => {
    const res = await api().fs_resolve_path(document.getElementById("exp-address").value);
    if (!res.ok) return notify(res.error);
    if (res.kind === "drives") loadFsFolder("");
    else if (res.kind === "dir") loadFsFolder(res.path);
    else if (res.kind === "prism") loadArchive(res.path);
    else api().fs_open_os(res.path);
  };
  document.getElementById("btn-exp-go").onclick = goAddress;
  document.getElementById("exp-address").onkeydown = (e) => { if (e.key === "Enter") goAddress(); };
  document.getElementById("btn-exp-copy-path").onclick = async () => {
    await api().copy_to_clipboard(state.mode === "fs" ? (state.fsPath || "Drives") : state.archive);
    setStatus("Path copied to clipboard", null);
  };
  document.getElementById("btn-exp-open-win").onclick = async () => {
    const target = state.mode === "archive"
      ? state.archive
      : (state.fsSelected.size === 1 ? Array.from(state.fsSelected)[0] : (state.fsPath || ""));
    const res = await api().fs_open_in_explorer(target);
    if (!res.ok && res.error) notify(res.error);
  };
  document.getElementById("btn-exp-new-folder").onclick = () => {
    if (!state.fsPath || state.mode !== "fs") return notify("Open a local folder first.");
    const modal = document.getElementById("modal-new-folder");
    const inp = document.getElementById("new-folder-name");
    inp.value = "";
    modal.classList.remove("hidden");
    inp.focus();
    const doCreate = async () => {
      const name = inp.value.trim();
      if (!name) return;
      modal.classList.add("hidden");
      const res = await api().fs_create_folder(state.fsPath, name);
      if (!res.ok) return notify(res.error);
      refreshFsFolder();
    };
    document.getElementById("nf-cancel").onclick = () => modal.classList.add("hidden");
    document.getElementById("nf-create").onclick = doCreate;
    inp.onkeydown = (e) => { if (e.key === "Enter") doCreate(); };
  };
  document.querySelectorAll("#view-explorer th.sortable").forEach((th) => {
    th.onclick = () => {
      const k = th.dataset.sort;
      state.fsSort = { key: k, dir: state.fsSort.key === k ? -state.fsSort.dir : 1 };
      if (state.mode === "fs") renderFsTable();
    };
  });
  document.getElementById("exp-select-all").onchange = (e) => {
    const checked = e.target.checked;
    if (state.mode === "fs") {
      state.fsSelected.clear();
      document.querySelectorAll(".fs-cb").forEach((cb) => {
        cb.checked = checked;
        if (checked) state.fsSelected.add(cb.dataset.path);
      });
      const dis = state.fsSelected.size === 0;
      const hasPrism = Array.from(state.fsSelected).some((p) => p.toLowerCase().endsWith(".prism"));
      const hasRepackArc = Array.from(state.fsSelected).some((p) => /\.(7z|zip|tar|gz|tgz|xz|rar|prism)$/i.test(p));
      document.getElementById("btn-exp-send-queue").disabled = dis;
      document.getElementById("btn-exp-send-bench").disabled = dis;
      document.getElementById("btn-exp-extract-fs").disabled = !hasPrism;
      document.getElementById("btn-exp-repack").disabled = !hasRepackArc;
      document.getElementById("btn-exp-compress-sel").disabled = dis;
      document.getElementById("btn-exp-compress-tog").disabled = dis;
    } else {
      state.selectedEntries.clear();
      document.querySelectorAll(".exp-cb").forEach((cb) => {
        cb.checked = checked;
        if (checked) state.selectedEntries.add(cb.dataset.path);
      });
      document.getElementById("btn-exp-extract-sel").disabled = state.selectedEntries.size === 0;
    }
  };
  document.getElementById("btn-exp-open").onclick = async () => {
    const files = await api().pick_files(false, true);
    if (files.length) loadArchive(files[0]);
  };
  document.getElementById("btn-exp-send-queue").onclick = async () => {
    await addPathsToQueue(Array.from(state.fsSelected));
    switchView("compress");
  };
  document.getElementById("btn-exp-send-bench").onclick = () => {
    const first = Array.from(state.fsSelected)[0];
    if (first) sendToBenchmark(first);
  };
  document.getElementById("btn-exp-extract-fs").onclick = () => {
    const firstPrism = Array.from(state.fsSelected).find((p) => p.toLowerCase().endsWith(".prism"));
    if (firstPrism) openExtractModal(firstPrism, null);
  };
  document.getElementById("btn-exp-repack").onclick = () => {
    const firstArc = Array.from(state.fsSelected).find((p) => /\.(7z|zip|tar|gz|tgz|xz|rar|prism)$/i.test(p));
    if (firstArc) openRepackModal(firstArc);
  };
  document.getElementById("btn-exp-compress-sel").onclick = async () => {
    const items = Array.from(state.fsSelected).map((p) => ({ path: p, size_bytes: 0, est_saved_bytes: 0 }));
    if (!items.length) return;
    setStatus("Compressing selected...", 20);
    await api().compress_cold_items(items, Number(state.settings.default_level || 9), false, false);
    setStatus("Done", null);
    refreshFsFolder();
  };
  document.getElementById("btn-exp-compress-tog").onclick = async () => {
    const paths = Array.from(state.fsSelected);
    if (!paths.length) return;
    const out = await api().pick_save_archive("bundle.prism");
    if (!out) return;
    api().start_compress(
      paths, out, Number(state.settings.default_level || 9), "overwrite", true, true,
      (state.settings && state.settings.media_image_mode) || "native",
      (state.settings && state.settings.media_video_mode) || "native",
      Number((state.settings && state.settings.default_threads) || 0),
      (state.settings && state.settings.media_audio_mode) || "native",
      !state.settings || state.settings.enable_ptns !== false
    );
  };
  document.getElementById("exp-search").oninput = () => (state.mode === "fs" ? refreshFsFolder() : refreshFolder());
  document.getElementById("btn-exp-verify").onclick = () => api().start_verify(state.archive);
  document.getElementById("btn-exp-extract-all").onclick = () => openExtractModal(state.archive, null);
  document.getElementById("btn-exp-extract-sel").onclick = () => openExtractModal(state.archive, Array.from(state.selectedEntries));

  // Compress / Pack
  document.getElementById("btn-comp-add-files").onclick = async () => {
    const files = await api().pick_files(true, false);
    if (files.length) await addPathsToQueue(files);
  };
  document.getElementById("btn-comp-add-folder").onclick = async () => {
    const d = await api().pick_folder();
    if (d) await addPathsToQueue([d]);
  };
  document.getElementById("btn-comp-clear").onclick = () => { state.compQueue = []; renderCompQueue(); };
  document.getElementById("btn-comp-browse-out").onclick = async () => {
    const p = await api().pick_save_archive("archive.prism");
    if (p) document.getElementById("comp-out").value = p;
  };
  document.querySelectorAll(".preset-card").forEach((c) => {
    c.onclick = () => {
      document.querySelectorAll(".preset-card").forEach((x) => x.classList.remove("active"));
      c.classList.add("active");
      document.getElementById("comp-level").value = c.dataset.level;
      document.getElementById("comp-level-val").textContent = c.dataset.level;
    };
  });
  document.getElementById("comp-level").oninput = (e) => {
    document.getElementById("comp-level-val").textContent = e.target.value;
    syncPresetCards(e.target.value);
  };
  document.getElementById("btn-comp-start").onclick = async () => {
    if (state.compQueue.length === 1 && !state.compQueue[0].is_dir && /\.(7z|zip|tar|gz|tgz|xz|rar|prism)$/i.test(state.compQueue[0].path)) {
      openRepackModal(state.compQueue[0].path, { level: Number(document.getElementById("comp-level").value || 5) });
      return;
    }
    const out = document.getElementById("comp-out").value.trim();
    if (!state.compQueue.length || !out) return notify("Select input items and output archive path.");
    const pol = await resolveOverwrite([out], document.getElementById("comp-overwrite").value);
    if (!pol) return;
    const paths = state.compQueue.map((x) => x.path);
    const lvl = Number(document.getElementById("comp-level").value);
    const meta = document.getElementById("comp-meta").checked;
    const verify = document.getElementById("comp-verify").checked;
    let imgMode = (state.settings && state.settings.media_image_mode) || "native";
    let vidMode = (state.settings && state.settings.media_video_mode) || "native";
    let audMode = (state.settings && state.settings.media_audio_mode) || "native";

    if (!state.settings || state.settings.media_prompt_on_compress !== false) {
      const scan = await api().scan_media_in_sources(paths);
      if (scan && (scan.has_images || scan.has_videos || scan.has_audio)) {
        const modal = document.getElementById("modal-media-compress");
        document.getElementById("mc-summary").textContent =
          `Detected ${scan.jpg_count} JPG, ${scan.png_count} PNG, ${scan.video_count} video(s), ${scan.audio_count || 0} audio file(s). Choose optional media optimization:`;
        document.getElementById("mc-img-mode").value = imgMode;
        document.getElementById("mc-vid-mode").value = vidMode;
        const mcAudSel = document.getElementById("mc-aud-mode");
        if (mcAudSel) mcAudSel.value = audMode;
        document.getElementById("mc-remember").checked = false;
        modal.classList.remove("hidden");
        const launchCompress = async (im, vm, am) => {
          setStatus("Starting compression...", 2);
          const th = Number((document.getElementById("comp-threads") && document.getElementById("comp-threads").value) || (state.settings && state.settings.default_threads) || 0);
          const ptns = !state.settings || state.settings.enable_ptns !== false;
          const res = await api().start_compress(paths, out, lvl, pol, meta, verify, im, vm, th, am, ptns);
          if (res && !res.ok && res.error) { setStatus("Ready", null); notify(res.error); }
        };
        const mcNative = document.getElementById("mc-native-img");
        const mcImgSel = document.getElementById("mc-img-mode");
        const mcVidSel = document.getElementById("mc-vid-mode");
        const _syncMcSkip = () => {
          const nat = !!(mcNative && mcNative.checked);
          for (const el of [mcImgSel, mcVidSel, mcAudSel]) {
            if (el) {
              el.disabled = nat;
              el.style.opacity = nat ? "0.45" : "1";
            }
          }
        };
        if (mcNative) {
          mcNative.checked = (state.settings.media_image_mode === "native" && state.settings.media_video_mode === "native" && state.settings.media_audio_mode === "native");
          mcNative.onchange = _syncMcSkip;
        }
        _syncMcSkip();
        document.getElementById("mc-cancel").onclick = () => modal.classList.add("hidden");
        document.getElementById("mc-apply").onclick = async () => {
          const nat = !!(mcNative && mcNative.checked);
          imgMode = nat ? "native" : document.getElementById("mc-img-mode").value;
          vidMode = nat ? "native" : document.getElementById("mc-vid-mode").value;
          audMode = nat ? "native" : (mcAudSel ? mcAudSel.value : "off");
          if (document.getElementById("mc-remember").checked) {
            state.settings = await api().save_settings({ media_image_mode: imgMode, media_video_mode: vidMode, media_audio_mode: audMode });
          }
          modal.classList.add("hidden");
          launchCompress(imgMode, vidMode, audMode);
        };
        return;
      }
    }
    setStatus("Starting compression...", 2);
    const th = Number((document.getElementById("comp-threads") && document.getElementById("comp-threads").value) || (state.settings && state.settings.default_threads) || 0);
    const ptns = !state.settings || state.settings.enable_ptns !== false;
    const res = await api().start_compress(paths, out, lvl, pol, meta, verify, imgMode, vidMode, th, audMode, ptns);
    if (res && !res.ok && res.error) { setStatus("Ready", null); notify(res.error); }
  };

  // Storage Optimizer
  document.getElementById("opt-age").oninput = (e) => {
    document.getElementById("opt-age-val").textContent = e.target.value === "0" ? "Any" : e.target.value;
  };
  document.getElementById("opt-min").oninput = (e) => (document.getElementById("opt-min-val").textContent = e.target.value);
  const renderOptRoots = () => {
    const bar = document.getElementById("opt-root-pills");
    bar.innerHTML = state.optRoots.length
      ? state.optRoots.map((p) => `<span class="folder-pill">${escHtml(p)} <button data-path="${escHtml(p)}">&times;</button></span>`).join("")
      : `<span class="subtitle">No folders selected &mdash; click a Quick-Add folder above or + Add Folder.</span>`;
    bar.querySelectorAll("button").forEach((b) => {
      b.onclick = () => { state.optRoots = state.optRoots.filter((x) => x !== b.dataset.path); renderOptRoots(); loadOptQuickFolders(); };
    });
  };
  async function loadOptQuickFolders() {
    state.optQuickLoaded = true;
    const qf = await api().get_quick_folders();
    const bar = document.getElementById("opt-quick-folders");
    if (!bar) return;
    bar.innerHTML = (qf || []).map((f) => {
      const active = state.optRoots.includes(f.path) ? "active" : "";
      return `<button class="quick-chip ${active}" data-path="${escHtml(f.path)}">+ ${escHtml(f.label)}</button>`;
    }).join("");
    bar.querySelectorAll(".quick-chip").forEach((b) => {
      b.onclick = () => {
        const p = b.dataset.path;
        if (!state.optRoots.includes(p)) state.optRoots.push(p);
        else state.optRoots = state.optRoots.filter((x) => x !== p);
        renderOptRoots();
        loadOptQuickFolders();
      };
    });
  }
  renderOptRoots();
  loadOptQuickFolders();
  const removeCompletedFromScan = async (donePaths) => {
    const doneSet = new Set(donePaths);
    state.scanCandidates = state.scanCandidates.filter((c) => !doneSet.has(c.path));
    donePaths.forEach((p) => state.selectedScan.delete(p));
    renderScanResults({
      elapsed_sec: 0, scanned_files: state.scanCandidates.length,
      scanned_bytes: state.scanCandidates.reduce((a, c) => a + c.size_bytes, 0),
      total_candidates: state.scanCandidates.length,
      total_est_saved_bytes: state.scanCandidates.reduce((a, c) => a + c.est_saved_bytes, 0), notes: [],
    });
  };
  document.getElementById("btn-opt-browse").onclick = async () => {
    const d = await api().pick_folder();
    if (d && !state.optRoots.includes(d)) { state.optRoots.push(d); renderOptRoots(); loadOptQuickFolders(); }
  };
  document.getElementById("btn-opt-clear-roots").onclick = () => {
    state.optRoots = [];
    state.optDrillStack = [];
    document.getElementById("btn-opt-back").classList.add("hidden");
    renderOptRoots();
    loadOptQuickFolders();
  };
  document.getElementById("btn-opt-toggle-notes").onclick = () => {
    document.getElementById("opt-notes").classList.toggle("hidden");
  };
  function updateOptBackBtn() {
    const btn = document.getElementById("btn-opt-back");
    if (!state.optDrillStack.length) {
      btn.classList.add("hidden");
    } else {
      const prev = state.optDrillStack[state.optDrillStack.length - 1];
      btn.textContent = `\u2190 Back (${prev.label})`;
      btn.classList.remove("hidden");
    }
  }
  window.__drillIntoOptFolder = (folderPath) => {
    const curMin = Number(document.getElementById("opt-min").value || 5);
    const label = state.optRoots.length === 1 ? (state.optRoots[0].split(/[\\/]/).pop() || state.optRoots[0]) : "Previous";
    state.optDrillStack.push({ roots: [...state.optRoots], minSize: curMin, label });
    state.optRoots = [folderPath];
    document.getElementById("opt-min").value = "1";
    document.getElementById("opt-min-val").textContent = "1";
    renderOptRoots();
    loadOptQuickFolders();
    updateOptBackBtn();
    document.getElementById("btn-opt-scan").click();
  };
  document.getElementById("btn-opt-back").onclick = () => {
    const prev = state.optDrillStack.pop();
    if (!prev) return;
    state.optRoots = prev.roots;
    document.getElementById("opt-min").value = String(prev.minSize);
    document.getElementById("opt-min-val").textContent = String(prev.minSize);
    renderOptRoots();
    loadOptQuickFolders();
    updateOptBackBtn();
    document.getElementById("btn-opt-scan").click();
  };
  document.getElementById("btn-opt-toggle-opts").onclick = () => {
    document.getElementById("opt-advanced-opts").classList.toggle("hidden");
  };
  document.getElementById("opt-select-all").onchange = (e) => {
    const checked = e.target.checked;
    for (const c of getFilteredOptCandidates()) {
      if (checked) state.selectedScan.add(c.path);
      else state.selectedScan.delete(c.path);
    }
    renderOptTable();
  };
  const btnSelectSafe = document.getElementById("btn-opt-select-safe");
  if (btnSelectSafe) {
    btnSelectSafe.onclick = () => {
      state.selectedScan.clear();
      state.scanCandidates.forEach((it) => { if (it.safety_tier === "safe") state.selectedScan.add(it.path); });
      renderOptTable();
    };
  }
  const btnRunRec = document.getElementById("btn-opt-run-recommended");
  if (btnRunRec) {
    btnRunRec.onclick = async () => {
      const sel = state.scanCandidates.filter((it) => state.selectedScan.has(it.path));
      if (!sel.length) return;
      const lvl = parseInt(document.getElementById("opt-comp-level")?.value || "5", 10);
      const lowStorage = !!document.getElementById("opt-low-storage")?.checked;
      const imgMode = document.getElementById("opt-img-mode")?.value || "hybrid";
      const vidMode = document.getElementById("opt-vid-mode")?.value || "visual_lossless";
      await api().execute_recommended_actions(sel, lvl, !lowStorage, lowStorage, imgMode, vidMode);
    };
  }
  document.getElementById("btn-opt-select-media").onclick = () => {
    for (const c of state.scanCandidates) {
      if (c.recommended_action === "reencode") state.selectedScan.add(c.path);
    }
    renderOptTable();
  };
  document.querySelectorAll("#opt-filter-pills .filter-pill").forEach((b) => {
    b.onclick = () => {
      document.querySelectorAll("#opt-filter-pills .filter-pill").forEach((x) => x.classList.remove("active"));
      b.classList.add("active");
      state.optFilter = b.dataset.optFilter || "all";
      renderOptTable();
    };
  });
  document.getElementById("opt-filter-search").oninput = (e) => {
    state.optSearch = e.target.value || "";
    renderOptTable();
  };
  document.getElementById("opt-sort").onchange = (e) => {
    state.optSort = e.target.value || "saved";
    renderOptTable();
  };
  document.getElementById("btn-opt-scan").onclick = async () => {
    const roots = state.optRoots.length ? state.optRoots : ["C:\\Users"];
    const disk = await api().get_disk_status(roots[0]);
    document.getElementById("opt-disk-banner").textContent = `Drive ${disk.drive} Free: ${fmtBytes(disk.free_bytes)} / ${fmtBytes(disk.total_bytes)}`;
    document.getElementById("btn-opt-scan").disabled = true;
    setStatus("Scanning...", 10);
    api().start_cold_scan(
      roots, Number(document.getElementById("opt-age").value), Number(document.getElementById("opt-min").value),
      document.getElementById("opt-include-archives").checked, document.getElementById("opt-scan-folders").checked,
      document.getElementById("opt-include-media").checked
    );
  };
  function openOptConfirmModal(actionType) {
    return new Promise((resolve) => {
      const selected = state.scanCandidates.filter((c) => state.selectedScan.has(c.path));
      if (!selected.length) return resolve(null);
      const modal = document.getElementById("modal-opt-confirm");
      const titleEl = document.getElementById("opt-conf-title");
      const sumEl = document.getElementById("opt-conf-summary");
      const detEl = document.getElementById("opt-conf-details");
      const polEl = document.getElementById("opt-conf-orig-policy");
      const outWrap = document.getElementById("opt-conf-out-wrap");
      const outDirEl = document.getElementById("opt-conf-out-dir");
      const listEl = document.getElementById("opt-conf-list");
      const goBtn = document.getElementById("opt-conf-go");

      const totSz = selected.reduce((a, c) => a + (c.size_bytes || 0), 0);
      const totSav = selected.reduce((a, c) => a + (c.est_saved_bytes || 0), 0);
      sumEl.textContent = `${selected.length} item(s) · Total ${fmtBytes(totSz)} · Est. savings ${fmtBytes(totSav)}`;
      listEl.innerHTML = selected.slice(0, 30).map((c) => `<div>${escHtml(c.name)} (${fmtBytes(c.size_bytes)})</div>`).join("")
        + (selected.length > 30 ? `<div>...and ${selected.length - 30} more</div>` : "");

      const lowMode = document.getElementById("opt-low-storage").checked;
      const lvl = document.getElementById("opt-comp-level").value || "5";
      const imgM = document.getElementById("opt-img-mode").value;
      const vidM = document.getElementById("opt-vid-mode").value;

      outWrap.classList.add("hidden");
      if (actionType === "reencode") {
        titleEl.textContent = "Confirm: Re-encode Media";
        goBtn.textContent = "Start Re-encode";
        detEl.innerHTML = `
          <li>Converts JPG/PNG (<code>${escHtml(imgM)}</code>) and H.264 video (<code>${escHtml(vidM)}</code>) without archiving.</li>
          <li>Files stay directly viewable/playable; originals are only replaced if the new file is smaller.</li>
          <li>Writes <code>__prism_media_manifest__.json</code> so you can restore original formats anytime.</li>`;
        polEl.innerHTML = `
          <option value="inplace">Replace originals in-place only when smaller (keeps manifest)</option>
          <option value="folder">Save re-encoded files to a new folder (keep originals untouched)</option>`;
        polEl.value = "inplace";
        outDirEl.value = `${selected[0].path}_optimized`;
      } else {
        const archivePolicies = `
          <option value="recycle">Move originals to Recycle Bin after SHA-256 verify (Safe — undoable)</option>
          <option value="keep">Keep originals untouched (only create .prism archives)</option>
          <option value="delete">Permanently delete originals immediately after SHA-256 verify (Low-Storage)</option>`;
        polEl.innerHTML = archivePolicies;
        polEl.value = lowMode ? "delete" : "recycle";
        if (actionType === "compress") {
          titleEl.textContent = "Confirm: Compress Each Item";
          goBtn.textContent = "Start Compression";
          detEl.innerHTML = `
            <li>Creates a separate <code>&lt;name&gt;.prism</code> (Level ${escHtml(lvl)}) next to each selected item.</li>
            <li>For <code>.7z</code> archives, unpacks and repacks into <code>.prism</code>.</li>
            <li>No-Waste Gate: skips &amp; deletes the archive if savings are &lt; 2%. Verifies SHA-256 before touching originals.</li>`;
        } else if (actionType === "compress_together") {
          titleEl.textContent = "Confirm: Compress Together (Solid Bundle)";
          goBtn.textContent = "Start Solid Bundle";
          detEl.innerHTML = `
            <li>Packs all ${selected.length} selected items into one solid <code>prism_bundle_*.prism</code> (Level ${escHtml(lvl)}) for maximum cross-file savings.</li>
            <li>No-Waste Gate: skips if savings are &lt; 2%. Verifies SHA-256 before touching originals.</li>`;
        } else {
          titleEl.textContent = "Confirm: Move to Direct-Use Vault";
          goBtn.textContent = "Move to Vault";
          detEl.innerHTML = `
            <li>Compresses each item (Level ${escHtml(lvl)}) into your managed PRISM Vault (<code>~/.prism_vault</code>).</li>
            <li>Verifies SHA-256 before touching originals; open any Vault item with 1 click later.</li>`;
        }
      }

      polEl.onchange = () => {
        outWrap.classList.toggle("hidden", !(actionType === "reencode" && polEl.value === "folder"));
      };
      document.getElementById("btn-opt-conf-browse").onclick = async () => {
        const d = await api().pick_folder();
        if (d) outDirEl.value = d;
      };
      const done = (val) => { modal.classList.add("hidden"); resolve(val); };
      document.getElementById("opt-conf-cancel").onclick = () => done(null);
      goBtn.onclick = () => {
        const pol = polEl.value;
        const outDir = outDirEl.value.trim();
        if (actionType === "reencode" && pol === "folder" && !outDir) return notify("Choose an output folder.");
        done({ confirmed: true, origPolicy: pol, outDir });
      };
      modal.classList.remove("hidden");
    });
  }

  document.getElementById("btn-opt-reencode").onclick = async () => {
    const conf = await openOptConfirmModal("reencode");
    if (!conf) return;
    const paths = Array.from(state.selectedScan);
    const imgMode = document.getElementById("opt-img-mode").value;
    const vidMode = document.getElementById("opt-vid-mode").value;
    setStatus("Re-encoding selected media...", 10);
    const res = await api().reencode_optimizer_items(paths, imgMode, vidMode, conf.origPolicy, conf.outDir || "", true);
    if (res && res.ok) {
      await removeCompletedFromScan(res.done_paths || paths);
      setStatus(`Re-encoded ${res.converted_count || 0} file(s), freed ${fmtBytes(res.saved_bytes || 0)}!`, null);
    } else if (res && !res.cancelled) {
      setStatus(`Re-encode failed: ${res.error || "Unknown error"}`, null);
    }
  };
  document.getElementById("btn-opt-compress").onclick = async () => {
    const conf = await openOptConfirmModal("compress");
    if (!conf) return;
    const items = state.scanCandidates.filter((c) => state.selectedScan.has(c.path));
    const lvl = Number(document.getElementById("opt-comp-level").value || 5);
    const imgMode = document.getElementById("opt-img-mode").value;
    const vidMode = document.getElementById("opt-vid-mode").value;
    const recycle = conf.origPolicy === "recycle";
    const permDel = conf.origPolicy === "delete";
    setStatus("Compressing selected items...", 5);
    const res = await api().compress_cold_items(items, lvl, recycle, permDel, imgMode, vidMode);
    const results = res.results || [];
    const donePaths = results.filter((r) => r.ok).map((r) => r.path);
    const recFail = results.filter((r) => r.ok && r.recycle_failed);
    await removeCompletedFromScan(donePaths);
    if (donePaths.length > 0) {
      setStatus(`Compressed ${donePaths.length} item(s)`, null);
      if (recFail.length > 0) {
        notify(`Archive created & verified, but Windows could not move ${recFail.length} original(s) to the Recycle Bin (folder may be open/locked or exceed Recycle Bin size).`);
      }
    } else {
      const msg = res.summary_error || res.error || "No items were compressed";
      setStatus(`Compression skipped/failed: ${msg}`, null);
      notify(msg);
    }
  };
  document.getElementById("btn-opt-compress-together").onclick = async () => {
    const conf = await openOptConfirmModal("compress_together");
    if (!conf) return;
    const paths = Array.from(state.selectedScan);
    const lvl = Number(document.getElementById("opt-comp-level").value || 5);
    const imgMode = document.getElementById("opt-img-mode").value;
    const vidMode = document.getElementById("opt-vid-mode").value;
    const recycle = conf.origPolicy === "recycle";
    const permDel = conf.origPolicy === "delete";
    setStatus("Compressing together (Max Savings)...", 5);
    const res = await api().compress_cold_together(paths, "", lvl, recycle, permDel, imgMode, vidMode);
    if (res.ok) { await removeCompletedFromScan(paths); setStatus(`Compressed together -> ${res.archive}`, null); }
    else setStatus(`Skipped: ${res.reason || res.error}`, null);
  };
  document.getElementById("btn-opt-vault").onclick = async () => {
    const conf = await openOptConfirmModal("vault");
    if (!conf) return;
    const paths = Array.from(state.selectedScan);
    const lvl = Number(document.getElementById("opt-comp-level").value || state.settings.default_level || 5);
    const recycle = conf.origPolicy === "recycle";
    const permDel = conf.origPolicy === "delete";
    setStatus("Moving to Direct-Use Vault...", 10);
    await api().vault_add(paths, lvl, recycle, permDel);
    await removeCompletedFromScan(paths);
    setStatus("Moved to Direct-Use Vault", null);
    switchView("vault");
  };
  document.getElementById("btn-vault-add").onclick = async () => {
    const files = await api().pick_files(true, false);
    if (files.length) { await api().vault_add(files, 5, false); refreshVault(); }
  };

  // Benchmarks
  document.querySelectorAll(".subtab-btn").forEach((b) => {
    b.onclick = () => {
      document.querySelectorAll(".subtab-btn").forEach((x) => x.classList.remove("active"));
      b.classList.add("active");
      const tab = b.dataset.benchTab;
      document.getElementById("bench-tab-corpus").classList.toggle("hidden", tab !== "corpus");
      document.getElementById("bench-tab-custom").classList.toggle("hidden", tab !== "custom");
    };
  });
  document.getElementById("bench-metric").onchange = renderBenchChart;
  document.getElementById("btn-bench-pick-file").onclick = async () => {
    const files = await api().pick_files(false, false);
    if (files.length) document.getElementById("bench-target").value = files[0];
  };
  document.getElementById("btn-bench-pick-folder").onclick = async () => {
    const d = await api().pick_folder();
    if (d) document.getElementById("bench-target").value = d;
  };
  document.getElementById("btn-bench-run").onclick = () => {
    const target = document.getElementById("bench-target").value.trim();
    if (!target) return notify("Pick a file or folder first.");
    document.getElementById("btn-bench-run").disabled = true;
    api().start_custom_benchmark(
      target, Number(document.getElementById("bench-level").value),
      document.getElementById("bench-cmp-lzma2").checked, document.getElementById("bench-verify").checked,
      !state.settings || state.settings.enable_ptns !== false
    );
  };
  document.getElementById("btn-bench-clear").onclick = async () => { await api().clear_custom_benchmarks(); loadCustomBenchmarks(); };

  // Settings
  const saveSet = async (patch) => { state.settings = await api().save_settings(patch); };
  document.getElementById("set-theme").onchange = async (e) => {
    await saveSet({ theme: e.target.value });
    document.documentElement.setAttribute("data-theme", e.target.value);
  };
  document.getElementById("set-unit").onchange = async (e) => {
    await saveSet({ size_unit: e.target.value });
    if (state.mode === "fs") renderFsTable();
    renderCompQueue();
  };
  document.getElementById("set-level").onchange = (e) => {
    saveSet({ default_level: Number(e.target.value) });
    const optLvlEl = document.getElementById("opt-comp-level");
    if (optLvlEl) optLvlEl.value = String(e.target.value);
  };
  const setThChg = document.getElementById("set-threads");
  if (setThChg) {
    setThChg.onchange = (e) => {
      saveSet({ default_threads: Number(e.target.value || 0) });
      const cTh = document.getElementById("comp-threads");
      if (cTh) cTh.value = String(e.target.value || 0);
    };
  }
  document.getElementById("set-overwrite").onchange = (e) => saveSet({ overwrite_policy: e.target.value });
  document.getElementById("set-out-dir").onchange = (e) => saveSet({ default_output_dir: e.target.value.trim() });
  document.getElementById("btn-set-browse-out").onclick = async () => {
    const d = await api().pick_folder();
    if (d) { document.getElementById("set-out-dir").value = d; saveSet({ default_output_dir: d }); }
  };
  document.getElementById("set-meta").onchange = (e) => saveSet({ embed_meta: e.target.checked });
  document.getElementById("set-verify").onchange = (e) => saveSet({ auto_verify: e.target.checked });
  const setPtnsEl = document.getElementById("set-ptns");
  if (setPtnsEl) setPtnsEl.onchange = (e) => saveSet({ enable_ptns: e.target.checked });
  document.getElementById("set-drawer-default").onchange = (e) => saveSet({ show_stats_drawer: e.target.checked });
  document.getElementById("set-folder-size-mode").onchange = (e) => saveSet({ folder_size_mode: e.target.value });
  document.getElementById("set-media-prompt").onchange = (e) => saveSet({ media_prompt_on_compress: e.target.checked });
  document.getElementById("set-media-img-mode").onchange = (e) => saveSet({ media_image_mode: e.target.value });
  document.getElementById("set-media-vid-mode").onchange = (e) => saveSet({ media_video_mode: e.target.value });
  const setAudChg = document.getElementById("set-media-aud-mode");
  if (setAudChg) setAudChg.onchange = (e) => saveSet({ media_audio_mode: e.target.value });
  document.getElementById("set-ext-restore-img").onchange = (e) => saveSet({ extract_restore_images: e.target.value });
  document.getElementById("set-ext-restore-vid").onchange = (e) => saveSet({ extract_restore_videos: e.target.value });
  document.getElementById("set-everything-path").onchange = async (e) => {
    await saveSet({ everything_path: e.target.value.trim() });
    loadSettings();
  };
  document.getElementById("btn-set-browse-es").onclick = async () => {
    const files = await api().pick_files(false, false);
    if (files.length) {
      document.getElementById("set-everything-path").value = files[0];
      await saveSet({ everything_path: files[0] });
      loadSettings();
    }
  };
  const assocCb = document.getElementById("set-prism-assoc");
  if (assocCb) {
    assocCb.onchange = async (e) => {
      const res = await api().set_prism_association(e.target.checked);
      if (res && !res.ok) notify(res.error || "Failed to update .prism file association");
      await loadSettings();
    };
  }
  document.getElementById("btn-reg-shell").onclick = async () => { await api().register_shell(); loadSettings(); };
  document.getElementById("btn-unreg-shell").onclick = async () => { await api().unregister_shell(); loadSettings(); };
  document.getElementById("btn-set-reset").onclick = async () => {
    await api().reset_settings();
    await loadSettings();
  };

  // Standalone Media Re-encode
  function renderMediaQueue() {
    const badge = document.getElementById("nav-media-badge");
    if (state.mediaQueue.length > 0) {
      badge.textContent = String(state.mediaQueue.length);
      badge.classList.remove("hidden");
    } else {
      badge.classList.add("hidden");
    }
    const totalBytes = state.mediaQueue.reduce((a, x) => a + (x.size > 0 ? x.size : 0), 0);
    document.getElementById("media-queue-summary").textContent = `${state.mediaQueue.length} item(s) · ${fmtBytes(totalBytes)}`;
    document.getElementById("media-tbody").innerHTML = !state.mediaQueue.length ? emptyRow(4, "\u{1F39E}", "Media queue is empty", "Drop images or videos anywhere in this window, or add them below.", [["btn-media-add-files", "+ Add Files"], ["btn-media-add-folder", "+ Add Folder"]]) : state.mediaQueue.map((it, idx) => `
      <tr>
        <td title="${escHtml(it.path)}">${escHtml(it.name)}<br><small style="color:var(--text-muted)">${escHtml(it.path)}</small></td>
        <td>${it.is_dir ? "Folder" : "File"}</td>
        <td>${fmtBytes(it.size)}</td>
        <td><div class="action-cell">${(!it.is_dir && isPreviewableFile(it.path)) ? `<button class="btn-secondary btn-sm btn-media-prev" data-path="${escHtml(it.path)}">Preview</button>` : ""}<button class="btn-ghost btn-sm btn-media-rm" data-idx="${idx}">&times;</button></div></td>
      </tr>
    `).join("");
    bindEmptyCtas(document.getElementById("media-tbody"));
    document.querySelectorAll(".btn-media-prev").forEach((b) => {
      b.onclick = () => {
        const gallery = state.mediaQueue.filter((x) => !x.is_dir && isPreviewableFile(x.path)).map((x) => x.path);
        openMediaLightbox(b.dataset.path, gallery);
      };
    });
    document.querySelectorAll(".btn-media-rm").forEach((b) => {
      b.onclick = () => {
        state.mediaQueue.splice(Number(b.dataset.idx), 1);
        renderMediaQueue();
      };
    });
  }
  window.renderMediaQueue = renderMediaQueue;

  async function addPathsToMediaQueue(paths) {
    const existing = new Set(state.mediaQueue.map((x) => x.path));
    const fresh = paths.filter((p) => p && !existing.has(p));
    if (!fresh.length) return;
    const inspected = await api().inspect_paths(fresh);
    state.mediaQueue.push(...(Array.isArray(inspected) ? inspected : []));
    const outEl = document.getElementById("media-out-dir");
    if (!outEl.value && state.mediaQueue.length) {
      const op = document.getElementById("media-op-mode").value;
      const suffix = op === "restore" ? "_restored" : "_optimized";
      outEl.value = `${state.mediaQueue[0].path}${suffix}`;
    }
    renderMediaQueue();
    const scan = await api().scan_media_in_sources(state.mediaQueue.map((x) => x.path));
    if (scan) {
      document.getElementById("media-scan-pill").textContent =
        `Detected ${scan.jpg_count} JPG (${fmtBytes(scan.jpg_bytes)}), ${scan.png_count} PNG (${fmtBytes(scan.png_bytes)}), ${scan.video_count} video(s) (${fmtBytes(scan.video_bytes)}).`;
    }
    const unresolved = (Array.isArray(inspected) ? inspected : []).filter((x) => x.is_dir && x.size < 0).map((x) => x.path);
    if (unresolved.length) {
      state.folderReqId += 1;
      api().fs_folder_sizes(state.folderReqId, unresolved);
    }
  }

  window.__addPathsToMediaQueue = addPathsToMediaQueue;
  document.getElementById("btn-media-add-files").onclick = async () => {
    const files = await api().pick_files(true, false);
    if (files.length) await addPathsToMediaQueue(files);
  };
  document.getElementById("btn-media-add-folder").onclick = async () => {
    const d = await api().pick_folder();
    if (d) await addPathsToMediaQueue([d]);
  };
  document.getElementById("btn-media-clear").onclick = () => {
    state.mediaQueue = [];
    document.getElementById("media-scan-pill").textContent = "Add photos, videos, or folders to re-encode or restore.";
    document.getElementById("media-result-box").classList.add("hidden");
    renderMediaQueue();
  };
  document.getElementById("btn-media-browse-out").onclick = async () => {
    const d = await api().pick_folder();
    if (d) document.getElementById("media-out-dir").value = d;
  };
  document.getElementById("btn-media-open-out").onclick = () => {
    if (state.lastMediaOutDir) api().fs_open_in_explorer(state.lastMediaOutDir);
  };
  document.getElementById("media-op-mode").onchange = (e) => {
    const isRestore = e.target.value === "restore";
    document.getElementById("media-opt-panel").classList.toggle("hidden", isRestore);
    document.getElementById("media-restore-panel").classList.toggle("hidden", !isRestore);
    document.getElementById("btn-media-start").textContent = isRestore ? "Start Restore" : "Start Re-encode";
    const outEl = document.getElementById("media-out-dir");
    if (outEl.value) {
      outEl.value = outEl.value.replace(/_(optimized|restored)$/, isRestore ? "_restored" : "_optimized");
    }
  };
  const mediaNatAll = document.getElementById("media-native-all");
  if (mediaNatAll) {
    mediaNatAll.onchange = () => {
      const nat = mediaNatAll.checked;
      for (const id of ["media-img-mode", "media-vid-mode", "media-aud-mode"]) {
        const el = document.getElementById(id);
        if (el) { el.disabled = nat; el.style.opacity = nat ? "0.45" : "1"; }
      }
    };
  }
  document.getElementById("media-out-mode").onchange = (e) => {
    const isFolder = e.target.value === "folder";
    document.getElementById("media-out-dir-wrap").classList.toggle("hidden", !isFolder);
    document.getElementById("media-copy-non-media-wrap").classList.toggle("hidden", !isFolder);
  };
  document.getElementById("btn-media-start").onclick = async () => {
    if (!state.mediaQueue.length) return notify("Add files or folders to the Media Re-encode queue first.");
    const op = document.getElementById("media-op-mode").value;
    const outMode = document.getElementById("media-out-mode").value;
    const outDir = document.getElementById("media-out-dir").value.trim();
    if (outMode === "folder" && !outDir) return notify("Choose an output folder.");
    if (outMode === "inplace" && !confirm("In-Place mode will replace original files when smaller (or when restoring). Continue?")) return;
    document.getElementById("media-result-box").classList.add("hidden");
    const sources = state.mediaQueue.map((x) => x.path);
    setStatus(op === "restore" ? "Restoring media..." : "Re-encoding media...", 2);
    let res;
    if (op === "restore") {
      const restAud = document.getElementById("media-rest-aud");
      res = await api().start_media_restore(
        sources, outDir,
        document.getElementById("media-rest-img").checked,
        document.getElementById("media-rest-vid").checked,
        outMode,
        restAud ? restAud.checked : true
      );
    } else {
      const natAll = !!(document.getElementById("media-native-all") && document.getElementById("media-native-all").checked);
      const audEl = document.getElementById("media-aud-mode");
      res = await api().start_media_reencode(
        sources, outDir,
        natAll ? "native" : document.getElementById("media-img-mode").value,
        natAll ? "native" : document.getElementById("media-vid-mode").value,
        outMode,
        document.getElementById("media-copy-non-media").checked,
        document.getElementById("media-write-manifest").checked,
        natAll ? "native" : (audEl ? audEl.value : "off")
      );
    }
    if (res && !res.ok && res.error) { setStatus("Ready", null); notify(res.error); }
  };

  // Global Media Preview Lightbox
  document.getElementById("prev-close").onclick = closeMediaLightbox;
  document.getElementById("prev-close-btn").onclick = closeMediaLightbox;
  document.getElementById("prev-open-os").onclick = () => {
    if (state.previewCurrentPath) api().fs_open_os(state.previewCurrentPath);
  };
  document.getElementById("prev-prev").onclick = () => {
    if (state.previewIdx > 0) openMediaLightbox(state.previewGallery[state.previewIdx - 1]);
  };
  document.getElementById("prev-next").onclick = () => {
    if (state.previewIdx >= 0 && state.previewIdx < state.previewGallery.length - 1) {
      openMediaLightbox(state.previewGallery[state.previewIdx + 1]);
    }
  };
  document.addEventListener("keydown", (e) => {
    const modal = document.getElementById("modal-preview");
    if (!modal || modal.classList.contains("hidden")) return;
    if (e.key === "Escape") closeMediaLightbox();
    else if (e.key === "ArrowLeft" && state.previewIdx > 0) openMediaLightbox(state.previewGallery[state.previewIdx - 1]);
    else if (e.key === "ArrowRight" && state.previewIdx >= 0 && state.previewIdx < state.previewGallery.length - 1) {
      openMediaLightbox(state.previewGallery[state.previewIdx + 1]);
    }
  });
});


// ======================================================================
// UX overhaul: completion banner, selection bar, context menu, shortcuts,
// drag & drop, log filter, smart queue helpers
// ======================================================================
function $id(id) { return document.getElementById(id); }

function fmtSavedSummary(d) {
  const orig = num(d.orig_bytes), out = num(d.out_bytes);
  const saved = Math.max(0, orig - out);
  const parts = [];
  if (orig > 0 && out > 0) parts.push(`Saved ${fmtBytes(saved)} (${num(d.savings_pct).toFixed(1)}%) \u00b7 ${fmtBytes(orig)} \u2192 ${fmtBytes(out)}`);
  parts.push(`Time ${fmtDuration(d.elapsed)}`);
  if (num(d.avg_speed_bps) > 0) parts.push(`Avg ${fmtSpeed(d.avg_speed_bps)}`);
  return parts.join(" \u00b7 ");
}

function hideDoneBanner() {
  const b = $id("done-banner");
  if (b) b.classList.add("hidden");
}

function showDoneBanner(d) {
  const b = $id("done-banner");
  if (!b || !d || d.task === "benchmark" && !d.ok && d.cancelled) return;
  state.lastDone = d;
  b.classList.toggle("fail", !d.ok);
  $id("done-title").textContent = d.ok ? `${d.task} finished` : `${d.task} failed`;
  $id("done-summary").textContent = d.ok ? fmtSavedSummary(d) : String(d.error || (d.cancelled ? "Cancelled" : "Unknown error")).split("\n").slice(-2).join(" ");
  const out = d.output_archive || d.output || "";
  $id("done-open-folder").classList.toggle("hidden", !(out || d.output_dir));
  $id("done-inspect").classList.toggle("hidden", !(d.ok && out));
  $id("done-verify").classList.toggle("hidden", !(d.ok && out && /\.prism(\.001)?$/i.test(out)));
  b.classList.remove("hidden");
}

function parentDir(p) {
  const s = String(p || "").replace(/[\\/]+$/, "");
  const i = Math.max(s.lastIndexOf("\\"), s.lastIndexOf("/"));
  return i > 0 ? s.slice(0, i) : s;
}

function showToast(msg, level = "info") {
  const box = document.getElementById("toast-container");
  if (!box) {
    if (level === "error" || level === "warn") { try { window.alert(String(msg)); } catch (_) { /* no-op */ } }
    return;
  }
  const el = document.createElement("div");
  el.className = `toast toast-${level}`;
  el.textContent = String(msg);
  const dismiss = () => { try { if (el.remove) el.remove(); } catch (_) { /* gone */ } };
  el.onclick = dismiss;
  box.appendChild(el);
  while (box.children && box.children.length > 5) {
    const first = box.children[0];
    if (first && first.remove) first.remove(); else break;
  }
  setTimeout(dismiss, level === "error" ? 9000 : (level === "warn" ? 6500 : 3800));
}

function toast(msg, level = "info") {
  appendLog(msg);
  setText("status-text", msg);
  showToast(msg, level);
}

// non-blocking replacement for window.alert() validation / error messages
function notify(msg, level) {
  const text = String(msg == null ? "" : msg);
  const lv = level || (/fail|error|could not|cannot|unable/i.test(text) ? "error" : "warn");
  appendLog(text);
  showToast(text, lv);
}

// ---- empty states
function emptyRow(cols, icon, title, hint, ctas) {
  const btns = (ctas || []).map(([id, label], i) =>
    `<button class="${i === 0 ? "btn-primary" : "btn-secondary"} btn-sm empty-cta" data-target="${escHtml(id)}">${escHtml(label)}</button>`).join("");
  return `<tr class="empty-row"><td colspan="${cols}"><div class="empty-state"><div class="empty-icon">${icon}</div><strong>${escHtml(title)}</strong><span>${escHtml(hint)}</span>${btns ? `<div class="empty-actions">${btns}</div>` : ""}</div></td></tr>`;
}
function bindEmptyCtas(root) {
  if (!root) return;
  root.querySelectorAll(".empty-cta").forEach((b) => {
    b.onclick = () => { const o = document.getElementById(b.dataset.target); if (o && !o.disabled) o.click(); };
  });
}
function setExpCount(n) {
  const el = document.getElementById("exp-count");
  if (el) el.textContent = `${n} item${n === 1 ? "" : "s"}`;
}
function setArchiveActionsVisible(on) {
  ["btn-exp-verify", "btn-exp-extract-all"].forEach((id) => {
    const b = document.getElementById(id);
    if (b) b.classList.toggle("exp-selection-hidden", !on);
  });
}

function activeView() {
  const v = document.querySelector(".view.active");
  return v ? v.id.replace("view-", "") : "explorer";
}

// ---- selection bar (Explorer)
const SEL_ACTIONS = [
  ["btn-exp-extract-all", "Extract All"], ["btn-exp-extract-sel", "Extract Selected"], ["btn-exp-verify", "Verify SHA-256"],
  ["btn-exp-compress-tog", "Compress Together"], ["btn-exp-compress-sel", "Compress Selected"],
  ["btn-exp-extract-fs", "Extract Archive"], ["btn-exp-repack", "Recompress"],
  ["btn-exp-send-queue", "Add to Queue"], ["btn-exp-send-bench", "Benchmark"],
];

function selectedPaths() {
  return state.mode === "fs" ? Array.from(state.fsSelected) : Array.from(state.selectedEntries || []);
}

function updateSelBar() {
  const bar = $id("sel-bar");
  if (!bar) return;
  const paths = activeView() === "explorer" ? selectedPaths() : [];
  if (!paths.length) { bar.classList.add("hidden"); return; }
  let total = 0, known = true;
  for (const p of paths) {
    const it = (state.mode === "fs" ? state.fsItems : (state.arcItems || [])).find((x) => x.path === p);
    if (it && Number.isFinite(Number(it.size))) total += Number(it.size); else known = false;
  }
  setText("sel-count", `${paths.length} selected`);
  setText("sel-size", total > 0 || known ? `\u00b7 ${fmtBytes(total)}${known ? "" : "+"}` : "");
  const box = $id("sel-actions");
  const sig = SEL_ACTIONS.map(([id]) => { const b = $id(id); return b && !b.classList.contains("hidden") && !b.disabled ? "1" : "0"; }).join("");
  if (box.dataset.sig !== sig) {
    box.dataset.sig = sig;
    box.innerHTML = "";
    SEL_ACTIONS.forEach(([id, label], i) => {
      if (sig[i] !== "1") return;
      const nb = document.createElement("button");
      nb.className = id.includes("tog") || id.includes("extract-all") ? "btn-primary btn-sm" : "btn-secondary btn-sm";
      nb.textContent = label;
      nb.onclick = () => { const o = $id(id); if (o && !o.disabled) o.click(); };
      box.appendChild(nb);
    });
  }
  bar.classList.remove("hidden");
}

function clearSelection() {
  state.fsSelected && state.fsSelected.clear();
  state.selectedEntries && state.selectedEntries.clear && state.selectedEntries.clear();
  document.querySelectorAll("#exp-tbody input[type=checkbox]").forEach((c) => (c.checked = false));
  document.querySelectorAll("#exp-tbody input[type=checkbox]").forEach((c) => c.dispatchEvent(new Event("change", { bubbles: true })));
  updateSelBar();
}

// ---- context menu
function closeCtxMenu() { const m = $id("ctx-menu"); if (m) m.classList.add("hidden"); }

function openCtxMenu(x, y, items) {
  const m = $id("ctx-menu");
  m.innerHTML = "";
  for (const it of items) {
    if (it === "-") { m.appendChild(document.createElement("hr")); continue; }
    const b = document.createElement("button");
    b.textContent = it.label;
    b.onclick = () => { closeCtxMenu(); it.run(); };
    m.appendChild(b);
  }
  m.classList.remove("hidden");
  m.style.left = `${Math.max(4, Math.min(x, window.innerWidth - m.offsetWidth - 6))}px`;
  m.style.top = `${Math.max(4, Math.min(y, window.innerHeight - m.offsetHeight - 6))}px`;
}

function wireExplorerContext() {
  const tb = $id("exp-tbody");
  if (!tb) return;
  tb.addEventListener("contextmenu", (e) => {
    const tr = e.target.closest("tr");
    const cb = tr && tr.querySelector("input[type=checkbox]");
    if (!cb) return;
    e.preventDefault();
    if (!cb.checked) {
      clearSelection();
      cb.checked = true;
      cb.dispatchEvent(new Event("change", { bubbles: true }));
    }
    const path = cb.dataset.path;
    const items = [];
    SEL_ACTIONS.forEach(([id, label]) => {
      const b = $id(id);
      if (b && !b.classList.contains("hidden") && !b.disabled) items.push({ label, run: () => b.click() });
    });
    if (state.mode === "fs") {
      items.push("-");
      items.push({ label: "Open", run: () => api().fs_open_os(path) });
      items.push({ label: "Show in Windows Explorer", run: () => api().fs_open_in_explorer(path) });
    }
    items.push({ label: "Copy path", run: async () => { try { await api().copy_to_clipboard(path); toast("Path copied"); } catch (_) { /* ignore */ } } });
    openCtxMenu(e.clientX, e.clientY, items);
  });
  document.addEventListener("click", closeCtxMenu);
  window.addEventListener("blur", closeCtxMenu);
}

// ---- shortcuts
function anyModalOpen() { return Array.from(document.querySelectorAll(".modal")).some((m) => !m.classList.contains("hidden")); }
function closeTopModal() {
  const open = Array.from(document.querySelectorAll(".modal")).filter((m) => !m.classList.contains("hidden"));
  if (!open.length) return false;
  const m = open[open.length - 1];
  const cancel = m.querySelector('[id*="cancel"], [id*="close"]');
  if (cancel) cancel.click(); else m.classList.add("hidden");
  return true;
}

function wireShortcuts() {
  const views = ["explorer", "compress", "media", "optimizer", "vault", "benchmarks", "settings"];
  $id("btn-shortcuts-close").onclick = () => $id("modal-shortcuts").classList.add("hidden");
  document.addEventListener("keydown", (e) => {
    const t = e.target;
    const typing = t && (t.tagName === "INPUT" && !["checkbox", "button", "range"].includes(t.type) || t.tagName === "TEXTAREA" || t.tagName === "SELECT" || t.isContentEditable);
    if (e.key === "Escape") {
      if ($id("ctx-menu") && !$id("ctx-menu").classList.contains("hidden")) { closeCtxMenu(); return; }
      if (closeTopModal()) return;
      if (typing && t.blur) t.blur();
      clearSelection();
      return;
    }
    if (anyModalOpen()) return;
    const ctrl = e.ctrlKey || e.metaKey;
    if (ctrl && /^[1-7]$/.test(e.key)) { e.preventDefault(); switchView(views[Number(e.key) - 1]); return; }
    if (ctrl && e.key.toLowerCase() === "f") {
      e.preventDefault();
      const map = { explorer: "exp-search", vault: "vault-search", optimizer: "opt-filter-search" };
      const el = $id(map[activeView()] || "exp-search");
      if (el) { if (activeView() !== "explorer" && !map[activeView()]) switchView("explorer"); el.focus(); el.select && el.select(); }
      return;
    }
    if (e.key === "F5") {
      e.preventDefault();
      if (activeView() === "explorer") $id("btn-exp-refresh").click();
      else if (activeView() === "vault") refreshVault();
      return;
    }
    if (typing) return;
    if (e.altKey && e.key === "ArrowLeft") { e.preventDefault(); $id("btn-exp-hist-back").click(); return; }
    if (e.altKey && e.key === "ArrowRight") { e.preventDefault(); $id("btn-exp-hist-fwd").click(); return; }
    if (e.key === "Backspace" && activeView() === "explorer") { e.preventDefault(); $id("btn-exp-up").click(); return; }
    if (ctrl && e.key.toLowerCase() === "a") {
      const sa = { explorer: "exp-select-all", optimizer: "opt-select-all" }[activeView()];
      const el = sa && $id(sa);
      if (el) { e.preventDefault(); el.checked = true; el.dispatchEvent(new Event("change", { bubbles: true })); }
      return;
    }
    if (e.key === "?" ) { e.preventDefault(); $id("modal-shortcuts").classList.remove("hidden"); }
  });
}

// ---- log tools
function wireLogTools() {
  const f = $id("log-errors-only");
  if (f) f.onchange = () => $id("status-log").classList.toggle("errors-only", f.checked);
}
const _appendLogBase = appendLog;
appendLog = function (line) {
  _appendLogBase(line);
  const el = $id("status-log");
  if (el && el.lastChild && /error|fail|cancel|corrupt|warn|mismatch/i.test(String(line))) el.lastChild.classList.add("err");
};

// ---- drag & drop (native paths arrive as `os_drop` from the Rust host)
async function handleOsDrop(paths) {
  paths = (paths || []).filter(Boolean);
  if (!paths.length) return;
  const v = activeView();
  try {
    if (v === "compress") { await addPathsToQueue(paths); toast(`Added ${paths.length} item(s) to Compress queue`); }
    else if (v === "media") { await addPathsToMediaQueue(paths); toast(`Added ${paths.length} item(s) to Media queue`); }
    else if (v === "vault") { await api().vault_add(paths, 5, false); refreshVault(); toast(`Added ${paths.length} item(s) to Vault`); }
    else if (v === "explorer") {
      if (paths.length === 1 && /\.prism(\.001)?$/i.test(paths[0])) await loadArchive(paths[0]);
      else if (paths.length === 1) { const r = await api().fs_list(paths[0], ""); if (r && r.ok) await loadFsFolder(paths[0]); else await loadFsFolder(parentDir(paths[0])); }
      else { await addPathsToQueue(paths); switchView("compress"); toast(`Added ${paths.length} item(s) to Compress queue`); }
    } else toast("Drop files onto Explorer, Compress, Media or Vault");
  } catch (err) { toast(`Drop failed: ${err && err.message ? err.message : err}`); }
}
const _prismEventBase = window.__prismEvent;
function setDropOverlay(on) {
  const o = document.getElementById("drop-overlay");
  if (o) o.classList.toggle("hidden", !on);
}
window.__prismEvent = (event, data) => {
  if (event === "os_drag_enter") return setDropOverlay(true);
  if (event === "os_drag_leave") return setDropOverlay(false);
  if (event === "os_drop") { setDropOverlay(false); return handleOsDrop((data || {}).paths); }
  return _prismEventBase(event, data);
};

// ---- compress queue helpers: total size, smart output, free space
let _outAuto = "";
async function afterCompQueueRender() {
  const q = state.compQueue || [];
  const sum = $id("comp-queue-summary");
  const total = q.reduce((a, x) => a + num(x.size), 0);
  if (sum) sum.textContent = `${q.length} item${q.length === 1 ? "" : "s"}${total > 0 ? ` \u00b7 ${fmtBytes(total)}` : ""}`;
  const out = $id("comp-out");
  if (!out || !q.length) return;
  if (!String(out.value || "").trim() || out.value === _outAuto) {
    const first = q[0].path.replace(/[\\/]+$/, "");
    const base = q.length === 1 ? first.replace(/\.[^.\\/]+$/, (m) => (/\.(prism|zip|7z|tar|gz)$/i.test(m) ? "" : "")) : parentDir(first) + "\\archive";
    let cand = (q.length === 1 ? (first.replace(/\.[A-Za-z0-9]{1,5}$/, "") || first) : base) + ".prism";
    const defDir = state.settings && state.settings.default_output_dir;
    if (defDir) cand = `${String(defDir).replace(/[\\/]+$/, "")}\\${cand.split(/[\\/]/).pop()}`;
    out.value = cand;
    _outAuto = cand;
  }
  try {
    const d = await api().get_disk_status(out.value || q[0].path);
    let w = $id("comp-space-warn");
    if (!w) { w = document.createElement("div"); w.id = "comp-space-warn"; w.className = "subtitle"; out.parentElement.appendChild(w); }
    const free = num(d && d.free_bytes, -1);
    if (free >= 0 && total > 0) {
      const tight = free < total;
      w.className = tight ? "subtitle space-warn" : "subtitle";
      w.textContent = tight ? `\u26a0 Only ${fmtBytes(free)} free on target drive; input is ${fmtBytes(total)}.` : `Free on target drive: ${fmtBytes(free)}`;
    }
  } catch (_) { /* disk info optional */ }
}
const _renderCompQueueBase = renderCompQueue;
renderCompQueue = function () { _renderCompQueueBase(); afterCompQueueRender(); };

document.addEventListener("DOMContentLoaded", () => {
  wireExplorerContext();
  wireShortcuts();
  wireLogTools();
  document.addEventListener("change", updateSelBar);
  document.addEventListener("click", () => setTimeout(updateSelBar, 0));
  if (typeof MutationObserver === "function") {
    const mo = new MutationObserver(() => updateSelBar());
    SEL_ACTIONS.forEach(([id]) => { const b = $id(id); if (b) mo.observe(b, { attributes: true, attributeFilter: ["disabled", "class"] }); });
  }
  $id("sel-clear").onclick = clearSelection;
  $id("done-close").onclick = hideDoneBanner;
  $id("done-open-folder").onclick = () => {
    const d = state.lastDone || {};
    const p = d.output_dir || d.output_archive || d.output;
    if (p) api().fs_open_in_explorer(p);
  };
  $id("done-inspect").onclick = () => {
    const d = state.lastDone || {};
    const p = d.output_archive || d.output;
    if (!p) return;
    switchView("explorer");
    loadArchive(p);
  };
  $id("done-verify").onclick = () => {
    const d = state.lastDone || {};
    const p = d.output_archive || d.output;
    if (p) api().start_verify(p);
  };
  // header clutter: selection-dependent buttons live in the contextual bar
  ["btn-exp-send-queue", "btn-exp-send-bench", "btn-exp-extract-fs", "btn-exp-repack", "btn-exp-compress-sel",
    "btn-exp-compress-tog", "btn-exp-verify", "btn-exp-extract-sel", "btn-exp-extract-all"].forEach((id) => {
    const b = $id(id);
    if (b) {
      const keep = state.mode === "archive" && (id === "btn-exp-verify" || id === "btn-exp-extract-all");
      if (!keep) b.classList.add("exp-selection-hidden");
      if (!b.title) b.title = "Select one or more items first";
    }
  });
  // archive inspector quick actions + shortcuts button + vault search
  const iex = $id("btn-exp-insp-extract"); if (iex) iex.onclick = () => { if (state.archive) openExtractModal(state.archive, null); };
  const ive = $id("btn-exp-insp-verify"); if (ive) ive.onclick = () => { if (state.archive) api().start_verify(state.archive); };
  const sho = $id("btn-shortcuts-open"); if (sho) sho.onclick = () => $id("modal-shortcuts").classList.remove("hidden");
  const vs = $id("vault-search"); if (vs) vs.oninput = () => refreshVault();
});