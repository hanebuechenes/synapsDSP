#!/usr/bin/env python3
"""Entkoppelt freq, lfo_hz, space und coupling rollenbasiert in schumann_cavity-Presets."""

import argparse
import hashlib
import json
import shutil
from pathlib import Path

KEYS = ("freq", "lfo_hz", "space", "coupling")

ROLE_PROFILES = {
    "bass": {
        "freq": (0.14, 0.42),
        "lfo_hz": (0.06, 0.28),
        "space": (0.20, 0.55),
        "coupling": (0.35, 0.75),
    },
    "melody": {
        "freq": (0.45, 0.88),
        "lfo_hz": (0.18, 0.65),
        "space": (0.45, 0.90),
        "coupling": (0.15, 0.55),
    },
    "default": {
        "freq": (0.20, 0.80),
        "lfo_hz": (0.12, 0.60),
        "space": (0.25, 0.85),
        "coupling": (0.20, 0.70),
    },
}


def unit_from_seed(seed: str) -> float:
    digest = hashlib.sha256(seed.encode("utf-8")).digest()
    return int.from_bytes(digest[:8], "big") / float((1 << 64) - 1)


def lerp(lo: float, hi: float, t: float) -> float:
    return round(lo + (hi - lo) * t, 4)


def remap_preset(data: dict, idx: int, total: int) -> dict:
    role = str(data.get("role", "default")).lower()
    profile = ROLE_PROFILES.get(role, ROLE_PROFILES["default"])
    base_id = str(data.get("id") or data.get("name") or idx)
    pos = idx / max(1, total - 1)

    updated = dict(data)
    for key in KEYS:
        lo, hi = profile[key]
        jitter = unit_from_seed(f"{base_id}:{key}")
        blend = 0.65 * pos + 0.35 * jitter
        updated[key] = lerp(lo, hi, blend)
    return updated


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--dir",
        type=Path,
        default=Path("modules/schumann_cavity.synapsdsp/presets"),
    )
    parser.add_argument(
        "--backup-dir",
        type=Path,
        default=Path("/tmp/schumann_cavity_presets_pre_remap"),
    )
    parser.add_argument("--apply", action="store_true", help="Schreibt Änderungen (sonst Dry-Run)")
    args = parser.parse_args()

    files = sorted(args.dir.glob("*.json"))
    if not files:
        print(f"Keine Presets unter {args.dir} gefunden.")
        return 1

    if args.apply:
        if args.backup_dir.exists():
            shutil.rmtree(args.backup_dir)
        shutil.copytree(args.dir, args.backup_dir)
        print(f"Backup angelegt: {args.backup_dir}")

    total = len(files)
    for idx, path in enumerate(files):
        orig = json.loads(path.read_text(encoding="utf-8"))
        remapped = remap_preset(orig, idx, total)
        if idx < 6 or not args.apply:
            print(
                f"{path.name:<38} role={str(orig.get('role')):<6} "
                f"f={remapped['freq']:.4f} lfo={remapped['lfo_hz']:.4f} "
                f"sp={remapped['space']:.4f} cp={remapped['coupling']:.4f}"
            )
        if args.apply:
            path.write_text(json.dumps(remapped, indent=2) + "\n", encoding="utf-8")

    print(f"MODE={'APPLY' if args.apply else 'DRY-RUN'} FILES={total}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
