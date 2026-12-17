#!/usr/bin/env python3
from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
HOST_BIN = REPO_ROOT / "build/bin/linux_x86_64/dsp_test_host"

MODULE_MAP: dict[str, str] = {
    "dub_chord": "modules/dub_chord.synapsdsp/bin/linux_x86_64/libdub_chord.so",
    "chord_stab": "modules/chord_stab.synapsdsp/bin/linux_x86_64/libchord_stab.so",
    "spacedrone": "modules/spacedrone.synapsdsp/bin/linux_x86_64/libspacedrone.so",
    "melody": "modules/dub_chord.synapsdsp/bin/linux_x86_64/libdub_chord.so",
    "deep_kick": "modules/deep_kick.synapsdsp/bin/linux_x86_64/libdeep_kick.so",
    "kick": "modules/deep_kick.synapsdsp/bin/linux_x86_64/libdeep_kick.so",
    "deep_sub": "modules/deep_sub.synapsdsp/bin/linux_x86_64/libdeep_sub.so",
    "sub_voice": "modules/sub_voice.synapsdsp/bin/linux_x86_64/libsub_voice.so",
    "bass": "modules/deep_sub.synapsdsp/bin/linux_x86_64/libdeep_sub.so",
    "deep_perc": "modules/deep_perc.synapsdsp/bin/linux_x86_64/libdeep_perc.so",
    "metal_perc": "modules/metal_perc.synapsdsp/bin/linux_x86_64/libmetal_perc.so",
    "perc": "modules/deep_perc.synapsdsp/bin/linux_x86_64/libdeep_perc.so",
}

# Ziel-Parameter pro Modul/Rolle:
# Quell-Keys aus Pattern/Candidate können auf echte Manifest-IDs abgebildet und skaliert werden.
PARAM_ALIASES: dict[str, dict[str, str]] = {
    "dub_chord": {
        "cutoff": "cutoff_hz",
        "resonance": "reso",
        "avg_midi": "root_hz",
        "avg_velocity": "drive",
        "note_density": "echo_fb",
    },
    "deep_sub": {
        "avg_midi": "note",
        "avg_velocity": "drive",
        "note_density": "decay",
    },
    "deep_kick": {
        "avg_midi": "note",
        "avg_velocity": "punch",
        "note_density": "decay",
    },
    "deep_perc": {
        "avg_midi": "note",
        "avg_velocity": "drive",
        "note_density": "dub_tail",
    },
    "spacedrone": {
        "avg_velocity": "sweep",
        "note_density": "space",
    },
    "metal_perc": {
        "avg_midi": "pitch_hz",
        "note_density": "decay_ms",
    },
}


def _resolve_so(dsp_module: str, role: str) -> Path | None:
    for key in (dsp_module.strip().lower(), role.strip().lower()):
        rel = MODULE_MAP.get(key)
        if rel:
            candidate = REPO_ROOT / rel
            if candidate.exists():
                return candidate
    fallback = REPO_ROOT / "modules/dub_chord.synapsdsp/bin/linux_x86_64/libdub_chord.so"
    return fallback if fallback.exists() else None


def _is_finite_number(val: Any) -> bool:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        return False
    return math.isfinite(float(val))


def _midi_to_hz(midi: float) -> float:
    return 440.0 * (2.0 ** ((midi - 69.0) / 12.0))


def _scale_to_target(param_id: str, raw_key: str, val: float) -> float:
    if param_id == "note":
        if raw_key == "avg_midi_norm":
            return round(24.0 + max(0.0, min(1.0, val)) * 60.0, 2)
        return round(max(12.0, min(108.0, val)), 2)
    if param_id in ("root_hz", "freq_hz", "pitch_hz"):
        if raw_key in ("avg_midi", "midi"):
            return round(_midi_to_hz(max(24.0, min(96.0, val))), 2)
        if raw_key == "avg_midi_norm":
            return round(_midi_to_hz(24.0 + max(0.0, min(1.0, val)) * 60.0), 2)
    if param_id == "cutoff_hz":
        if raw_key == "cutoff" and 0.0 <= val <= 1.0:
            return round(180.0 * ((4500.0 / 180.0) ** val), 2)
    if param_id == "decay_ms":
        if raw_key == "note_density" and 0.0 <= val <= 1.0:
            return round(80.0 + val * 1200.0, 1)
    if param_id in ("reso", "drive", "punch", "decay", "dub_tail", "sweep", "space", "echo_fb"):
        if raw_key in ("avg_velocity", "velocity") and val > 1.0:
            return round(max(0.0, min(1.0, val / 127.0)), 4)
        return round(max(0.0, min(1.0, val)), 4)
    return round(val, 6)


def _derive_pattern_features(pattern: dict[str, Any], bars: int, beats_per_bar: int) -> dict[str, float]:
    notes = pattern.get("notes")
    steps = pattern.get("steps")
    total_beats = max(1.0, float(bars * beats_per_bar))

    features: dict[str, float] = {}
    if isinstance(notes, list) and notes:
        vels = [float(n["velocity"]) for n in notes if isinstance(n, dict) and _is_finite_number(n.get("velocity"))]
        midis = [float(n["midi"]) for n in notes if isinstance(n, dict) and _is_finite_number(n.get("midi"))]
        features["note_density"] = round(min(1.0, len(notes) / (total_beats * 4.0)), 4)
        if vels:
            avg_v = sum(vels) / len(vels)
            features["avg_velocity"] = round(max(0.0, min(1.0, avg_v / 127.0 if avg_v > 1.0 else avg_v)), 4)
        if midis:
            avg_m = sum(midis) / len(midis)
            features["avg_midi"] = round(avg_m, 2)
            features["avg_midi_norm"] = round(max(0.0, min(1.0, (avg_m - 24.0) / 60.0)), 4)

    if isinstance(steps, list) and steps:
        active = sum(
            1 for s in steps
            if (isinstance(s, dict) and (s.get("active") or s.get("gate") or float(s.get("velocity", 0) or 0) > 0))
            or (_is_finite_number(s) and float(s) > 0)
        )
        features.setdefault("note_density", round(max(0.0, min(1.0, active / float(len(steps)))), 4))

    return features


def _collect_param_overrides(
    candidate: dict[str, Any],
    pattern: dict[str, Any],
    bars: int,
    beats_per_bar: int,
    dsp_module: str,
    role: str,
) -> dict[str, float]:
    raw_items: list[tuple[str, float]] = list(
        _derive_pattern_features(pattern, bars, beats_per_bar).items()
    )

    for container in (pattern, candidate):
        p_dict = container.get("params") if isinstance(container, dict) else None
        if isinstance(p_dict, dict):
            for k, v in p_dict.items():
                if isinstance(k, str) and k.strip() and _is_finite_number(v):
                    raw_items.append((k.strip(), float(v)))

    alias_map: dict[str, str] = {}
    for key in (dsp_module.strip().lower(), role.strip().lower()):
        if key in PARAM_ALIASES:
            alias_map.update(PARAM_ALIASES[key])

    resolved: dict[str, float] = {}
    for raw_key, raw_val in raw_items:
        if raw_key == "avg_midi_norm":
            continue
        target_id = alias_map.get(raw_key, raw_key)
        resolved[target_id] = _scale_to_target(target_id, raw_key, raw_val)

    return resolved


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline-WAV-Wrapper um dsp_test_host mit realen Modul-Parametern")
    parser.add_argument("--pattern-json", required=True)
    parser.add_argument("--wav-out", required=True)
    parser.add_argument("--max-params", type=int, default=32)
    args = parser.parse_args()

    if not HOST_BIN.exists():
        print(f"[render_offline] Host-Binary fehlt: {HOST_BIN}", file=sys.stderr)
        return 1

    payload = json.loads(Path(args.pattern_json).read_text(encoding="utf-8"))
    candidate = payload.get("candidate") if isinstance(payload.get("candidate"), dict) else {}
    pattern = candidate.get("pattern") if isinstance(candidate.get("pattern"), dict) else {}
    project = payload.get("project") if isinstance(payload.get("project"), dict) else {}
    target = payload.get("target") if isinstance(payload.get("target"), dict) else {}

    dsp_module = str(target.get("dsp_module") or "dub_chord")
    role = str(target.get("role") or "dub_chord")
    so_path = _resolve_so(dsp_module, role)
    if so_path is None:
        print(f"[render_offline] Kein passendes .so gefunden für {dsp_module}/{role}", file=sys.stderr)
        return 1

    bpm = max(60.0, min(200.0, float(project.get("bpm", 128.0) or 128.0)))
    bars = max(1, min(16, int(pattern.get("bars", target.get("bars", 4)) or 4)))
    beats_per_bar = 4
    ts = project.get("time_signature")
    if isinstance(ts, list) and ts:
        beats_per_bar = max(1, int(ts[0]))
    duration_sec = max(0.5, min(30.0, bars * beats_per_bar * (60.0 / bpm)))
    seed = int(candidate.get("seed", payload.get("seed", 424242)) or 424242)

    param_overrides = _collect_param_overrides(candidate, pattern, bars, beats_per_bar, dsp_module, role)

    wav_out = Path(args.wav_out)
    wav_out.parent.mkdir(parents=True, exist_ok=True)

    cmd: list[str] = [
        str(HOST_BIN),
        str(so_path),
        str(wav_out),
        "--seed",
        str(seed),
        "--duration",
        f"{duration_sec:.4f}",
        "--sr",
        "44100",
        "--no-det-check",
    ]

    for pid, val in list(param_overrides.items())[: max(0, args.max_params)]:
        if "=" in pid or any(ch.isspace() for ch in pid):
            continue
        cmd.extend(["--param", f"{pid}={val:.6g}"])

    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    if proc.returncode != 0 or not wav_out.exists():
        print(
            f"[render_offline] dsp_test_host fehlgeschlagen (rc={proc.returncode}): {proc.stderr.strip()}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
