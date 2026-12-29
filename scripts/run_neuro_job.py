#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path
from typing import Any

MODULES_DIR = Path("/opt/synapsDSP/modules")
RENDER_SCRIPT = Path("/opt/synapsDSP/scripts/render_offline.py")
DEFAULT_RESULTS_DIR = Path("/opt/synapsDSP/storage/results")


def bundle_sha256(bundle_name: str) -> str:
    bdir = MODULES_DIR / bundle_name
    if not bdir.exists():
        return ""
    h = hashlib.sha256()
    for fp in sorted(bdir.rglob("*")):
        if fp.is_file() and fp.suffix in {".so", ".json", ".toml", ".yaml"}:
            h.update(fp.name.encode("utf-8"))
            h.update(fp.read_bytes())
    return h.hexdigest()[:16]


def _read_wav_samples(wav_path: Path) -> tuple[int, list[float]]:
    try:
        with wave.open(str(wav_path), "rb") as wf:
            ch = max(1, wf.getnchannels())
            sw = wf.getsampwidth()
            frames = wf.readframes(wf.getnframes())
        if sw == 2:
            return ch, [v / 32768.0 for (v,) in struct.iter_unpack("<h", frames)]
        if sw == 4:
            return ch, [v / 2147483648.0 for (v,) in struct.iter_unpack("<i", frames)]
        return ch, []
    except wave.Error:
        raw = wav_path.read_bytes()
        if len(raw) < 44 or raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
            return 1, []
        pos = 12
        fmt_tag = 0
        channels = 1
        bits = 0
        data = b""
        while pos + 8 <= len(raw):
            cid = raw[pos:pos+4]
            csz = struct.unpack_from("<I", raw, pos + 4)[0]
            body = raw[pos+8:pos+8+csz]
            if cid == b"fmt " and len(body) >= 16:
                fmt_tag, channels, _, _, _, bits = struct.unpack_from("<HHIIHH", body, 0)
            elif cid == b"data":
                data = body
                break
            pos += 8 + csz + (csz & 1)
        channels = max(1, channels)
        if fmt_tag == 3 and bits == 32:
            cnt = len(data) // 4
            return channels, list(struct.unpack_from(f"<{cnt}f", data, 0))
        if fmt_tag == 1 and bits == 16:
            cnt = len(data) // 2
            return channels, [v / 32768.0 for v in struct.unpack_from(f"<{cnt}h", data, 0)]
        if fmt_tag == 1 and bits == 32:
            cnt = len(data) // 4
            return channels, [v / 2147483648.0 for v in struct.unpack_from(f"<{cnt}i", data, 0)]
        return channels, []


def find_bundle_so(bundle_name: str) -> str:
    bdir = MODULES_DIR / bundle_name
    preferred = sorted((bdir / "bin" / "linux_x86_64").glob("lib*.so"))
    if preferred:
        return str(preferred[0])
    fallback = sorted(bdir.rglob("*.so"))
    return str(fallback[0]) if fallback else ""

def analyze_wav(wav_path: Path) -> dict[str, Any]:
    empty = {
        "rms": 0.0,
        "peak": 0.0,
        "crest_db": 0.0,
        "clip_ratio": 0.0,
        "nan_inf_count": 0,
        "dc_offset": 0.0,
    }
    if not wav_path.exists():
        return empty
    channels, vals = _read_wav_samples(wav_path)

    if not vals:
        return empty

    nan_inf = 0
    clipped = 0
    peak = 0.0
    sum_sq = 0.0
    sum_val = 0.0
    valid = 0
    for s in vals:
        if not math.isfinite(s):
            nan_inf += 1
            continue
        valid += 1
        a = abs(s)
        if a > peak:
            peak = a
        if a >= 0.999:
            clipped += 1
        sum_sq += s * s
        sum_val += s

    if valid == 0:
        return {**empty, "nan_inf_count": nan_inf}

    rms = math.sqrt(sum_sq / valid)
    dc_offset = sum_val / valid
    crest_db = 20.0 * math.log10(peak / rms) if (rms > 1e-12 and peak > 1e-12) else 0.0
    return {
        "rms": round(rms, 6),
        "peak": round(peak, 6),
        "crest_db": round(crest_db, 3),
        "clip_ratio": round(clipped / max(1, len(vals) // channels), 6),
        "nan_inf_count": nan_inf,
        "dc_offset": round(dc_offset, 6),
    }



def mirror_result_to_pg(payload: dict[str, Any]) -> None:
    dsn = (os.environ.get("SYNAPS_PG_DSN") or "").strip()
    if not dsn:
        return
    try:
        import psycopg
    except Exception:
        return
    m = payload.get("metrics") if isinstance(payload.get("metrics"), dict) else {}
    sql_init = """
    CREATE SCHEMA IF NOT EXISTS dsp_audit;
    CREATE TABLE IF NOT EXISTS dsp_audit.neuro_runs (
        job_id TEXT PRIMARY KEY,
        bundle TEXT NOT NULL,
        bundle_sha256 TEXT,
        status TEXT NOT NULL,
        exit_code INT NOT NULL,
        duration_ms DOUBLE PRECISION NOT NULL,
        quarantine_reason TEXT,
        rms DOUBLE PRECISION,
        peak DOUBLE PRECISION,
        crest_db DOUBLE PRECISION,
        clip_ratio DOUBLE PRECISION,
        nan_inf_count INT,
        dc_offset DOUBLE PRECISION,
        created_at TIMESTAMPTZ NOT NULL DEFAULT NOW()
    );
    """
    sql_upsert = """
    INSERT INTO dsp_audit.neuro_runs (
        job_id, bundle, bundle_sha256, status, exit_code, duration_ms,
        quarantine_reason, rms, peak, crest_db, clip_ratio, nan_inf_count, dc_offset
    ) VALUES (
        %(job_id)s, %(bundle)s, %(bundle_sha256)s, %(status)s, %(exit_code)s, %(duration_ms)s,
        %(quarantine_reason)s, %(rms)s, %(peak)s, %(crest_db)s, %(clip_ratio)s, %(nan_inf_count)s, %(dc_offset)s
    )
    ON CONFLICT (job_id) DO UPDATE SET
        status = EXCLUDED.status,
        exit_code = EXCLUDED.exit_code,
        duration_ms = EXCLUDED.duration_ms,
        quarantine_reason = EXCLUDED.quarantine_reason,
        rms = EXCLUDED.rms,
        peak = EXCLUDED.peak,
        crest_db = EXCLUDED.crest_db,
        clip_ratio = EXCLUDED.clip_ratio,
        nan_inf_count = EXCLUDED.nan_inf_count,
        dc_offset = EXCLUDED.dc_offset;
    """
    params = {
        "job_id": payload.get("job_id"),
        "bundle": payload.get("bundle"),
        "bundle_sha256": payload.get("bundle_sha256"),
        "status": payload.get("status"),
        "exit_code": int(payload.get("exit_code") or 0),
        "duration_ms": float(payload.get("duration_ms") or 0.0),
        "quarantine_reason": payload.get("quarantine_reason"),
        "rms": m.get("rms"),
        "peak": m.get("peak"),
        "crest_db": m.get("crest_db"),
        "clip_ratio": m.get("clip_ratio"),
        "nan_inf_count": m.get("nan_inf_count"),
        "dc_offset": m.get("dc_offset"),
    }
    try:
        with psycopg.connect(dsn, connect_timeout=2) as conn:
            with conn.cursor() as cur:
                cur.execute(sql_init)
                cur.execute(sql_upsert, params)
            conn.commit()
    except Exception:
        pass

def write_result_atomic(results_dir: Path, job_id: str, payload: dict[str, Any]) -> Path:
    results_dir.mkdir(parents=True, exist_ok=True)
    target = results_dir / f"res_{job_id}.json"
    tmp = results_dir / f".res_{job_id}.json.tmp"
    tmp.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, target)
    mirror_result_to_pg(payload)
    return target


def main() -> int:
    parser = argparse.ArgumentParser(description="Execute one synapsNEURO DSP job request")
    parser.add_argument("--request-json", required=True)
    parser.add_argument("--results-dir", default=str(DEFAULT_RESULTS_DIR))
    args = parser.parse_args()

    req = json.loads(Path(args.request_json).read_text(encoding="utf-8"))
    job_id = str(req["job_id"])
    bundle = str(req["bundle"])
    expected_sha = str(req.get("bundle_sha256") or "")
    actual_sha = bundle_sha256(bundle)
    timeout_sec = max(1.0, float(req.get("timeout_ms") or 5000) / 1000.0)
    results_dir = Path(args.results_dir)

    if not (MODULES_DIR / bundle).exists():
        write_result_atomic(results_dir, job_id, {
            "job_id": job_id,
            "status": "quarantined",
            "exit_code": 2,
            "duration_ms": 0.0,
            "bundle": bundle,
            "bundle_sha256": actual_sha,
            "quarantine_reason": "missing_bundle",
            "metrics": {},
        })
        return 2

    if expected_sha and actual_sha and expected_sha != actual_sha:
        write_result_atomic(results_dir, job_id, {
            "job_id": job_id,
            "status": "quarantined",
            "exit_code": 3,
            "duration_ms": 0.0,
            "bundle": bundle,
            "bundle_sha256": actual_sha,
            "quarantine_reason": f"sha_mismatch:{expected_sha}!={actual_sha}",
            "metrics": {},
        })
        return 3

    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="neuro_job_") as td:
        td_path = Path(td)
        pat_path = td_path / "pattern.json"
        wav_path = td_path / "out.wav"
        so_path = find_bundle_so(bundle)
        role_hint = bundle.removesuffix(".synapsdsp")
        pat_path.write_text(json.dumps({
            "job_id": job_id,
            "seed": req.get("seed", 1337),
            "bundle": bundle,
            "so_path": so_path,
            "candidate": {"role": role_hint, "bundle": bundle, "pattern": {}},
            "params": req.get("params") or {},
            "fx_chain": req.get("fx_chain") or [],
        }), encoding="utf-8")

        cmd = [
            sys.executable,
            str(RENDER_SCRIPT),
            "--pattern-json",
            str(pat_path),
            "--wav-out",
            str(wav_path),
        ]
        if so_path:
            cmd.extend(["--so-path", so_path])
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_sec)
            duration_ms = round((time.monotonic() - t0) * 1000.0, 2)
            metrics = analyze_wav(wav_path)
            status = "ok" if proc.returncode == 0 else "crash"
            reason = None if status == "ok" else (
                proc.stderr.strip().splitlines()[-1] if proc.stderr.strip() else f"exit_{proc.returncode}"
            )
            if status == "ok" and (metrics.get("nan_inf_count", 0) > 0 or metrics.get("clip_ratio", 0.0) > 0.05):
                status = "quarantined"
                reason = "audio_integrity_violation"
            write_result_atomic(results_dir, job_id, {
                "job_id": job_id,
                "status": status,
                "exit_code": proc.returncode,
                "duration_ms": duration_ms,
                "bundle": bundle,
                "bundle_sha256": actual_sha,
                "quarantine_reason": reason,
                "metrics": metrics,
            })
            return 0 if status == "ok" else 1
        except subprocess.TimeoutExpired:
            duration_ms = round((time.monotonic() - t0) * 1000.0, 2)
            write_result_atomic(results_dir, job_id, {
                "job_id": job_id,
                "status": "timeout",
                "exit_code": 124,
                "duration_ms": duration_ms,
                "bundle": bundle,
                "bundle_sha256": actual_sha,
                "quarantine_reason": "render_timeout",
                "metrics": {},
            })
            return 124


if __name__ == "__main__":
    raise SystemExit(main())
