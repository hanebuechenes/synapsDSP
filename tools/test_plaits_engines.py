#!/usr/bin/env python3
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path("/home/cyrano/data/cloud.local.lan/Code/apps/synapsDSP")
HOST = ROOT / "build/bin/linux_x86_64/dsp_test_host"
MOD = ROOT / "modules/plaits_voice.synapsdsp/bin/linux_x86_64/libplaits_voice.so"
OUT_DIR = ROOT / "build/wav/engines"


def parse_output(text: str) -> dict:
    det_match = re.search(
        r"Determinismus-Check:\s*([^\n|]+?)\s*\|\s*MaxDiff:\s*([^\s|]+)\s*\|\s*Abweichende Samples:\s*(\d+)",
        text,
    )
    stats_match = re.search(
        r"Fertig:\s*(\d+)\s*Frames\s*\|\s*NaN/Inf:\s*(\d+)\s*\|\s*Peak:\s*([0-9.eE+-]+)",
        text,
    )
    return {
        "det_status": det_match.group(1).strip() if det_match else "UNBEKANNT",
        "max_diff": det_match.group(2).strip() if det_match else "?",
        "diff_samples": int(det_match.group(3)) if det_match else -1,
        "frames": int(stats_match.group(1)) if stats_match else 0,
        "nan_inf": int(stats_match.group(2)) if stats_match else -1,
        "peak": float(stats_match.group(3)) if stats_match else -1.0,
    }


def main() -> int:
    if not HOST.exists():
        print(f"Fehler: {HOST} nicht gefunden.", file=sys.stderr)
        return 1
    if not MOD.exists():
        print(f"Fehler: {MOD} nicht gefunden.", file=sys.stderr)
        return 1

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    failures = 0

    print(f"{'Eng':>3} | {'RC':>2} | {'Frames':>6} | {'NaN/Inf':>7} | {'Peak':>8} | {'Diff':>4} | {'MaxDiff':>9} | {'Determinismus'}")
    print("-" * 82)

    for eng in range(16):
        wav_path = OUT_DIR / f"engine_{eng:02d}.wav"
        # Passe --param ggf. an das Override-Flag deines dsp_test_host an
        cmd = [str(HOST), str(MOD), str(wav_path), "--param", f"engine={eng}"]
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        combined = proc.stdout + "\n" + proc.stderr
        info = parse_output(combined)

        ok = (
            proc.returncode == 0
            and info["diff_samples"] == 0
            and info["nan_inf"] == 0
            and info["frames"] > 0
        )
        if not ok:
            failures += 1

        print(
            f"{eng:3d} | {proc.returncode:2d} | {info['frames']:6d} | {info['nan_inf']:7d} | "
            f"{info['peak']:8.4f} | {info['diff_samples']:4d} | {info['max_diff']:>9} | {info['det_status']}"
        )
        if not ok and proc.returncode != 0:
            print(f"  [stderr/stdout engine {eng}]: {combined.strip()}", file=sys.stderr)

    print("-" * 82)
    print(f"Ergebnis: {16 - failures}/16 Engines fehlerfrei.")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
