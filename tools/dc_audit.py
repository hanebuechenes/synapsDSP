#!/usr/bin/env python3
"""Reproducible DC-offset, RMS, and peak audit for synapsDSP .so modules."""
import argparse
import glob
import json
import math
import os
import subprocess
import sys
import time
from pathlib import Path

WORKER = r'''
import ctypes, math, sys

class ProcessCtx(ctypes.Structure):
    _fields_ = [
        ("audio_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("audio_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_out", ctypes.c_void_p),
        ("events", ctypes.c_void_p),
        ("num_events", ctypes.c_uint32),
        ("num_frames", ctypes.c_uint32),
        ("sample_rate", ctypes.c_double),
    ]

class Api(ctypes.Structure):
    _fields_ = [
        ("abi_major", ctypes.c_uint32),
        ("abi_minor", ctypes.c_uint32),
        ("create", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_double, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p))),
        ("destroy", ctypes.CFUNCTYPE(None, ctypes.c_void_p)),
        ("reset", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64)),
        ("set_sample_rate", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_double, ctypes.c_uint32)),
        ("get_io_spec", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)),
        ("get_param_count", ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)),
        ("get_param_info", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p)),
        ("set_param", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_float)),
        ("get_param", ctypes.CFUNCTYPE(ctypes.c_float, ctypes.c_void_p, ctypes.c_uint32)),
        ("process", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ProcessCtx))),
    ]

so, sr, frames, seed = sys.argv[1], float(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
checkpoints = sorted({int(x) for x in sys.argv[5].split(",") if int(x) > 0})
max_blk = max(checkpoints)

ol = (ctypes.c_float * frames)()
orr = (ctypes.c_float * frames)()
out_ptrs = (ctypes.POINTER(ctypes.c_float) * 2)(ol, orr)
sil = (ctypes.c_float * frames)()
in_ptrs = (ctypes.POINTER(ctypes.c_float) * 2)(sil, sil)

lib = ctypes.CDLL(so)
fn = getattr(lib, "synaps_dsp_get_api", None)
if not fn:
    print("SKIP\tno_api")
    sys.exit(0)
fn.restype = ctypes.POINTER(Api)
ptr = fn()
if not ptr:
    print("SKIP\tnull_api")
    sys.exit(0)

api = ptr.contents
inst = ctypes.c_void_p()
if api.create(sr, frames, ctypes.byref(inst)) != 0 or not inst:
    print("ERR\tcreate")
    sys.exit(0)
if api.reset:
    api.reset(inst, seed)

sum_sq = 0.0
peak = 0.0
nan_inf = 0
rows = {}

for blk in range(1, max_blk + 1):
    ctypes.memset(ol, 0, frames * 4)
    ctypes.memset(orr, 0, frames * 4)
    ctx = ProcessCtx(in_ptrs, out_ptrs, None, None, None, 0, frames, sr)
    rc = api.process(inst, ctypes.byref(ctx))
    if rc != 0:
        print(f"ERR\tprocess={rc}")
        api.destroy(inst)
        sys.exit(0)
    blk_l = 0.0
    blk_r = 0.0
    for i in range(frames):
        vl, vr = ol[i], orr[i]
        if not (math.isfinite(vl) and math.isfinite(vr)):
            nan_inf += 1
            continue
        al, ar = abs(vl), abs(vr)
        if al > peak:
            peak = al
        if ar > peak:
            peak = ar
        blk_l += vl
        blk_r += vr
        sum_sq += 0.5 * (vl * vl + vr * vr)
    if blk in checkpoints:
        dc = 0.5 * (abs(blk_l / frames) + abs(blk_r / frames))
        rms = math.sqrt(sum_sq / (blk * frames))
        rms_db = -120.0 if rms <= 1e-12 else 20.0 * math.log10(rms)
        pk_db = -120.0 if peak <= 1e-12 else 20.0 * math.log10(peak)
        rows[str(blk)] = {
            "dc": dc,
            "rms_dbfs": round(rms_db, 2),
            "peak_dbfs": round(pk_db, 2),
            "nan_inf": nan_inf,
        }

api.destroy(inst)
import json
print("OK\t" + json.dumps(rows))
'''

def git_head(repo: Path) -> str:
    try:
        r = subprocess.run(["git", "-C", str(repo), "rev-parse", "--short", "HEAD"], capture_output=True, text=True, check=True)
        return r.stdout.strip()
    except Exception:
        return "unknown"

def main() -> int:
    ap = argparse.ArgumentParser(description="Audit synapsDSP .so modules across block checkpoints.")
    ap.add_argument("--root", default="/opt/synapsDSP")
    ap.add_argument("--sr", type=float, default=48000.0)
    ap.add_argument("--frames", type=int, default=4096)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--checkpoints", default="64,128,256")
    ap.add_argument("--dc-limit", type=float, default=5e-3)
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--modules", default="", help="Comma-separated module names to filter")
    ap.add_argument("--mod-only", action="store_true", help="Only audit *_mod.so binaries")
    ap.add_argument("--json-out", default="/tmp/dc_audit_final.json")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    pattern = str(root / "modules" / "**" / ("*_mod.so" if args.mod_only else "*.so"))
    sos = sorted(set(glob.glob(pattern, recursive=True)))
    if args.modules:
        wanted = {m.strip() for m in args.modules.split(",") if m.strip()}
        sos = [s for s in sos if any(f"/{m}.synapsdsp/" in s or f"lib{m}_mod.so" in s or f"lib{m}.so" in s for m in wanted)]

    ckpts = [int(x) for x in args.checkpoints.split(",") if int(x) > 0]
    ref_ckpt = str(ckpts[0]) if ckpts else "64"

    results = {}
    outliers = []
    errors = []

    for so in sos:
        rel = os.path.relpath(so, root)
        try:
            r = subprocess.run(
                [sys.executable, "-c", WORKER, so, str(args.sr), str(args.frames), str(args.seed), args.checkpoints],
                capture_output=True,
                text=True,
                timeout=args.timeout,
            )
        except subprocess.TimeoutExpired:
            errors.append({"so": rel, "error": "timeout"})
            continue

        out = r.stdout.strip()
        if not out.startswith("OK\t"):
            errors.append({"so": rel, "error": out or f"rc={r.returncode}"})
            continue

        ckpt_map = json.loads(out.split("\t", 1)[1])
        results[rel] = ckpt_map
        ref = ckpt_map.get(ref_ckpt)
        if ref and (ref["dc"] > args.dc_limit or ref["peak_dbfs"] > 0.0 or ref["nan_inf"] > 0):
            outliers.append({
                "so": rel,
                f"dc_b{ref_ckpt}": ref["dc"],
                "peak_dbfs": ref["peak_dbfs"],
                "nan_inf": ref["nan_inf"],
            })

    outliers.sort(key=lambda x: x.get(f"dc_b{ref_ckpt}", 0.0), reverse=True)
    payload = {
        "ts": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "commit": git_head(root),
        "sr": args.sr,
        "frames": args.frames,
        "checkpoints": ckpts,
        "dc_limit": args.dc_limit,
        "total_so": len(sos),
        "audited_so": len(results),
        "outliers": outliers,
        "errors": errors,
        "modules": results,
    }
    Path(args.json_out).write_text(json.dumps(payload, indent=2), encoding="utf-8")
    print(f"commit={payload['commit']} total_so={len(sos)} audited={len(results)} outliers={len(outliers)} errors={len(errors)}")
    return 1 if (outliers or errors) else 0

if __name__ == "__main__":
    sys.exit(main())
