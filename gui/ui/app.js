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
  optExcluded: new Set(),
  optScanning: false,
  optHasScanned: false,
  optScanError: null,
  optLastByCategory: null,
  optDiskStatus: null,
  optDrivesLoaded: false,
  optMarks: new Map(), // path -> "act" | "delete"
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
    if (data.task === "benchmark") {
      const bpWrap = document.getElementById("bench-progress-wrap");
      const bpText = document.getElementById("bench-progress-text");
      const bpPill = document.getElementById("bench-progress-pill");
      const bpFill = document.getElementById("bench-progress-fill");
      if (bpWrap) bpWrap.classList.remove("hidden");
      if (bpText) bpText.textContent = data.msg || data.phase || "Running benchmark...";
      if (bpPill) bpPill.textContent = `${Math.round(num(data.pct))}%`;
      if (bpFill) bpFill.style.width = `${Math.max(4, Math.min(100, num(data.pct)))}%`;
    }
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
    } else if ((data.task === "extract" || data.task === "repack" || data.task === "repack_archive") && data.ok && state.mode === "fs") {
      refreshFsFolder();
    } else if (data.task === "media_reencode" || data.task === "media_restore") {
      const box = document.getElementById("media-result-box");
      const txt = document.getElementById("media-result-text");
      const openBtn = document.getElementById("btn-media-open-out");
      if (data.ok) {
        if (box && txt) {
          const cnt = data.task === "media_reencode" ? (data.converted_count || 0) : (data.restored || 0);
          const verb = data.task === "media_reencode" ? "Re-encoded" : "Restored";
          const saved = (data.orig_bytes || 0) - (data.out_bytes || 0);
          const savedStr = data.orig_bytes > 0
            ? ` &middot; ${fmtBytes(data.orig_bytes)} &rarr; ${fmtBytes(data.out_bytes)} (${saved >= 0 ? "-" : "+"}${fmtBytes(Math.abs(saved))})`
            : "";
          txt.innerHTML = `<strong>${verb} ${cnt} file(s)</strong> in ${num(data.elapsed).toFixed(1)}s${savedStr}`;
          box.classList.remove("hidden", "opt-error-state");
          state.lastMediaOutDir = data.output_dir || "";
          if (openBtn) openBtn.classList.toggle("hidden", !state.lastMediaOutDir);
        }
      } else {
        state.lastMediaOutDir = "";
        if (txt) txt.textContent = "";
        if (box) {
          box.classList.add("hidden");
          box.classList.remove("opt-error-state");
        }
        if (openBtn) openBtn.classList.add("hidden");
      }
    } else if (data.task === "benchmark") {
      const bpWrap = document.getElementById("bench-progress-wrap");
      const bpText = document.getElementById("bench-progress-text");
      const bpPill = document.getElementById("bench-progress-pill");
      const bpFill = document.getElementById("bench-progress-fill");
      const runBtn = document.getElementById("btn-bench-run");
      const qBtn = document.getElementById("btn-bench-quick");
      const cBtn = document.getElementById("btn-bench-cancel");
      if (bpWrap) bpWrap.classList.add("hidden");
      if (bpText) bpText.textContent = "Preparing benchmark...";
      if (bpPill) bpPill.textContent = "0%";
      if (bpFill) bpFill.style.width = "0%";
      if (runBtn) runBtn.disabled = false;
      if (qBtn) qBtn.disabled = false;
      if (cBtn) cBtn.classList.add("hidden");
    } else if (data.task === "execute_recommended_actions") {
      handleRecommendedActionsResult(data);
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
    state.optScanning = true;
    const cancelBtn = document.getElementById("btn-opt-cancel-scan");
    if (cancelBtn) cancelBtn.classList.remove("hidden");
    const scanBtn = document.getElementById("btn-opt-scan");
    if (scanBtn) scanBtn.disabled = true;
    const pWrap = document.getElementById("opt-scan-progress-wrap");
    if (pWrap) pWrap.classList.remove("hidden");
    const sf = (data.scanned_files || 0).toLocaleString();
    const sd = (data.scanned_folders || 0).toLocaleString();
    const fps = data.files_per_sec || 0;
    const pct = Math.max(0, Math.min(100, Number(data.pct) || 0));
    const midPath = (p) => {
      const s = String(p || "");
      if (s.length <= 58) return s;
      return `${s.slice(0, 22)}\u2026${s.slice(-32)}`;
    };
    const msg = data.phase === "probing"
      ? `Probing compressibility ${data.probed || 0}/${data.total_to_probe || 0} (${data.found || 0} found)`
      : `Scanning ${midPath(data.current_dir || "")}`;
    const pillText = data.phase === "probing"
      ? `${pct > 0 ? `${pct}%` : "Probing"}`
      : `${sf} files \u00B7 ${fps}/s`;
    const phaseEl = document.getElementById("opt-scan-phase");
    if (phaseEl) { phaseEl.textContent = msg; phaseEl.title = data.current_dir || msg; }
    const pillEl = document.getElementById("opt-scan-pill");
    if (pillEl) pillEl.textContent = pillText;
    const fillEl = document.getElementById("opt-scan-progress-fill");
    if (fillEl) {
      fillEl.style.width = `${pct > 0 ? pct : 30}%`;
      fillEl.classList.toggle("indeterminate", pct === 0);
    }
    const sumEl = document.getElementById("opt-summary");
    if (sumEl) {
      sumEl.textContent = data.phase === "probing"
        ? `Probing candidates \u2014 ${sf} files \u00B7 ${sd} folders (${fmtBytes(data.scanned_bytes || 0)}) scanned`
        : `${sf} files \u00B7 ${sd} folders \u00B7 ${fmtBytes(data.scanned_bytes || 0)} scanned`;
    }
    setStatus(msg, pct || 25);
  } else if (event === "scan_done") {
    state.optScanning = false;
    state.optHasScanned = true;
    const scanBtn = document.getElementById("btn-opt-scan");
    if (scanBtn) scanBtn.disabled = false;
    const rescanBtn = document.getElementById("btn-opt-force-rescan");
    if (rescanBtn) rescanBtn.disabled = false;
    const cancelBtn = document.getElementById("btn-opt-cancel-scan");
    if (cancelBtn) cancelBtn.classList.add("hidden");
    const pWrap = document.getElementById("opt-scan-progress-wrap");
    if (pWrap) pWrap.classList.add("hidden");
    if (data && data.ok === false) {
      state.optScanError = data.error || "Scan failed";
      state.scanCandidates = [];
      state.optMarks.clear();
      state.selectedScan.clear();
      state.optLastByCategory = null;
      const sumEl = document.getElementById("opt-summary");
      if (sumEl) sumEl.textContent = `Scan failed: ${state.optScanError}`;
      renderOptBreakdown(null);
      renderOptKpis();
      renderOptTable();
      updateOptActionButtons();
      toast(`Scan failed: ${state.optScanError}`, "error");
      setStatus("Scan failed", null);
    } else if (data && data.cancelled) {
      const sumEl = document.getElementById("opt-summary");
      if (sumEl) sumEl.textContent = "Scan cancelled.";
      toast("Scan cancelled.", "warn");
      setStatus("Scan cancelled", null);
      renderOptTable();
    } else {
      state.optScanError = null;
      state.scanCandidates = (data && (data.candidates || data.items)) || [];
      state.optLastByCategory = (data && data.by_category) || null;
      state.optMarks.clear();
      state.selectedScan.clear();
      if (data && data.disk_status && data.disk_status.free_bytes != null) {
        state.optDiskStatus = data.disk_status;
      }
      renderScanResults(data || {});
      const autoSel = document.getElementById("opt-pref-auto-select");
      if (autoSel && autoSel.checked && !data.cancelled && data.ok !== false) {
        let autoCnt = 0;
        for (const c of state.scanCandidates) {
          if (state.optExcluded.has(c.path)) continue;
          if (c.safety_tier === "safe" && !optIsDeleteOnly(c) && (Number(c.confidence ?? 0) >= 80)) {
            optSetMark(c.path, "act");
            autoCnt++;
          }
        }
        if (autoCnt > 0) {
          renderOptTable();
          toast(`Auto-selected ${autoCnt} safe, >=80% confidence item(s) to Optimize (none marked Delete).`, "info");
        }
      }
      const sumEl = document.getElementById("opt-summary");
      if (sumEl && data) {
        if (data.from_cache) {
          const ageS = Math.max(0, Number(data.cache_age_secs || 0));
          const ageTxt = ageS < 60 ? `${ageS}s` : `${Math.round(ageS / 60)}m`;
          sumEl.textContent = `${sumEl.textContent} · cached ${ageTxt} ago (Rescan to refresh)`;
        } else if (data.scan_ms != null) {
          sumEl.textContent = `${sumEl.textContent} · ${(Number(data.scan_ms) / 1000).toFixed(2)}s`;
        }
      }
      appendLog(`Scan complete: ${(data && data.total_candidates) || state.scanCandidates.length} candidates`);
      setStatus("Scan complete", null);
    }
  } else if (event === "bench_done") {
    const runBtn = document.getElementById("btn-bench-run");
    const qBtn = document.getElementById("btn-bench-quick");
    const cBtn = document.getElementById("btn-bench-cancel");
    const bpWrap = document.getElementById("bench-progress-wrap");
    const bpText = document.getElementById("bench-progress-text");
    const bpPill = document.getElementById("bench-progress-pill");
    const bpFill = document.getElementById("bench-progress-fill");
    if (runBtn) runBtn.disabled = false;
    if (qBtn) qBtn.disabled = false;
    if (cBtn) cBtn.classList.add("hidden");
    if (bpWrap) bpWrap.classList.add("hidden");
    if (bpText) bpText.textContent = "Preparing benchmark...";
    if (bpPill) bpPill.textContent = "0%";
    if (bpFill) bpFill.style.width = "0%";
    if (data && data.ok && Array.isArray(data.records) && data.records.length) {
      renderBenchPresetComparison(data.records);
    }
    loadCustomBenchmarks();
    if (data && data.ok) toast("Benchmark completed!", "success");
    else if (data && data.error) notify(data.error);
  }
};

function switchView(name) {
  document.querySelectorAll(".nav-item").forEach((b) => b.classList.toggle("active", b.dataset.view === name));
  document.querySelectorAll(".view").forEach((v) => v.classList.toggle("active", v.id === `view-${name}`));
  if (name === "archives") initArchivesView();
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
    const spaceEl = document.getElementById("ext-space-note");
    if (spaceEl) {
      const ds = state.optDiskStatus;
      const driveMatch = target.match(/^([A-Za-z]:\\?)/);
      const freeBytes = (ds && ds.free_bytes != null && (!driveMatch || !ds.drive || ds.drive.toLowerCase().startsWith(driveMatch[1][0].toLowerCase())))
        ? Number(ds.free_bytes) : null;
      const estSize = (state.archiveMeta && Number(state.archiveMeta.orig_bytes || state.archiveMeta.total_orig_bytes)) || 0;
      if (freeBytes != null && estSize > 0) {
        const tight = estSize > freeBytes * 0.9;
        spaceEl.textContent = `Est. extracted: ${fmtBytes(estSize)} \u00B7 Free on drive: ${fmtBytes(freeBytes)}${tight ? " (low space warning!)" : ""}`;
        spaceEl.classList.toggle("space-warn", tight);
        spaceEl.classList.remove("hidden");
      } else if (freeBytes != null) {
        spaceEl.textContent = `Free on drive: ${fmtBytes(freeBytes)}`;
        spaceEl.classList.remove("space-warn", "hidden");
      } else {
        spaceEl.classList.add("hidden");
      }
    }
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

const OPT_CATEGORY_META = {
  dev_cache: { label: "Dev Cache", color: "#f87171" },
  temp_cache: { label: "Temp Cache", color: "#fb923c" },
  installer: { label: "Installer", color: "#facc15" },
  duplicate: { label: "Duplicate", color: "#f59e0b" },
  old_archive: { label: "Old Archive", color: "#a78bfa" },
  large_media: { label: "Media", color: "#34d399" },
  game_folder: { label: "Game Folder", color: "#e879f9" },
  cold_folder: { label: "Cold Folder", color: "#60a5fa" },
  cold_file: { label: "Cold File", color: "#94a3b8" },
};

function optSize(c) {
  const v = Number((c && (c.size_bytes ?? c.size)) || 0);
  return Number.isFinite(v) && v >= 0 ? v : 0;
}

function optSaved(c) {
  const v = Number((c && c.est_saved_bytes) || 0);
  return Number.isFinite(v) && v >= 0 ? v : 0;
}

function optPct(c) {
  const raw = c && (c.est_savings_pct ?? c.savings_pct);
  if (raw !== undefined && raw !== null && Number.isFinite(Number(raw))) {
    return Math.max(0, Math.min(100, Number(raw)));
  }
  const sz = optSize(c);
  if (sz <= 0) return 0;
  return Math.max(0, Math.min(100, Math.round((optSaved(c) / sz) * 100)));
}

function optCategoryKey(c) {
  if (!c) return "cold_file";
  const cat = String(c.category || "").toLowerCase();
  if (OPT_CATEGORY_META[cat]) return cat;
  if (cat.includes("dev") || cat.includes("build") || cat.includes("cache")) {
    return cat.includes("temp") ? "temp_cache" : "dev_cache";
  }
  if (cat.includes("temp")) return "temp_cache";
  if (cat.includes("install")) return "installer";
  if (cat.includes("dup")) return "duplicate";
  if (cat.includes("game")) return "game_folder";
  if (cat.includes("media") || c.source_kind === "media_folder" || c.source_kind === "media_file") return "large_media";
  if (cat.includes("archive") || c.source_kind === "archive") return "old_archive";
  if (c.is_dir || c.source_kind === "folder") return "cold_folder";
  return "cold_file";
}

function optVisibleCandidates() {
  const ex = state.optExcluded;
  if (!ex || ex.size === 0) return state.scanCandidates || [];
  return (state.scanCandidates || []).filter((c) => !ex.has(c.path));
}

function optIsDeleteOnly(c) {
  if (!c) return false;
  if (c.default_action === "delete_choice") return true;
  if (c.action_type === "delete_safe") return true;
  const cat = optCategoryKey(c);
  return cat === "duplicate" || cat === "dev_cache" || cat === "temp_cache" || cat === "installer";
}

function optCanOptimize(c) {
  return !optIsDeleteOnly(c);
}

function optSyncLegacySelection() {
  if (!state.optMarks) state.optMarks = new Map();
  if (!state.selectedScan) state.selectedScan = new Set();
  for (const p of Array.from(state.optMarks.keys())) {
    if (!state.selectedScan.has(p)) state.optMarks.delete(p);
  }
  for (const p of state.selectedScan) {
    if (!state.optMarks.has(p)) {
      const cand = (state.scanCandidates || []).find((x) => x.path === p);
      state.optMarks.set(p, optIsDeleteOnly(cand) ? "delete" : "act");
    }
  }
}

function optGetMark(path) {
  if (!path) return "none";
  if (state.optMarks && state.optMarks.has(path)) return state.optMarks.get(path);
  if (state.selectedScan && state.selectedScan.has(path)) {
    const cand = (state.scanCandidates || []).find((x) => x.path === path);
    return optIsDeleteOnly(cand) ? "delete" : "act";
  }
  return "none";
}

function optSetMark(path, mark) {
  if (!path) return;
  if (!state.optMarks) state.optMarks = new Map();
  if (!state.selectedScan) state.selectedScan = new Set();
  if (mark === "act" || mark === "delete") {
    state.optMarks.set(path, mark);
    state.selectedScan.add(path);
  } else {
    state.optMarks.delete(path);
    state.selectedScan.delete(path);
  }
}

function optClearAllMarks() {
  if (state.optMarks) state.optMarks.clear();
  if (state.selectedScan) state.selectedScan.clear();
}

function optCycleMark(c) {
  if (!c) return "none";
  const cur = optGetMark(c.path);
  let next = "none";
  if (optCanOptimize(c)) {
    if (cur === "none") next = "act";
    else if (cur === "act") next = "delete";
    else next = "none";
  } else {
    next = cur === "none" ? "delete" : "none";
  }
  optSetMark(c.path, next);
  return next;
}

function optGetMarkedItems(markType) {
  optSyncLegacySelection();
  return optVisibleCandidates().filter((c) => optGetMark(c.path) === markType);
}

function normWinPath(p) {
  return String(p || "").replace(/\//g, "\\").toLowerCase();
}

function optConfidenceInfo(c) {
  const raw = c && c.confidence;
  if (raw === undefined || raw === null || !Number.isFinite(Number(raw))) return null;
  const val = Number(raw);
  const pct = val <= 1 ? Math.round(val * 100) : Math.round(val);
  const clamped = Math.max(0, Math.min(100, pct));
  let cls = "badge-conf-uncertain";
  let fallbackTier = "Uncertain";
  if (clamped >= 82) { cls = "badge-conf-high"; fallbackTier = "High"; }
  else if (clamped >= 60) { cls = "badge-conf-med"; fallbackTier = "Medium"; }
  else if (clamped >= 40) { cls = "badge-conf-low"; fallbackTier = "Low"; }
  const tier = (c && c.confidence_label) ? String(c.confidence_label) : fallbackTier;
  const factors = (c && Array.isArray(c.confidence_factors)) ? c.confidence_factors.filter(Boolean).map(String) : [];
  const tipLines = [`${tier} confidence (${clamped}%)`, ...factors];
  return {
    pct: clamped,
    cls,
    tier,
    label: `Conf ${clamped}%`,
    factors,
    tooltip: tipLines.join("\n"),
  };
}

function optTickSvg(mark) {
  if (mark === "act") {
    return `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><polyline points="3 8.5 6.5 12 13 4.5"/></svg>`;
  }
  if (mark === "delete") {
    return `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><polyline points="2.5 4.5 13.5 4.5"/><path d="M5.5 4.5V3a1 1 0 0 1 1-1h3a1 1 0 0 1 1 1v1.5"/><path d="M4 4.5l.7 8.5a1 1 0 0 0 1 .9h4.6a1 1 0 0 0 1-.9l.7-8.5"/></svg>`;
  }
  if (mark === "all") {
    return `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><polyline points="1.8 8.5 4.8 11.5 10 5"/><polyline points="7.5 11.5 14 4.5"/></svg>`;
  }
  if (mark === "mixed") {
    return `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><line x1="3.5" y1="8" x2="12.5" y2="8"/></svg>`;
  }
  return "";
}

function updateOptExcludedSummary() {
  const cnt = state.optExcluded ? state.optExcluded.size : 0;
  const el = document.getElementById("opt-excluded-summary");
  const btn = document.getElementById("btn-opt-reset-excluded");
  if (el) {
    el.textContent = cnt > 0 ? `${cnt} excluded` : "";
    el.classList.toggle("hidden", cnt === 0);
  }
  if (btn) btn.classList.toggle("hidden", cnt === 0);
}

function syncOptSelectAll(filtered) {
  const selAll = document.getElementById("opt-select-all");
  if (!selAll) return;
  optSyncLegacySelection();
  const list = filtered || getFilteredOptCandidates();
  const optList = list.filter((c) => optCanOptimize(c));
  const delList = list.filter((c) => optIsDeleteOnly(c));
  let optAct = 0;
  let optDel = 0;
  let delMarked = 0;
  for (const c of optList) {
    const m = optGetMark(c.path);
    if (m === "act") optAct++;
    else if (m === "delete") optDel++;
  }
  for (const c of delList) {
    if (optGetMark(c.path) === "delete") delMarked++;
  }
  const totalMarked = optAct + optDel + delMarked;
  let cycleState = "none";
  if (totalMarked === 0) {
    cycleState = "none";
  } else if (optList.length > 0 && optAct === optList.length && delMarked === 0 && optDel === 0) {
    cycleState = "act";
  } else if (delList.length > 0 && delMarked === delList.length && optAct === 0 && optDel === 0) {
    cycleState = "delete";
  } else if ((optList.length === 0 || optAct === optList.length) && (delList.length === 0 || delMarked === delList.length) && optDel === 0 && totalMarked === list.length) {
    cycleState = "all";
  } else {
    cycleState = "mixed";
  }
  selAll.dataset.cycleState = cycleState;
  selAll.classList.remove("opt-tick-none", "opt-tick-act", "opt-tick-delete", "opt-tick-all", "opt-tick-mixed");
  selAll.classList.add(`opt-tick-${cycleState}`);
  selAll.innerHTML = optTickSvg(cycleState);
  const tips = {
    none: "None selected — click to select all Optimize items (excluding delete-only)",
    act: "Optimize items selected — click to select ONLY delete-only items",
    delete: "Delete-only items selected — click to select ALL items",
    all: "All items selected — click to clear selection",
    mixed: "Custom selection — click to select all Optimize items (excluding delete-only)",
  };
  selAll.title = tips[cycleState] || tips.none;
}

function updateOptActionButtons() {
  const actItems = optGetMarkedItems("act");
  const delItems = optGetMarkedItems("delete");
  const actSaved = actItems.reduce((a, c) => a + optSaved(c), 0);
  const delBytes = delItems.reduce((a, c) => a + optSize(c), 0);
  const hasAct = actItems.length > 0;
  const hasDel = delItems.length > 0;
  const hasAny = hasAct || hasDel;

  const actBtn = document.getElementById("btn-opt-act-optimize");
  if (actBtn) {
    actBtn.disabled = !hasAct;
    const reencCnt = actItems.filter((c) => c.recommended_action === "reencode" || c.action_type === "media_native" || c.action_type === "media_lossless").length;
    const compCnt = actItems.length - reencCnt;
    if (reencCnt > 0 && compCnt > 0) {
      actBtn.textContent = `Act on Optimize (${reencCnt} Re-encode \u00B7 ${compCnt} Compress)`;
    } else if (reencCnt > 0) {
      actBtn.textContent = `Act on Optimize (${reencCnt} Re-encode \u00B7 ${fmtBytes(actSaved)})`;
    } else {
      actBtn.textContent = `Act on Optimize (${actItems.length} \u00B7 ${fmtBytes(actSaved)})`;
    }
  }
  const delBtn = document.getElementById("btn-opt-delete-selected");
  if (delBtn) {
    delBtn.disabled = !hasDel;
    delBtn.textContent = `Delete Marked (${delItems.length} \u00B7 ${fmtBytes(delBytes)})...`;
  }
  [
    "btn-opt-reencode", "btn-opt-compress", "btn-opt-compress-together",
    "btn-opt-vault", "btn-opt-run-recommended",
  ].forEach((id) => {
    const el = document.getElementById(id);
    if (el) el.disabled = !hasAct;
  });
  const exclBtn = document.getElementById("btn-opt-exclude-selected");
  if (exclBtn) exclBtn.disabled = !hasAny;
  const clearBtn = document.getElementById("btn-opt-clear-marks");
  if (clearBtn) clearBtn.disabled = !hasAny;

  const legAct = document.getElementById("opt-legend-act-cnt");
  const legDel = document.getElementById("opt-legend-del-cnt");
  if (legAct) legAct.textContent = String(actItems.length);
  if (legDel) legDel.textContent = String(delItems.length);

  const sumEl = document.getElementById("opt-sel-summary");
  if (sumEl) {
    if (!hasAny) {
      sumEl.textContent = "0 marked";
    } else {
      const parts = [];
      if (hasAct) parts.push(`${actItems.length} optimize (${fmtBytes(actSaved)} est. saved)`);
      if (hasDel) parts.push(`${delItems.length} delete (${fmtBytes(delBytes)})`);
      sumEl.textContent = parts.join(" \u00B7 ");
    }
  }
}

function renderOptBreakdown(byCategory) {
  const card = document.getElementById("opt-breakdown-card");
  const bar = document.getElementById("opt-breakdown-bar");
  const legend = document.getElementById("opt-breakdown-legend");
  if (!bar || !legend) return;

  const totals = {};
  const vis = optVisibleCandidates();
  const hasExcluded = state.optExcluded && state.optExcluded.size > 0;
  if (!hasExcluded && byCategory && typeof byCategory === "object" && Object.keys(byCategory).length) {
    for (const [k, v] of Object.entries(byCategory)) {
      const key = OPT_CATEGORY_META[k] ? k : optCategoryKey({ category: k });
      const b = Number((v && v.bytes) || 0);
      const cnt = Number((v && v.count) || 0);
      if (Number.isFinite(b) && b > 0) {
        if (!totals[key]) totals[key] = { count: 0, bytes: 0 };
        totals[key].count += Number.isFinite(cnt) ? cnt : 0;
        totals[key].bytes += b;
      }
    }
  } else {
    for (const c of vis) {
      const key = optCategoryKey(c);
      const b = optSaved(c);
      if (!totals[key]) totals[key] = { count: 0, bytes: 0 };
      totals[key].count += 1;
      totals[key].bytes += b;
    }
  }

  const entries = Object.entries(totals)
    .filter(([, v]) => Number.isFinite(v.bytes) && v.bytes > 0)
    .sort((a, b) => b[1].bytes - a[1].bytes);
  const grandTotal = entries.reduce((a, [, v]) => a + v.bytes, 0);

  if (!entries.length || !Number.isFinite(grandTotal) || grandTotal <= 0) {
    bar.innerHTML = "";
    legend.innerHTML = "";
    if (card) card.classList.add("hidden");
    return;
  }

  if (card) card.classList.remove("hidden");
  bar.innerHTML = entries.map(([k, v]) => {
    const meta = OPT_CATEGORY_META[k] || { label: k, color: "#94a3b8" };
    const pct = Math.max(0.5, Math.min(100, (v.bytes / grandTotal) * 100));
    const pctStr = pct.toFixed(1);
    return `<div class="opt-bd-seg" style="width:${pctStr}%;background:${meta.color}" title="${escHtml(meta.label)}: ${fmtBytes(v.bytes)} (${pctStr}%)"></div>`;
  }).join("");
  legend.innerHTML = entries.map(([k, v]) => {
    const meta = OPT_CATEGORY_META[k] || { label: k, color: "#94a3b8" };
    return `<span class="opt-bd-leg-item"><span class="opt-bd-dot" style="background:${meta.color}"></span>${escHtml(meta.label)} (${v.count}) · ${fmtBytes(v.bytes)}</span>`;
  }).join("");
}

function renderOptKpis() {
  optSyncLegacySelection();
  let mediaSav = 0;
  let compSav = 0;
  let actCount = 0;
  let actSav = 0;
  let delCount = 0;
  let delBytes = 0;
  for (const c of optVisibleCandidates()) {
    const sav = optSaved(c);
    if (c.recommended_action === "reencode" || c.action_type === "media_native" || c.action_type === "media_lossless") {
      mediaSav += sav;
    } else {
      compSav += sav;
    }
    const mark = optGetMark(c.path);
    if (mark === "act") {
      actCount++;
      actSav += sav;
    } else if (mark === "delete") {
      delCount++;
      delBytes += optSize(c);
    }
  }
  const elTot = document.getElementById("opt-kpi-total");
  const elMed = document.getElementById("opt-kpi-media");
  const elCmp = document.getElementById("opt-kpi-comp");
  const elSel = document.getElementById("opt-kpi-sel");
  const elAct = document.getElementById("opt-kpi-act");
  const elDel = document.getElementById("opt-kpi-del");
  const elFree = document.getElementById("opt-kpi-free-after");
  const elFreeSub = document.getElementById("opt-kpi-free-sub");
  if (elTot) elTot.textContent = fmtBytes(mediaSav + compSav);
  if (elMed) elMed.textContent = fmtBytes(mediaSav);
  if (elCmp) elCmp.textContent = fmtBytes(compSav);
  if (elSel) elSel.textContent = fmtBytes(actSav + delBytes);
  if (elAct) {
    elAct.textContent = `${actCount} \u00B7 ${fmtBytes(actSav)}`;
    const card = elAct.closest(".kpi-card");
    if (card) card.classList.toggle("has-value", actCount > 0);
  }
  if (elDel) {
    elDel.textContent = `${delCount} \u00B7 ${fmtBytes(delBytes)}`;
    const card = elDel.closest(".kpi-card");
    if (card) card.classList.toggle("has-value", delCount > 0);
  }
  if (elFree) {
    const disk = state.optDiskStatus;
    const gain = actSav + delBytes;
    if (disk && disk.free_bytes != null && Number.isFinite(Number(disk.free_bytes))) {
      const freeNow = Number(disk.free_bytes);
      const projected = freeNow + gain;
      elFree.textContent = fmtBytes(projected);
      if (elFreeSub) {
        elFreeSub.textContent = gain > 0
          ? `+${fmtBytes(gain)} from ${fmtBytes(freeNow)} free`
          : `Drive ${disk.drive || ""} currently free`;
      }
      const card = elFree.closest(".kpi-card");
      if (card) card.classList.toggle("has-value", gain > 0);
    } else {
      elFree.textContent = gain > 0 ? `+${fmtBytes(gain)}` : "\u2014";
      if (elFreeSub) elFreeSub.textContent = gain > 0 ? "Est. space gained" : "Select a drive or scan";
      const card = elFree.closest(".kpi-card");
      if (card) card.classList.toggle("has-value", gain > 0);
    }
  }
}

function updateOptFilterCounts() {
  const vis = optVisibleCandidates();
  const cnt = (id, n) => {
    const el = document.getElementById(id);
    if (el) el.textContent = String(n);
  };
  const cntAll = vis.length;
  const cntSafe = vis.filter((it) => it.safety_tier === "safe").length;
  const cntReview = vis.filter((it) => it.safety_tier === "review").length;
  const cntDev = vis.filter((c) => optCategoryKey(c) === "dev_cache").length;
  const cntTemp = vis.filter((c) => optCategoryKey(c) === "temp_cache").length;
  const cntInst = vis.filter((c) => optCategoryKey(c) === "installer").length;
  const cntDup = vis.filter((c) => optCategoryKey(c) === "duplicate").length;
  const cntMedia = vis.filter((c) => c.source_kind === "media_folder" || c.source_kind === "media_file" || optCategoryKey(c) === "large_media").length;
  const cntFolder = vis.filter((c) => c.is_dir || c.source_kind === "folder" || c.source_kind === "media_folder").length;
  const cntArc = vis.filter((c) => c.source_kind === "archive" || optCategoryKey(c) === "old_archive").length;
  const cntFile = vis.filter((c) => !c.is_dir && c.source_kind !== "archive" && (c.source_kind === "file" || c.source_kind === "media_file" || !c.source_kind)).length;

  cnt("opt-cnt-all", cntAll);
  cnt("opt-cnt-safe", cntSafe);
  cnt("opt-cnt-review", cntReview);
  cnt("opt-cnt-dev_cache", cntDev);
  cnt("opt-cnt-temp_cache", cntTemp);
  cnt("opt-cnt-installer", cntInst);
  cnt("opt-cnt-duplicate", cntDup);
  cnt("opt-cnt-media", cntMedia);
  cnt("opt-cnt-folder", cntFolder);
  cnt("opt-cnt-archive", cntArc);
  cnt("opt-cnt-file", cntFile);

  const btnSafe = document.getElementById("btn-opt-select-safe");
  if (btnSafe) btnSafe.disabled = cntSafe === 0;
  const btnMed = document.getElementById("btn-opt-select-media");
  if (btnMed) btnMed.disabled = cntMedia === 0;
  updateOptExcludedSummary();
}

function getFilteredOptCandidates() {
  const q = (state.optSearch || "").trim().toLowerCase();
  const f = state.optFilter || "all";
  let list = optVisibleCandidates().filter((c) => {
    const catKey = optCategoryKey(c);
    if (f === "safe" && c.safety_tier !== "safe") return false;
    if (f === "review" && c.safety_tier !== "review") return false;
    if (f === "dev_cache" && catKey !== "dev_cache") return false;
    if (f === "temp_cache" && catKey !== "temp_cache") return false;
    if (f === "installer" && catKey !== "installer") return false;
    if (f === "duplicate" && catKey !== "duplicate") return false;
    if (f === "media" && c.source_kind !== "media_folder" && c.source_kind !== "media_file" && catKey !== "large_media") return false;
    if (f === "folder" && !c.is_dir && c.source_kind !== "folder" && c.source_kind !== "media_folder") return false;
    if (f === "archive" && c.source_kind !== "archive" && catKey !== "old_archive") return false;
    if (f === "file" && (c.is_dir || c.source_kind === "archive" || c.source_kind === "folder" || c.source_kind === "media_folder")) return false;
    if (q) {
      const hay = `${c.name || ""} ${c.path || ""} ${c.category || ""} ${c.safety_reason || ""}`.toLowerCase();
      if (!hay.includes(q)) return false;
    }
    return true;
  });
  const s = state.optSort || "saved";
  list = [...list].sort((a, b) => {
    if (s === "confidence") {
      const diff = (Number(b.confidence) || 0) - (Number(a.confidence) || 0);
      return diff !== 0 ? diff : (optSaved(b) - optSaved(a));
    }
    if (s === "size") return optSize(b) - optSize(a);
    if (s === "pct") return optPct(b) - optPct(a);
    if (s === "age") return (Number(b.age_days) || 0) - (Number(a.age_days) || 0);
    if (s === "name") return (a.name || "").localeCompare(b.name || "");
    return optSaved(b) - optSaved(a);
  });
  return list;
}

async function copyOptPath(pathText) {
  if (!pathText) return;
  try {
    if (typeof api === "function" && api() && typeof api().copy_to_clipboard === "function") {
      await api().copy_to_clipboard(pathText);
      toast("Path copied to clipboard.", "success");
      return;
    }
  } catch (_) { /* fall back to navigator.clipboard */ }
  if (typeof navigator !== "undefined" && navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
    navigator.clipboard.writeText(pathText)
      .then(() => toast("Path copied to clipboard.", "success"))
      .catch(() => toast("Failed to copy path.", "error"));
  } else {
    toast("Clipboard API unavailable.", "warn");
  }
}

function handleRecommendedActionsResult(res) {
  const donePaths = (res && Array.isArray(res.done_paths)) ? res.done_paths : [];
  const failed = (res && Array.isArray(res.failed)) ? res.failed : [];
  if (donePaths.length) {
    const doneSet = new Set(donePaths);
    state.scanCandidates = state.scanCandidates.filter((c) => !doneSet.has(c.path));
    donePaths.forEach((p) => optSetMark(p, "none"));
    state.optLastByCategory = null;
    if (state.optActivePath && doneSet.has(state.optActivePath)) {
      state.optActivePath = "";
      const pb = document.getElementById("opt-preview-body");
      if (pb) pb.innerHTML = `<p class="subtitle">Item processed.</p>`;
    }
    updateOptFilterCounts();
    renderOptBreakdown(null);
    renderOptTable();
    toast(`Completed ${donePaths.length} action(s), saved ${fmtBytes((res && res.saved_bytes) || 0)}.`, "success");
  }
  if (failed.length) {
    const firstErr = (failed[0] && failed[0].error) || "Action failed";
    toast(`${failed.length} action(s) failed: ${firstErr}`, "error");
  } else if (res && res.ok === false && !donePaths.length) {
    toast(`Recommended actions failed: ${res.error || "Unknown error"}`, "error");
  } else if (!donePaths.length && res && res.ok) {
    toast("Recommended actions completed.", "success");
  }
  setStatus(res && res.ok === false ? `Failed: ${res.error || "Unknown error"}` : "Ready", null);
}

function excludeOptPaths(paths) {
  if (!paths || !paths.length) return;
  for (const p of paths) {
    state.optExcluded.add(p);
    optSetMark(p, "none");
  }
  if (state.optActivePath && state.optExcluded.has(state.optActivePath)) {
    state.optActivePath = "";
    const body = document.getElementById("opt-preview-body");
    if (body) body.innerHTML = `<p class="subtitle">Item excluded from this session.</p>`;
  }
  updateOptFilterCounts();
  renderOptBreakdown(state.optLastByCategory);
  renderOptTable();
  toast(`Excluded ${paths.length} item(s) from this session.`, "info");
}

function renderModalItemRows(containerEl, items, maxInitial = 100) {
  if (!containerEl) return;
  const fileSvg = `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"/><polyline points="14 2 14 8 20 8"/></svg>`;
  const dirSvg = `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M22 19a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h5l2 3h9a2 2 0 0 1 2 2z"/></svg>`;
  const draw = (limit) => {
    const shown = items.slice(0, limit);
    const html = shown.map((c) => {
      const fullPath = String(c.path || c.name || "");
      const parent = fullPath.replace(/[\\/][^\\/]+$/, "");
      const catKey = optCategoryKey(c);
      const catMeta = OPT_CATEGORY_META[catKey] || { label: c.category || catKey };
      const revBadge = c.safety_tier === "review" ? `<span class="badge-review">Review</span>` : "";
      return `
        <div class="opt-modal-item-row" title="${escHtml(fullPath)}">
          <div class="opt-modal-item-icon">${c.is_dir ? dirSvg : fileSvg}</div>
          <div class="opt-modal-item-main">
            <div class="opt-modal-item-top">
              <strong>${escHtml(c.name || fullPath.split(/[\\/]/).pop() || "")}</strong>
              <span class="badge-cat badge-cat-${escHtml(catKey)}">${escHtml(catMeta.label)}</span>
              ${revBadge}
            </div>
            <div class="opt-modal-item-path">${escHtml(parent || fullPath)}</div>
          </div>
          <div class="opt-modal-item-size">${fmtBytes(optSize(c))}</div>
        </div>`;
    }).join("");
    const more = items.length > limit
      ? `<button type="button" class="btn-ghost btn-sm opt-modal-more-btn">Show all ${items.length} items (${items.length - limit} more)</button>`
      : "";
    containerEl.innerHTML = shown.length ? html + more : `<div class="subtitle" style="padding:10px;text-align:center">No matching items.</div>`;
    const moreBtn = containerEl.querySelector(".opt-modal-more-btn");
    if (moreBtn) moreBtn.onclick = () => draw(items.length);
  };
  draw(maxInitial);
}

function openOptDeleteModal(items) {
  const list = (items || []).filter(Boolean);
  if (!list.length) return;
  const modal = document.getElementById("modal-opt-delete");
  if (!modal) return;
  const titleEl = document.getElementById("opt-del-title");
  const sumEl = document.getElementById("opt-del-summary");
  const warnEl = document.getElementById("opt-del-warning");
  const filterEl = document.getElementById("opt-del-filter");
  const listEl = document.getElementById("opt-del-list");
  const modeCard = document.getElementById("opt-del-mode-card");
  const modeSub = document.getElementById("opt-del-mode-sub");
  const iconWrap = document.getElementById("opt-del-icon-wrap");
  const permCb = document.getElementById("opt-del-permanent");
  const permNote = document.getElementById("opt-del-perm-note");
  const cancelBtn = document.getElementById("opt-del-cancel");
  const goBtn = document.getElementById("opt-del-go");

  const totalBytes = list.reduce((a, c) => a + optSize(c), 0);
  const hasDir = list.some((c) => c.is_dir);
  const hasReview = list.some((c) => c.safety_tier === "review");
  const isLarge = totalBytes >= 1024 * 1024 * 1024;

  if (titleEl) titleEl.textContent = list.length === 1 ? `Delete "${list[0].name}"?` : `Delete ${list.length} Selected Items?`;
  if (sumEl) sumEl.textContent = `${list.length} item(s) \u00B7 Total ${fmtBytes(totalBytes)}`;

  const warnings = [];
  if (hasDir) warnings.push("Includes folder(s) \u2014 all contents inside will be removed.");
  if (hasReview) warnings.push("Includes item(s) marked Needs Review \u2014 verify before deleting.");
  if (isLarge) warnings.push("Total size exceeds 1 GB.");
  if (warnEl) {
    warnEl.textContent = warnings.join(" ");
    warnEl.classList.toggle("hidden", warnings.length === 0);
  }

  renderModalItemRows(listEl, list, 100);
  if (filterEl) {
    filterEl.value = "";
    filterEl.classList.toggle("hidden", list.length <= 6);
    filterEl.oninput = () => {
      const q = filterEl.value.trim().toLowerCase();
      const filtered = q
        ? list.filter((c) => `${c.name || ""} ${c.path || ""} ${c.category || ""}`.toLowerCase().includes(q))
        : list;
      renderModalItemRows(listEl, filtered, 100);
    };
  }

  // Always default to safe Recycle Bin mode (unchecked)
  const syncPerm = () => {
    const isPerm = Boolean(permCb && permCb.checked);
    if (permNote) permNote.classList.toggle("hidden", !isPerm);
    if (modeCard) modeCard.classList.toggle("is-danger", isPerm);
    if (iconWrap) iconWrap.classList.toggle("is-danger", isPerm);
    if (modeSub) {
      modeSub.textContent = isPerm
        ? "On: permanently erases items from disk (cannot be undone)."
        : "Off: safely moves items to the Windows Recycle Bin where they can be restored.";
    }
    if (goBtn) goBtn.textContent = isPerm ? "Permanently Delete" : "Move to Recycle Bin";
  };
  if (permCb) {
    permCb.checked = false;
    permCb.onchange = syncPerm;
  }
  syncPerm();

  if (cancelBtn) cancelBtn.onclick = () => modal.classList.add("hidden");
  if (goBtn) {
    goBtn.onclick = async () => {
      const permanent = Boolean(permCb && permCb.checked);
      const paths = list.map((c) => c.path);
      modal.classList.add("hidden");
      setStatus(permanent ? "Permanently deleting..." : "Moving to Recycle Bin...", 20);
      let res = null;
      try {
        res = await api().delete_optimizer_items(paths, permanent);
      } catch (err) {
        res = { ok: false, deleted_paths: [], failed: paths.map((p) => ({ path: p, error: err.message || String(err) })), freed_bytes: 0, permanent };
      }
      const deletedPaths = (res && Array.isArray(res.deleted_paths)) ? res.deleted_paths : [];
      const failed = (res && Array.isArray(res.failed)) ? res.failed : [];
      const freed = Number((res && res.freed_bytes) || 0);

      const skippedLocked = Number((res && res.skipped_locked_count) || 0);
      const partialPaths = (res && Array.isArray(res.partial_paths)) ? res.partial_paths : [];
      if (deletedPaths.length) {
        const delSet = new Set(deletedPaths.map(normWinPath));
        state.scanCandidates = state.scanCandidates
          .filter((c) => !delSet.has(normWinPath(c.path)))
          .map((c) => {
            if (optCategoryKey(c) !== "duplicate") return c;
            const remDups = Array.isArray(c.duplicate_paths)
              ? c.duplicate_paths.filter((p) => !delSet.has(normWinPath(p)))
              : [];
            if (c.duplicate_keep_path && delSet.has(normWinPath(c.duplicate_keep_path))) return null;
            if (remDups.length < 2) return null;
            return { ...c, duplicate_paths: remDups };
          })
          .filter(Boolean);
        deletedPaths.forEach((p) => optSetMark(p, "none"));
        if (state.optActivePath && delSet.has(normWinPath(state.optActivePath))) {
          state.optActivePath = "";
          const pb = document.getElementById("opt-preview-body");
          if (pb) pb.innerHTML = `<p class="subtitle">Item deleted.</p>`;
        }
        state.optLastByCategory = null;
        updateOptFilterCounts();
        renderOptBreakdown(null);
        renderOptTable();
        const verb = permanent ? "Permanently deleted" : "Moved to Recycle Bin";
        toast(`${verb}: ${deletedPaths.length} item(s), freed ${fmtBytes(freed)}.`, "success");
        setStatus(`${verb} ${deletedPaths.length} item(s) (${fmtBytes(freed)})`, null);
      }
      if (partialPaths.length) {
        toast(`Freed ${fmtBytes(freed)} across ${partialPaths.length} folder(s); skipped ${skippedLocked} in-use file(s).`, "warn");
        setStatus(`Freed ${fmtBytes(freed)} (${skippedLocked} in-use file(s) skipped)`, null);
      }
      if (failed.length && !(partialPaths.length && failed.length === partialPaths.length)) {
        const firstErr = failed[0].error || "Permission denied or locked";
        toast(`Failed to delete ${failed.length} item(s): ${firstErr}`, "error");
        if (!deletedPaths.length && !partialPaths.length) setStatus(`Delete failed: ${firstErr}`, null);
      } else if (res && res.ok === false && !deletedPaths.length && !partialPaths.length) {
        const errMsg = res.error || "Delete failed";
        toast(`Delete failed: ${errMsg}`, "error");
        setStatus(`Delete failed: ${errMsg}`, null);
      }
    };
  }
  modal.classList.remove("hidden");
}

function renderOptInspector(c, mediaHtml, res) {
  const body = document.getElementById("opt-preview-body");
  if (!body) return;
  const mc = c.media_counts || {};
  const mediaDesc = (mc.jpg || mc.png || mc.video)
    ? `${(mc.jpg || 0) + (mc.png || 0)} img, ${mc.video || 0} vid`
    : "\u2014";
  const isSafe = c.safety_tier === "safe";
  const safetyBadge = c.safety_tier
    ? `<span class="${isSafe ? "badge-safe" : "badge-review"}">${isSafe ? "Safe" : "Needs Review"}</span>`
    : "";
  const conf = optConfidenceInfo(c);
  const confBadge = conf ? `<span class="badge-conf ${conf.cls}" title="${escHtml(conf.tooltip)}">${conf.label}</span>` : "";
  const confBoxHtml = conf
    ? `<div id="opt-prev-conf" class="opt-conf-box">
        <div class="opt-conf-head">
          <strong>Why this confidence?</strong>
          <span class="badge-conf ${conf.cls}">${escHtml(conf.tier)} &middot; ${conf.pct}%</span>
        </div>
        ${conf.factors.length ? `<div class="opt-conf-factors">${conf.factors.map((f) => {
          const t = f.trim();
          const fCls = t.startsWith("+") ? "is-pos" : (t.startsWith("-") ? "is-neg" : "is-neutral");
          return `<span class="opt-factor-chip ${fCls}">${escHtml(t)}</span>`;
        }).join("")}</div>` : `<div class="subtitle">No additional scoring factors reported.</div>`}
      </div>`
    : "";
  const catKey = optCategoryKey(c);
  const catMeta = OPT_CATEGORY_META[catKey] || { label: c.category || catKey };
  const reasonText = c.safety_reason || "";
  const reasonHtml = reasonText
    ? `<div id="opt-prev-reason" class="opt-prev-reason ${isSafe ? "" : "is-review"}"><strong>Why flagged:</strong> ${escHtml(reasonText)}</div>`
    : `<div id="opt-prev-reason" class="opt-prev-reason hidden"></div>`;
  const dupKeep = c.duplicate_keep_path || "";
  const dupHtml = dupKeep
    ? `<div id="opt-prev-dup" class="opt-prev-dup"><strong>Duplicate of:</strong> ${escHtml(dupKeep)}</div>`
    : "";
  const curMark = optGetMark(c.path);
  const canOpt = optCanOptimize(c);
  const stateSwitcherHtml = `
    <div class="opt-state-switcher" role="group" aria-label="Mark action for item">
      <button type="button" class="opt-state-btn is-act ${curMark === "act" ? "active" : ""}" id="opt-prev-mark-act" ${canOpt ? "" : "disabled"} title="${canOpt ? "Mark for non-destructive Optimize" : "Delete-only item: cannot compress/re-encode"}">&#10003; Mark Optimize</button>
      <button type="button" class="opt-state-btn is-del ${curMark === "delete" ? "active" : ""}" id="opt-prev-mark-del" title="Explicitly mark for Delete (Recycle Bin default)">&#128465; Mark Delete</button>
      ${curMark !== "none" ? `<button type="button" class="opt-state-btn is-clear" id="opt-prev-mark-clear" title="Clear mark">Clear</button>` : ""}
    </div>
    ${!canOpt ? `<div class="opt-state-note">Delete-only item: compressing won't help much. Use <strong>Mark Delete</strong> (Recycle Bin default).</div>` : ""}`;
  const children = (c.top_children && c.top_children.length)
    ? c.top_children
    : ((res && res.largest_children) || []);
  const childrenHtml = children.length
    ? `<div id="opt-prev-children" class="opt-prev-children"><div class="field-label" style="margin-top:2px">Largest Items</div>${children.slice(0, 5).map((ch) => `
        <div class="opt-prev-child-row" title="${escHtml(ch.path || ch.name || "")}">
          <span class="opt-prev-child-name">${ch.is_dir ? "\u{1F4C1} " : ""}${escHtml(ch.name || "")}</span>
          <strong>${fmtBytes(ch.size_bytes ?? ch.size ?? 0)}</strong>
        </div>`).join("")}</div>`
    : `<div id="opt-prev-children" class="opt-prev-children hidden"></div>`;
  const recLabel = c.action_type === "delete_safe" ? "Delete (Recycle Bin)"
    : (c.recommended_action === "reencode" ? "Re-encode Media"
    : (c.action_type === "repack_prism" || c.source_kind === "archive" ? "Repack to .prism" : "Compress (.prism)"));
  const fileCntStr = c.file_count != null ? Number(c.file_count).toLocaleString() : (c.is_dir ? "0" : "1");
  const ageStr = c.age_days != null ? `${c.age_days}d ago` : "\u2014";

  body.innerHTML = `
    ${mediaHtml}
    ${stateSwitcherHtml}
    <div class="opt-row-badges">
      ${safetyBadge}
      ${confBadge}
      <span class="badge-cat badge-cat-${escHtml(catKey)}">${escHtml(catMeta.label)}</span>
    </div>
    ${reasonHtml}
    ${confBoxHtml}
    ${dupHtml}
    <div class="opt-prev-path-row">
      <div class="opt-prev-path" title="${escHtml(c.path)}">${escHtml(c.path)}</div>
      <button class="btn-ghost btn-sm" id="opt-prev-copy-path" title="Copy full path">Copy</button>
    </div>
    <div class="kv-list">
      <div class="kv-row"><span>Size</span><strong>${fmtBytes(optSize(c))}</strong></div>
      <div class="kv-row"><span>Est. Savings</span><strong>${fmtBytes(optSaved(c))} (${optPct(c)}%)</strong></div>
      <div class="kv-row"><span>Category</span><strong>${escHtml(catMeta.label)}</strong></div>
      <div class="kv-row"><span>File Count</span><strong>${fileCntStr}</strong></div>
      <div class="kv-row"><span>Age</span><strong>${ageStr}</strong></div>
      <div class="kv-row"><span>Recommended</span><strong>${escHtml(recLabel)}</strong></div>
      <div class="kv-row"><span>Media</span><strong>${mediaDesc}</strong></div>
    </div>
    ${childrenHtml}
    <div class="opt-prev-actions">
      <button class="btn-secondary btn-sm" id="opt-prev-open">Reveal</button>
      ${c.is_dir ? `<button class="btn-secondary btn-sm" id="opt-prev-drill">Drill In</button>` : ""}
      ${(c.recommended_action === "reencode" || catKey === "large_media" || (mc.jpg || mc.png || mc.video)) ? `<button class="btn-secondary btn-sm" id="opt-prev-reencode">Re-encode</button>` : ""}
      <button class="btn-secondary btn-sm" id="opt-prev-compress" ${canOpt ? "" : "disabled"}>Compress</button>
      <button class="btn-danger-outline" id="opt-prev-delete">Delete</button>
      <button class="btn-ghost btn-sm" id="opt-prev-exclude">Exclude</button>
    </div>
  `;

  const markActBtn = document.getElementById("opt-prev-mark-act");
  if (markActBtn) {
    markActBtn.onclick = () => {
      optSetMark(c.path, optGetMark(c.path) === "act" ? "none" : "act");
      renderOptTable();
      renderOptInspector(c, mediaHtml, res);
    };
  }
  const markDelBtn = document.getElementById("opt-prev-mark-del");
  if (markDelBtn) {
    markDelBtn.onclick = () => {
      optSetMark(c.path, optGetMark(c.path) === "delete" ? "none" : "delete");
      renderOptTable();
      renderOptInspector(c, mediaHtml, res);
    };
  }
  const markClrBtn = document.getElementById("opt-prev-mark-clear");
  if (markClrBtn) {
    markClrBtn.onclick = () => {
      optSetMark(c.path, "none");
      renderOptTable();
      renderOptInspector(c, mediaHtml, res);
    };
  }

  const imgEl = document.getElementById("opt-prev-img");
  if (imgEl) imgEl.onclick = () => openMediaLightbox(c.path, [c.path]);
  const copyBtn = document.getElementById("opt-prev-copy-path");
  if (copyBtn) copyBtn.onclick = () => copyOptPath(c.path);
  const openBtn = document.getElementById("opt-prev-open");
  if (openBtn) openBtn.onclick = () => api().fs_open_in_explorer(c.path);
  const drillBtn = document.getElementById("opt-prev-drill");
  if (drillBtn) drillBtn.onclick = () => { if (window.__drillIntoOptFolder) window.__drillIntoOptFolder(c.path); };
  const reencBtn = document.getElementById("opt-prev-reencode");
  if (reencBtn) {
    reencBtn.onclick = () => {
      optClearAllMarks();
      optSetMark(c.path, "act");
      renderOptTable();
      const b = document.getElementById("btn-opt-reencode");
      if (b) b.click();
    };
  }
  const medBtn = document.getElementById("opt-prev-media");
  if (medBtn) {
    medBtn.onclick = () => {
      if (window.__addPathsToMediaQueue) {
        window.__addPathsToMediaQueue([c.path]);
        switchView("media");
      }
    };
  }
  const compBtn = document.getElementById("opt-prev-compress");
  if (compBtn) {
    compBtn.onclick = () => {
      optClearAllMarks();
      optSetMark(c.path, "act");
      renderOptTable();
      const b = document.getElementById("btn-opt-compress");
      if (b) b.click();
    };
  }
  const delBtn = document.getElementById("opt-prev-delete");
  if (delBtn) delBtn.onclick = () => openOptDeleteModal([c]);
  const exclBtn = document.getElementById("opt-prev-exclude");
  if (exclBtn) exclBtn.onclick = () => excludeOptPaths([c.path]);
}

function closeOptPreview() {
  const panel = document.getElementById("opt-preview-panel");
  if (panel) panel.classList.add("hidden");
  const backdrop = document.getElementById("opt-preview-backdrop");
  if (backdrop) backdrop.classList.add("hidden");
}

async function showOptPreview(c) {
  if (!c) return;
  state.optActivePath = c.path;
  const panel = document.getElementById("opt-preview-panel");
  if (panel) panel.classList.remove("hidden");
  const backdrop = document.getElementById("opt-preview-backdrop");
  if (backdrop) backdrop.classList.remove("hidden");
  document.querySelectorAll("#opt-tbody tr").forEach((tr) => {
    tr.classList.toggle("row-active", tr.dataset.path === c.path);
  });
  const body = document.getElementById("opt-preview-body");
  const fullBtn = document.getElementById("btn-opt-preview-full");
  if (!body) return;
  if (fullBtn) fullBtn.classList.add("hidden");

  renderOptInspector(c, `<p class="subtitle">Loading preview for ${escHtml(c.name)}...</p>`, null);

  let res = null;
  try {
    res = await api().get_media_preview(c.path, 640);
  } catch (_) { /* preview optional */ }
  if (state.optActivePath !== c.path) return;

  let mediaHtml = "";
  if (res && res.ok) {
    if (res.kind === "image" && res.data_url) {
      mediaHtml = `<div class="preview-media-stage"><img id="opt-prev-img" src="${res.data_url}" alt="${escHtml(c.name)}" /></div>`;
      if (fullBtn) {
        fullBtn.classList.remove("hidden");
        fullBtn.onclick = () => openMediaLightbox(c.path, [c.path]);
      }
    } else if (res.kind === "video") {
      if (res.video_url) {
        mediaHtml = `<div class="preview-media-stage"><video controls playsinline ${res.poster_data_url ? `poster="${res.poster_data_url}"` : ""} src="${res.video_url}"></video></div>`;
      } else if (res.poster_data_url) {
        mediaHtml = `<div class="preview-media-stage"><img id="opt-prev-img" src="${res.poster_data_url}" alt="${escHtml(c.name)}" /></div>`;
      }
      if (fullBtn) {
        fullBtn.classList.remove("hidden");
        fullBtn.onclick = () => openMediaLightbox(c.path, [c.path]);
      }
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
  renderOptInspector(c, mediaHtml, res);
}

function renderOptTable() {
  const filtered = getFilteredOptCandidates();
  const tbody = document.getElementById("opt-tbody");
  if (!tbody) return;
  const visCount = optVisibleCandidates().length;

  let emptyHtml = "";
  if (!filtered.length) {
    if (state.optScanError) {
      emptyHtml = `<tr class="empty-row"><td colspan="6"><div class="empty-state opt-error-state"><div class="empty-icon">\u26A0\uFE0F</div><strong>Scan failed</strong><span>${escHtml(state.optScanError)}</span><div class="empty-actions"><button class="btn-primary btn-sm empty-cta" data-click="btn-opt-scan">Retry Scan</button></div></div></td></tr>`;
    } else if (visCount > 0) {
      emptyHtml = emptyRow(6, "\u{1F50D}", "No results match this filter", "Try another category tab or clear the filter box.", []);
    } else if (state.optHasScanned && state.scanCandidates.length === 0) {
      emptyHtml = emptyRow(6, "\u2728", "All clean!", "No reclaimable junk, caches, or stale files matched your scan options.", []);
    } else {
      emptyHtml = emptyRow(6, "\u{1F50D}", "No scan results yet", "Pick a preset or folders above and scan to find reclaimable space.", [["btn-opt-scan", "Scan Now"]]);
    }
  }

  tbody.innerHTML = !filtered.length ? emptyHtml : filtered.map((c) => {
    const catKey = optCategoryKey(c);
    const catMeta = OPT_CATEGORY_META[catKey] || { label: c.category || catKey };
    const isSafe = c.safety_tier === "safe";
    const safetyBadge = c.safety_tier
      ? `<span class="${isSafe ? "badge-safe" : "badge-review"}" title="${escHtml(c.safety_reason || "")}">${isSafe ? "Safe" : "Review"}</span>`
      : "";
    const conf = optConfidenceInfo(c);
    const confBadge = conf ? `<span class="badge-conf ${conf.cls}" title="${escHtml(conf.tooltip)}">${conf.label}</span>` : "";
    const metaParts = [];
    if (c.is_dir && c.file_count != null) metaParts.push(`${Number(c.file_count).toLocaleString()} files`);
    if (c.age_days != null) metaParts.push(`${c.age_days}d ago`);
    if (c.source_kind === "media_folder") {
      const mc = c.media_counts || {};
      metaParts.push(`${(mc.jpg || 0) + (mc.png || 0)} img, ${mc.video || 0} vid`);
    }
    const metaText = metaParts.join(" \u00B7 ");
    const delOnly = optIsDeleteOnly(c);
    const mark = optGetMark(c.path);
    const tickTitle = delOnly
      ? "Delete-only item: click to mark for Recycle Bin"
      : "Click to cycle: Optimize \u2192 Delete \u2192 Clear";
    const tickAria = `${c.name}: ${mark === "act" ? "marked for Optimize" : (mark === "delete" ? "marked for Delete" : "unmarked")}`;
    const stratTip = delOnly
      ? "Delete-only item: compressing won't help much. Click tick or Del to recycle/delete (your choice only)."
      : (c.recommended_action === "reencode" || c.action_type === "media_native" || c.action_type === "media_lossless"
          ? "Non-destructive media re-encode (lossless JXL/WebP or visual-lossless AV1/HEVC)"
          : (c.source_kind === "archive" || c.action_type === "repack_prism"
              ? "Lossless repack into a smaller .prism archive"
              : "Lossless reversible .prism archive with SHA-256 verification"));
    const stratBadge = delOnly
      ? `<span class="badge-pill badge-delete" title="${escHtml(stratTip)}">Delete choice</span>`
      : (c.recommended_action === "reencode" || c.action_type === "media_native" || c.action_type === "media_lossless"
          ? `<span class="badge-pill badge-media" title="${escHtml(stratTip)}">Re-encode</span>`
          : (c.source_kind === "archive" || c.action_type === "repack_prism"
              ? `<span class="badge-pill badge-archive" title="${escHtml(stratTip)}">Repack</span>`
              : `<span class="badge-pill badge-compress" title="${escHtml(stratTip)}">Compress</span>`));
    const parentDir = (c.path || "").replace(/[\\/][^\\/]+$/, "");
    const dupBase = c.duplicate_keep_path ? String(c.duplicate_keep_path).split(/[\\/]/).pop() : "";
    const dupLine = c.duplicate_keep_path
      ? `<div class="opt-row-dup" title="Duplicate of ${escHtml(c.duplicate_keep_path)}">Duplicate of ${escHtml(dupBase || c.duplicate_keep_path)}</div>`
      : "";
    const reasonLine = c.safety_reason || dupLine || parentDir;
    const subParts = [];
    if (c.duplicate_keep_path) subParts.push(`Dup of ${dupBase || c.duplicate_keep_path}`);
    if (metaText) subParts.push(metaText);
    if (c.safety_reason) subParts.push(c.safety_reason);
    const fullTip = [c.path, c.safety_reason, c.duplicate_keep_path ? `Duplicate of ${c.duplicate_keep_path}` : ""].filter(Boolean).join("\n");
    return `
      <tr data-path="${escHtml(c.path)}" data-opt-state="${mark}" class="${state.optActivePath === c.path ? "row-active" : ""}">
        <td>
          <button type="button" class="opt-tick opt-tick-${mark} ${delOnly ? "opt-tick-del-only" : ""}" data-path="${escHtml(c.path)}" data-opt-state="${mark}" title="${escHtml(tickTitle)}" aria-label="${escHtml(tickAria)}">${optTickSvg(mark)}</button>
        </td>
        <td title="${escHtml(fullTip)}" class="opt-row-click" style="cursor:pointer">
          <div class="opt-row-title">
            <strong>${escHtml(c.name)}</strong>
            ${safetyBadge}
            ${confBadge}
            <span class="badge-cat badge-cat-${escHtml(catKey)}">${escHtml(catMeta.label)}</span>
            ${delOnly ? `<span class="opt-row-del-hint">Del-only</span>` : ""}
          </div>
          <div class="opt-row-sub">
            <span class="opt-row-reason-inline">${escHtml(subParts.join(" \u00B7 ") || parentDir)}</span>
          </div>
        </td>
        <td>${stratBadge}</td>
        <td>${fmtBytes(optSize(c))}</td>
        <td>${fmtBytes(optSaved(c))} <small style="color:var(--text-muted)">(${optPct(c)}%)</small></td>
        <td>
          <div class="action-cell">
            <button class="btn-secondary btn-sm btn-opt-preview" data-path="${escHtml(c.path)}" title="Inspect item">View</button>
            ${(c.recommended_action === "reencode" || catKey === "large_media" || c.source_kind === "media_folder")
              ? `<button class="btn-secondary btn-sm btn-opt-reenc-row" data-path="${escHtml(c.path)}" title="Re-encode media directly">Re-encode</button>`
              : `<button class="btn-ghost btn-sm btn-opt-open" data-path="${escHtml(c.path)}" title="Reveal in Explorer">Open</button>`}
            ${c.is_dir ? `<button class="btn-secondary btn-sm btn-opt-drill" data-path="${escHtml(c.path)}" title="Scan inside folder">Drill</button>` : ""}
            <button class="btn-danger-outline btn-opt-delete" data-path="${escHtml(c.path)}" title="Delete item">Del</button>
          </div>
        </td>
      </tr>
    `;
  }).join("");

  bindEmptyCtas(tbody);
  syncOptSelectAll(filtered);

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
  tbody.querySelectorAll(".btn-opt-reenc-row").forEach((b) => {
    b.onclick = () => {
      const cand = filtered.find((x) => x.path === b.dataset.path);
      if (!cand) return;
      optClearAllMarks();
      optSetMark(cand.path, "act");
      renderOptTable();
      const rb = document.getElementById("btn-opt-reencode");
      if (rb) rb.click();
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
  tbody.querySelectorAll(".btn-opt-delete").forEach((b) => {
    b.onclick = () => {
      const cand = filtered.find((x) => x.path === b.dataset.path);
      if (cand) openOptDeleteModal([cand]);
    };
  });
  tbody.querySelectorAll(".opt-tick").forEach((btn) => {
    btn.onclick = (ev) => {
      if (ev && ev.stopPropagation) ev.stopPropagation();
      const cand = filtered.find((x) => x.path === btn.dataset.path);
      if (!cand) return;
      optCycleMark(cand);
      state.optActivePath = cand.path;
      renderOptTable();
    };
  });
  renderOptKpis();
  updateOptActionButtons();
}

function renderScanResults(data) {
  const stats = (data && data.stats) || data || {};
  const scannedFolders = stats.scanned_folders || data.scanned_folders || 0;
  const scannedFiles = stats.scanned_files || data.scanned_files || 0;
  const scannedBytes = stats.scanned_bytes || data.scanned_bytes || 0;
  const sf = scannedFolders ? `${scannedFolders} folders, ` : "";
  const sysSk = stats.skipped_system_dirs ? `, ${stats.skipped_system_dirs} system dirs` : "";
  const denSk = stats.skipped_access_denied ? `, ${stats.skipped_access_denied} access denied` : "";
  const repSk = stats.skipped_reparse ? `, ${stats.skipped_reparse} symlinks` : "";
  const cldSk = stats.skipped_cloud_placeholders ? `, ${stats.skipped_cloud_placeholders} cloud placeholders` : "";
  const optSk = stats.skipped_already_optimized ? `, ${stats.skipped_already_optimized} already optimized` : "";
  const totalReclaim = data.total_reclaimable_bytes ?? data.total_est_saved_bytes ?? data.total_est_saved ?? state.scanCandidates.reduce((a, c) => a + optSaved(c), 0);
  const totalCands = data.total_candidates ?? state.scanCandidates.length;

  document.getElementById("opt-summary").textContent =
    `Scanned ${sf}${scannedFiles} files (${fmtBytes(scannedBytes)}) in ${data.elapsed_sec || 0}s · ` +
    `Found ${totalCands} optimizable (${fmtBytes(totalReclaim)} reclaimable) · ` +
    `Skipped: ${stats.skipped_too_new || 0} too new, ${stats.skipped_too_small || 0} too small, ${stats.skipped_incompressible || 0} incompressible${sysSk}${denSk}${repSk}${cldSk}${optSk}` +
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

  updateOptFilterCounts();
  renderOptBreakdown(data.by_category || state.optLastByCategory);
  // Auto-collapse pre-scan setup card after scan so the results table gets full viewport height!
  const scopeCard = document.getElementById("opt-scope-card");
  const toggleSetupBtn = document.getElementById("btn-opt-toggle-setup");
  if (scopeCard && state.scanCandidates.length > 0) {
    scopeCard.classList.add("is-collapsed");
    if (toggleSetupBtn) {
      toggleSetupBtn.classList.remove("hidden");
      toggleSetupBtn.textContent = "Edit Setup";
    }
  }
  renderOptTable();
}

// ===== v2.1.0: Archives Library & Instant Search =====
const _archState = {
  initialized: false,
  scannedOnce: false,
  scanning: false,
  category: "all",
  debounceTimer: null,
  lastResults: [],
  lastStats: null,
};

function formatArchiveEngine(engine) {
  const s = String(engine || "").toLowerCase();
  if (s.includes("everything")) return { label: "Everything Instant", isEverything: true };
  return { label: "Native Fast Index", isEverything: false };
}

function updateArchiveStats(stats) {
  if (!stats) return;
  _archState.lastStats = stats;
  const elCount = document.getElementById("arch-stat-count");
  const elComp = document.getElementById("arch-stat-compressed");
  const elOrig = document.getElementById("arch-stat-orig");
  const elSaved = document.getElementById("arch-stat-saved");
  const elBadge = document.getElementById("arch-engine-badge");
  if (elCount) elCount.textContent = String(num(stats.total_archives));
  if (elComp) elComp.textContent = fmtBytes(num(stats.total_compressed_bytes));
  if (elOrig) elOrig.textContent = fmtBytes(num(stats.total_orig_bytes));
  if (elSaved) elSaved.textContent = fmtBytes(num(stats.total_saved_bytes));
  if (elBadge) {
    const info = formatArchiveEngine(stats.engine);
    elBadge.textContent = info.label;
    elBadge.classList.toggle("is-everything", info.isEverything);
  }
}

function renderArchiveResults(payload) {
  const listEl = document.getElementById("arch-results-list");
  const metaEl = document.getElementById("arch-results-meta");
  if (!listEl) return;

  const results = Array.isArray(payload && payload.results) ? payload.results : [];
  _archState.lastResults = results;
  if (payload && payload.stats) updateArchiveStats(payload.stats);

  const totalMatches = num(payload && payload.total_matches != null ? payload.total_matches : results.length);
  const elapsed = payload && payload.elapsed_ms != null ? Number(payload.elapsed_ms).toFixed(1) : "0.0";
  if (metaEl) {
    metaEl.textContent = `${totalMatches} result${totalMatches === 1 ? "" : "s"} \u00b7 ${elapsed} ms`;
  }

  if (!results.length) {
    const q = ((document.getElementById("arch-search-input") || {}).value || "").trim();
    listEl.innerHTML = `
      <div class="arch-empty-state">
        <strong>${q ? "No matching archives or inner files" : "No .prism archives indexed yet"}</strong>
        <span>${q ? "Try broadening your query or switching category chips." : "Click Rescan PC to discover all .prism archives on your drives."}</span>
      </div>`;
    return;
  }

  listEl.innerHTML = results.map((r) => {
    const isArchive = r.kind === "archive";
    const safeArcPath = escHtml(r.archive_path || r.path || "");
    const safeInnerPath = escHtml(r.path || "");
    if (isArchive) {
      const compBytes = num(r.compressed_bytes != null ? r.compressed_bytes : r.size);
      const origBytes = num(r.orig_bytes);
      const savedBytes = num(r.saved_bytes != null ? r.saved_bytes : Math.max(0, origBytes - compBytes));
      const ratioPct = r.ratio_pct != null ? Number(r.ratio_pct).toFixed(1) : (origBytes > 0 ? ((savedBytes / origBytes) * 100).toFixed(1) : "0.0");
      const entryCount = num(r.entry_count);
      const algo = escHtml(r.algorithm || "prism");
      const dir = escHtml(r.dir || "");
      return `
        <div class="arch-result-row arch-row-archive">
          <div class="arch-res-main">
            <div class="arch-res-title">\u{1F4E6} ${escHtml(r.name || "archive.prism")}</div>
            <div class="arch-res-sub" title="${safeArcPath}">${dir || safeArcPath}</div>
            <div class="arch-res-meta">
              <span class="arch-pill arch-pill-kind">Archive</span>
              <span class="arch-pill">${fmtBytes(compBytes)} &rarr; ${fmtBytes(origBytes)}</span>
              <span class="arch-pill arch-pill-saved">Saved ${ratioPct}%</span>
              <span class="arch-pill">${entryCount} ${entryCount === 1 ? "entry" : "entries"}</span>
              <span class="arch-pill">${algo}</span>
            </div>
          </div>
          <div class="arch-res-actions">
            <button class="btn-primary btn-sm arch-act-browse" data-arc="${safeArcPath}" title="Open archive in Explorer">Browse</button>
            <button class="btn-secondary btn-sm arch-act-verify" data-arc="${safeArcPath}" title="Verify archive integrity (SHA-256)">Verify</button>
            <button class="btn-ghost btn-sm arch-act-reveal" data-arc="${safeArcPath}" title="Reveal archive in Windows Explorer">Reveal</button>
          </div>
        </div>`;
    } else {
      const arcName = escHtml(r.archive_name || String(r.archive_path || "").split(/[\\/]/).pop() || "archive.prism");
      const fileSize = num(r.size);
      const isDir = Boolean(r.is_dir || r.kind === "folder");
      return `
        <div class="arch-result-row arch-row-inner">
          <div class="arch-res-main">
            <div class="arch-res-title">${isDir ? "\u{1F4C1}" : "\u{1F4C4}"} ${escHtml(r.name || "")}</div>
            <div class="arch-res-sub" title="${safeArcPath} \u2192 ${safeInnerPath}">${arcName} &rarr; ${safeInnerPath}</div>
            <div class="arch-res-meta">
              <span class="arch-pill">${isDir ? "Inner Folder" : "Inner File"}</span>
              <span class="arch-pill">${fmtBytes(fileSize)}</span>
            </div>
          </div>
          <div class="arch-res-actions">
            ${isDir ? "" : `<button class="btn-primary btn-sm arch-act-open" data-arc="${safeArcPath}" data-entry="${safeInnerPath}" title="Open file directly with default app">Open</button>`}
            <button class="btn-secondary btn-sm arch-act-extract" data-arc="${safeArcPath}" data-entry="${safeInnerPath}" title="Extract from archive">Extract File</button>
            <button class="btn-ghost btn-sm arch-act-browse" data-arc="${safeArcPath}" title="Browse containing archive">Browse Archive</button>
          </div>
        </div>`;
    }
  }).join("");

  listEl.querySelectorAll(".arch-act-browse").forEach((b) => {
    b.onclick = () => {
      const arc = b.dataset.arc;
      if (!arc) return;
      switchView("explorer");
      loadArchive(arc);
    };
  });
  listEl.querySelectorAll(".arch-act-verify").forEach((b) => {
    b.onclick = () => {
      const arc = b.dataset.arc;
      if (arc) api().start_verify(arc);
    };
  });
  listEl.querySelectorAll(".arch-act-reveal").forEach((b) => {
    b.onclick = () => {
      const arc = b.dataset.arc;
      if (arc) api().fs_open_in_explorer(arc);
    };
  });
  listEl.querySelectorAll(".arch-act-open").forEach((b) => {
    b.onclick = async () => {
      const arc = b.dataset.arc;
      const entry = b.dataset.entry;
      if (!arc || !entry) return;
      setStatus("Opening entry from archive...", 30);
      const r = await api().open_entry_direct(arc, entry);
      if (r && r.ok === false) toast(`Open failed: ${r.error || "unknown error"}`, "error");
      else setStatus("Ready", null);
    };
  });
  listEl.querySelectorAll(".arch-act-extract").forEach((b) => {
    b.onclick = async () => {
      const arc = b.dataset.arc;
      const entry = b.dataset.entry;
      if (!arc) return;
      if (typeof openExtractModal === "function") openExtractModal(arc, entry ? [entry] : null);
      else {
        const dest = await api().pick_folder();
        if (dest) api().start_extract(arc, dest);
      }
    };
  });
}

async function runArchiveSearch() {
  const input = document.getElementById("arch-search-input");
  const query = (input && input.value) || "";
  const clearBtn = document.getElementById("arch-search-clear");
  if (clearBtn) clearBtn.classList.toggle("hidden", !query);
  try {
    const res = await api().search_prism_archives(query, _archState.category, 500);
    renderArchiveResults(res || { results: [], total_matches: 0, elapsed_ms: 0 });
  } catch (err) {
    toast(`Archive search failed: ${err && err.message ? err.message : err}`, "error");
  }
}

async function rescanPrismArchives(force = true) {
  if (_archState.scanning) return;
  _archState.scanning = true;
  const btn = document.getElementById("arch-rescan-btn");
  const origText = btn ? btn.textContent : "Rescan PC";
  if (btn) { btn.disabled = true; btn.textContent = "Scanning..."; }
  setStatus("Scanning PC for .prism archives...", 20);
  try {
    const res = await api().scan_prism_archives(Boolean(force));
    _archState.scannedOnce = true;
    if (res && res.stats) updateArchiveStats(res.stats);
    else if (res && res.engine) updateArchiveStats({ engine: res.engine, total_archives: (res.archives || []).length, total_compressed_bytes: 0, total_orig_bytes: 0, total_saved_bytes: 0 });
    await runArchiveSearch();
    if (force) {
      const count = num(res && res.stats ? res.stats.total_archives : (res && res.archives ? res.archives.length : 0));
      toast(`Indexed ${count} .prism archive${count === 1 ? "" : "s"}.`, "success");
    }
  } catch (err) {
    toast(`Archive scan failed: ${err && err.message ? err.message : err}`, "error");
  } finally {
    _archState.scanning = false;
    if (btn) { btn.disabled = false; btn.textContent = origText; }
    setStatus("Ready", null);
  }
}

function bindArchivesControlsOnce() {
  if (_archState.initialized) return;
  _archState.initialized = true;
  const inp = document.getElementById("arch-search-input");
  if (inp) {
    inp.oninput = () => {
      if (_archState.debounceTimer) clearTimeout(_archState.debounceTimer);
      _archState.debounceTimer = setTimeout(() => runArchiveSearch(), 80);
    };
  }
  const clearBtn = document.getElementById("arch-search-clear");
  if (clearBtn) {
    clearBtn.onclick = () => {
      const el = document.getElementById("arch-search-input");
      if (el) { el.value = ""; el.focus(); }
      runArchiveSearch();
    };
  }
  const rescanBtn = document.getElementById("arch-rescan-btn");
  if (rescanBtn) rescanBtn.onclick = () => rescanPrismArchives(true);
  document.querySelectorAll("#arch-filter-chips .arch-chip").forEach((chip) => {
    chip.onclick = () => {
      _archState.category = chip.dataset.archCat || "all";
      document.querySelectorAll("#arch-filter-chips .arch-chip").forEach((c) => c.classList.toggle("active", c === chip));
      runArchiveSearch();
    };
  });
}

async function initArchivesView() {
  bindArchivesControlsOnce();
  try {
    const stats = await api().get_archive_index_stats();
    if (stats) updateArchiveStats(stats);
    if ((!stats || num(stats.total_archives) === 0) && !_archState.scannedOnce) {
      await rescanPrismArchives(false);
    } else {
      await runArchiveSearch();
    }
  } catch (_e) {
    await runArchiveSearch();
  }
}

function shelfModeLabel(mode) {
  const m = String(mode || "lossless").toLowerCase();
  if (m === "hybrid") return "Smart Hybrid";
  if (m === "max_space") return "Max Space";
  return "Lossless";
}

async function refreshVault() {
  const rawItems = await api().vault_list();
  const items = Array.isArray(rawItems) ? rawItems : [];
  const orig = items.reduce((a, x) => a + num(x.orig_bytes), 0);
  const comp = items.reduce((a, x) => a + num(x.comp_bytes), 0);
  const savedTotal = items.length && items[0].total_saved_bytes != null
    ? num(items[0].total_saved_bytes)
    : Math.max(0, orig - comp);
  const cacheTotal = items.length && items[0].total_cache_bytes != null
    ? num(items[0].total_cache_bytes)
    : items.reduce((a, x) => a + num(x.cache_bytes), 0);

  const sumSaved = document.getElementById("vault-sum-saved");
  const sumCache = document.getElementById("vault-sum-cache");
  if (sumSaved) sumSaved.textContent = fmtBytes(savedTotal);
  if (sumCache) sumCache.textContent = fmtBytes(cacheTotal);

  document.getElementById("vault-kpis").innerHTML = `
    <div class="kpi-card"><small>Shelf Items</small><strong>${items.length}</strong></div>
    <div class="kpi-card"><small>Original Size</small><strong>${fmtBytes(orig)}</strong></div>
    <div class="kpi-card"><small>Space Saved</small><strong>${fmtBytes(savedTotal)}</strong></div>
  `;
  const vq = ((document.getElementById("vault-search") || {}).value || "").trim().toLowerCase();
  const shown = vq ? items.filter((it) => `${it.name || ""} ${it.original_path || ""}`.toLowerCase().includes(vq)) : items;
  document.getElementById("vault-tbody").innerHTML = !shown.length ? emptyRow(5, "\u{1F512}", vq ? "No Shelf items match" : "Your PRISM Shelf is empty", vq ? "Try a different search term." : "Keep files or folders compressed on disk and open them instantaneously from cache.", vq ? [] : [["btn-vault-add", "+ Shelve Files"], ["btn-vault-add-folder", "+ Shelve Folder"]]) : shown.map((it) => {
    const mode = shelfModeLabel(it.media_mode);
    const cached = Boolean(it.cached);
    const dirty = Boolean(it.dirty);
    const pinned = Boolean(it.pinned);
    const statusBadge = dirty
      ? `<span class="shelf-badge shelf-badge-dirty" title="Local cached copy was modified; click Sync Back to save into archive">Modified</span>`
      : cached
        ? `<span class="shelf-badge shelf-badge-cached" title="Extracted in local Shelf cache for instant opening">Cached &middot; Instant</span>`
        : `<span class="shelf-badge" title="Stored compressed on disk">Shelved</span>`;
    const pinBadge = pinned ? `<span class="shelf-badge shelf-badge-pinned" title="Pinned in cache">Pinned</span>` : "";
    const modeBadge = `<span class="shelf-badge shelf-badge-mode">${escHtml(mode)}</span>`;
    return `
    <tr>
      <td title="${escHtml(it.original_path)}">
        <div class="shelf-name-cell">
          <div class="shelf-name-top">${it.is_dir ? "\u{1F4C1}" : "\u{1F4C4}"} <span>${escHtml(it.name)}</span></div>
          <div class="shelf-badges">${modeBadge}${statusBadge}${pinBadge}</div>
        </div>
      </td>
      <td>${fmtBytes(it.orig_bytes)}</td>
      <td>${fmtBytes(it.comp_bytes)}</td>
      <td>${fmtBytes(it.saved_bytes)}${it.orig_bytes > 0 ? `<br><small class="vault-saved-pct">${Math.round((Number(it.saved_bytes) || 0) / Number(it.orig_bytes) * 100)}%</small>` : ""}</td>
      <td>
        <div class="shelf-actions-cell">
          <button class="btn-primary btn-sm v-open" data-id="${escHtml(it.id)}" title="${cached ? "Open instantaneously from local cache" : "Extract to cache & open with default app"}">Open</button>
          <button class="btn-secondary btn-sm v-pin" data-id="${escHtml(it.id)}" data-pinned="${pinned ? "1" : "0"}" title="${pinned ? "Unpin item from cache" : "Pin item to keep cached"}">${pinned ? "Unpin" : "Pin"}</button>
          ${dirty ? `<button class="btn-secondary btn-sm v-sync" data-id="${escHtml(it.id)}" title="Re-pack modified cached files back into .prism archive">Sync Back</button>` : ""}
          ${cached ? `<button class="btn-ghost btn-sm v-evict" data-id="${escHtml(it.id)}" title="Evict local cache (keeps .prism archive intact)">Evict Cache</button>` : ""}
          <button class="btn-secondary btn-sm v-rest" data-id="${escHtml(it.id)}" title="Restore back to original location">Restore</button>
          <button class="btn-ghost btn-sm v-reveal" data-id="${escHtml(it.id)}" title="Reveal .prism archive in Explorer">Reveal</button>
          <button class="btn-ghost btn-sm v-del" data-id="${escHtml(it.id)}" title="Remove item & delete Shelf archive">Remove</button>
        </div>
      </td>
    </tr>`;
  }).join("");
  document.querySelectorAll(".v-open").forEach((b) => (b.onclick = async () => {
    setStatus("Opening from PRISM Shelf...", 30);
    const r = await api().vault_open(b.dataset.id, true);
    if (r && r.ok === false) toast(`Open failed: ${r.error || "unknown error"}`, "error");
    else { setStatus("Opened from PRISM Shelf", null); refreshVault(); }
  }));
  document.querySelectorAll(".v-pin").forEach((b) => (b.onclick = async () => {
    const nextPinned = b.dataset.pinned !== "1";
    const r = await api().vault_pin_cache(b.dataset.id, nextPinned);
    if (r && r.ok === false) toast(`Pin toggle failed: ${r.error || "unknown error"}`, "error");
    else refreshVault();
  }));
  document.querySelectorAll(".v-sync").forEach((b) => (b.onclick = async () => {
    const lvl = Number(document.getElementById("vault-add-level")?.value || 5);
    setStatus("Syncing changes back to Shelf archive...", 35);
    const r = await api().vault_sync_back(b.dataset.id, lvl);
    setStatus("Ready", null);
    if (r && r.ok === false) toast(`Sync failed: ${r.error || "unknown error"}`, "error");
    else { toast("Synced back to PRISM Shelf archive.", "success"); refreshVault(); }
  }));
  document.querySelectorAll(".v-evict").forEach((b) => (b.onclick = async () => {
    const r = await api().vault_evict_cache(b.dataset.id);
    if (r && r.ok === false) toast(`Evict failed: ${r.error || "unknown error"}`, "error");
    else { toast("Cache evicted; archive preserved.", "success"); refreshVault(); }
  }));
  document.querySelectorAll(".v-reveal").forEach((b) => (b.onclick = () => api().vault_open(b.dataset.id, false)));
  document.querySelectorAll(".v-rest").forEach((b) => (b.onclick = async () => {
    try {
      const r = await api().vault_restore(b.dataset.id, true);
      if (r && r.ok === false) { toast(`Shelf restore failed: ${r.error || "unknown error"}`, "error"); return; }
      setStatus("Restored from PRISM Shelf", null);
      toast("Restored from PRISM Shelf", "success");
    } catch (err) {
      toast(`Shelf restore failed: ${err && err.message ? err.message : err}`, "error");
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
  const dirNote = document.getElementById("bench-direction-note");
  if (dirNote) {
    dirNote.textContent = (metric === "enc" || metric === "dec") ? "Higher is better" : "Lower is better";
  }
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

function renderBenchPresetComparison(records) {
  const card = document.getElementById("bench-compare-card");
  if (!card) return;
  if (!records || !records.length) {
    card.classList.add("hidden");
    card.innerHTML = "";
    return;
  }
  const showBars = document.getElementById("bench-cmp-lzma2")?.checked !== false;
  if (!showBars) {
    card.classList.add("hidden");
    return;
  }
  const smallest = records.reduce((a, b) => (Number(a.prism_bytes) <= Number(b.prism_bytes) ? a : b));
  const fastest = records.reduce((a, b) => (Number(a.prism_enc_mibs) >= Number(b.prism_enc_mibs) ? a : b));
  card.classList.remove("hidden");
  card.innerHTML = `
    <div style="display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap">
      <strong style="font-size:13.5px">Latest Run: ${escHtml(records[0].target || "")} (${fmtBytes(records[0].orig_bytes || 0)})</strong>
      <span class="subtitle">Comparing ${records.length} preset(s)</span>
    </div>
    <div class="bench-preset-grid">
      ${records.map((r) => {
        const isSmall = r === smallest && records.length > 1;
        const isFast = r === fastest && records.length > 1;
        const tag = isSmall ? "Smallest" : (isFast ? "Fastest" : (Number(r.level) === 5 && records.length > 1 ? "Balanced" : ""));
        const sav = r.savings_pct !== undefined ? r.savings_pct : Math.max(0, 100 - Number(r.prism_ratio || 0)).toFixed(1);
        return `
          <div class="bench-preset-card ${tag === "Balanced" || records.length === 1 ? "is-best" : ""}">
            <div class="bench-preset-top">
              <span style="font-weight:700;font-size:12.5px">Level ${escHtml(r.level)}</span>
              ${tag ? `<span class="bench-preset-tag">${tag}</span>` : ""}
            </div>
            <strong>${fmtBytes(r.prism_bytes || 0)}</strong>
            <div class="bench-preset-meta">Ratio ${r.prism_ratio}% \u00B7 Saved ${sav}%</div>
            <div class="bench-preset-meta">Enc ${fmtSpeedMibs(r.prism_enc_mibs)} \u00B7 Dec ${fmtSpeedMibs(r.prism_dec_mibs)}</div>
            <div class="bench-preset-meta">${r.verified ? "\u2713 SHA-256 verified" : "Unverified"}</div>
          </div>`;
      }).join("")}
    </div>`;
}

async function loadCustomBenchmarks() {
  const items = await api().get_custom_benchmarks();
  const _bc = Array.isArray(items) ? items : [];
  if (_bc.length) {
    const gid = _bc[0].run_group_id;
    const grp = gid ? _bc.filter((r) => r.run_group_id === gid).sort((a, b) => Number(a.level) - Number(b.level)) : [_bc[0]];
    renderBenchPresetComparison(grp);
  } else {
    renderBenchPresetComparison([]);
  }
  document.getElementById("bench-custom-tbody").innerHTML = !_bc.length ? emptyRow(8, "\u{1F4CA}", "No benchmarks run yet", "Pick a file or folder, or click Quick Test (8 MB) to compare L1 vs L5 vs L9.", [["btn-bench-quick", "Quick Test (8 MB)"]]) : _bc.map((r) => {
    const sav = r.savings_pct !== undefined ? r.savings_pct : (r.orig_bytes > 0 ? Math.max(0, (1 - r.prism_bytes / r.orig_bytes) * 100).toFixed(1) : 0);
    return `
      <tr>
        <td title="${escHtml(r.path)}">${escHtml(r.target)}<br><small style="color:var(--text-muted)">${escHtml(r.timestamp)}</small></td>
        <td>L${escHtml(r.level)}</td>
        <td>${fmtBytes(r.orig_bytes)}</td>
        <td>${fmtBytes(r.prism_bytes)} (${r.prism_ratio}%)</td>
        <td>${sav}%</td>
        <td>${fmtSpeedMibs(r.prism_enc_mibs)} / ${fmtSpeedMibs(r.prism_dec_mibs)}</td>
        <td>${r.verified ? `<span class="badge-safe">OK</span>` : `<span class="subtitle">\u2014</span>`}</td>
        <td><button class="btn-ghost btn-sm btn-del-bench" data-id="${escHtml(r.id)}">&times;</button></td>
      </tr>`;
  }).join("");
  bindEmptyCtas(document.getElementById("bench-custom-tbody"));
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

function updateThemeQuickBtn(theme) {
  const btn = document.getElementById("btn-theme-quick");
  if (!btn) return;
  const isLight = theme === "light";
  const lbl = document.getElementById("theme-quick-label");
  const icon = document.getElementById("theme-quick-icon");
  if (lbl) lbl.textContent = isLight ? "Light" : "Dark";
  if (icon) {
    icon.innerHTML = isLight
      ? `<circle cx="12" cy="12" r="5"/><line x1="12" y1="1" x2="12" y2="3"/><line x1="12" y1="21" x2="12" y2="23"/><line x1="4.22" y1="4.22" x2="5.64" y2="5.64"/><line x1="18.36" y1="18.36" x2="19.78" y2="19.78"/><line x1="1" y1="12" x2="3" y2="12"/><line x1="21" y1="12" x2="23" y2="12"/><line x1="4.22" y1="19.78" x2="5.64" y2="18.36"/><line x1="18.36" y1="5.64" x2="19.78" y2="4.22"/>`
      : `<path d="M21 12.79A9 9 0 1 1 11.21 3 7 7 0 0 0 21 12.79z"/>`;
  }
  btn.title = isLight ? "Switch to Dark theme" : "Switch to Light theme";
}

function applySidebarCollapsed(collapsed) {
  const shell = document.querySelector(".app-shell");
  if (!shell) return;
  shell.classList.toggle("sidebar-collapsed", Boolean(collapsed));
  const toggleBtn = document.getElementById("btn-sidebar-toggle");
  if (toggleBtn) toggleBtn.title = collapsed ? "Expand sidebar (Ctrl+B)" : "Collapse sidebar (Ctrl+B)";
  document.querySelectorAll(".nav-item").forEach((n) => {
    const label = n.querySelector("span:not(.nav-badge)")?.textContent?.trim() || "";
    if (collapsed && label) n.title = label;
    else if (!collapsed) n.removeAttribute("title");
  });
}

function renderGpuInfoNote(gpu, computeDevice) {
  const gpuNote = document.getElementById("gpu-info-note");
  if (!gpuNote) return;
  const g = gpu || {};
  if (!g.available) {
    gpuNote.textContent = "No OpenCL GPU detected (falls back to CPU)";
    return;
  }
  const rawName = g.name || "OpenCL GPU";
  const vendor = (g.vendor || "").trim();
  const displayName = vendor && !rawName.toLowerCase().startsWith(vendor.toLowerCase())
    ? `${vendor} ${rawName}`
    : rawName;
  const isDiscrete = typeof g.discrete === "boolean" ? g.discrete : !g.unified;
  const badge = isDiscrete ? "Discrete GPU" : "Integrated GPU";
  const parts = [displayName, badge];
  if (g.compute_units) parts.push(`${g.compute_units} CUs`);
  if (g.vram_mb) parts.push(`${g.vram_mb} MB${g.unified ? " Unified" : ""}`);
  if (g.clock_mhz) parts.push(`${g.clock_mhz} MHz`);
  const dev = ["cpu", "gpu", "auto"].includes(computeDevice) ? computeDevice : "cpu";
  const tip = dev === "auto"
    ? "Auto: uses GPU when beneficial, falls back to CPU"
    : dev === "gpu"
      ? "GPU: prefers OpenCL acceleration"
      : "CPU: runs strictly on CPU threads";
  gpuNote.textContent = `${parts.join(" · ")} — ${tip}`;
}

async function loadSettings() {
  const s = await api().get_settings();
  state.settings = s;
  const verEl = document.getElementById("brand-version");
  if (verEl && s.app_version) verEl.textContent = `Studio v${s.app_version}`;
  const theme = s.theme || "dark";
  document.documentElement.setAttribute("data-theme", theme);
  document.getElementById("set-theme").value = theme;
  updateThemeQuickBtn(theme);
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
  const compDev = ["cpu", "gpu", "auto"].includes(s.compute_device) ? s.compute_device : "cpu";
  const setDevEl = document.getElementById("set-compute-device");
  if (setDevEl) setDevEl.value = compDev;
  const compDevEl = document.getElementById("comp-device");
  if (compDevEl) compDevEl.value = compDev;
  renderGpuInfoNote(s.gpu_info || {}, compDev);
  state.gpuInfo = s.gpu_info || {};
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
  try {
    applySidebarCollapsed(localStorage.getItem("prism_sidebar_collapsed") === "1");
  } catch (_) {}
  const sbToggle = document.getElementById("btn-sidebar-toggle");
  if (sbToggle) {
    sbToggle.onclick = () => {
      const shell = document.querySelector(".app-shell");
      const next = !(shell && shell.classList.contains("sidebar-collapsed"));
      applySidebarCollapsed(next);
      try { localStorage.setItem("prism_sidebar_collapsed", next ? "1" : "0"); } catch (_) {}
    };
  }
  const syncMediaSelects = (fromId, toId) => {
    const f = document.getElementById(fromId);
    const t = document.getElementById(toId);
    if (f && t) f.onchange = () => { t.value = f.value; };
  };
  syncMediaSelects("opt-setup-img-mode", "opt-img-mode");
  syncMediaSelects("opt-img-mode", "opt-setup-img-mode");
  syncMediaSelects("opt-setup-vid-mode", "opt-vid-mode");
  syncMediaSelects("opt-vid-mode", "opt-setup-vid-mode");
  document.getElementById("btn-theme-quick").onclick = async () => {
    const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
    await api().save_settings({ theme: next });
    document.documentElement.setAttribute("data-theme", next);
    const setThemeEl = document.getElementById("set-theme");
    if (setThemeEl) setThemeEl.value = next;
    updateThemeQuickBtn(next);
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
  async function loadOptDrivePills() {
    state.optDrivesLoaded = true;
    const bar = document.getElementById("opt-drive-pills");
    if (!bar) return;
    let drives = [];
    try {
      const res = await api().get_drives();
      if (Array.isArray(res) && res.length) {
        drives = res.map((d) => (typeof d === "string" ? d : (d.path || d.drive || d.name || ""))).filter(Boolean);
      }
    } catch (_) { /* optional */ }
    if (!drives.length) drives = ["C:\\"];
    const statuses = await Promise.all(drives.map(async (dr) => {
      let info = null;
      try { info = await api().get_disk_status(dr); } catch (_) { /* optional */ }
      return { drive: dr, info };
    }));
    const firstValid = statuses.find((s) => s.info && s.info.free_bytes != null);
    if (firstValid && !state.optDiskStatus) {
      state.optDiskStatus = firstValid.info;
      renderOptKpis();
    }
    bar.innerHTML = statuses.map(({ drive, info }) => {
      const norm = drive.endsWith("\\") ? drive : `${drive}\\`;
      const active = state.optRoots.some((r) => r.toLowerCase() === norm.toLowerCase()) ? "active" : "";
      const hasInfo = info && info.total_bytes > 0 && info.free_bytes != null;
      const usedPct = hasInfo ? Math.max(0, Math.min(100, Math.round(((info.total_bytes - info.free_bytes) / info.total_bytes) * 100))) : 0;
      const fillCls = usedPct >= 90 ? "crit" : (usedPct >= 75 ? "warn" : "");
      const meta = hasInfo ? `${fmtBytes(info.free_bytes)} free / ${fmtBytes(info.total_bytes)}` : "Click to scan";
      return `<button type="button" class="drive-pill ${active}" data-drive="${escHtml(norm)}" title="Toggle ${escHtml(norm)} as scan root">
        <div class="drive-pill-head"><strong>${escHtml(norm)}</strong><span>${escHtml(meta)}</span></div>
        ${hasInfo ? `<div class="drive-pill-track"><div class="drive-pill-fill ${fillCls}" style="width:${usedPct}%"></div></div>` : ""}
      </button>`;
    }).join("");
    bar.querySelectorAll(".drive-pill").forEach((b) => {
      b.onclick = async () => {
        const dr = b.dataset.drive;
        const exists = state.optRoots.some((x) => x.toLowerCase() === dr.toLowerCase());
        if (exists) {
          state.optRoots = state.optRoots.filter((x) => x.toLowerCase() !== dr.toLowerCase());
        } else {
          state.optRoots.push(dr);
          try {
            const disk = await api().get_disk_status(dr);
            if (disk && disk.free_bytes != null) state.optDiskStatus = disk;
          } catch (_) { /* optional */ }
        }
        renderOptRoots();
        loadOptQuickFolders();
        loadOptDrivePills();
        renderOptKpis();
      };
    });
  }
  renderOptRoots();
  loadOptQuickFolders();
  loadOptDrivePills();
  const removeCompletedFromScan = async (donePaths) => {
    const doneSet = new Set(donePaths);
    state.scanCandidates = state.scanCandidates.filter((c) => !doneSet.has(c.path));
    donePaths.forEach((p) => optSetMark(p, "none"));
    renderScanResults({
      elapsed_sec: 0, scanned_files: state.scanCandidates.length,
      scanned_bytes: state.scanCandidates.reduce((a, c) => a + optSize(c), 0),
      total_candidates: state.scanCandidates.length,
      total_est_saved_bytes: state.scanCandidates.reduce((a, c) => a + optSaved(c), 0), notes: [],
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
  const toggleSetupBtn = document.getElementById("btn-opt-toggle-setup");
  if (toggleSetupBtn) {
    toggleSetupBtn.onclick = () => {
      const sc = document.getElementById("opt-scope-card");
      if (!sc) return;
      const collapsed = sc.classList.toggle("is-collapsed");
      toggleSetupBtn.textContent = collapsed ? "Edit Setup" : "Hide Setup";
    };
  }
  const closePrevBtn = document.getElementById("btn-opt-close-preview");
  if (closePrevBtn) {
    closePrevBtn.onclick = () => closeOptPreview();
  }
  const prevBackdrop = document.getElementById("opt-preview-backdrop");
  if (prevBackdrop) {
    prevBackdrop.onclick = () => closeOptPreview();
  }
  document.getElementById("btn-opt-toggle-opts").onclick = () => {
    const sc = document.getElementById("opt-scope-card");
    if (sc && sc.classList.contains("is-collapsed")) {
      sc.classList.remove("is-collapsed");
      if (toggleSetupBtn) toggleSetupBtn.textContent = "Hide Setup";
    }
    document.getElementById("opt-advanced-opts").classList.toggle("hidden");
  };
  document.getElementById("opt-select-all").onclick = () => {
    const selAll = document.getElementById("opt-select-all");
    const list = getFilteredOptCandidates();
    const optList = list.filter((c) => optCanOptimize(c));
    const delList = list.filter((c) => optIsDeleteOnly(c));
    const cur = selAll.dataset.cycleState || "none";
    let next = "none";
    if (cur === "none" || cur === "mixed") {
      next = optList.length > 0 ? "act" : (delList.length > 0 ? "delete" : "none");
    } else if (cur === "act") {
      next = delList.length > 0 ? "delete" : "none";
    } else if (cur === "delete") {
      next = optList.length > 0 ? "all" : "none";
    } else {
      next = "none";
    }
    for (const c of list) {
      if (next === "act") {
        optSetMark(c.path, optCanOptimize(c) ? "act" : "none");
      } else if (next === "delete") {
        optSetMark(c.path, optIsDeleteOnly(c) ? "delete" : "none");
      } else if (next === "all") {
        optSetMark(c.path, optCanOptimize(c) ? "act" : "delete");
      } else {
        optSetMark(c.path, "none");
      }
    }
    renderOptTable();
  };
  const btnSelectSafe = document.getElementById("btn-opt-select-safe");
  if (btnSelectSafe) {
    btnSelectSafe.onclick = () => {
      optClearAllMarks();
      optVisibleCandidates().forEach((it) => {
        if (it.safety_tier === "safe" && optCanOptimize(it) && (Number(it.confidence ?? 0) >= 80)) {
          optSetMark(it.path, "act");
        }
      });
      renderOptTable();
    };
  }
  const btnClearMarks = document.getElementById("btn-opt-clear-marks");
  if (btnClearMarks) {
    btnClearMarks.onclick = () => {
      optClearAllMarks();
      renderOptTable();
    };
  }
  const runOptimizeActions = async () => {
    const sel = optGetMarkedItems("act").filter((it) => optCanOptimize(it));
    if (!sel.length) return;
    const conf = await openOptConfirmModal("recommended");
    if (!conf) return;
    const lvl = parseInt(document.getElementById("opt-comp-level")?.value || "5", 10);
    const lowStorage = conf.origPolicy === "delete" || !!document.getElementById("opt-low-storage")?.checked;
    const recycle = conf.origPolicy === "recycle";
    const imgMode = document.getElementById("opt-img-mode")?.value || "hybrid";
    const vidMode = document.getElementById("opt-vid-mode")?.value || "visual_lossless";

    const isMediaItem = (it) =>
      it.action_type === "media_native" ||
      it.action_type === "media_lossless" ||
      it.recommended_action === "reencode";
    const mediaItems = sel.filter(isMediaItem);
    const archiveItems = sel.filter((it) => !isMediaItem(it));

    setStatus("Running recommended actions...", 10);

    if (mediaItems.length) {
      const mediaPaths = mediaItems.map((it) => it.path);
      const reencPolicy = conf.origPolicy === "keep" ? "folder" : conf.origPolicy;
      let mRes = null;
      try {
        mRes = await api().reencode_optimizer_items(mediaPaths, imgMode, vidMode, reencPolicy, conf.outDir || "", true);
      } catch (err) {
        mRes = { ok: false, error: err.message || String(err) };
      }
      if (mRes && mRes.ok) {
        const doneMedia = Array.isArray(mRes.done_paths) ? mRes.done_paths : mediaPaths;
        await removeCompletedFromScan(doneMedia);
        const recNote = mRes.recycled_count > 0 ? ` (${mRes.recycled_count} original(s) sent to Recycle Bin)` : "";
        toast(`Re-encoded ${mRes.converted_count || doneMedia.length} media item(s), saved ${fmtBytes(mRes.saved_bytes || 0)}${recNote}.`, "success");
        if (!archiveItems.length) setStatus(`Re-encoded ${mRes.converted_count || doneMedia.length} item(s)`, null);
      } else if (mRes && !mRes.cancelled) {
        toast(`Media re-encode failed: ${mRes.error || "Unknown error"}`, "error");
        if (!archiveItems.length) setStatus(`Re-encode failed: ${mRes.error || "Unknown error"}`, null);
      }
    }

    if (archiveItems.length) {
      let res = null;
      try {
        res = await api().execute_recommended_actions(archiveItems, lvl, recycle, lowStorage, imgMode, vidMode);
      } catch (err) {
        res = { ok: false, error: err.message || String(err), done_paths: [], failed: [] };
      }
      const hasImmediatePayload = Boolean(res && (Array.isArray(res.done_paths) || Array.isArray(res.failed) || res.ok === false));
      if (hasImmediatePayload) {
        handleRecommendedActionsResult(res);
      }
    }
  };
  const btnActOpt = document.getElementById("btn-opt-act-optimize");
  if (btnActOpt) btnActOpt.onclick = runOptimizeActions;
  const btnRunRec = document.getElementById("btn-opt-run-recommended");
  if (btnRunRec) btnRunRec.onclick = runOptimizeActions;
  const btnDelSel = document.getElementById("btn-opt-delete-selected");
  if (btnDelSel) {
    btnDelSel.onclick = () => {
      const sel = optGetMarkedItems("delete");
      if (sel.length) openOptDeleteModal(sel);
    };
  }
  const btnExclSel = document.getElementById("btn-opt-exclude-selected");
  if (btnExclSel) {
    btnExclSel.onclick = () => {
      optSyncLegacySelection();
      excludeOptPaths(Array.from(state.selectedScan));
    };
  }
  const btnResetExcl = document.getElementById("btn-opt-reset-excluded");
  if (btnResetExcl) {
    btnResetExcl.onclick = () => {
      state.optExcluded.clear();
      updateOptFilterCounts();
      renderOptBreakdown(state.optLastByCategory);
      renderOptTable();
      toast("Excluded items restored.", "info");
    };
  }
  const btnCancelScan = document.getElementById("btn-opt-cancel-scan");
  if (btnCancelScan) {
    btnCancelScan.onclick = async () => {
      btnCancelScan.disabled = true;
      try {
        await api().cancel_cold_scan();
      } catch (_) { /* ignore */ }
      btnCancelScan.disabled = false;
      btnCancelScan.classList.add("hidden");
      const scanBtn = document.getElementById("btn-opt-scan");
      if (scanBtn) scanBtn.disabled = false;
      const rescanBtn = document.getElementById("btn-opt-force-rescan");
      if (rescanBtn) rescanBtn.disabled = false;
      const pWrap = document.getElementById("opt-scan-progress-wrap");
      if (pWrap) pWrap.classList.add("hidden");
      state.optScanning = false;
      setStatus("Scan cancelled", null);
    };
  }
  const optPresetBar = document.getElementById("opt-preset-bar");
  (optPresetBar ? optPresetBar.querySelectorAll(".preset-chip") : []).forEach((b) => {
    b.onclick = async () => {
      const preset = b.dataset.optPreset;
      let qf = [];
      try { qf = await api().get_quick_folders() || []; } catch (_) {}
      const findLabel = (re) => (qf.find((f) => re.test(f.label || "")) || {}).path;
      if (preset === "downloads") {
        const dl = findLabel(/download/i) || "C:\\Users";
        state.optRoots = [dl];
        document.getElementById("opt-age").value = "30";
        document.getElementById("opt-age-val").textContent = "30";
      } else if (preset === "dev") {
        const devPaths = qf.filter((f) => /code|dev|project|repo|doc/i.test(f.label || "")).map((f) => f.path);
        state.optRoots = devPaths.length ? devPaths : (qf.slice(0, 2).map((f) => f.path).filter(Boolean));
        if (!state.optRoots.length) state.optRoots = ["C:\\Users"];
        document.getElementById("opt-age").value = "0";
        document.getElementById("opt-age-val").textContent = "Any";
        document.getElementById("opt-scan-folders").checked = true;
      } else if (preset === "drive") {
        state.optRoots = ["C:\\"];
        document.getElementById("opt-scan-folders").checked = true;
      } else {
        const prof = qf.map((f) => f.path).filter(Boolean);
        state.optRoots = prof.length ? prof : ["C:\\Users"];
      }
      renderOptRoots();
      loadOptQuickFolders();
      toast(`Preset applied: ${b.textContent}`, "info");
    };
  });
  document.querySelectorAll(".opt-sort-th").forEach((th) => {
    th.onclick = () => {
      const k = th.dataset.optSort;
      if (!k) return;
      state.optSort = k;
      const sel = document.getElementById("opt-sort");
      if (sel) sel.value = k;
      renderOptTable();
    };
  });
  document.getElementById("btn-opt-select-media").onclick = () => {
    for (const c of optVisibleCandidates()) {
      if ((c.recommended_action === "reencode" || optCategoryKey(c) === "large_media") && optCanOptimize(c)) {
        optSetMark(c.path, "act");
      }
    }
    renderOptTable();
  };
  const optFilterPillsEl = document.getElementById("opt-filter-pills");
  (optFilterPillsEl ? optFilterPillsEl.querySelectorAll(".filter-pill") : []).forEach((b) => {
    b.onclick = () => {
      (optFilterPillsEl ? optFilterPillsEl.querySelectorAll(".filter-pill") : []).forEach((x) => x.classList.remove("active"));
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
  async function runOptScan(forceRescan = false) {
    const roots = state.optRoots.length ? state.optRoots : ["C:\\Users"];
    state.optScanError = null;
    try {
      const disk = await api().get_disk_status(roots[0]);
      if (disk && disk.total_bytes != null) {
        state.optDiskStatus = disk;
        document.getElementById("opt-disk-banner").textContent = `Drive ${disk.drive || ""} Free: ${fmtBytes(disk.free_bytes)} / ${fmtBytes(disk.total_bytes)}`;
        renderOptKpis();
      }
    } catch (_) { /* disk banner optional */ }
    document.getElementById("btn-opt-scan").disabled = true;
    const rescanBtn = document.getElementById("btn-opt-force-rescan");
    if (rescanBtn) rescanBtn.disabled = true;
    const cancelBtn = document.getElementById("btn-opt-cancel-scan");
    if (cancelBtn) cancelBtn.classList.remove("hidden");
    const pWrap = document.getElementById("opt-scan-progress-wrap");
    if (pWrap) pWrap.classList.remove("hidden");
    state.optScanning = true;
    setStatus(forceRescan ? "Rescanning..." : "Scanning...", 10);
    const scanPrefs = {
      include_dev_caches: !!document.getElementById("opt-pref-dev")?.checked,
      include_temp_caches: !!document.getElementById("opt-pref-temp")?.checked,
      include_installers: !!document.getElementById("opt-pref-installers")?.checked,
      include_duplicates: !!document.getElementById("opt-pref-dups")?.checked,
      include_cold_files: !!document.getElementById("opt-pref-cold-files")?.checked,
      high_trust_only: !!document.getElementById("opt-pref-high-trust")?.checked,
      include_archives: !!document.getElementById("opt-include-archives")?.checked,
      scan_folders: !!document.getElementById("opt-scan-folders")?.checked,
      include_media: !!document.getElementById("opt-include-media")?.checked,
      force_rescan: !!forceRescan,
    };
    api().start_cold_scan(
      roots, Number(document.getElementById("opt-age").value), Number(document.getElementById("opt-min").value),
      scanPrefs.include_archives, scanPrefs.scan_folders, scanPrefs.include_media, scanPrefs
    );
  }
  document.getElementById("btn-opt-scan").onclick = () => runOptScan(false);
  const btnForceRescan = document.getElementById("btn-opt-force-rescan");
  if (btnForceRescan) btnForceRescan.onclick = () => runOptScan(true);
  function openOptConfirmModal(actionType) {
    return new Promise((resolve) => {
      const selected = optGetMarkedItems("act");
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
      sumEl.textContent = `${selected.length} item(s) \u00B7 Total ${fmtBytes(totSz)} \u00B7 Est. savings ${fmtBytes(totSav)}`;
      renderModalItemRows(listEl, selected, 80);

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
          <option value="recycle">Replace in-place &amp; move originals to Recycle Bin (Safe &#8212; undoable)</option>
          <option value="folder">Save re-encoded files to a new folder (keep originals untouched)</option>
          <option value="delete">Replace in-place &amp; permanently delete originals (Low-Storage)</option>`;
        polEl.value = lowMode ? "delete" : "recycle";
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
        } else if (actionType === "recommended") {
          titleEl.textContent = "Confirm: Act on Optimize";
          goBtn.textContent = "Run Optimize";
          detEl.innerHTML = `
            <li>Runs non-destructive actions <strong>ONLY</strong> on Optimize-marked items (re-encode media, repack archives, or compress cold items at Level ${escHtml(lvl)}).</li>
            <li>Never deletes items marked with the Delete tick. Verifies SHA-256 before removing originals for archived items.</li>`;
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
    const paths = optGetMarkedItems("act").map((c) => c.path);
    const imgMode = document.getElementById("opt-img-mode").value;
    const vidMode = document.getElementById("opt-vid-mode").value;
    setStatus("Re-encoding selected media...", 10);
    const res = await api().reencode_optimizer_items(paths, imgMode, vidMode, conf.origPolicy, conf.outDir || "", true);
    if (res && res.ok) {
      await removeCompletedFromScan(res.done_paths || paths);
      const recNote = res.recycled_count > 0 ? ` (${res.recycled_count} original(s) sent to Recycle Bin)` : "";
      toast(`Re-encoded ${res.converted_count || 0} file(s), freed ${fmtBytes(res.saved_bytes || 0)}${recNote}.`, "success");
      setStatus(`Re-encoded ${res.converted_count || 0} file(s), freed ${fmtBytes(res.saved_bytes || 0)}!`, null);
    } else if (res && !res.cancelled) {
      toast(`Re-encode failed: ${res.error || "Unknown error"}`, "error");
      setStatus(`Re-encode failed: ${res.error || "Unknown error"}`, null);
    }
  };
  document.getElementById("btn-opt-compress").onclick = async () => {
    const conf = await openOptConfirmModal("compress");
    if (!conf) return;
    const items = optGetMarkedItems("act");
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
    const paths = optGetMarkedItems("act").map((c) => c.path);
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
    const paths = optGetMarkedItems("act").map((c) => c.path);
    const lvl = Number(document.getElementById("opt-comp-level").value || state.settings.default_level || 5);
    const recycle = conf.origPolicy === "recycle";
    const permDel = conf.origPolicy === "delete";
    const mediaMode = (document.getElementById("vault-media-mode") || {}).value || "lossless";
    setStatus("Shelving in PRISM Shelf...", 10);
    await api().vault_add(paths, lvl, recycle, permDel, mediaMode);
    await removeCompletedFromScan(paths);
    setStatus("Added to PRISM Shelf", null);
    switchView("vault");
  };
  const addToVaultWithFeedback = async (paths) => {
    if (!paths || !paths.length) return;
    const lvl = Number(document.getElementById("vault-add-level")?.value || 5);
    const recycle = document.getElementById("vault-recycle-orig")?.checked !== false;
    const mediaMode = (document.getElementById("vault-media-mode") || {}).value || "lossless";
    const b1 = document.getElementById("btn-vault-add");
    const b2 = document.getElementById("btn-vault-add-folder");
    if (b1) b1.disabled = true;
    if (b2) b2.disabled = true;
    setStatus(`Shelving ${paths.length} item(s) in PRISM Shelf (L${lvl})...`, 20);
    try {
      const r = await api().vault_add(paths, lvl, recycle, false, mediaMode);
      if (r && r.ok === false) toast(`Shelf add warning: ${r.error || "failed"}`, "error");
      else toast(`Shelved ${paths.length} item(s) in PRISM Shelf (SHA-256 verified).`, "success");
    } catch (err) {
      toast(`Shelf add failed: ${err && err.message ? err.message : err}`, "error");
    } finally {
      if (b1) b1.disabled = false;
      if (b2) b2.disabled = false;
      setStatus("Ready", null);
      refreshVault();
    }
  };
  const vaultEvictAllBtn = document.getElementById("btn-vault-evict-all");
  if (vaultEvictAllBtn) {
    vaultEvictAllBtn.onclick = async () => {
      const r = await api().vault_evict_cache("");
      if (r && r.ok === false) toast(`Clear cache failed: ${r.error || "unknown error"}`, "error");
      else { toast("Cleared non-pinned Shelf cache.", "success"); refreshVault(); }
    };
  }
  document.getElementById("btn-vault-add").onclick = async () => {
    const files = await api().pick_files(true, false);
    if (files.length) await addToVaultWithFeedback(files);
  };
  const vaultAddFolderBtn = document.getElementById("btn-vault-add-folder");
  if (vaultAddFolderBtn) {
    vaultAddFolderBtn.onclick = async () => {
      const d = await api().pick_folder();
      if (d) await addToVaultWithFeedback([d]);
    };
  }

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
  const startBenchRun = (targetOverride) => {
    const target = targetOverride || document.getElementById("bench-target").value.trim();
    if (!target) return notify("Pick a file/folder or click Quick Test (8 MB).");
    const lvl = Number(document.getElementById("bench-level").value);
    const comparePresets = lvl === 0;
    const runBtn = document.getElementById("btn-bench-run");
    const qBtn = document.getElementById("btn-bench-quick");
    const cBtn = document.getElementById("btn-bench-cancel");
    const bpWrap = document.getElementById("bench-progress-wrap");
    if (runBtn) runBtn.disabled = true;
    if (qBtn) qBtn.disabled = true;
    if (cBtn) cBtn.classList.remove("hidden");
    if (bpWrap) bpWrap.classList.remove("hidden");
    api().start_custom_benchmark(
      target, lvl, comparePresets,
      document.getElementById("bench-verify").checked,
      !state.settings || state.settings.enable_ptns !== false
    );
  };
  document.getElementById("btn-bench-run").onclick = () => startBenchRun("");
  const benchQuickBtn = document.getElementById("btn-bench-quick");
  if (benchQuickBtn) benchQuickBtn.onclick = () => startBenchRun("__builtin_quick__");
  const benchCancelBtn = document.getElementById("btn-bench-cancel");
  if (benchCancelBtn) benchCancelBtn.onclick = () => api().cancel_task();
  document.getElementById("btn-bench-clear").onclick = async () => { await api().clear_custom_benchmarks(); loadCustomBenchmarks(); };

  // Settings
  const saveSet = async (patch) => { state.settings = await api().save_settings(patch); };
  document.getElementById("set-theme").onchange = async (e) => {
    await saveSet({ theme: e.target.value });
    document.documentElement.setAttribute("data-theme", e.target.value);
    updateThemeQuickBtn(e.target.value);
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
  const syncComputeDevice = (val) => {
    const dev = ["cpu", "gpu", "auto"].includes(val) ? val : "cpu";
    const sEl = document.getElementById("set-compute-device");
    const cEl = document.getElementById("comp-device");
    if (sEl && sEl.value !== dev) sEl.value = dev;
    if (cEl && cEl.value !== dev) cEl.value = dev;
    renderGpuInfoNote(state.gpuInfo || (state.settings && state.settings.gpu_info) || {}, dev);
    saveSet({ compute_device: dev });
  };
  const setDevChg = document.getElementById("set-compute-device");
  if (setDevChg) setDevChg.onchange = (e) => syncComputeDevice(e.target.value);
  const compDevChg = document.getElementById("comp-device");
  if (compDevChg) compDevChg.onchange = (e) => syncComputeDevice(e.target.value);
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
    state.lastMediaOutDir = "";
    document.getElementById("media-scan-pill").textContent = "Add photos, videos, or folders to re-encode or restore.";
    document.getElementById("media-result-box").classList.add("hidden");
    document.getElementById("media-result-text").textContent = "";
    document.getElementById("btn-media-open-out").classList.add("hidden");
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
  if (activeView() === "optimizer") {
    optClearAllMarks();
    renderOptTable();
  }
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
  const views = ["explorer", "compress", "media", "optimizer", "archives", "vault", "benchmarks", "settings"];
  $id("btn-shortcuts-close").onclick = () => $id("modal-shortcuts").classList.add("hidden");
  document.addEventListener("keydown", (e) => {
    const t = e.target;
    const typing = t && (t.tagName === "INPUT" && !["checkbox", "button", "range"].includes(t.type) || t.tagName === "TEXTAREA" || t.tagName === "SELECT" || t.isContentEditable);
    if (e.key === "Escape") {
      if ($id("ctx-menu") && !$id("ctx-menu").classList.contains("hidden")) { closeCtxMenu(); return; }
      if (closeTopModal()) return;
      const optPanel = $id("opt-preview-panel");
      if (optPanel && !optPanel.classList.contains("hidden")) { closeOptPreview(); return; }
      if (typing && t.blur) t.blur();
      clearSelection();
      return;
    }
    if (anyModalOpen()) return;
    const ctrl = e.ctrlKey || e.metaKey;
    if (ctrl && /^[1-7]$/.test(e.key)) { e.preventDefault(); switchView(views[Number(e.key) - 1]); return; }
    if (ctrl && e.key.toLowerCase() === "b") {
      e.preventDefault();
      const sb = document.getElementById("btn-sidebar-toggle");
      if (sb) sb.click();
      return;
    }
    if (ctrl && e.key.toLowerCase() === "k") {
      e.preventDefault();
      switchView("archives");
      const inp = $id("arch-search-input");
      if (inp) { inp.focus(); inp.select && inp.select(); }
      return;
    }
    if (ctrl && e.key.toLowerCase() === "f") {
      e.preventDefault();
      const map = { explorer: "exp-search", archives: "arch-search-input", vault: "vault-search", optimizer: "opt-filter-search" };
      const el = $id(map[activeView()] || "exp-search");
      if (el) { if (activeView() !== "explorer" && !map[activeView()]) switchView("explorer"); el.focus(); el.select && el.select(); }
      return;
    }
    if (e.key === "F5") {
      e.preventDefault();
      if (activeView() === "explorer") $id("btn-exp-refresh").click();
      else if (activeView() === "archives") runArchiveSearch();
      else if (activeView() === "vault") refreshVault();
      return;
    }
    if (typing) return;
    if (e.altKey && e.key === "ArrowLeft") { e.preventDefault(); $id("btn-exp-hist-back").click(); return; }
    if (e.altKey && e.key === "ArrowRight") { e.preventDefault(); $id("btn-exp-hist-fwd").click(); return; }
    if (e.key === "Backspace" && activeView() === "explorer") { e.preventDefault(); $id("btn-exp-up").click(); return; }
    if (activeView() === "optimizer" && !ctrl && !e.altKey) {
      const k = (e.key || "").toLowerCase();
      if (e.key === " " || e.key === "Spacebar" || k === "o" || k === "d" || e.key === "ArrowDown" || e.key === "ArrowUp") {
        const list = getFilteredOptCandidates();
        if (list.length) {
          let idx = list.findIndex((c) => c.path === state.optActivePath);
          if (idx < 0) idx = 0;
          if (e.key === "ArrowDown") {
            e.preventDefault();
            const next = list[Math.min(list.length - 1, idx + 1)];
            if (next) showOptPreview(next);
            return;
          }
          if (e.key === "ArrowUp") {
            e.preventDefault();
            const prev = list[Math.max(0, idx - 1)];
            if (prev) showOptPreview(prev);
            return;
          }
          const cand = list[idx];
          if (cand) {
            e.preventDefault();
            state.optActivePath = cand.path;
            if (e.key === " " || e.key === "Spacebar") {
              optCycleMark(cand);
            } else if (k === "o" && optCanOptimize(cand)) {
              optSetMark(cand.path, optGetMark(cand.path) === "act" ? "none" : "act");
            } else if (k === "d") {
              optSetMark(cand.path, optGetMark(cand.path) === "delete" ? "none" : "delete");
            }
            renderOptTable();
            return;
          }
        }
      }
    }
    if (ctrl && e.key.toLowerCase() === "a") {
      const sa = { explorer: "exp-select-all", optimizer: "opt-select-all" }[activeView()];
      const el = sa && $id(sa);
      if (el) {
        e.preventDefault();
        if (el.tagName === "BUTTON") el.click();
        else { el.checked = true; el.dispatchEvent(new Event("change", { bubbles: true })); }
      }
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
    else if (v === "vault") {
      const lvl = Number(document.getElementById("vault-add-level")?.value || 5);
      const recycle = document.getElementById("vault-recycle-orig")?.checked !== false;
      const mediaMode = (document.getElementById("vault-media-mode") || {}).value || "lossless";
      await api().vault_add(paths, lvl, recycle, false, mediaMode);
      refreshVault();
      toast(`Shelved ${paths.length} item(s) in PRISM Shelf`, "success");
    }
    else if (v === "benchmarks") {
      const t = document.getElementById("bench-target");
      if (t) t.value = paths[0];
      toast(`Benchmark target set: ${paths[0].split(/[\\/]/).pop()}`, "info");
    }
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
  if (typeof bindArchivesControlsOnce === "function") bindArchivesControlsOnce();
});