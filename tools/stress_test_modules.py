#!/usr/bin/env python3
"""Headless-Stresstest fuer parallele synapsDSP-Instanzen."""

from __future__ import annotations

import argparse
import ctypes
import json
import math
import statistics
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import tools.synaps_gui as gui_mod  # noqa: E402

DENORMAL_THRESHOLD = 1e-30
CLIP_THRESHOLD = 1.0


def _percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round((pct / 100.0) * (len(s) - 1)))))
    return s[idx]


def _parse_block_sizes(raw: str | None) -> list[int] | None:
    if not raw:
        return None
    sizes: list[int] = []
    for part in raw.split(","):
        part = part.strip()
        if not part:
            continue
        val = int(part)
        if val <= 0:
            raise ValueError(f"Ungueltige Blockgroesse: {val}")
        if val not in sizes:
            sizes.append(val)
    return sizes or None


def run_single_worker(
    worker_id: int,
    manifest_path: Path,
    duration_sec: float,
    seed: int,
    trigger_note: bool,
    clip_limit: float,
    warmup_blocks: int = 8,
    block_sizes: list[int] | None = None,
) -> dict:
    gui_mod._enable_ftz_daz()
    mod_name = manifest_path.parent.name
    dsp = gui_mod.SynapsDspModule(manifest_path)

    nan_inf_count = 0
    denormal_count = 0
    clip_count = 0
    total_samples = 0
    peak = 0.0
    rms_acc = 0.0
    block_latencies_us: list[float] = []
    error_msg: str | None = None

    try:
        dsp.reset(seed + worker_id)
        sr = float(dsp.sample_rate or 48000.0)
        default_bs = max(1, int(dsp.block_size or 256))
        sizes = block_sizes or [default_bs]
        out_ch = max(2, int(getattr(dsp.io_spec, "audio_outputs", 2) or 2))

        ev_arr = None
        if trigger_note and hasattr(gui_mod, "SynapsDspEvent"):
            ev_arr = (gui_mod.SynapsDspEvent * 1)()
            ev_arr[0].sample_offset = 0
            ev_arr[0].type = 1  # SYNAPS_DSP_EVENT_NOTE_ON
            ev_arr[0].channel = worker_id % 16
            ev_arr[0].data1 = 36 if "kick" in mod_name or "sub" in mod_name else 60
            ev_arr[0].data2 = 127
            ev_arr[0].value = 1.0

        total_frames = max(1, int(round(duration_sec * sr)))
        per_bs_stats: list[dict] = []
        note_sent = False

        for bs in sizes:
            bufs = [(ctypes.c_float * bs)() for _ in range(out_ch)]
            buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)
            bs_lats: list[float] = []
            done = 0
            block_idx = 0

            while done < total_frames:
                n = min(bs, total_frames - done)
                send_ev = ev_arr is not None and not note_sent
                ev_ptr = ev_arr if send_ev else None
                ev_cnt = 1 if ev_ptr is not None else 0

                ctx = gui_mod.SynapsDspProcessCtx(
                    None, buf_ptrs, None, None, ev_ptr, ev_cnt, n, sr
                )

                t0 = time.perf_counter_ns()
                with dsp._lock:
                    rc = dsp.api.process(dsp.instance, ctypes.byref(ctx))
                dt_us = (time.perf_counter_ns() - t0) / 1000.0
                if send_ev:
                    note_sent = True

                if rc != 0:
                    error_msg = f"process rc={rc} at bs={bs} frame={done}"
                    break

                if block_idx >= max(0, warmup_blocks):
                    block_latencies_us.append(dt_us)
                    bs_lats.append(dt_us)

                left_arr = bufs[0]
                right_arr = bufs[1] if out_ch > 1 else bufs[0]

                for i in range(n):
                    lv = float(left_arr[i])
                    rv = float(right_arr[i])
                    total_samples += 2

                    for v in (lv, rv):
                        if not math.isfinite(v):
                            nan_inf_count += 1
                            continue
                        av = abs(v)
                        if 0.0 < av < DENORMAL_THRESHOLD:
                            denormal_count += 1
                        if av > clip_limit:
                            clip_count += 1
                        if av > peak:
                            peak = av
                        rms_acc += v * v

                done += n
                block_idx += 1

            budget_us = (bs / sr) * 1e6
            bs_p50 = _percentile(bs_lats, 50.0)
            per_bs_stats.append({
                "block_size": bs,
                "budget_us": round(budget_us, 2),
                "p50_us": round(bs_p50, 2),
                "rt_budget_pct": round((bs_p50 / budget_us) * 100.0, 2) if budget_us > 0 else 0.0,
            })
            if error_msg:
                break

    except Exception as exc:  # noqa: BLE001
        error_msg = f"{type(exc).__name__}: {exc}"
    finally:
        try:
            dsp.close()
        except Exception:
            pass

    rms = math.sqrt(rms_acc / max(1, total_samples))
    status = "ok"
    if error_msg or nan_inf_count > 0:
        status = "fail"
    elif clip_count > 0 or denormal_count > 0:
        status = "warn"

    max_rt_pct = max((entry["rt_budget_pct"] for entry in per_bs_stats), default=0.0)
    return {
        "worker_id": worker_id,
        "module": mod_name,
        "status": status,
        "error": error_msg,
        "samples": total_samples,
        "blocks": len(block_latencies_us),
        "peak": round(peak, 6),
        "rms": round(rms, 6),
        "nan_inf": nan_inf_count,
        "denormals": denormal_count,
        "clipping": clip_count,
        "rt_budget_pct": max_rt_pct,
        "by_block_size": per_bs_stats,
        "latency_us": {
            "mean": round(statistics.fmean(block_latencies_us), 2) if block_latencies_us else 0.0,
            "p50": round(_percentile(block_latencies_us, 50.0), 2),
            "p95": round(_percentile(block_latencies_us, 95.0), 2),
            "max": round(max(block_latencies_us), 2) if block_latencies_us else 0.0,
        },
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Headless-Stresstest fuer synapsDSP.")
    parser.add_argument("--instances", type=int, default=32, help="Anzahl paralleler Instanzen.")
    parser.add_argument("--threads", type=int, default=8, help="ThreadPool-Groesse.")
    parser.add_argument("--duration", type=float, default=1.0, help="Dauer pro Instanz in Sekunden.")
    parser.add_argument("--warmup", type=int, default=8, help="Anzahl Warmup-Bloecke vor Latenzmessung.")
    parser.add_argument(
        "--block-sizes",
        type=str,
        default=None,
        help="Kommagetrennte Blockgroessen, z. B. 64,128,256,512.",
    )
    parser.add_argument("--seed", type=int, default=42, help="Basis-Seed.")
    parser.add_argument("--clip-limit", type=float, default=CLIP_THRESHOLD, help="Clipping-Schwelle.")
    parser.add_argument("--trigger-note", action="store_true", help="NOTE_ON am Anfang senden.")
    parser.add_argument("--modules", nargs="*", help="Optionale Modulnamen (ohne .synapsdsp).")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "stress_report.json")
    args = parser.parse_args()

    modules_dir = REPO_ROOT / "modules"
    if args.modules:
        manifests = [modules_dir / f"{m}.synapsdsp" / "manifest.json" for m in args.modules]
    else:
        manifests = sorted(modules_dir.glob("*.synapsdsp/manifest.json"))

    manifests = [m for m in manifests if m.exists()]
    if not manifests:
        print("Keine gueltigen manifest.json gefunden.", file=sys.stderr)
        return 2

    block_sizes = _parse_block_sizes(args.block_sizes)
    tasks = [
        (
            i,
            manifests[i % len(manifests)],
            args.duration,
            args.seed,
            args.trigger_note,
            args.clip_limit,
            args.warmup,
            block_sizes,
        )
        for i in range(args.instances)
    ]

    t_wall0 = time.perf_counter()
    results: list[dict] = []
    with ThreadPoolExecutor(max_workers=max(1, args.threads)) as pool:
        futs = [pool.submit(run_single_worker, *t) for t in tasks]
        for fut in as_completed(futs):
            results.append(fut.result())
    wall_sec = time.perf_counter() - t_wall0

    results.sort(key=lambda r: r["worker_id"])

    summary = {
        "instances": len(results),
        "threads": args.threads,
        "duration_sec": args.duration,
        "wall_sec": round(wall_sec, 4),
        "ok": sum(1 for r in results if r["status"] == "ok"),
        "warn": sum(1 for r in results if r["status"] == "warn"),
        "fail": sum(1 for r in results if r["status"] == "fail"),
        "total_nan_inf": sum(r["nan_inf"] for r in results),
        "total_denormals": sum(r["denormals"] for r in results),
        "total_clipping": sum(r["clipping"] for r in results),
        "warmup_blocks": args.warmup,
        "block_sizes": block_sizes,
        "max_rt_budget_pct": max((r["rt_budget_pct"] for r in results), default=0.0),
        "max_p95_us": max((r["latency_us"]["p95"] for r in results), default=0.0),
        "max_lat_us": max((r["latency_us"]["max"] for r in results), default=0.0),
    }

    payload = {"summary": summary, "results": results}
    args.out.write_text(json.dumps(payload, indent=2, ensure_ascii=False), encoding="utf-8")

    print(
        f"Stress fertig in {wall_sec:.2f}s | inst={summary['instances']} "
        f"ok={summary['ok']} warn={summary['warn']} fail={summary['fail']} | "
        f"nan_inf={summary['total_nan_inf']} denorm={summary['total_denormals']} "
        f"clip={summary['total_clipping']} | max_rt={summary['max_rt_budget_pct']:.1f}% "
        f"max_p95={summary['max_p95_us']}us max={summary['max_lat_us']}us"
    )
    for r in results:
        if r["status"] != "ok":
            print(
                f"  [{r['status']:4s}] #{r['worker_id']:02d} {r['module']:28s} "
                f"nan={r['nan_inf']} denorm={r['denormals']} clip={r['clipping']} "
                f"peak={r['peak']:.3f} err={r['error']}"
            )
    print(f"Bericht geschrieben: {args.out}")
    return 1 if summary["fail"] > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
