#!/usr/bin/env python3
import argparse
import array
import collections
import json
import math
import re
import struct
import subprocess
import tempfile
import time
from pathlib import Path

DSP_ROOT = Path("/opt/synapsDSP")
HOST_BIN = DSP_ROOT / "build/bin/linux_x86_64/dsp_test_host"
CFG_PATH = DSP_ROOT / "config/synapsneuro_freerun.json"
REPORT_JSON = Path("/tmp/neuro_freerun_deep_audit.json")
REPORT_CSV = Path("/tmp/neuro_freerun_deep_audit.csv")


def read_wav_float32(wav_path: Path):
    data = wav_path.read_bytes()
    if len(data) < 44 or data[:4] != b"RIFF":
        raise RuntimeError(f"Ungueltige WAV-Datei: {wav_path}")
    pos, ch, sr, fmt_tag, pcm = 12, 2, 48000, 0, None
    while pos + 8 <= len(data):
        cid = data[pos : pos + 4]
        csz = struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8 : pos + 8 + csz]
        if cid == b"fmt ":
            fmt_tag, ch, sr = struct.unpack_from("<HHI", body, 0)
        elif cid == b"data":
            if fmt_tag == 3:
                pcm = array.array("f")
                fb = 4 * max(ch, 1)
                pcm.frombytes(body[: (len(body) // fb) * fb])
            elif fmt_tag == 1:
                raw = array.array("h")
                fb = 2 * max(ch, 1)
                raw.frombytes(body[: (len(body) // fb) * fb])
                pcm = array.array("f", (x / 32768.0 for x in raw))
            else:
                raise RuntimeError(f"Unbekanntes WAV-Format {fmt_tag}")
            break
        pos += 8 + csz + (csz & 1)
    if pcm is None:
        raise RuntimeError("Kein data-Chunk")
    return ch, sr, pcm


def pct(arr_sorted, q):
    if not arr_sorted:
        return 0.0
    idx = min(len(arr_sorted) - 1, max(0, int(q * (len(arr_sorted) - 1))))
    return arr_sorted[idx]


def analyze_module(mod: str, duration: float, sr: int, block: int, timeout: float):
    mod_dir = DSP_ROOT / f"modules/{mod}.synapsdsp/bin/linux_x86_64"
    candidates = [
        mod_dir / f"lib{mod}.so",
        mod_dir / f"lib{mod}_mod.so",
        mod_dir / f"lib{mod}.synapsdsp.so",
    ]
    so_path = next((c for c in candidates if c.exists()), None)
    if so_path is None:
        return {"module": mod, "status": "MISSING_SO", "so_path": str(candidates[0])}

    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        wav_path = Path(tf.name)

    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            [
                str(HOST_BIN),
                str(so_path),
                str(wav_path),
                "--duration", str(duration),
                "--sr", str(sr),
                "--block", str(block),
                "--no-det-check",
            ],
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        out = proc.stdout + "\n" + proc.stderr

        m_det = re.search(r"Abweichende Samples:\s*(\d+)", out)
        det_diff = int(m_det.group(1)) if m_det else 0
        m_nan = re.search(r"NaN/Inf:\s*(\d+)", out)
        nan_inf = int(m_nan.group(1)) if m_nan else 0

        if not wav_path.exists() or wav_path.stat().st_size < 44:
            return {
                "module": mod,
                "status": "HOST_ERR",
                "rc": proc.returncode,
                "elapsed_ms": round(elapsed_ms, 1),
                "stderr_tail": out[-300:],
            }

        ch, _, pcm = read_wav_float32(wav_path)
        n_total = len(pcm) // max(ch, 1)
        if n_total < block * 2:
            return {"module": mod, "status": "TOO_SHORT", "frames": n_total}

        l = pcm[0::ch]
        r = pcm[1::ch] if ch > 1 else l

        edge_d, inner_d = [], []
        sum_sq = sum_l = sum_r = peak = 0.0
        finite_ok = True

        for i in range(n_total):
            sl, sr_v = l[i], r[i]
            if not (math.isfinite(sl) and math.isfinite(sr_v)):
                finite_ok = False
                continue
            peak = max(peak, abs(sl), abs(sr_v))
            sum_l += sl
            sum_r += sr_v
            sum_sq += 0.5 * (sl * sl + sr_v * sr_v)
            if i > 0:
                d = max(abs(sl - l[i - 1]), abs(sr_v - r[i - 1]))
                if (i % block) in (0, 1, block - 1):
                    edge_d.append(d)
                else:
                    inner_d.append(d)

        rms = math.sqrt(sum_sq / max(n_total, 1))
        dc_abs = max(abs(sum_l / n_total), abs(sum_r / n_total))
        if peak < 1e-6:
            status = "INPUT_DRIVEN" if mod in INPUT_DRIVEN_MODULES else "SILENT"
            return {
                "module": mod, "status": status, "frames": n_total,
                "peak": 0.0, "rms": 0.0, "dc_abs": 0.0,
                "det_diff_samples": det_diff, "elapsed_ms": round(elapsed_ms, 1),
            }

        inner_s = sorted(inner_d)
        edge_s = sorted(edge_d)
        inner_p95, edge_p95 = pct(inner_s, 0.95), pct(edge_s, 0.95)
        inner_p99, edge_p99 = pct(inner_s, 0.99), pct(edge_s, 0.99)
        inner_max, edge_max = inner_s[-1], edge_s[-1]

        ratio_p95 = edge_p95 / max(inner_p95, 1e-9)
        ratio_p99 = edge_p99 / max(inner_p99, 1e-9)
        ratio_max = edge_max / max(inner_max, 1e-9)

        thresh = max(inner_p99 * 1.35, inner_max * 1.05, 0.02)
        phases = collections.Counter()
        for i in range(1, n_total):
            ph = i % block
            if ph in (0, 1, block - 1):
                d = max(abs(l[i] - l[i - 1]), abs(r[i] - r[i - 1]))
                if d > thresh:
                    phases[str(ph)] += 1

        hard_edge_click = (ratio_p95 > 1.35 and edge_p95 > 0.05) or (ratio_max > 1.60 and edge_max > 0.12)
        if not finite_ok or nan_inf > 0:
            status = "NAN_INF"
        elif hard_edge_click:
            status = "EDGE_CLICK"
        elif dc_abs > 0.08:
            status = "DC_HIGH"
        else:
            status = "OK"

        return {
            "module": mod, "status": status, "frames": n_total,
            "peak": round(peak, 4), "rms": round(rms, 4), "dc_abs": round(dc_abs, 5),
            "inner_p95": round(inner_p95, 4), "edge_p95": round(edge_p95, 4),
            "ratio_p95": round(ratio_p95, 3), "ratio_p99": round(ratio_p99, 3), "ratio_max": round(ratio_max, 3), "edge_ratio": round(ratio_max, 3),
            "edge_outliers": sum(phases.values()), "phases": dict(phases),
            "det_diff_samples": det_diff, "nan_inf": nan_inf, "elapsed_ms": round(elapsed_ms, 1),
        }
    finally:
        wav_path.unlink(missing_ok=True)


INPUT_DRIVEN_MODULES = frozenset({"mi_clouds", "mi_elements"})

def classify_module_status(module_name: str, peak: float, det_diff: int, rc: int) -> str:
    if rc != 0:
        return "FAIL"
    if det_diff != 0:
        return "NONDET"
    if peak <= 1e-6:
        return "INPUT_DRIVEN" if module_name in INPUT_DRIVEN_MODULES else "SILENT"
    return "OK"

def compute_exit_code(results, counts, *, strict_outliers: bool = False, max_outliers: int = 0) -> int:
    if counts.get("FAIL", 0) > 0 or counts.get("NONDET", 0) > 0 or counts.get("SILENT", 0) > 0:
        return 1
    if strict_outliers:
        total_out = sum(int(r.get("edge_outliers", 0) or 0) for r in results)
        if total_out > max_outliers:
            return 1
        for r in results:
            ratio = float(r.get("edge_ratio") if r.get("edge_ratio") is not None else (r.get("ratio_max") or r.get("ratio_p99") or 0.0))
            if ratio > 3.0:
                return 1
    return 0

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--duration", type=float, default=4.0)
    ap.add_argument("--strict-outliers", action="store_true")
    ap.add_argument("--max-outliers", type=int, default=0)
    ap.add_argument("--sr", type=int, default=48000)
    ap.add_argument("--block", type=int, default=256)
    ap.add_argument("--timeout", type=float, default=25.0)
    args = ap.parse_args()

    cfg = json.loads(CFG_PATH.read_text(encoding="utf-8"))
    modules = list(cfg["modules"])
    results, counts = [], collections.Counter()

    for idx, mod in enumerate(modules, 1):
        res = analyze_module(mod, args.duration, args.sr, args.block, args.timeout)
        results.append(res)
        counts[res["status"]] += 1
        print(
            f"[{idx:2d}/{len(modules)}] {mod:22s} {res['status']:10s} "
            f"peak={res.get('peak',0):.3f} r95={res.get('ratio_p95',0):.2f}x "
            f"out={res.get('edge_outliers',0):3d} det={res.get('det_diff_samples',0):6d}"
        )

    REPORT_JSON.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    cols = [
        "module", "status", "peak", "rms", "dc_abs",
        "inner_p95", "edge_p95", "ratio_p95", "ratio_p99", "ratio_max", "edge_ratio",
        "edge_outliers", "det_diff_samples", "nan_inf", "elapsed_ms",
    ]
    with REPORT_CSV.open("w", encoding="utf-8") as f:
        f.write(",".join(cols) + "\n")
        for r in results:
            f.write(",".join(str(r.get(c, "")) for c in cols) + "\n")
    print("\nSUMMARY:", dict(counts))


if __name__ == "__main__":
    main()
