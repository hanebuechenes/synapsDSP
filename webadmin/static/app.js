let ALL_MODULES = [];
let CURRENT_UNIT = 'synapsdsp-admin.service';
let FROZEN = false;
let JOB_HIST = [];
let PROBE_HIST = [];
let LAST_UNITS = [];
let LAST_PROBES = [];
let LAST_JOBS = [];
let LAST_HEALTH = null;

const ACTION_META = {
  dc_audit_16k: {
    label: '16k DC Audit',
    cls: '',
    unit: 'synapsdsp-admin.service',
    tip: '16.384-Frame-Stereo-DC-Check über alle .so-Module (reports/dc_audit_16k_web.json).'
  },
  dc_audit_1k: {
    label: '1k Baseline',
    cls: '',
    unit: 'synapsdsp-admin.service',
    tip: 'Schneller 1.024-Frame-Baseline-Audit für schnelle Smoke-Checks nach Rebuilds.'
  },
  stress_test: {
    label: 'Stress Test',
    cls: 'warn',
    unit: 'synapsdsp-admin.service',
    tip: 'Lasttest (tools/stress_test_modules.py) auf Crashes, NaNs und Timeouts.'
  },
  sync_so: {
    label: 'Sync .so',
    cls: '',
    unit: 'synapsdsp-admin.service',
    tip: 'Synchronisiert gebaute Shared Objects über scripts/sync_so_from_audio.sh.'
  },
  sync_brain_presets_dry: {
    label: 'Sync Dry',
    cls: 'warn',
    unit: 'synapsdsp-admin.service',
    tip: 'Trockenlauf von sync_brain_to_dsp_repo.py gegen PostgreSQL (ohne Schreibvorgänge).'
  },
  sync_brain_presets: {
    label: 'Sync Promoted',
    cls: 'warn',
    unit: 'synapsdsp-admin.service',
    tip: 'Schreibt status=promoted Presets in Registry-Header & presets/brain_promoted.'
  },
  export_curated_dry: {
    label: 'Export Dry',
    cls: '',
    unit: 'synapsdsp-admin.service',
    tip: 'Testet export_curated_presets.py (per-module=50, min-score=0.90) im Dry-Run.'
  },
  db_checkpoint: {
    label: 'DB Checkpoint',
    cls: 'warn',
    unit: 'synapsdsp-admin.service',
    tip: 'Führt VACUUM (ANALYZE) auf dsp_audit.neuro_telemetry und dsp_audit.presets aus.'
  },
  brain_dsp_audit_once: {
    label: 'Brain Audit 1x',
    cls: 'pulse',
    unit: 'synapsbrain-dsp-audit.service',
    tip: 'Startet synapsbrain-dsp-audit.service einmalig (--no-block) für PG-Candidate-Audits.'
  }
};

function newestFirst(text) {
  if (!text) return '';
  return text.split(/\r?\n/).filter(Boolean).reverse().join('\n');
}

function showErr(ctx, err) {
  const msg = '[' + ctx + '] ' + (err && err.message ? err.message : String(err));
  document.getElementById('logTitle').textContent = 'UI ERROR · ' + ctx;
  document.getElementById('logOut').textContent = msg;
}

async function apiJson(url, opts) {
  const r = await fetch(url, opts);
  const txt = await r.text();
  if (!r.ok) throw new Error(url + ' -> HTTP ' + r.status + ': ' + txt.slice(0, 300));
  return JSON.parse(txt);
}

function toggleFreeze() {
  FROZEN = !FROZEN;
  const b = document.getElementById('freezeBtn');
  if (b) b.textContent = FROZEN ? 'unfreeze' : 'freeze';
}

function clearLog() {
  document.getElementById('logOut').textContent = '';
}

function showTip(target, text) {
  const tip = document.getElementById('hoverTip');
  if (!tip || !text) return;
  const rect = target.getBoundingClientRect();
  tip.textContent = text;
  tip.style.left = Math.max(8, Math.min(window.innerWidth - 360, rect.left)) + 'px';
  tip.style.top = (rect.bottom + 6) + 'px';
  tip.classList.add('show');
}

function hideTip() {
  const tip = document.getElementById('hoverTip');
  if (tip) tip.classList.remove('show');
}

function sparkSvg(values, stroke) {
  const vals = values.length ? values : [0, 0];
  const w = 140, h = 22;
  const max = Math.max(1, ...vals);
  const pts = vals.map((v, i) => {
    const x = (i / Math.max(1, vals.length - 1)) * (w - 6) + 3;
    const y = h - 3 - ((v / max) * (h - 6));
    return x.toFixed(1) + ',' + y.toFixed(1);
  }).join(' ');
  return '<svg class="spark" viewBox="0 0 ' + w + ' ' + h + '">'
    + '<polyline fill="none" stroke="' + stroke + '" stroke-width="1.8" points="' + pts + '"/>'
    + '</svg>';
}

function renderWorkflowSvg() {
  const host = document.getElementById('workflowSvg');
  if (!host) return;

  const uMap = Object.fromEntries((LAST_UNITS || []).map(u => [u.unit, u.active === 'active']));
  const pMap = Object.fromEntries((LAST_PROBES || []).map(p => [p.proto, !!p.ok]));
  const hasRunning = !!(LAST_JOBS && LAST_JOBS.some(j => j.status === 'running'));

  const nodes = [
    { id: 'pg', x: 18, y: 24, w: 132, h: 52, title: 'PG · dsp_audit', sub: pMap['PG 5432'] ? 'SOCKET OK' : 'OFFLINE', ok: !!pMap['PG 5432'], action: 'sync_brain_presets_dry', info: 'Klick: Dry-Sync testen' },
    { id: 'audit', x: 176, y: 24, w: 136, h: 52, title: 'BRAIN AUDIT', sub: uMap['synapsbrain-dsp-audit.service'] ? 'ACTIVE' : 'OFFLOADED', ok: !!uMap['synapsbrain-dsp-audit.service'], action: 'brain_dsp_audit_once', info: 'Klick: Audit 1x starten' },
    { id: 'sync', x: 338, y: 24, w: 138, h: 52, title: 'PRESET SYNC', sub: hasRunning ? 'JOB RUN' : 'READY', ok: true, action: 'sync_brain_presets', info: 'Klick: Promoted Sync' },
    { id: 'dsp', x: 502, y: 24, w: 146, h: 52, title: 'synapsDSP 8099', sub: (LAST_HEALTH ? LAST_HEALTH.modules_total + 'm / ' + LAST_HEALTH.so_total + 'so' : 'CONTROL'), ok: !!uMap['synapsdsp-admin.service'], action: 'dc_audit_16k', info: 'Klick: 16k DC Audit' },
    { id: 'neuro', x: 674, y: 12, w: 146, h: 34, title: 'NEURO STREAM', sub: uMap['synapsneuro-audio-stream.service'] ? '8097 LIVE' : 'STOPPED', ok: !!uMap['synapsneuro-audio-stream.service'], unit: 'synapsneuro-audio-stream.service', info: 'Klick: Log anzeigen' },
    { id: 'bin', x: 674, y: 54, w: 146, h: 34, title: 'BINAURAL 8096', sub: uMap['synaps-binaural-admin.service'] ? 'LIVE' : 'STOPPED', ok: !!uMap['synaps-binaural-admin.service'], unit: 'synaps-binaural-admin.service', info: 'Klick: Log anzeigen' },
  ];

  const links = [
    [150, 50, 176, 50, nodes[0].ok],
    [312, 50, 338, 50, true],
    [476, 50, 502, 50, nodes[3].ok],
    [648, 42, 674, 29, nodes[4].ok],
    [648, 58, 674, 71, nodes[5].ok],
  ];

  const linkSvg = links.map(([x1, y1, x2, y2, active], idx) =>
    '<line x1="' + x1 + '" y1="' + y1 + '" x2="' + x2 + '" y2="' + y2 + '" class="wf-link ' + (active ? 'on' : 'off') + '" />'
    + (active ? '<circle r="3" fill="#38bdf8"><animateMotion dur="' + (2.2 + idx * 0.3) + 's" repeatCount="indefinite" path="M' + x1 + ',' + y1 + ' L' + x2 + ',' + y2 + '" /></circle>' : '')
  ).join('');

  const nodeSvg = nodes.map(n => {
    const cls = n.ok ? 'wf-node on' : 'wf-node off';
    return '<g class="' + cls + '" data-action="' + (n.action || '') + '" data-unit="' + (n.unit || '') + '" data-tip="' + n.title + ': ' + n.info + '">'
      + '<rect x="' + n.x + '" y="' + n.y + '" width="' + n.w + '" height="' + n.h + '" rx="5" />'
      + '<text x="' + (n.x + 10) + '" y="' + (n.y + 20) + '" class="wf-t">' + n.title + '</text>'
      + '<text x="' + (n.x + 10) + '" y="' + (n.y + 36) + '" class="wf-s">' + n.sub + '</text>'
      + '</g>';
  }).join('');

  host.innerHTML = '<svg viewBox="0 0 838 98" class="wf-svg">' + linkSvg + nodeSvg + '</svg>';
  host.querySelectorAll('.wf-node').forEach(g => {
    g.onclick = () => {
      if (g.dataset.action) runJob(g.dataset.action);
      else if (g.dataset.unit) selectUnitLog(g.dataset.unit);
    };
    g.onmouseenter = (ev) => showTip(ev.currentTarget, ev.currentTarget.dataset.tip);
    g.onmouseleave = hideTip;
  });
}

function renderActionBlocks() {
  const auditBox = document.getElementById('blockAuditActions');
  const syncBox = document.getElementById('blockSyncActions');
  if (!auditBox || !syncBox) return;

  const mkBtn = (key) => {
    const m = ACTION_META[key];
    return '<button class="act-btn ' + m.cls + '" data-action="' + key + '" data-tip="' + m.tip.replace(/"/g, '&quot;') + '">' + m.label + '</button>';
  };

  auditBox.innerHTML = ['dc_audit_16k', 'dc_audit_1k', 'stress_test', 'sync_so', 'brain_dsp_audit_once', 'db_checkpoint'].map(mkBtn).join('');
  syncBox.innerHTML = ['sync_brain_presets_dry', 'sync_brain_presets', 'export_curated_dry'].map(mkBtn).join('');

  document.querySelectorAll('.act-btn').forEach(btn => {
    btn.onclick = () => runJob(btn.dataset.action);
    btn.onmouseenter = (ev) => showTip(ev.currentTarget, ev.currentTarget.dataset.tip);
    btn.onmouseleave = hideTip;
  });
}

async function runJob(action) {
  try {
    const j = await apiJson('/api/jobs', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({action})
    });
    document.getElementById('logTitle').textContent = 'JOB · ' + action + ' (newest first)';
    document.getElementById('logOut').textContent = newestFirst(JSON.stringify(j, null, 2));
    await loadJobs();
  } catch (e) { showErr('runJob', e); }
}

async function runRender() {
  try {
    const module = document.getElementById('renderMod').value.trim();
    const pattern_json = document.getElementById('renderPattern').value.trim();
    const wav_out = document.getElementById('renderWav').value.trim();
    const j = await apiJson('/api/render', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({module, pattern_json, wav_out})
    });
    document.getElementById('logTitle').textContent = 'RENDER · ' + module + ' (rc=' + j.returncode + ')';
    document.getElementById('logOut').textContent = newestFirst((j.stdout_tail || '') + '\n' + (j.stderr_tail || ''));
  } catch (e) { showErr('runRender', e); }
}

async function unitAct(unit, action) {
  try {
    const j = await apiJson('/api/units', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({unit, action})
    });
    CURRENT_UNIT = unit;
    document.getElementById('logTitle').textContent = 'UNIT · ' + unit + ' (' + action + ')';
    const combined = (j.stdout || '') + '\n' + (j.stderr || '') + '\n' + ((j.unit && j.unit.logs_tail) || '');
    document.getElementById('logOut').textContent = newestFirst(combined);
    await loadUnits();
  } catch (e) { showErr('unitAct', e); }
}

async function selectUnitLog(unit) {
  CURRENT_UNIT = unit;
  await loadLog(true);
}

async function loadLog(force) {
  if (FROZEN && !force) return;
  try {
    const r = await apiJson('/api/units?unit=' + encodeURIComponent(CURRENT_UNIT) + '&lines=140');
    const u = r.units && r.units[0];
    document.getElementById('logTitle').textContent = 'LIVE LOG · ' + CURRENT_UNIT + ' (newest top)';
    document.getElementById('logOut').textContent = newestFirst((u && u.logs_tail) || '');
  } catch (e) { showErr('loadLog', e); }
}

async function loadUnits() {
  try {
    const r = await apiJson('/api/units');
    const units = r.units || [];
    LAST_UNITS = units;
    const activeCnt = units.filter(u => u.active === 'active').length;
    document.getElementById('unitMeta').textContent = activeCnt + '/' + units.length + ' active';
    document.getElementById('unitsList').innerHTML = units.map(u => {
      const shortName = u.unit.replace('.service', '');
      const dot = u.active === 'active' ? 'ok pulse-dot' : 'off';
      return '<div class="row">'
        + '<div class="row-left"><span class="dot ' + dot + '"></span>'
        + '<a href="#" data-u="' + u.unit + '" class="u-log">' + shortName + '</a></div>'
        + '<div class="acts">'
        + '<button data-u="' + u.unit + '" data-a="restart">rst</button>'
        + '<button class="warn" data-u="' + u.unit + '" data-a="stop">stp</button>'
        + '<button data-u="' + u.unit + '" data-a="log">log</button>'
        + '<button class="danger" data-u="' + u.unit + '" data-a="disable">dis</button>'
        + '</div></div>';
    }).join('');
    document.querySelectorAll('#unitsList a.u-log').forEach(el => {
      el.onclick = (ev) => { ev.preventDefault(); selectUnitLog(el.dataset.u); };
    });
    document.querySelectorAll('#unitsList button').forEach(btn => {
      btn.onclick = () => {
        if (btn.dataset.a === 'log') selectUnitLog(btn.dataset.u);
        else unitAct(btn.dataset.u, btn.dataset.a);
      };
    });
    renderWorkflowSvg();
  } catch (e) { showErr('loadUnits', e); }
}

async function loadProbes() {
  try {
    const r = await apiJson('/api/probes');
    const probes = r.probes || [];
    LAST_PROBES = probes;
    const okCount = probes.filter(p => p.ok).length;
    PROBE_HIST.push(okCount);
    PROBE_HIST = PROBE_HIST.slice(-24);
    document.getElementById('probeSpark').innerHTML = sparkSvg(PROBE_HIST, '#4ade80');
    document.getElementById('probesList').innerHTML = probes.map(p =>
      '<div class="row"><div class="row-left"><span class="dot ' + (p.ok ? 'ok pulse-dot' : 'off') + '"></span><span>'
      + p.name + '</span></div><span class="meta">' + p.proto + '</span></div>'
    ).join('');
    renderWorkflowSvg();
  } catch (e) { showErr('loadProbes', e); }
}

async function loadJobs() {
  try {
    const [h, j] = await Promise.all([apiJson('/api/health'), apiJson('/api/jobs')]);
    LAST_HEALTH = h;
    LAST_JOBS = j.jobs || [];
    window.__JOBS = LAST_JOBS;
    const badge = document.getElementById('activeJobBadge');
    if (j.active) {
      badge.textContent = 'RUN · ' + j.active.action;
      badge.className = 'tag run';
    } else {
      badge.textContent = 'IDLE';
      badge.className = 'tag ok';
    }
    const covPct = h.modules_total ? Math.min(100, Math.round((h.promoted_preset_files / (h.modules_total * 34)) * 100)) : 0;
    JOB_HIST = LAST_JOBS.slice(0, 20).reverse().map(x => (x.returncode === 0 ? 10 : 3));
    document.getElementById('jobSpark').innerHTML = sparkSvg(JOB_HIST, '#38bdf8');
    document.getElementById('kpis').innerHTML =
      '<div class="kpi"><div class="meta">MODULES</div><div class="v">' + h.modules_total + '</div><div class="bar"><i style="width:100%"></i></div></div>'
      + '<div class="kpi"><div class="meta">.SO FILES</div><div class="v">' + h.so_total + '</div><div class="bar"><i style="width:100%;background:#4ade80"></i></div></div>'
      + '<div class="kpi"><div class="meta">PRESET JSON</div><div class="v">' + h.promoted_preset_files + '</div><div class="bar"><i style="width:' + covPct + '%;background:#f59e0b"></i></div></div>'
      + '<div class="kpi"><div class="meta">JOBS</div><div class="v">' + LAST_JOBS.length + '</div><div class="bar"><i style="width:' + Math.min(100, LAST_JOBS.length * 10) + '%;background:#a78bfa"></i></div></div>';
    document.getElementById('jobsList').innerHTML = LAST_JOBS.slice(0, 12).map(item => {
      const dot = item.status === 'completed' ? 'ok' : (item.status === 'failed' ? 'off' : 'run pulse-dot');
      return '<div class="row"><div class="row-left"><span class="dot ' + dot + '"></span>'
        + '<a href="#" class="j-out" data-id="' + item.id + '">' + item.action + '</a>'
        + '<span class="meta">' + item.status + ' · rc=' + (item.returncode ?? '-') + '</span></div>'
        + '<span class="meta">' + item.id.slice(0, 10) + '</span></div>';
    }).join('');
    document.querySelectorAll('#jobsList a.j-out').forEach(el => {
      el.onclick = (ev) => { ev.preventDefault(); showJobOut(el.dataset.id); };
    });
    renderWorkflowSvg();
  } catch (e) { showErr('loadJobs', e); }
}

function showJobOut(id) {
  const item = (window.__JOBS || []).find(x => x.id === id);
  if (!item) return;
  document.getElementById('logTitle').textContent = 'JOB · ' + item.action + ' (' + item.status + ')';
  const combined = (item.stdout_tail || '') + (item.stderr_tail ? '\nERR:\n' + item.stderr_tail : '');
  document.getElementById('logOut').textContent = newestFirst(combined);
}

async function loadPresets() {
  try {
    const q = encodeURIComponent(document.getElementById('presetFilter').value || '');
    const minS = encodeURIComponent(document.getElementById('presetScore')?.value || '0');
    const p = await apiJson('/api/presets/promoted?limit=80&min_score=' + minS + '&module=' + q);
    document.getElementById('presetSummary').textContent =
      'registry=' + p.total_in_registry + ' · match=' + p.filtered_count + ' · mods=' + p.modules_with_promoted;
    document.getElementById('presetsList').innerHTML = (p.entries || []).slice(0, 36).map(e => {
      const pct = Math.max(5, Math.min(100, Math.round(Number(e.composite_score) * 100)));
      return '<div class="row"><div class="row-left"><a href="#" class="p-prev" data-p="' + e.preset_path + '">'
        + e.module_key + '/' + e.preset_id + '</a><span class="meta">' + e.role + '/' + e.style + '</span></div>'
        + '<div class="score-wrap"><span class="meta">' + Number(e.composite_score).toFixed(2) + '</span>'
        + '<span class="mini-bar"><i style="width:' + pct + '%"></i></span></div></div>';
    }).join('');
    document.querySelectorAll('#presetsList a.p-prev').forEach(el => {
      el.onclick = (ev) => { ev.preventDefault(); previewPreset(el.dataset.p); };
    });
  } catch (e) { showErr('loadPresets', e); }
}

async function previewPreset(relPath) {
  try {
    const r = await fetch('/api/presets/file?rel_path=' + encodeURIComponent(relPath));
    const txt = await r.text();
    document.getElementById('presetPreview').textContent = relPath + '\n' + txt.slice(0, 1400);
  } catch (e) { showErr('previewPreset', e); }
}

function renderModules() {
  const q = (document.getElementById('modFilter').value || '').toLowerCase();
  const rows = ALL_MODULES.filter(m =>
    !q || m.name.toLowerCase().includes(q) || (m.so_files || []).some(s => s.toLowerCase().includes(q))
  );
  document.getElementById('modulesList').innerHTML = rows.map(m =>
    '<div class="row"><div class="row-left"><span class="dot ' + (m.so_count > 0 ? 'ok' : 'off') + '"></span>'
    + '<span>' + m.name + '</span><span class="meta">' + (m.has_src ? 'src' : '') + ' · p=' + m.preset_count + '</span></div>'
    + '<span class="meta">' + m.so_count + ' so</span></div>'
  ).join('');
}

function initLogResizer() {
  const resizer = document.getElementById('logResizer');
  const logbar = document.getElementById('logbar');
  if (!resizer || !logbar) return;

  const saved = Number(localStorage.getItem('synapsdsp_log_h') || '210');
  if (saved >= 85 && saved <= window.innerHeight * 0.68) {
    logbar.style.height = saved + 'px';
  }

  let dragging = false, startY = 0, startH = 0;
  resizer.addEventListener('mousedown', (ev) => {
    dragging = true; startY = ev.clientY; startH = logbar.getBoundingClientRect().height;
    document.body.style.cursor = 'ns-resize'; ev.preventDefault();
  });
  window.addEventListener('mousemove', (ev) => {
    if (!dragging) return;
    const nextH = Math.max(85, Math.min(window.innerHeight * 0.68, startH + (startY - ev.clientY)));
    logbar.style.height = nextH + 'px';
    localStorage.setItem('synapsdsp_log_h', String(Math.round(nextH)));
  });
  window.addEventListener('mouseup', () => { dragging = false; document.body.style.cursor = ''; });
  resizer.addEventListener('dblclick', () => { logbar.style.height = '210px'; localStorage.setItem('synapsdsp_log_h', '210'); });
}

async function refreshAll() {
  try {
    const m = await apiJson('/api/modules');
    ALL_MODULES = m.modules || [];
    renderModules();
  } catch (e) { showErr('loadModules', e); }
  await Promise.all([loadUnits(), loadProbes(), loadJobs(), loadPresets(), loadBrainTelemetry(), loadLog()]);
}

document.addEventListener('DOMContentLoaded', () => {
  renderActionBlocks();
  renderWorkflowSvg();
  initLogResizer();

  const pf = document.getElementById('presetFilter');
  const ps = document.getElementById('presetScore');
  const mf = document.getElementById('modFilter');
  const fr = document.getElementById('freezeBtn');
  const rf = document.getElementById('refreshBtn');
  const cl = document.getElementById('clearLogBtn');
  const rBtn = document.getElementById('renderBtn');

  if (pf) pf.addEventListener('input', loadPresets);
  if (ps) ps.addEventListener('change', loadPresets);
  if (mf) mf.addEventListener('input', renderModules);
  if (fr) fr.addEventListener('click', toggleFreeze);
  if (rf) rf.addEventListener('click', refreshAll);
  if (cl) cl.addEventListener('click', clearLog);
  if (rBtn) rBtn.addEventListener('click', runRender);

  refreshAll();
  setInterval(() => { if (!FROZEN) { loadJobs(); loadProbes(); loadLog(); } }, 5000);
});


async function loadBrainTelemetry() {
  const host = document.getElementById('brainTelemetryBox');
  if (!host) return;
  try {
    const [t, f] = await Promise.all([apiJson('/api/brain/telemetry'), apiJson('/api/brain/funnel')]);
    if (!t.ok) {
      host.textContent = 'PG error: ' + (t.error || 'unknown');
      return;
    }
    const tot = t.totals || {};
    const topRows = (t.modules || []).slice(0, 12).map(r =>
      '<div class="row"><div class="row-left"><span>' + r.module_key + '</span>'
      + '<span class="meta">crest=' + (r.avg_crest ?? '-') + ' · drift=' + (r.avg_drift ?? '-') + '</span></div>'
      + '<span class="meta">n=' + r.samples + ' · r=' + (r.avg_reward ?? '-') + '</span></div>'
    ).join('');
    const gateSummary = (f.gates || []).slice(0, 6).map(g => g.gate_name + ':' + (g.passed ? 'OK' : 'FAIL') + '=' + g.cnt).join(' · ');
    host.innerHTML =
      '<div class="meta" style="margin-bottom:4px">rows=' + (tot.telemetry_rows ?? 0)
      + ' · outbox=' + (tot.outbox_rows ?? 0)
      + ' · presets_db=' + (tot.presets_rows ?? 0)
      + ' · runs=' + (tot.audit_runs ?? 0) + '</div>'
      + (gateSummary ? '<div class="meta" style="margin-bottom:6px">' + gateSummary + '</div>' : '')
      + topRows;
  } catch (e) { showErr('loadBrainTelemetry', e); }
}

// --- Brain Contracts, Drop-Reasons & Stale Runs Parity ---
ACTION_META.stale_runs_abort = {
  label: 'Abort Stale Runs',
  cls: 'danger',
  unit: 'synapsdsp-admin.service',
  tip: 'Setzt hängende audit_runs (status=running älter als 60 Min) auf aborted.'
};

(function patchParityUi() {
  const auditBox = document.getElementById('blockAuditActions');
  if (auditBox && !auditBox.querySelector('[data-action="stale_runs_abort"]')) {
    const m = ACTION_META.stale_runs_abort;
    const btn = document.createElement('button');
    btn.className = 'act-btn ' + m.cls;
    btn.dataset.action = 'stale_runs_abort';
    btn.dataset.tip = m.tip;
    btn.textContent = m.label;
    btn.onclick = () => runJob('stale_runs_abort');
    btn.onmouseenter = (ev) => showTip(ev.currentTarget, ev.currentTarget.dataset.tip);
    btn.onmouseleave = hideTip;
    auditBox.appendChild(btn);
  }

  const cf = document.getElementById('contractFilter');
  const ca = document.getElementById('contractActive');
  if (cf) cf.addEventListener('input', loadBrainContracts);
  if (ca) ca.addEventListener('change', loadBrainContracts);
})();

async function loadBrainContracts() {
  const host = document.getElementById('contractsList');
  if (!host) return;
  try {
    const q = encodeURIComponent(document.getElementById('contractFilter')?.value || '');
    const act = encodeURIComponent(document.getElementById('contractActive')?.value || '');
    const [c, s] = await Promise.all([
      apiJson('/api/brain/contracts?q=' + q + '&active=' + act),
      apiJson('/api/brain/stale-runs?minutes=60')
    ]);
    if (!c.ok) {
      host.textContent = 'Contracts error: ' + (c.error || 'unknown');
      return;
    }
    const staleTxt = s.ok ? ('stale(>60m)=' + s.count) : 'stale=?';
    const head = '<div class="meta" style="margin-bottom:5px">match=' + c.count + '/' + c.total + ' · ' + staleTxt + '</div>';
    const rows = (c.contracts || []).slice(0, 28).map(x => {
      const g = x.gates || {};
      const roles = (x.roles || []).join(',');
      return '<div class="row"><div class="row-left">'
        + '<span class="dot ' + (x.is_active ? 'ok' : 'off') + '"></span>'
        + '<span>' + x.module_key + '</span>'
        + '<span class="meta">' + roles + '</span></div>'
        + '<span class="meta">p≥' + (g.promote_min_score ?? '-') + ' · dc≤' + (g.dc_offset_max ?? '-') + '</span></div>';
    }).join('');
    host.innerHTML = head + rows;
  } catch (e) { showErr('loadBrainContracts', e); }
}

const _origLoadBrainTelemetry = window.loadBrainTelemetry || (async () => {});
window.loadBrainTelemetry = async function patchedBrainTelemetry() {
  if (typeof loadBrainTelemetry === 'function' && patchedBrainTelemetry !== _origLoadBrainTelemetry) {
    // Basis-Aufruf über API analog zum bestehenden Panel
  }
  const host = document.getElementById('brainTelemetryBox');
  if (!host) return;
  try {
    const [t, f] = await Promise.all([apiJson('/api/brain/telemetry'), apiJson('/api/brain/funnel')]);
    if (!t.ok) { host.textContent = 'PG error: ' + (t.error || 'unknown'); return; }
    const tot = t.totals || {};
    const drops = (t.drop_reasons || []).slice(0, 5).map(d => d.code + ':' + d.cnt).join(' · ');
    const topRows = (t.modules || []).slice(0, 10).map(r =>
      '<div class="row"><div class="row-left"><span>' + r.module_key + '</span>'
      + '<span class="meta">crest=' + (r.avg_crest ?? '-') + ' · drift=' + (r.avg_drift ?? '-') + '</span></div>'
      + '<span class="meta">n=' + r.samples + ' · r=' + (r.avg_reward ?? '-') + '</span></div>'
    ).join('');
    const seeds = (t.seeds || []).slice(-3).map(s => s.preset_id || s.module_key || JSON.stringify(s).slice(0, 40)).join(' · ');
    host.innerHTML =
      '<div class="meta" style="margin-bottom:4px">rows=' + (tot.telemetry_rows ?? 0)
      + ' · outbox=' + (tot.outbox_rows ?? 0) + ' · runs=' + (tot.audit_runs ?? 0) + '</div>'
      + (drops ? '<div class="meta" style="margin-bottom:4px;color:#fca5a5">drops: ' + drops + '</div>' : '')
      + (seeds ? '<div class="meta" style="margin-bottom:6px">seeds: ' + seeds + '</div>' : '')
      + topRows;
    await loadBrainContracts();
  } catch (e) { showErr('loadBrainTelemetry', e); }
};

document.addEventListener('DOMContentLoaded', () => {
  setTimeout(() => { window.loadBrainTelemetry(); }, 400);
});

(() => {
  if (window.__synapsDspAuditBound) return;
  window.__synapsDspAuditBound = true;
  const host = document.getElementById("dsp-audit");
  if (!host) return;
  async function loadDspAudit(mode = "all") {
    const res = await fetch(`/api/dsp-audit?filter_mode=${encodeURIComponent(mode)}`);
    const data = await res.json();
    const srcEl = document.getElementById("dsp-audit-source");
    const cntEl = document.getElementById("dsp-audit-counts");
    const tbody = document.getElementById("dsp-audit-rows");
    if (srcEl) srcEl.textContent = data.source || "unknown";
    const c = data.counts || {};
    if (cntEl) {
      cntEl.textContent = `${c.present_bundles}/${c.registry_keys} bundles · ${c.missing_non_banned} missing · ${c.extra_on_disk} extra · ${c.quarantined} quarantined · pg=${c.neuro_runs_sampled}`;
    }
    if (tbody) {
      tbody.innerHTML = (data.items || []).map(it => `
        <tr>
          <td>${it.bundle_key}</td>
          <td><code>${(it.sha256 || "").slice(0, 8)}</code></td>
          <td>${it.quarantined ? "QUARANTINED" : it.status}</td>
          <td>${it.drift_state}</td>
          <td style="text-align:right;">${it.rms ?? "-"}</td>
          <td style="text-align:right;">${it.crest_db ?? "-"}</td>
          <td>${it.best_seed !== null && it.best_seed !== undefined ? `${it.best_seed} (${it.best_score})` : "-"}</td>
          <td>${it.quarantine_reason || ""}</td>
        </tr>
      `).join("");
    }
  }
  host.querySelectorAll(".filters button").forEach(btn => {
    btn.addEventListener("click", () => loadDspAudit(btn.dataset.filter || "all"));
  });
  loadDspAudit("all");
})();

(() => {
  if (window.__synapsDspAuditBound) return;
  window.__synapsDspAuditBound = true;
  const host = document.getElementById("dsp-audit");
  if (!host) return;
  const esc = (v) => String(v ?? "").replace(/[&<>"']/g, (c) => ({ "&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;" }[c]));
  const fmt = (v, n = 4) => (typeof v === "number" && Number.isFinite(v)) ? v.toFixed(n) : "-";
  async function loadDspAudit(mode = "all") {
    host.querySelectorAll(".filters button").forEach((b) => {
      b.classList.toggle("is-active", (b.dataset.filter || "all") === mode);
    });
    const res = await fetch(`/api/dsp-audit?filter_mode=${encodeURIComponent(mode)}`);
    const data = await res.json();
    const srcEl = document.getElementById("dsp-audit-source");
    const cntEl = document.getElementById("dsp-audit-counts");
    const dotEl = document.getElementById("dsp-audit-dot");
    const tbody = document.getElementById("dsp-audit-rows");
    if (srcEl) {
      srcEl.textContent = data.source || "unknown";
      srcEl.className = "tag " + (data.source === "pg" ? "ok" : "run");
    }
    const c = data.counts || {};
    if (dotEl) {
      dotEl.className = "dot " + ((c.quarantined || 0) > 0 ? "off" : "ok");
    }
    if (cntEl) {
      cntEl.textContent = `${c.present_bundles ?? 0}/${c.registry_keys ?? 0} bundles · ${c.missing_non_banned ?? 0} missing · ${c.extra_on_disk ?? 0} extra · ${c.quarantined ?? 0} q · pg=${c.neuro_runs_sampled ?? 0}`;
    }
    if (!tbody) return;
    tbody.innerHTML = (data.items || []).map((it) => {
      const st = it.quarantined ? "QUARANTINED" : (it.status || "-");
      const stCls = it.quarantined ? "st-err" : (st === "ok" ? "st-ok" : "st-warn");
      const best = (it.best_seed !== null && it.best_seed !== undefined && it.best_score !== null && it.best_score !== undefined)
        ? `${esc(it.best_seed)} · ${fmt(it.best_score, 3)}`
        : "—";
      return `<tr>
        <td title="${esc(it.bundle_key)}">${esc(it.bundle_key)}</td>
        <td class="sha">${esc((it.sha256 || "").slice(0, 8) || "-")}</td>
        <td class="${stCls}">${esc(st)}</td>
        <td style="color:var(--muted);">${esc(it.drift_state || "-")}</td>
        <td class="num">${fmt(it.rms, 3)}</td>
        <td class="num">${fmt(it.crest_db, 1)}</td>
        <td style="color:var(--muted);">${best}</td>
        <td class="st-warn" title="${esc(it.quarantine_reason || "")}">${esc(it.quarantine_reason || "")}</td>
      </tr>`;
    }).join("");
  }
  host.querySelectorAll(".filters button").forEach((btn) => {
    btn.addEventListener("click", () => loadDspAudit(btn.dataset.filter || "all"));
  });
  loadDspAudit("all");
})();

(() => {
  const host = document.getElementById("dsp-audit");
  const sweepBtn = document.getElementById("dsp-audit-sweep-top");
  if (!host || !sweepBtn || sweepBtn.dataset.bound) return;
  sweepBtn.dataset.bound = "1";

  let activeMode = "all";
  host.querySelectorAll(".filters button[data-filter]").forEach((btn) => {
    btn.addEventListener("click", () => { activeMode = btn.dataset.filter || "all"; });
  });

  async function waitJob(jobId) {
    for (let i = 0; i < 60; i++) {
      await new Promise((r) => setTimeout(r, 1500));
      const res = await fetch("/api/jobs");
      if (!res.ok) continue;
      const data = await res.json();
      const jobs = Array.isArray(data) ? data : (data.jobs || []);
      const job = jobs.find((j) => j && j.id === jobId);
      if (!job || (job.status && job.status !== "queued" && job.status !== "running")) return job;
    }
    return null;
  }

  sweepBtn.addEventListener("click", async () => {
    const orig = sweepBtn.textContent;
    sweepBtn.disabled = true;
    sweepBtn.textContent = "Sweeping…";
    try {
      const res = await fetch("/api/jobs", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "neuro_patch_sweep" }),
      });
      if (res.status === 409) {
        sweepBtn.textContent = "Busy (409)";
        return;
      }
      if (!res.ok) {
        sweepBtn.textContent = `Err ${res.status}`;
        return;
      }
      const created = await res.json();
      if (created && created.id) await waitJob(created.id);
      const auditRes = await fetch(`/api/dsp-audit?filter_mode=${encodeURIComponent(activeMode)}`);
      if (auditRes.ok) {
        host.querySelector(`.filters button[data-filter="${activeMode}"]`)?.click();
      }
    } finally {
      setTimeout(() => {
        sweepBtn.disabled = false;
        sweepBtn.textContent = orig;
      }, 1200);
    }
  });
})();
