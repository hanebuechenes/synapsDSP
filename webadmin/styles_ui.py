from __future__ import annotations

from fastapi import APIRouter
from fastapi.responses import HTMLResponse

router = APIRouter(tags=["styles-ui"])

STYLES_EDITOR_HTML = """<!doctype html>
<html lang="de">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>synapsDSP – Stile-Editor</title>
  <style>
    :root {
      --bg: #090c10; --panel: #11161d; --panel-2: #161d27; --border: #263140;
      --text: #e6edf3; --muted: #8b9bb0; --accent: #2dd4bf; --accent-2: #38bdf8;
      --warn: #f59e0b; --danger: #ef4444; --ok: #4ade80;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0; font-family: ui-sans-serif, system-ui, -apple-system, sans-serif;
      background: var(--bg); color: var(--text);
    }
    header {
      display: flex; align-items: center; justify-content: space-between; gap: 12px;
      padding: 12px 18px; border-bottom: 1px solid var(--border); background: var(--panel);
      position: sticky; top: 0; z-index: 10;
    }
    .brand { display: flex; align-items: center; gap: 10px; font-weight: 600; }
    .dot { width: 10px; height: 10px; border-radius: 50%; background: var(--accent); }
    .toolbar { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
    button, input, select, textarea {
      background: var(--panel-2); color: var(--text); border: 1px solid var(--border);
      border-radius: 6px; padding: 6px 10px; font-size: 13px;
    }
    button { cursor: pointer; font-weight: 500; }
    button:hover { border-color: var(--accent); }
    button.primary { background: rgba(45,212,191,.16); border-color: var(--accent); color: #99f6e4; }
    button.warn { background: rgba(245,158,11,.15); border-color: var(--warn); color: #fde68a; }
    button.ok { background: rgba(74,222,128,.15); border-color: var(--ok); color: #bbf7d0; }
    button:disabled { opacity: .45; cursor: not-allowed; }
    .grid {
      display: grid; grid-template-columns: 310px minmax(360px, 1fr) 360px;
      gap: 12px; padding: 12px; min-height: calc(100vh - 58px);
    }
    @media (max-width: 1180px) { .grid { grid-template-columns: 1fr; } }
    .card {
      background: var(--panel); border: 1px solid var(--border); border-radius: 8px;
      padding: 12px; display: flex; flex-direction: column; gap: 10px; min-height: 0;
    }
    .list { display: flex; flex-direction: column; gap: 6px; overflow: auto; max-height: calc(100vh - 175px); }
    .item {
      display: flex; align-items: center; justify-content: space-between; gap: 8px;
      padding: 8px 10px; border: 1px solid var(--border); border-radius: 6px;
      background: var(--panel-2); cursor: pointer;
    }
    .item.active { border-color: var(--accent-2); outline: 1px solid rgba(56,189,248,.35); }
    .item.quarantined { opacity: .62; border-style: dashed; border-color: var(--danger); }
    .rank { font-family: ui-monospace, monospace; font-size: 11px; color: var(--muted); min-width: 28px; }
    .swatch { width: 10px; height: 10px; border-radius: 2px; flex: 0 0 auto; }
    .badge {
      font-size: 11px; padding: 2px 6px; border-radius: 999px;
      border: 1px solid var(--border); color: var(--muted);
    }
    .badge.q { border-color: var(--danger); color: #fca5a5; background: rgba(239,68,68,.12); }
    .row-actions { display: flex; gap: 4px; }
    .row-actions button { padding: 2px 6px; font-size: 12px; }
    label { display: flex; flex-direction: column; gap: 4px; font-size: 12px; color: var(--muted); }
    .two { display: grid; grid-template-columns: 1fr 1fr; gap: 8px; }
    textarea.mono, pre {
      font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px;
      line-height: 1.45; background: var(--bg); border: 1px solid var(--border);
      border-radius: 6px; padding: 10px; color: var(--text); margin: 0;
    }
    textarea.mono { min-height: 220px; resize: vertical; }
    pre { overflow: auto; max-height: 360px; white-space: pre-wrap; word-break: break-word; }
    .banner {
      padding: 8px 10px; border-radius: 6px; font-size: 12px;
      border: 1px solid var(--border); background: var(--panel-2);
    }
    .banner.warn { border-color: var(--warn); color: #fde68a; background: rgba(245,158,11,.12); }
    .banner.err { border-color: var(--danger); color: #fca5a5; background: rgba(239,68,68,.12); }
    .banner.ok { border-color: var(--ok); color: #bbf7d0; background: rgba(74,222,128,.12); }
    .kpis { display: grid; grid-template-columns: repeat(2, 1fr); gap: 8px; }
    .kpi { background: var(--panel-2); border: 1px solid var(--border); border-radius: 6px; padding: 8px; }
    .kpi .v { font-size: 18px; font-weight: 700; font-family: ui-monospace, monospace; }
    .kpi .l { font-size: 11px; color: var(--muted); }
    .chips { display: flex; flex-wrap: wrap; gap: 6px; }
    .chip { font-size: 11px; padding: 3px 7px; border-radius: 4px; background: var(--panel-2); border: 1px solid var(--border); }
    #toast { font-size: 12px; color: var(--accent); min-height: 18px; }
  </style>
</head>
<body>
  <header>
    <div class="brand">
      <span class="dot"></span>
      <span>synapsDSP Stile-Editor</span>
      <span id="meta" class="badge">lade…</span>
    </div>
    <div class="toolbar">
      <a href="/" style="color:var(--accent-2);text-decoration:none;font-size:13px;">← Webadmin</a>
      <button id="btn-save-order" class="primary" disabled>Rank speichern</button>
      <button id="btn-reload">Neu laden</button>
    </div>
  </header>

  <main class="grid">
    <section class="card">
      <div class="two">
        <input id="filter-q" type="search" placeholder="Filter (id / label)…" />
        <select id="filter-state">
          <option value="all">Alle</option>
          <option value="active">Nur aktiv</option>
          <option value="quarantined">Nur Quarantäne</option>
        </select>
      </div>
      <div id="style-list" class="list"></div>
    </section>

    <section class="card">
      <div style="display:flex;justify-content:space-between;align-items:center;gap:8px;">
        <h3 id="editor-title" style="margin:0;font-size:15px;">Kein Stil gewählt</h3>
        <span id="editor-q-badge" class="badge" style="display:none;"></span>
      </div>
      <div class="two">
        <label>Label <input id="f-label" type="text" /></label>
        <label>Weight (0–10) <input id="f-weight" type="number" step="0.05" min="0" max="10" /></label>
      </div>
      <label>Roles (kommagetrennt) <input id="f-roles" type="text" placeholder="synth, dub_chord, effect" /></label>
      <label>Notes <input id="f-notes" type="text" /></label>
      <label>Params (JSON) <textarea id="f-params" class="mono"></textarea></label>
      <div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;">
        <button id="btn-save" class="primary">Speichern (PUT)</button>
        <input id="f-q-reason" type="text" placeholder="Quarantäne-Grund…" style="flex:1;min-width:160px;" />
        <button id="btn-quarantine" class="warn">Quarantäne</button>
        <span id="toast"></span>
      </div>
    </section>

    <section class="card">
      <div style="display:flex;justify-content:space-between;align-items:center;gap:8px;">
        <h3 style="margin:0;font-size:15px;">Dry-Run</h3>
        <div style="display:flex;gap:6px;align-items:center;">
          <input id="f-seed" type="number" value="42" style="width:76px;" title="Seed" />
          <button id="btn-dry-run" class="ok">Dry-Run starten</button>
        </div>
      </div>
      <div id="dry-warnings"></div>
      <div class="kpis">
        <div class="kpi"><div class="v" id="k-active">–</div><div class="l">Aktive Contracts</div></div>
        <div class="kpi"><div class="v" id="k-inactive">–</div><div class="l">Inaktive Contracts</div></div>
        <div class="kpi"><div class="v" id="k-fx">–</div><div class="l">fx_chains Fallback</div></div>
        <div class="kpi"><div class="v" id="k-nopreset">–</div><div class="l">Ohne Preset</div></div>
      </div>
      <div id="dry-modules" class="chips"></div>
      <pre id="dry-raw">Noch kein Dry-Run ausgeführt.</pre>
    </section>
  </main>

  <script>
    const state = { styles: [], orderDirty: false, selectedId: null, quarantineCount: 0 };
    const $ = (id) => document.getElementById(id);

    function toast(msg, err = false) {
      const el = $("toast");
      el.textContent = msg;
      el.style.color = err ? "var(--danger)" : "var(--accent)";
    }

    async function api(path, opts = {}) {
      const res = await fetch(path, {
        headers: { "Content-Type": "application/json" },
        ...opts,
      });
      if (!res.ok) throw new Error(`${res.status} ${await res.text()}`);
      return res.json();
    }

    function filteredStyles() {
      const q = $("filter-q").value.trim().toLowerCase();
      const mode = $("filter-state").value;
      return state.styles.filter((s) => {
        if (mode === "active" && s.quarantined) return false;
        if (mode === "quarantined" && !s.quarantined) return false;
        if (!q) return true;
        return s.id.toLowerCase().includes(q) || (s.label || "").toLowerCase().includes(q);
      });
    }

    function renderList() {
      const box = $("style-list");
      box.innerHTML = "";
      const rows = filteredStyles();
      rows.forEach((s) => {
        const idx = state.styles.findIndex((x) => x.id === s.id);
        const div = document.createElement("div");
        div.className = `item ${s.id === state.selectedId ? "active" : ""} ${s.quarantined ? "quarantined" : ""}`;
        div.draggable = true;
        div.innerHTML = `
          <div style="display:flex;align-items:center;gap:8px;min-width:0;">
            <span class="rank">#${idx + 1}</span>
            <span class="swatch" style="background:${s.color_tag || "#2dd4bf"}"></span>
            <div style="min-width:0;">
              <div style="font-size:13px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;">${s.label || s.id}</div>
              <div style="font-size:11px;color:var(--muted);">${s.id}</div>
            </div>
          </div>
          <div style="display:flex;align-items:center;gap:6px;">
            ${s.quarantined ? '<span class="badge q">Q</span>' : ""}
            <div class="row-actions">
              <button type="button" data-move="-1" title="Hoch">↑</button>
              <button type="button" data-move="1" title="Runter">↓</button>
            </div>
          </div>`;
        div.addEventListener("click", () => selectStyle(s.id));
        div.querySelectorAll("[data-move]").forEach((btn) => {
          btn.addEventListener("click", (ev) => {
            ev.stopPropagation();
            moveStyle(s.id, Number(btn.dataset.move));
          });
        });
        div.addEventListener("dragstart", (ev) => ev.dataTransfer.setData("text/plain", s.id));
        div.addEventListener("dragover", (ev) => ev.preventDefault());
        div.addEventListener("drop", (ev) => {
          ev.preventDefault();
          const fromId = ev.dataTransfer.getData("text/plain");
          if (!fromId || fromId === s.id) return;
          const fromIdx = state.styles.findIndex((x) => x.id === fromId);
          const toIdx = state.styles.findIndex((x) => x.id === s.id);
          if (fromIdx < 0 || toIdx < 0) return;
          const [moved] = state.styles.splice(fromIdx, 1);
          state.styles.splice(toIdx, 0, moved);
          state.orderDirty = true;
          $("btn-save-order").disabled = false;
          renderList();
        });
        box.appendChild(div);
      });
    }

    function moveStyle(id, delta) {
      const i = state.styles.findIndex((x) => x.id === id);
      const j = i + delta;
      if (i < 0 || j < 0 || j >= state.styles.length) return;
      const [item] = state.styles.splice(i, 1);
      state.styles.splice(j, 0, item);
      state.orderDirty = true;
      $("btn-save-order").disabled = false;
      renderList();
    }

    function selectStyle(id) {
      const s = state.styles.find((x) => x.id === id);
      if (!s) return;
      state.selectedId = id;
      $("editor-title").textContent = `${s.label || s.id} (${s.id})`;
      $("f-label").value = s.label || "";
      $("f-weight").value = s.weight ?? 1.0;
      $("f-roles").value = (s.roles || []).join(", ");
      $("f-notes").value = s.notes || "";
      $("f-params").value = JSON.stringify(s.params || {}, null, 2);
      $("f-q-reason").value = (s.quarantine && s.quarantine.reason) || "";
      const qb = $("editor-q-badge");
      if (s.quarantined) {
        qb.style.display = "inline-block";
        qb.className = "badge q";
        qb.textContent = "QUARANTÄNE";
        $("btn-quarantine").textContent = "Freigeben";
        $("btn-quarantine").className = "ok";
      } else {
        qb.style.display = "none";
        $("btn-quarantine").textContent = "In Quarantäne";
        $("btn-quarantine").className = "warn";
      }
      renderList();
    }

    async function loadStyles(keepId = null) {
      const data = await api("/api/styles?include_quarantined=true");
      state.styles = data.styles || [];
      state.quarantineCount = data.quarantine_count || 0;
      state.orderDirty = false;
      $("btn-save-order").disabled = true;
      $("meta").textContent = `${state.styles.length} Stile · ${state.quarantineCount} Quarantäne`;
      const target = keepId || state.selectedId || (state.styles[0] && state.styles[0].id);
      renderList();
      if (target) selectStyle(target);
    }

    async function saveStyle() {
      const id = state.selectedId;
      if (!id) return;
      let params;
      try {
        params = JSON.parse($("f-params").value || "{}");
      } catch (e) {
        toast("Ungültiges JSON in Params", true);
        return;
      }
      const roles = $("f-roles").value.split(",").map((r) => r.trim()).filter(Boolean);
      await api(`/api/styles/${encodeURIComponent(id)}`, {
        method: "PUT",
        body: JSON.stringify({
          label: $("f-label").value.trim(),
          weight: Number($("f-weight").value),
          roles,
          notes: $("f-notes").value,
          params,
        }),
      });
      toast("Gespeichert");
      await loadStyles(id);
    }

    async function saveOrder() {
      const ordered_ids = state.styles.map((s) => s.id);
      await api("/api/styles/reorder", {
        method: "POST",
        body: JSON.stringify({ ordered_ids }),
      });
      toast("Rank-Reihenfolge gespeichert");
      await loadStyles(state.selectedId);
    }

    async function toggleQuarantine() {
      const id = state.selectedId;
      const s = state.styles.find((x) => x.id === id);
      if (!s) return;
      const nextQ = !s.quarantined;
      await api(`/api/styles/${encodeURIComponent(id)}/quarantine`, {
        method: "POST",
        body: JSON.stringify({ quarantined: nextQ, reason: $("f-q-reason").value.trim() }),
      });
      toast(nextQ ? "In Quarantäne verschoben" : "Freigegeben");
      await loadStyles(id);
    }

    async function runDryRun() {
      const id = state.selectedId;
      if (!id) return;
      const seed = Number($("f-seed").value || 42);
      const res = await api(`/api/styles/${encodeURIComponent(id)}/dry-run`, {
        method: "POST",
        body: JSON.stringify({ seed, module_limit: 40 }),
      });
      $("k-active").textContent = res.matched_active_count ?? "–";
      $("k-inactive").textContent = res.matched_inactive_count ?? "–";
      $("k-fx").textContent = res.fx_fallback_count ?? "–";
      $("k-nopreset").textContent = res.no_preset_active_count ?? "–";

      const wb = $("dry-warnings");
      wb.innerHTML = "";
      (res.warnings || []).forEach((w) => {
        const d = document.createElement("div");
        d.className = "banner warn";
        d.textContent = w;
        wb.appendChild(d);
      });

      const mb = $("dry-modules");
      mb.innerHTML = "";
      (res.matched_active_modules || []).slice(0, 24).forEach((m) => {
        const c = document.createElement("span");
        c.className = "chip";
        c.textContent = m;
        mb.appendChild(c);
      });

      $("dry-raw").textContent = JSON.stringify(res, null, 2);
      toast("Dry-Run fertig");
    }

    $("btn-reload").addEventListener("click", () => loadStyles().catch((e) => toast(e.message, true)));
    $("btn-save").addEventListener("click", () => saveStyle().catch((e) => toast(e.message, true)));
    $("btn-save-order").addEventListener("click", () => saveOrder().catch((e) => toast(e.message, true)));
    $("btn-quarantine").addEventListener("click", () => toggleQuarantine().catch((e) => toast(e.message, true)));
    $("btn-dry-run").addEventListener("click", () => runDryRun().catch((e) => toast(e.message, true)));
    $("filter-q").addEventListener("input", renderList);
    $("filter-state").addEventListener("change", renderList);

    loadStyles().catch((e) => {
      $("dry-raw").textContent = e.message;
      toast("Ladefehler", true);
    });
  </script>
</body>
</html>
"""


@router.get("/styles", response_class=HTMLResponse)
def styles_editor_page() -> HTMLResponse:
    return HTMLResponse(content=STYLES_EDITOR_HTML)
