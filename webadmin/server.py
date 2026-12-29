import json
import os
import re
import socket
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path
from typing import Any

from fastapi import FastAPI, HTTPException, Query
from fastapi.staticfiles import StaticFiles
from fastapi.responses import HTMLResponse, JSONResponse, Response
from pydantic import BaseModel

from webadmin.styles_api import configure_style_providers, router as styles_router
from webadmin.styles_ui import router as styles_ui_router
from webadmin.tester_ui import router as tester_ui_router

DSP_ROOT = Path(os.environ.get("SYNAPS_DSP_ROOT", "/opt/synapsDSP"))
BRAIN_ROOT = Path("/opt/synapsBrain")
BRAIN_PY = BRAIN_ROOT / ".venv" / "bin" / "python"
JOBS_DIR = DSP_ROOT / "reports" / "jobs"
JOBS_DIR.mkdir(parents=True, exist_ok=True)

PG_DSN = os.environ.get(
    "SYNAPS_PG_DSN",
    "dbname=synaps_brain user=synaps_brain host=/var/run/postgresql",
)

MANAGED_UNITS = (
    "synapsbrain-dsp-audit.service",
    "synapsneuro-sweep.service",
    "synapsneuro-sweep.timer",
    "synapsneuro-renderer.service",
    "synapsneuro-audio-stream.service",
    "synaps-binaural-admin.service",
    "synapsdsp-admin.service",
)

PY_RUNNER = str(BRAIN_PY if BRAIN_PY.is_file() else Path(sys.executable))

ALLOWED_ACTIONS: dict[str, list[str]] = {
    "dc_audit_16k": [
        sys.executable, "tools/dc_audit.py",
        "--frames", "16384", "--checkpoints", "1", "--timeout", "10",
        "--json-out", "reports/dc_audit_16k_web.json",
    ],
    "dc_audit_1k": [
        sys.executable, "tools/dc_audit.py",
        "--frames", "1024", "--checkpoints", "1", "--timeout", "5",
        "--json-out", "reports/dc_audit_latest.json",
    ],
    "stress_test": [sys.executable, "tools/stress_test_modules.py"],
    "sync_so": ["bash", "scripts/sync_so_from_audio.sh"],
    "neuro_patch_sweep": [
        "/opt/synapsNEURO/tools/sweep_and_export.sh",
    ],
    "brain_dsp_audit_once": ["systemctl", "start", "--no-block", "synapsbrain-dsp-audit.service"],
    "db_checkpoint": ["psql", PG_DSN, "-c", "VACUUM (ANALYZE) dsp_audit.neuro_telemetry, dsp_audit.presets;"],
    "stale_runs_abort": ["psql", PG_DSN, "-c", "UPDATE dsp_audit.audit_runs SET status='aborted', finished_at=COALESCE(finished_at, now()) WHERE status='running' AND started_at < now() - interval '60 minutes';"],
    "sync_brain_presets_dry": [
        PY_RUNNER, str(BRAIN_ROOT / "scripts" / "sync_brain_to_dsp_repo.py"),
        "--dsp-root", str(DSP_ROOT), "--dry-run",
    ],
    "sync_brain_presets": [
        PY_RUNNER, str(BRAIN_ROOT / "scripts" / "sync_brain_to_dsp_repo.py"),
        "--dsp-root", str(DSP_ROOT), "--only-promoted",
    ],
    "export_curated_dry": [
        PY_RUNNER, str(BRAIN_ROOT / "scripts" / "export_curated_presets.py"),
        "--per-module", "50", "--min-score", "0.90", "--dry-run",
    ],
}

LOCK = threading.Lock()
ACTIVE_JOB: dict[str, Any] | None = None


app = FastAPI(title="synapsDSP Webadmin", version="0.4.0")
app.mount("/static", StaticFiles(directory=str(DSP_ROOT / "webadmin" / "static")), name="static")


class JobRequest(BaseModel):
    action: str


class UnitRequest(BaseModel):
    unit: str
    action: str  # start | stop | restart | disable


class RenderRequest(BaseModel):
    module: str
    pattern_json: str
    wav_out: str


def _job_path(job_id: str) -> Path:
    return JOBS_DIR / f"{job_id}.json"


def _run_cmd(cmd: list[str], timeout: int = 900) -> tuple[int, str, str]:
    env = os.environ.copy()
    env.setdefault("SYNAPS_PG_DSN", PG_DSN)
    env.setdefault("SYNAPSBRAIN_PG_DSN", PG_DSN)
    env.setdefault("PYTHONPATH", str(BRAIN_ROOT))
    proc = subprocess.run(
        cmd,
        cwd=str(DSP_ROOT),
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout[-4000:], proc.stderr[-4000:]


def _run_job(job_id: str, cmd: list[str]) -> None:
    global ACTIVE_JOB
    record = json.loads(_job_path(job_id).read_text(encoding="utf-8"))
    record["status"] = "running"
    record["started_at"] = time.time()
    _job_path(job_id).write_text(json.dumps(record, indent=2), encoding="utf-8")

    try:
        rc, out, err = _run_cmd(cmd)
        record["returncode"] = rc
        record["stdout_tail"] = out
        record["stderr_tail"] = err
        record["status"] = "completed" if rc == 0 else "failed"
    except Exception as exc:
        record["status"] = "failed"
        record["stderr_tail"] = str(exc)
    finally:
        record["finished_at"] = time.time()
        _job_path(job_id).write_text(json.dumps(record, indent=2), encoding="utf-8")
        with LOCK:
            ACTIVE_JOB = None


def _unit_info(unit: str, lines: int = 12) -> dict[str, Any]:
    active = subprocess.run(["systemctl", "is-active", unit], capture_output=True, text=True).stdout.strip()
    enabled = subprocess.run(["systemctl", "is-enabled", unit], capture_output=True, text=True).stdout.strip()
    logs = subprocess.run(
        ["journalctl", "-u", unit, "-n", str(lines), "--no-pager"],
        capture_output=True, text=True,
    ).stdout[-4000:]
    return {"unit": unit, "active": active, "enabled": enabled, "logs_tail": logs}


def _tcp_probe(host: str, port: int) -> bool:
    try:
        with socket.create_connection((host, port), timeout=0.35):
            return True
    except OSError:
        return False


ENTRY_RE = re.compile(
    r'\{\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*([0-9.]+)\s*\}'
)



def _psql_json(sql: str) -> list[dict[str, Any]]:
    wrapped = f"SELECT COALESCE(json_agg(t), '[]'::json)::text FROM ({sql}) t;"
    cmd = ["psql", PG_DSN, "-t", "-A", "-c", wrapped]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or "psql query failed")
    raw = proc.stdout.strip()
    return json.loads(raw) if raw else []

def _load_promoted_entries() -> list[dict[str, Any]]:
    hdr = DSP_ROOT / "src" / "presets" / "brain_promoted_registry.h"
    if not hdr.is_file():
        return []
    text = hdr.read_text(encoding="utf-8", errors="replace")
    out: list[dict[str, Any]] = []
    for m in ENTRY_RE.finditer(text):
        out.append({
            "preset_id": m.group(1),
            "module_key": m.group(2),
            "kernel_build_tag": m.group(3),
            "role": m.group(4),
            "style": m.group(5),
            "preset_path": m.group(6),
            "sha256": m.group(7)[:12],
            "composite_score": float(m.group(8)),
        })
    seen = {e["module_key"] for e in out}
    fx_dir = DSP_ROOT / "presets" / "fx_chains"
    if fx_dir.is_dir():
        for jf in sorted(fx_dir.glob("*.json")):
            mod_key = jf.name.split(".synapsdsp", 1)[0]
            if mod_key in seen:
                continue
            seen.add(mod_key)
            out.append({
                "preset_id": jf.stem,
                "module_key": mod_key,
                "kernel_build_tag": "fx_chain",
                "role": "effect",
                "style": "fx_chains",
                "preset_path": str(jf.relative_to(DSP_ROOT)),
                "sha256": "",
                "composite_score": 0.0,
            })
    return out


@app.get("/favicon.ico")
def favicon() -> Response:
    svg = (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">'
        '<rect width="32" height="32" rx="6" fill="#090c10"/>'
        '<circle cx="16" cy="16" r="8" fill="none" stroke="#4ade80" stroke-width="2.5"/>'
        '<circle cx="16" cy="16" r="3" fill="#38bdf8"/>'
        '</svg>'
    )
    return Response(content=svg, media_type="image/svg+xml")


@app.get("/api/health")
def health() -> dict[str, Any]:
    mod_dirs = sorted((DSP_ROOT / "modules").glob("*.synapsdsp"))
    so_count = sum(1 for _ in (DSP_ROOT / "modules").rglob("*.so"))
    promoted_dir = DSP_ROOT / "presets" / "brain_promoted"
    promoted_files = sum(1 for _ in promoted_dir.rglob("*.json")) if promoted_dir.is_dir() else 0
    return {
        "ok": True,
        "dsp_root": str(DSP_ROOT),
        "modules_total": len(mod_dirs),
        "so_total": so_count,
        "promoted_preset_files": promoted_files,
        "active_job": ACTIVE_JOB,
    }


@app.get("/api/probes")
def probes() -> dict[str, Any]:
    pg_sock = Path("/var/run/postgresql/.s.PGSQL.5432").exists()
    items = [
        {"name": "synapsDSP Admin", "proto": "TCP 8099", "ok": _tcp_probe("127.0.0.1", 8099)},
        {"name": "synapsBINAURAL Admin", "proto": "TCP 8096", "ok": _tcp_probe("127.0.0.1", 8096)},
        {"name": "synapsNEURO Stream", "proto": "TCP 8097", "ok": _tcp_probe("127.0.0.1", 8097)},
        {"name": "PostgreSQL Socket", "proto": "PG 5432", "ok": pg_sock},
    ]
    return {"probes": items}


@app.get("/api/modules")
def modules() -> dict[str, Any]:
    rows = []
    for d in sorted((DSP_ROOT / "modules").glob("*.synapsdsp")):
        name = d.name[: -len(".synapsdsp")]
        has_src = (DSP_ROOT / "src" / "modules" / name).is_dir()
        so_files = [str(p.relative_to(DSP_ROOT)) for p in d.rglob("*.so")]
        presets = sorted((d / "presets").glob("*.json")) if (d / "presets").is_dir() else []
        rows.append({
            "name": name,
            "has_src": has_src,
            "so_count": len(so_files),
            "so_files": so_files,
            "preset_count": len(presets),
        })
    return {"count": len(rows), "modules": rows}


@app.get("/api/presets/promoted")
def presets_promoted(
    module: str | None = Query(default=None),
    min_score: float = Query(default=0.0),
    limit: int = Query(default=120, ge=1, le=2000),
) -> dict[str, Any]:
    entries = _load_promoted_entries()
    by_module: dict[str, int] = {}
    for e in entries:
        by_module[e["module_key"]] = by_module.get(e["module_key"], 0) + 1
    filtered = [
        e for e in entries
        if e["composite_score"] >= min_score
        and (not module or module.lower() in e["module_key"].lower() or module.lower() in e["preset_id"].lower())
    ]
    return {
        "total_in_registry": len(entries),
        "filtered_count": len(filtered),
        "modules_with_promoted": len(by_module),
        "top_modules": sorted(by_module.items(), key=lambda x: -x[1])[:40],
        "entries": filtered[:limit],
    }


@app.get("/api/presets/file")
def preset_file(rel_path: str = Query(...)) -> JSONResponse:
    target = (DSP_ROOT / rel_path).resolve()
    allowed_roots = (
        (DSP_ROOT / "presets").resolve(),
        (DSP_ROOT / "modules").resolve(),
    )
    if not any(target == r or r in target.parents for r in allowed_roots):
        raise HTTPException(status_code=403, detail="Path outside allowed preset directories")
    if not target.is_file() or target.suffix != ".json":
        raise HTTPException(status_code=404, detail="Preset JSON not found")
    return JSONResponse(json.loads(target.read_text(encoding="utf-8")))


@app.get("/api/units")
def units_status(unit: str | None = None, lines: int = 80) -> dict[str, Any]:
    if unit:
        if unit not in MANAGED_UNITS:
            raise HTTPException(status_code=400, detail="Unit not managed")
        return {"units": [_unit_info(unit, lines=lines)]}
    return {"units": [_unit_info(u, lines=12) for u in MANAGED_UNITS]}


@app.post("/api/units")
def unit_control(req: UnitRequest) -> dict[str, Any]:
    if req.unit not in MANAGED_UNITS:
        raise HTTPException(status_code=400, detail="Unit not managed by synapsDSP control plane")
    if req.action == "disable":
        cmd = ["systemctl", "disable", "--now", req.unit]
    elif req.action in ("start", "stop", "restart"):
        cmd = ["systemctl", req.action, req.unit]
    else:
        raise HTTPException(status_code=400, detail="Unsupported unit action")
    rc, out, err = _run_cmd(cmd, timeout=60)
    return {"returncode": rc, "stdout": out, "stderr": err, "unit": _unit_info(req.unit)}



_DROPS_CACHE: dict[str, Any] = {"ts": 0.0, "rows": []}

@app.get("/api/brain/telemetry")

def brain_telemetry() -> dict[str, Any]:
    try:
        totals = _psql_json(
            "SELECT "
            "(SELECT count(*) FROM dsp_audit.neuro_telemetry) AS telemetry_rows, "
            "(SELECT count(*) FROM dsp_audit.neuro_telemetry_outbox) AS outbox_rows, "
            "(SELECT count(*) FROM dsp_audit.presets) AS presets_rows, "
            "(SELECT count(*) FROM dsp_audit.audit_runs) AS audit_runs"
        )
        per_mod = _psql_json(
            "SELECT module_key, count(*) AS samples, "
            "round(avg(crest_db)::numeric, 2) AS avg_crest, "
            "round(avg(rms_drift)::numeric, 4) AS avg_drift, "
            "round(avg(reward)::numeric, 3) AS avg_reward "
            "FROM dsp_audit.neuro_telemetry "
            "GROUP BY module_key ORDER BY samples DESC LIMIT 40"
        )
    except Exception as exc:
        return {"ok": False, "error": str(exc), "totals": {}, "modules": [], "drop_reasons": [], "seeds": []}

    now = time.time()
    if now - float(_DROPS_CACHE.get("ts") or 0.0) > 60.0:
        try:
            rows = _psql_json(
                "SELECT code, phase, kind, count(*) AS cnt "
                "FROM dsp_audit.audit_gate_results WHERE NOT passed "
                "GROUP BY code, phase, kind ORDER BY cnt DESC LIMIT 12"
            )
            _DROPS_CACHE["ts"] = now
            _DROPS_CACHE["rows"] = rows
        except Exception:
            pass
    drops = list(_DROPS_CACHE.get("rows") or [])

    seeds_path = Path("/var/lib/synapsbrain/neuro_seeds.json")
    seeds: list[Any] = []
    if seeds_path.is_file():
        try:
            data = json.loads(seeds_path.read_text(encoding="utf-8"))
            if isinstance(data, list):
                seeds = data[-12:]
            elif isinstance(data, dict) and isinstance(data.get("seeds"), list):
                seeds = data["seeds"][-12:]
        except Exception:
            seeds = []

    return {
        "ok": True,
        "totals": totals[0] if totals else {},
        "modules": per_mod,
        "drop_reasons": drops,
        "seeds": seeds,
    }
@app.get("/api/brain/funnel")
def brain_funnel() -> dict[str, Any]:
    try:
        runs = _psql_json(
            "SELECT run_id, module_key, status, started_at "
            "FROM dsp_audit.audit_runs ORDER BY started_at DESC NULLS LAST LIMIT 25"
        )
        gates = _psql_json(
            "SELECT code AS gate_name, passed, count(*) AS cnt "
            "FROM dsp_audit.audit_gate_results GROUP BY code, passed ORDER BY cnt DESC LIMIT 30"
        )
        return {"ok": True, "runs": runs, "gates": gates}
    except Exception as exc:
        return {"ok": False, "error": str(exc), "runs": [], "gates": []}


@app.get("/api/brain/stale-runs")
def brain_stale_runs(minutes: int = Query(60, ge=1, le=10080)) -> dict[str, Any]:
    try:
        rows = _psql_json(
            f"SELECT run_id, module_key, mode, status, started_at, "
            f"round(extract(epoch from (now() - started_at)) / 60.0)::int AS age_min "
            f"FROM dsp_audit.audit_runs "
            f"WHERE status = 'running' AND started_at < now() - interval '{int(minutes)} minutes' "
            f"ORDER BY started_at ASC LIMIT 100"
        )
        return {"ok": True, "minutes": minutes, "count": len(rows), "runs": rows}
    except Exception as exc:
        return {"ok": False, "error": str(exc), "count": 0, "runs": []}


@app.get("/api/brain/contracts")
def brain_contracts(
    role: str = Query(""),
    active: str = Query(""),
    q: str = Query(""),
) -> dict[str, Any]:
    try:
        rows = _psql_json(
            "SELECT module_key, kernel_build_tag, sample_rate_hz, channels, roles, is_active, updated_at, "
            "contract_json->'gates' AS gates "
            "FROM dsp_audit.dsp_contracts ORDER BY module_key ASC LIMIT 300"
        )
        r_low = role.strip().lower()
        q_low = q.strip().lower()
        filtered = []
        for c in rows:
            roles = [str(x).lower() for x in (c.get("roles") or [])]
            is_act = bool(c.get("is_active"))
            if active == "true" and not is_act:
                continue
            if active == "false" and is_act:
                continue
            if r_low and r_low not in roles:
                continue
            if q_low and q_low not in str(c.get("module_key", "")).lower() and q_low not in str(c.get("kernel_build_tag", "")).lower():
                continue
            filtered.append(c)
        return {"ok": True, "total": len(rows), "count": len(filtered), "contracts": filtered}
    except Exception as exc:
        return {"ok": False, "error": str(exc), "total": 0, "count": 0, "contracts": []}

@app.get("/api/dsp-audit")
def api_dsp_audit(filter_mode: str = Query("all", pattern="^(all|quarantined|drift|top_score)$")) -> dict[str, Any]:
    neuro_storage = Path("/opt/synapsNEURO/storage")
    drift_fp = neuro_storage / "bundle_drift_report.json"
    quar_fp = neuro_storage / "quarantine_hashes.json"
    cand_fp = neuro_storage / "patch_gen_candidates.json"
    base_fp = neuro_storage / "baseline_96_report.json"

    def _read_json(fp: Path, default: Any) -> Any:
        try:
            if fp.exists():
                return json.loads(fp.read_text(encoding="utf-8"))
        except Exception:
            pass
        return default

    drift = _read_json(drift_fp, {})
    quar_data = _read_json(quar_fp, {})
    quar_bundles = quar_data.get("bundles") if isinstance(quar_data, dict) else {}
    if not isinstance(quar_bundles, dict):
        quar_bundles = {}
    candidates = _read_json(cand_fp, {})
    if not isinstance(candidates, dict):
        candidates = {}

    source = "pg"
    rows_by_bundle: dict[str, dict[str, Any]] = {}
    pg_rows = _psql_json(
        "SELECT DISTINCT ON (bundle) bundle, job_id, bundle_sha256, status, exit_code, "
        "duration_ms, quarantine_reason, rms, peak, crest_db, clip_ratio, nan_inf_count, created_at "
        "FROM dsp_audit.neuro_runs ORDER BY bundle, created_at DESC LIMIT 300"
    )
    if pg_rows:
        for r in pg_rows:
            b = str(r.get("bundle") or "").removesuffix(".synapsdsp")
            if b:
                rows_by_bundle[b] = {**r, "bundle_key": b}
    else:
        source = "json_fallback"
        for r in _read_json(base_fp, []):
            if isinstance(r, dict) and r.get("bundle"):
                b = str(r["bundle"]).removesuffix(".synapsdsp")
                rows_by_bundle[b] = {**r, "bundle_key": b}

    missing_set = set(drift.get("missing_non_banned") or [])
    extra_set = set(drift.get("extra_on_disk") or [])
    items: list[dict[str, Any]] = []

    all_keys = sorted(set(rows_by_bundle.keys()) | missing_set | extra_set)
    for key in all_keys:
        row = rows_by_bundle.get(key, {})
        bname = f"{key}.synapsdsp"
        q_entry = quar_bundles.get(bname)
        is_quar = isinstance(q_entry, dict) or (row.get("status") == "quarantined")
        is_drift = (key in missing_set) or (key in extra_set)
        cands = candidates.get(key) or []
        best_cand = cands[0] if (isinstance(cands, list) and cands) else None

        item = {
            "bundle_key": key,
            "bundle": bname,
            "sha256": (row.get("bundle_sha256") or (q_entry or {}).get("sha256") or ""),
            "status": row.get("status") or ("drift_missing" if key in missing_set else "unknown"),
            "quarantined": bool(is_quar),
            "drift_state": "missing" if key in missing_set else ("extra" if key in extra_set else "ok"),
            "quarantine_reason": row.get("quarantine_reason") or (q_entry or {}).get("reason"),
            "duration_ms": row.get("duration_ms"),
            "rms": row.get("rms"),
            "peak": row.get("peak"),
            "crest_db": row.get("crest_db"),
            "clip_ratio": row.get("clip_ratio"),
            "nan_inf_count": row.get("nan_inf_count"),
            "best_seed": (best_cand or {}).get("seed"),
            "best_score": (best_cand or {}).get("score"),
        }
        if filter_mode == "quarantined" and not item["quarantined"]:
            continue
        if filter_mode == "drift" and item["drift_state"] == "ok":
            continue
        if filter_mode == "top_score" and item["best_score"] is None:
            continue
        items.append(item)

    if filter_mode == "top_score":
        items.sort(key=lambda x: float(x["best_score"] or -1.0), reverse=True)

    return {
        "source": source,
        "counts": {
            "present_bundles": drift.get("present_bundles", 96),
            "registry_keys": drift.get("registry_keys", 135),
            "missing_non_banned": drift.get("missing_non_banned_count", len(missing_set)),
            "extra_on_disk": drift.get("extra_on_disk_count", len(extra_set)),
            "quarantined": len(quar_bundles),
            "neuro_runs_sampled": len(rows_by_bundle),
        },
        "items": items[:250],
    }

@app.get("/api/audit/latest")
def audit_latest() -> JSONResponse:
    for candidate in ("reports/dc_audit_16k_web.json", "reports/dc_audit_latest.json"):
        p = DSP_ROOT / candidate
        if p.is_file():
            return JSONResponse(json.loads(p.read_text(encoding="utf-8")))
    raise HTTPException(status_code=404, detail="No audit report found")


@app.get("/api/jobs")
def list_jobs() -> dict[str, Any]:
    items = [json.loads(p.read_text(encoding="utf-8")) for p in sorted(JOBS_DIR.glob("*.json"), reverse=True)[:30]]
    return {"active": ACTIVE_JOB, "jobs": items}


@app.post("/api/jobs")
def create_job(req: JobRequest) -> dict[str, Any]:
    global ACTIVE_JOB
    if req.action not in ALLOWED_ACTIONS:
        raise HTTPException(status_code=400, detail=f"Unsupported action: {req.action}")
    with LOCK:
        if ACTIVE_JOB is not None:
            raise HTTPException(status_code=409, detail="Another DSP job is already running")
        job_id = f"{int(time.time())}_{uuid.uuid4().hex[:8]}"
        record = {"id": job_id, "action": req.action, "status": "queued", "created_at": time.time()}
        _job_path(job_id).write_text(json.dumps(record, indent=2), encoding="utf-8")
        ACTIVE_JOB = record
    threading.Thread(target=_run_job, args=(job_id, ALLOWED_ACTIONS[req.action]), daemon=True).start()
    return record


@app.post("/api/render")
def render_offline(req: RenderRequest) -> dict[str, Any]:
    render_script = DSP_ROOT / "scripts" / "render_offline.py"
    if not render_script.is_file():
        raise HTTPException(status_code=404, detail="scripts/render_offline.py missing")
    rc, out, err = _run_cmd([sys.executable, str(render_script), req.module, req.pattern_json, req.wav_out], timeout=180)
    return {"returncode": rc, "stdout_tail": out, "stderr_tail": err, "wav_out": req.wav_out}


@app.get("/", response_class=HTMLResponse)
def index() -> str:
    return """<!doctype html>
<html lang="de">
<head>
  <meta charset="utf-8" />
  <title>synapsDSP Control Plane</title>
  <style>
    :root {
      --bg:#06090d; --panel:#0b1016; --panel2:#0f1620; --border:#1c2938;
      --text:#cbd5e1; --muted:#64748b; --ok:#4ade80; --warn:#f59e0b;
      --err:#f87171; --acc:#38bdf8; --vio:#a78bfa;
    }
    * { box-sizing:border-box; }
    body {
      margin:0; background:var(--bg); color:var(--text);
      font-family:ui-monospace,SFMono-Regular,Menlo,monospace; font-size:12px;
      display:flex; flex-direction:column; height:100vh; overflow:hidden;
      background-image:radial-gradient(circle at 18% 0%, rgba(56,189,248,0.09), transparent 42%),
                       radial-gradient(circle at 82% 0%, rgba(74,222,128,0.06), transparent 40%);
    }
    header {
      display:flex; justify-content:space-between; align-items:center;
      padding:6px 12px; background:var(--panel); border-bottom:1px solid var(--border);
      position:relative; overflow:hidden;
    }
    header::after {
      content:""; position:absolute; inset:0; pointer-events:none;
      background:linear-gradient(90deg, transparent, rgba(56,189,248,0.16), transparent);
      transform:translateX(-100%); animation:sweep 6s linear infinite;
    }
    @keyframes sweep { to { transform:translateX(100%); } }
    .brand { display:flex; align-items:center; gap:8px; font-weight:700; color:#e2e8f0; z-index:1; }
    .dot { width:8px; height:8px; border-radius:50%; display:inline-block; background:var(--muted); flex-shrink:0; }
    .dot.ok { background:var(--ok); box-shadow:0 0 8px rgba(74,222,128,0.65); }
    .dot.off { background:var(--err); box-shadow:0 0 8px rgba(248,113,113,0.55); }
    .dot.run { background:var(--acc); box-shadow:0 0 10px rgba(56,189,248,0.85); }
    .pulse-dot { animation:pulse 1.6s ease-in-out infinite; }
    @keyframes pulse { 0%,100% { opacity:1; transform:scale(1); } 50% { opacity:0.35; transform:scale(0.8); } }
    button, input, select {
      background:var(--panel2); color:var(--text); border:1px solid var(--border);
      border-radius:3px; padding:3px 8px; font:inherit; font-size:11px;
    }
    button { color:var(--acc); cursor:pointer; transition:border-color .15s, box-shadow .15s, transform .08s; }
    button:hover { border-color:var(--acc); box-shadow:0 0 8px rgba(56,189,248,0.22); }
    button:active { transform:translateY(1px); }
    button.warn { color:var(--warn); }
    button.danger { color:var(--err); }
    button.pulse { color:var(--ok); border-color:rgba(74,222,128,0.45); }
    .tag { font-size:10px; padding:1px 6px; border-radius:3px; border:1px solid var(--border); }
    .tag.ok { color:var(--ok); border-color:rgba(74,222,128,0.35); }
    .tag.run { color:var(--acc); border-color:rgba(56,189,248,0.5); animation:pulse 1.1s infinite; }
    .layout { display:grid; grid-template-columns: 300px 1.35fr 320px; gap:8px; padding:8px; flex:1; min-height:0; }
    .col { display:flex; flex-direction:column; gap:8px; min-height:0; }
    .panel { background:var(--panel); border:1px solid var(--border); border-radius:4px; display:flex; flex-direction:column; min-height:0; }
    .panel-hd {
      display:flex; justify-content:space-between; align-items:center;
      padding:5px 8px; border-bottom:1px solid var(--border);
      font-size:11px; font-weight:700; color:#94a3b8; text-transform:uppercase; gap:6px;
    }
    .panel-bd { padding:6px 8px; overflow:auto; flex:1; min-height:0; }
    .wf-svg { width:100%; height:98px; display:block; }
    .wf-link.on { stroke:#38bdf8; stroke-width:2; opacity:0.85; }
    .wf-link.off { stroke:#334155; stroke-width:1.5; stroke-dasharray:4 4; }
    .wf-node { cursor:pointer; }
    .wf-node rect { fill:#080d13; stroke:#27384d; stroke-width:1.4; }
    .wf-node.on rect { stroke:#4ade80; filter:drop-shadow(0 0 6px rgba(74,222,128,0.22)); }
    .wf-node.off rect { stroke:#475569; opacity:0.65; }
    .wf-node:hover rect { stroke:#38bdf8; }
    .wf-t { fill:#e2e8f0; font-size:11px; font-weight:700; }
    .wf-s { fill:#94a3b8; font-size:10px; }
    .row { display:flex; justify-content:space-between; align-items:center; padding:3px 0; border-bottom:1px solid #121a24; gap:6px; }
    .row-left { display:flex; align-items:center; gap:6px; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
    .acts { display:flex; gap:3px; flex-shrink:0; }
    .acts button { padding:1px 5px; font-size:10px; }
    .meta { color:var(--muted); font-size:10px; }
    .kv { display:grid; grid-template-columns: repeat(4, 1fr); gap:6px; margin-bottom:6px; }
    .kpi { background:#070b10; border:1px solid var(--border); padding:5px 7px; border-radius:3px; }
    .kpi .v { font-size:14px; font-weight:700; color:#e2e8f0; }
    .bar { height:3px; background:#141e2b; border-radius:2px; margin-top:4px; overflow:hidden; }
    .bar > i { display:block; height:100%; background:var(--acc); }
    .op-grid { display:grid; grid-template-columns: 1fr 1fr; gap:6px; margin-bottom:6px; }
    .op-box { background:#070b10; border:1px solid var(--border); border-radius:3px; padding:7px; }
    .op-title { font-size:10px; color:#94a3b8; text-transform:uppercase; margin-bottom:4px; font-weight:700; }
    .op-desc { font-size:10px; color:#64748b; margin-bottom:6px; line-height:1.3; }
    .btn-row { display:flex; flex-wrap:wrap; gap:4px; }
    .render-row { display:grid; grid-template-columns: 120px 1fr 150px auto; gap:4px; margin-top:4px; }
    .spark { width:120px; height:20px; display:block; }
    .score-wrap { display:flex; align-items:center; gap:5px; }
    .mini-bar { width:48px; height:4px; background:#131c28; border-radius:2px; display:inline-block; overflow:hidden; }
    .mini-bar > i { display:block; height:100%; background:linear-gradient(90deg, var(--acc), var(--ok)); }
    pre { margin:0; white-space:pre-wrap; word-break:break-word; font-size:11px; }
    .resizer { height:6px; margin:0 8px; cursor:ns-resize; display:flex; align-items:center; }
    .resizer::before { content:""; width:100%; height:2px; background:linear-gradient(90deg, transparent, var(--acc), var(--vio), transparent); opacity:0.65; }
    .logbar { height:210px; margin:0 8px 8px; }
    a { color:var(--acc); text-decoration:none; }
    a:hover { text-decoration:underline; }
    .tooltip {
      position:fixed; z-index:9999; pointer-events:none; max-width:360px;
      background:#070c12; color:#e2e8f0; border:1px solid var(--acc);
      box-shadow:0 6px 24px rgba(0,0,0,0.65); border-radius:4px;
      padding:6px 8px; font-size:11px; line-height:1.35; opacity:0; transition:opacity .12s;
    }
    .tooltip.show { opacity:1; }
  
    #dsp-audit { margin:8px 12px 10px; color-scheme:dark; }
    #dsp-audit .audit-head { display:flex; align-items:center; justify-content:space-between; gap:8px; flex-wrap:wrap; padding:6px 10px; border-bottom:1px solid var(--border); background:var(--panel2); }
    #dsp-audit .audit-meta { display:flex; align-items:center; gap:8px; flex-wrap:wrap; font-size:11px; color:var(--muted); font-variant-numeric:tabular-nums; }
    #dsp-audit .audit-title { font-size:10px; font-weight:700; letter-spacing:.08em; text-transform:uppercase; color:var(--acc); }
    #dsp-audit .filters { display:flex; gap:5px; flex-wrap:wrap; }
    #dsp-audit .filters button { padding:2px 8px; font-size:10px; border-radius:3px; background:var(--panel); border:1px solid var(--border); color:var(--text); }
    #dsp-audit .filters button.is-active { color:var(--acc); border-color:var(--acc); box-shadow:0 0 6px rgba(56,189,248,0.25); }
    #dsp-audit .audit-scroll { max-height:210px; overflow:auto; background:#070b10; color-scheme:dark; scrollbar-color:#243447 #070b10; scrollbar-width:thin; }
    #dsp-audit table { width:100%; table-layout:fixed; border-collapse:collapse; font-size:11px; font-variant-numeric:tabular-nums; }
    #dsp-audit thead th { position:sticky; top:0; background:var(--panel); color:var(--muted); font-size:10px; text-transform:uppercase; letter-spacing:.04em; padding:5px 8px; border-bottom:1px solid var(--border); z-index:1; }
    #dsp-audit tbody td { padding:4px 8px; border-bottom:1px solid #111923; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
    #dsp-audit tbody tr:hover { background:rgba(56,189,248,0.05); }
    #dsp-audit .st-ok { color:var(--ok); font-weight:600; }
    #dsp-audit .st-warn { color:var(--warn); font-weight:600; }
    #dsp-audit .st-err { color:var(--err); font-weight:600; }
    #dsp-audit .sha { font-family:ui-monospace,SFMono-Regular,Menlo,monospace; color:var(--muted); }
    #dsp-audit .num { text-align:right; color:var(--text); }

  </style>
</head>
<body>
  <header>
    <div class="brand">
      <span class="dot ok pulse-dot"></span>
      <span>synapsDSP</span>
      <span class="meta">10.1.1.190:8099 · /opt/synapsDSP</span>
      <span id="activeJobBadge" class="tag ok">IDLE</span>
    </div>
    <div class="acts">
      <button id="refreshBtn">refresh</button>
      <a href="/tester" style="display:inline-flex;align-items:center;padding:4px 10px;border:1px solid #38bdf8;border-radius:6px;color:#bae6fd;background:rgba(56,189,248,.14);text-decoration:none;font-size:12px;font-weight:600;">Modul-Tester</a>
      <a href="/styles" style="display:inline-flex;align-items:center;padding:4px 10px;border:1px solid #2dd4bf;border-radius:6px;color:#99f6e4;background:rgba(45,212,191,.14);text-decoration:none;font-size:12px;font-weight:600;">Stile-Editor</a>
    </div>
  </header>

  <div class="layout">
    <div class="col">
      <div class="panel" style="flex:1.5">
        <div class="panel-hd"><span>Systemd Units</span><span id="unitMeta" class="meta"></span></div>
        <div class="panel-bd" id="unitsList"></div>
      </div>
      <div class="panel" style="flex:0.8">
        <div class="panel-hd"><span>Sockets &amp; Probes</span><span id="probeSpark"></span></div>
        <div class="panel-bd" id="probesList"></div>
      </div>
    </div>

    <div class="col">
      <div class="panel" style="flex:0.52">
        <div class="panel-hd"><span>Interactive Workflow Graph</span><span class="meta">CLICK NODE = TRIGGER / LOG</span></div>
        <div class="panel-bd" id="workflowSvg" style="padding:4px 8px"></div>
      </div>
      <div class="panel" style="flex:1.05">
        <div class="panel-hd"><span>Audits, Sync &amp; Render Control</span><span id="jobSpark"></span></div>
        <div class="panel-bd">
          <div class="kv" id="kpis"></div>
          <div class="op-grid">
            <div class="op-box">
              <div class="op-title">Audits &amp; Runtime</div>
              <div class="op-desc">DC-Offset-Audits, Stress-Tests, .so-Sync und einmaliger Brain-Audit-Lauf.</div>
              <div class="btn-row" id="blockAuditActions"></div>
            </div>
            <div class="op-box">
              <div class="op-title">Brain Preset Sync &amp; Export</div>
              <div class="op-desc">Übernimmt freigegebene Presets aus PostgreSQL in Registry-Header &amp; Manifeste.</div>
              <div class="btn-row" id="blockSyncActions"></div>
            </div>
          </div>
          <div class="op-box" style="margin-bottom:6px">
            <div class="op-title">Offline Render Trigger (/api/render)</div>
            <div class="op-desc">Rendert ein Pattern synchron über scripts/render_offline.py als WAV-Datei.</div>
            <div class="render-row">
              <input id="renderMod" placeholder="module (z.B. aether)" />
              <input id="renderPattern" placeholder="/path/to/pattern.json" />
              <input id="renderWav" placeholder="/tmp/out.wav" />
              <button id="renderBtn" class="pulse">render</button>
            </div>
          </div>
          <div id="jobsList"></div>
        </div>
      </div>
      <div class="panel" style="flex:1.45">
        <div class="panel-hd">
          <span>Promoted Presets Registry</span>
          <div class="acts">
            <select id="presetScore">
              <option value="0">score ≥ 0.00</option>
              <option value="0.90">score ≥ 0.90</option>
              <option value="0.95">score ≥ 0.95</option>
              <option value="0.97">score ≥ 0.97</option>
            </select>
            <input id="presetFilter" placeholder="filter module/id..." style="width:150px" />
          </div>
        </div>
        <div class="panel-bd">
          <div id="presetSummary" class="meta" style="margin-bottom:6px"></div>
          <div id="presetsList"></div>
          <pre id="presetPreview" style="margin-top:8px;color:#93c5fd"></pre>
        </div>
      </div>
    </div>

    <div class="col">
      <div class="panel" style="flex:1">
        <div class="panel-hd">
          <span>Modules &amp; .so</span>
          <input id="modFilter" placeholder="filter .so / mod..." style="width:150px" />
        </div>
        <div class="panel-bd" id="modulesList" style="flex:1.3"></div>
        <div class="panel-hd" style="border-top:1px solid var(--border)"><span>Brain Telemetry &amp; Funnel</span><span class="meta">PG</span></div>
        <div class="panel-bd" id="brainTelemetryBox" style="flex:0.9"></div>
        <div class="panel-hd" style="border-top:1px solid var(--border)">
          <span>Contracts &amp; Gates</span>
          <div class="acts">
            <select id="contractActive">
              <option value="">alle</option>
              <option value="true">aktiv</option>
              <option value="false">inaktiv</option>
            </select>
            <input id="contractFilter" placeholder="role/mod..." style="width:105px" />
          </div>
        </div>
        <div class="panel-bd" id="contractsList" style="flex:0.85"></div>
      </div>
    </div>
  </div>

  <div id="logResizer" class="resizer" title="Ziehen zum Ändern der Log-Höhe (Doppelklick = Reset)"></div>

  <div id="logbar" class="panel logbar">
    <div class="panel-hd">
      <span id="logTitle">LIVE LOG · synapsdsp-admin.service (newest top)</span>
      <div class="acts">
        <button id="freezeBtn">freeze</button>
        <button onclick="loadLog(true)">refresh</button>
        <button id="clearLogBtn" class="danger">clear</button>
      </div>
    </div>
    <div class="panel-bd"><pre id="logOut"></pre></div>
  </div>

  <div id="hoverTip" class="tooltip"></div>
  
<section id="dsp-audit" class="panel">
  <div class="audit-head">
    <div class="audit-meta">
      <span class="dot ok" id="dsp-audit-dot"></span>
      <span class="audit-title">DSP Audit</span>
      <span id="dsp-audit-source" class="tag">loading</span>
      <span id="dsp-audit-counts"></span>
    </div>
    <div class="filters">
      <button type="button" id="dsp-audit-sweep-top" class="warn">Sweep Top</button>
      <button type="button" data-filter="all" class="is-active">All</button>
      <button type="button" data-filter="quarantined">Quarantined</button>
      <button type="button" data-filter="drift">Drift</button>
      <button type="button" data-filter="top_score">Top Score</button>
    </div>
  </div>
  <div class="audit-scroll">
    <table>
      <thead>
        <tr>
          <th style="text-align:left;width:25%;">Bundle</th>
          <th style="text-align:left;width:10%;">SHA</th>
          <th style="text-align:left;width:12%;">Status</th>
          <th style="text-align:left;width:10%;">Drift</th>
          <th style="text-align:right;width:9%;">RMS</th>
          <th style="text-align:right;width:8%;">Crest</th>
          <th style="text-align:left;width:12%;">Best Seed</th>
          <th style="text-align:left;width:14%;">Reason</th>
        </tr>
      </thead>
      <tbody id="dsp-audit-rows"></tbody>
    </table>
  </div>
</section>

<script src="/static/app.js?v=3"></script>
</body>
</html>"""
# === STYLES_ROUTER_WIRED ===
app.include_router(styles_router)
def _styles_contracts_provider():
    try:
        return _psql_json("SELECT module_key, roles, is_active FROM dsp_audit.dsp_contracts ORDER BY module_key")
    except Exception:
        return []
configure_style_providers(
    contracts_provider=_styles_contracts_provider,
    promoted_provider=_load_promoted_entries,
)

# === STYLES_UI_WIRED ===
app.include_router(styles_ui_router)
app.include_router(tester_ui_router)
