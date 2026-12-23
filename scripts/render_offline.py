#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import json
import math
import random
import shutil
import subprocess
import sys
import tempfile
import wave
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

from module_discovery import discover_modules as _discover_dsp_modules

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

PARAM_ALIASES: dict[str, dict[str, str]] = {
    # synapsbrain_kick_note_density_decoupled_v1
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


def _discovered_so_map() -> tuple[dict[str, Path], dict[str, list[Path]]]:
    by_mod: dict[str, Path] = {}
    by_role: dict[str, list[Path]] = {}
    for entry in _discover_dsp_modules(probe_params=False):
        m_name = str(entry["module"]).lower()
        so_p = Path(entry["so_path"])
        by_mod[m_name] = so_p
        for r in entry.get("roles", []):
            by_role.setdefault(str(r).lower(), []).append(so_p)
    return by_mod, by_role


def _resolve_so(dsp_module: str, role: str, explicit_so: str = "") -> Path | None:
    if explicit_so:
        ep = Path(explicit_so)
        if not ep.is_absolute():
            ep = REPO_ROOT / ep
        if ep.exists():
            return ep.resolve()

    by_mod, by_role = _discovered_so_map()
    mod_key = dsp_module.strip().lower()
    role_key = role.strip().lower()

    if mod_key in by_mod and by_mod[mod_key].exists():
        return by_mod[mod_key].resolve()

    for key in (mod_key, role_key):
        rel = MODULE_MAP.get(key)
        if rel:
            candidate = REPO_ROOT / rel
            if candidate.exists():
                return candidate.resolve()

    if role_key in by_role:
        for cand in by_role[role_key]:
            if cand.exists():
                return cand.resolve()

    return None
def _module_dir_for_so(so_path: Path) -> Path | None:
    # Erwartet .../modules/<name>.synapsdsp/bin/<arch>/lib*.so
    for anc in [so_path.parent, *so_path.parents]:
        if anc.name.endswith(".synapsdsp") and anc.is_dir():
            return anc
        if anc == REPO_ROOT:
            break
    return None


def _load_manifest_info(so_path: Path) -> tuple[dict[str, dict[str, float]], list[Path]]:
    mod_dir = _module_dir_for_so(so_path)
    specs: dict[str, dict[str, float]] = {}
    presets: list[Path] = []
    if mod_dir is None:
        return specs, presets

    manifest_path = mod_dir / "manifest.json"
    if manifest_path.exists():
        try:
            data = json.loads(manifest_path.read_text(encoding="utf-8"))
            for p_item in data.get("params") or []:
                if isinstance(p_item, dict) and isinstance(p_item.get("id"), str):
                    pid = p_item["id"].strip()
                    spec: dict[str, float] = {}
                    for k in ("min", "max", "default", "step"):
                        if _is_finite_number(p_item.get(k)):
                            spec[k] = float(p_item[k])
                    specs[pid] = spec
            for rel_p in data.get("presets") or []:
                if isinstance(rel_p, str) and rel_p.strip():
                    cand = (mod_dir / rel_p.strip()).resolve()
                    if cand.exists():
                        presets.append(cand)
        except Exception:
            pass

    if not presets:
        p_dir = mod_dir / "presets"
        if p_dir.is_dir():
            presets = sorted(p_dir.glob("*.json"))

    return specs, presets


def _load_preset_params(
    presets: list[Path],
    seed: int,
    role: str,
    style: str,
) -> dict[str, float]:
    if not presets:
        return {}
    role_l = role.lower()
    style_l = style.lower()
    scored: list[tuple[int, Path]] = []
    for pr in presets:
        name_l = pr.stem.lower()
        score = 0
        if role_l and role_l in name_l:
            score += 3
        if "deep" in name_l and "deep" in style_l:
            score += 2
        if "dub" in name_l and ("chord" in role_l or "dub" in style_l):
            score += 2
        if "sub" in name_l and ("bass" in role_l or "sub" in role_l):
            score += 2
        scored.append((score, pr))

    scored.sort(key=lambda x: (-x[0], x[1].name))
    top_score = scored[0][0]
    if role_l in {"kick", "deep_kick"}:
        pool = [pr for sc, pr in scored if sc >= 2] or [pr for _, pr in scored]
    else:
        pool = [pr for sc, pr in scored if sc == top_score] if top_score > 0 else [pr for _, pr in scored]
    chosen = pool[abs(int(seed)) % len(pool)]

    try:
        pdata = json.loads(chosen.read_text(encoding="utf-8"))
        raw_params = pdata.get("params") if isinstance(pdata, dict) else {}
        if isinstance(raw_params, dict):
            return {
                str(k).strip(): float(v)
                for k, v in raw_params.items()
                if isinstance(k, str) and k.strip() and _is_finite_number(v)
            }
    except Exception:
        pass
    return {}


def _is_finite_number(val: Any) -> bool:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        return False
    return math.isfinite(float(val))


def _midi_to_hz(midi: float) -> float:
    return 440.0 * (2.0 ** ((midi - 69.0) / 12.0))


def _clamp_to_spec(param_id: str, val: float, spec: dict[str, float] | None) -> float:
    out = float(val)
    if spec:
        if "min" in spec and "max" in spec and spec["min"] <= spec["max"]:
            out = max(spec["min"], min(spec["max"], out))
        step = spec.get("step", 0.0)
        if step and step > 0.0 and spec.get("min") is not None:
            base = spec["min"]
            out = base + round((out - base) / step) * step
            if "max" in spec:
                out = max(spec["min"], min(spec["max"], out))
    return out


def _scale_to_target(
    param_id: str,
    raw_key: str,
    val: float,
    spec: dict[str, float] | None = None,
) -> float:
    if param_id == "note":
        if raw_key == "avg_midi_norm":
            scaled = 24.0 + max(0.0, min(1.0, val)) * 60.0
        else:
            scaled = max(12.0, min(108.0, val))
        return round(_clamp_to_spec(param_id, scaled, spec), 2)

    if param_id == "root" and (spec or {}).get("unit") == "st":
        if raw_key in ("midi", "avg_midi"):
            scaled = max(24.0, min(96.0, val)) - 60.0
        elif raw_key == "avg_midi_norm":
            scaled = (max(0.0, min(1.0, val)) - 0.5) * 48.0
        else:
            scaled = val
        return round(_clamp_to_spec(param_id, scaled, spec), 2)

    if param_id in ("root_hz", "freq_hz", "pitch_hz", "base_hz"):
        if raw_key in ("avg_midi", "midi"):
            scaled = _midi_to_hz(max(24.0, min(96.0, val)))
        elif raw_key == "avg_midi_norm":
            scaled = _midi_to_hz(24.0 + max(0.0, min(1.0, val)) * 60.0)
        else:
            scaled = val
        return round(_clamp_to_spec(param_id, scaled, spec), 2)

    if param_id == "cutoff_hz":
        if raw_key == "cutoff" and 0.0 <= val <= 1.0:
            lo = spec.get("min", 140.0) if spec else 140.0
            hi = spec.get("max", 6400.0) if spec else 6400.0
            scaled = lo * ((max(lo, hi) / max(1.0, lo)) ** val)
            return round(_clamp_to_spec(param_id, scaled, spec), 2)
        return round(_clamp_to_spec(param_id, val, spec), 2)

    if param_id == "decay_ms":
        if raw_key == "note_density" and 0.0 <= val <= 1.0:
            scaled = 80.0 + val * 1200.0
            return round(_clamp_to_spec(param_id, scaled, spec), 1)
        return round(_clamp_to_spec(param_id, val, spec), 1)

    if param_id in ("reso", "drive", "punch", "decay", "dub_tail", "sweep", "space", "echo_fb", "cutoff", "warmth", "glide", "sub_boost", "sub_oct", "pulse_rate", "stereo_detune", "detune", "env_amt", "echo_time", "stereo_w", "drone", "sub", "stereo"):
        if raw_key in ("avg_velocity", "velocity") and val > 1.0:
            scaled = max(0.0, min(1.0, val / 127.0))
        else:
            scaled = max(0.0, min(1.0, val))
        return round(_clamp_to_spec(param_id, scaled, spec), 4)

    return round(_clamp_to_spec(param_id, val, spec), 6)


def _normalize_events_to_notes(pattern: dict[str, Any], bars: int, beats_per_bar: int) -> list[dict[str, float]]:
    notes_out: list[dict[str, float]] = []
    steps_per_beat = 4
    total_steps = max(1, bars * beats_per_bar * steps_per_beat)

    raw_events = pattern.get("events")
    if isinstance(raw_events, list) and raw_events:
        for idx, ev in enumerate(raw_events):
            if not isinstance(ev, dict):
                continue
            ev_type = str(ev.get("type", ev.get("kind", "note"))).lower()
            if ev_type in {"note_off", "cc", "automation"}:
                continue
            if "step" in ev and _is_finite_number(ev.get("step")):
                st = float(ev["step"])
            elif "tick" in ev and _is_finite_number(ev.get("tick")):
                st = float(ev["tick"]) / 60.0
            elif "time_beats" in ev and _is_finite_number(ev.get("time_beats")):
                st = float(ev["time_beats"]) * steps_per_beat
            else:
                st = float(idx) * 2.0

            dur_steps = 2.0
            for dk in ("duration_steps", "dur_steps", "len_steps", "length_steps"):
                if _is_finite_number(ev.get(dk)) and float(ev[dk]) > 0.0:
                    dur_steps = float(ev[dk])
                    break
            else:
                if _is_finite_number(ev.get("duration_ticks")) and float(ev["duration_ticks"]) > 0.0:
                    dur_steps = max(0.25, float(ev["duration_ticks"]) / 60.0)
                elif _is_finite_number(ev.get("duration_beats")) and float(ev["duration_beats"]) > 0.0:
                    dur_steps = max(0.25, float(ev["duration_beats"]) * steps_per_beat)

            # synaps_drum_pitchless_event_v1
            midi_val: float | None = None
            for mk in ("midi", "note", "pitch"):
                if _is_finite_number(ev.get(mk)):
                    midi_val = float(ev[mk])
                    break
            if midi_val is None:
                role_hint = str(pattern.get("role") or pattern.get("loop_type") or "").lower()
                if role_hint in {"kick", "deep_kick", "hat", "perc", "rhythm", "drums"}:
                    midi_val = 36.0
                else:
                    continue

            vel_val = 0.8
            for vk in ("velocity", "vel", "amp"):
                if _is_finite_number(ev.get(vk)):
                    vv = float(ev[vk])
                    vel_val = vv / 127.0 if vv > 1.0 else vv
                    break

            notes_out.append({
                "step": max(0.0, min(float(total_steps - 0.01), st)),
                "dur_steps": max(0.25, min(float(total_steps), dur_steps)),
                "midi": max(12.0, min(120.0, midi_val)),
                "velocity": max(0.05, min(1.0, vel_val)),
            })

    if notes_out:
        notes_out.sort(key=lambda n: n["step"])
        return notes_out

    raw_notes = pattern.get("notes")
    if isinstance(raw_notes, list) and raw_notes:
        for idx, n in enumerate(raw_notes):
            if not isinstance(n, dict) or not _is_finite_number(n.get("midi")):
                continue
            st = float(n["step"]) if _is_finite_number(n.get("step")) else (float(n["tick"]) / 60.0 if _is_finite_number(n.get("tick")) else float(idx) * 2.0)
            dur_s = float(n["duration_steps"]) if _is_finite_number(n.get("duration_steps")) else (max(0.25, float(n["duration_ticks"]) / 60.0) if _is_finite_number(n.get("duration_ticks")) else 2.0)
            vv = float(n["velocity"]) if _is_finite_number(n.get("velocity")) else 0.8
            notes_out.append({
                "step": max(0.0, min(float(total_steps - 0.01), st)),
                "dur_steps": max(0.25, min(float(total_steps), dur_s)),
                "midi": max(12.0, min(120.0, float(n["midi"]))),
                "velocity": max(0.05, min(1.0, vv / 127.0 if vv > 1.0 else vv)),
            })
        notes_out.sort(key=lambda n: n["step"])
    return notes_out


def _derive_pattern_features(pattern: dict[str, Any], bars: int, beats_per_bar: int) -> dict[str, float]:
    norm_notes = _normalize_events_to_notes(pattern, bars, beats_per_bar)
    steps = pattern.get("steps")
    total_beats = max(1.0, float(bars * beats_per_bar))

    features: dict[str, float] = {}
    if norm_notes:
        vels = [n["velocity"] for n in norm_notes]
        midis = [n["midi"] for n in norm_notes]
        features["note_density"] = round(min(1.0, len(norm_notes) / (total_beats * 4.0)), 4)
        if vels:
            features["avg_velocity"] = round(sum(vels) / len(vels), 4)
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
    manifest_specs: dict[str, dict[str, float]] | None = None,
    preset_params: dict[str, float] | None = None,
) -> dict[str, float]:
    specs = manifest_specs or {}
    resolved: dict[str, float] = {}

    # 1. Manifest-Defaults als saubere Basis
    for pid, pspec in specs.items():
        if "default" in pspec:
            resolved[pid] = round(_clamp_to_spec(pid, pspec["default"], pspec), 6)

    # 2. Preset-Parameter über Defaults legen
    if preset_params:
        for pid, pval in preset_params.items():
            resolved[pid] = round(_clamp_to_spec(pid, pval, specs.get(pid)), 6)

    # 3. Abgeleitete Pattern-Features + Pattern/Candidate-Params anwenden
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

    role_key = role.strip().lower()
    for raw_key, raw_val in raw_items:
        if raw_key == "avg_midi_norm":
            continue
        target_id = alias_map.get(raw_key, raw_key)
        pspec = specs.get(target_id)
        scaled = _scale_to_target(target_id, raw_key, raw_val, None if (specs and target_id not in specs) else pspec)
        if role_key in {"kick", "deep_kick"} and target_id == "level" and target_id in resolved:
            resolved[target_id] = round(0.65 * float(resolved[target_id]) + 0.35 * float(scaled), 6)
        else:
            resolved[target_id] = scaled
    if "level" in resolved and role_key in {"melody", "dub_chord"}:
        floor_level = 0.85 if role_key == "melody" else 0.72
        resolved["level"] = round(max(float(resolved["level"]), floor_level), 4)

    return resolved


def _run_host_segment(
    so_path: Path,
    seg_wav: Path,
    seed: int,
    duration_sec: float,
    param_overrides: dict[str, float],
    max_params: int,
) -> bool:
    cmd: list[str] = [
        str(HOST_BIN),
        str(so_path),
        str(seg_wav),
        "--seed",
        str(seed),
        "--duration",
        f"{duration_sec:.4f}",
        "--sr",
        "44100",
        "--no-det-check",
    ]
    for pid, val in list(param_overrides.items())[: max(0, max_params)]:
        if "=" in pid or any(ch.isspace() for ch in pid):
            continue
        cmd.extend(["--param", f"{pid}={val:.6g}"])

    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    return proc.returncode == 0 and seg_wav.exists()


import struct


def _read_riff_wav(path: Path) -> tuple[tuple[int, int, int, int], bytes] | None:
    raw = path.read_bytes()
    if len(raw) < 44 or raw[0:4] != b"RIFF" or raw[8:12] != b"WAVE":
        return None
    pos = 12
    fmt_info: tuple[int, int, int, int] | None = None
    data_bytes: bytes | None = None
    n = len(raw)
    while pos + 8 <= n:
        chunk_id = raw[pos : pos + 4]
        chunk_size = struct.unpack_from("<I", raw, pos + 4)[0]
        payload_start = pos + 8
        payload_end = min(n, payload_start + chunk_size)
        if chunk_id == b"fmt " and (payload_end - payload_start) >= 16:
            audio_fmt, channels, sample_rate, _byte_rate, _block_align, bits_per_sample = struct.unpack_from(
                "<HHIIHH", raw, payload_start
            )
            fmt_info = (audio_fmt, channels, sample_rate, bits_per_sample)
        elif chunk_id == b"data":
            data_bytes = raw[payload_start:payload_end]
        pos = payload_start + chunk_size + (chunk_size & 1)
    if fmt_info is None or data_bytes is None:
        return None
    return fmt_info, data_bytes


def _write_riff_wav(path: Path, fmt_info: tuple[int, int, int, int], data_bytes: bytes) -> bool:
    audio_fmt, channels, sample_rate, bits_per_sample = fmt_info
    block_align = max(1, channels * (bits_per_sample // 8))
    byte_rate = sample_rate * block_align
    fmt_chunk = struct.pack("<HHIIHH", audio_fmt, channels, sample_rate, byte_rate, block_align, bits_per_sample)
    data_size = len(data_bytes)
    riff_size = 4 + (8 + len(fmt_chunk)) + (8 + data_size)
    out = bytearray()
    out.extend(b"RIFF")
    out.extend(struct.pack("<I", riff_size))
    out.extend(b"WAVEfmt ")
    out.extend(struct.pack("<I", len(fmt_chunk)))
    out.extend(fmt_chunk)
    out.extend(b"data")
    out.extend(struct.pack("<I", data_size))
    out.extend(data_bytes)
    path.write_bytes(bytes(out))
    return path.exists()


def _apply_short_edge_fade(
    data_bytes: bytes,
    fmt_info: tuple[int, int, int, int],
    fade_ms: float = 3.0,
) -> bytes:
    audio_fmt, channels, sample_rate, bits_per_sample = fmt_info
    if audio_fmt != 3 or bits_per_sample != 32 or channels < 1 or sample_rate <= 0:
        return data_bytes
    sample_count = len(data_bytes) // 4
    frame_count = sample_count // channels
    fade_frames = min(frame_count // 4, max(1, int(sample_rate * (fade_ms / 1000.0))))
    if fade_frames <= 1:
        return data_bytes

    samples = list(struct.unpack_from(f"<{sample_count}f", data_bytes, 0))
    # Fade-In am Segmentstart
    for f in range(fade_frames):
        gain = f / float(fade_frames)
        base = f * channels
        for ch in range(channels):
            samples[base + ch] *= gain
    # Fade-Out am Segmentende
    tail_start = frame_count - fade_frames
    for f in range(fade_frames):
        gain = 1.0 - (f / float(fade_frames))
        base = (tail_start + f) * channels
        for ch in range(channels):
            samples[base + ch] *= gain

    return struct.pack(f"<{len(samples)}f", *samples)


def _render_drum_grid_wav(
    so_path: Path,
    wav_out: Path,
    norm_notes: list[dict[str, float]],
    base_overrides: dict[str, float],
    manifest_specs: dict[str, dict[str, float]],
    role: str,
    seed: int,
    duration_sec: float,
    total_steps: float,
    max_params: int,
    sr: int = 44100,
) -> bool:
    import struct

    total_frames = max(1, int(round(duration_sec * sr)))
    sec_per_step = duration_sec / max(1.0, total_steps)
    mix_l = [0.0] * total_frames
    mix_r = [0.0] * total_frames

    # Events auf Step-Raster deduplizieren (verhindert 0.09s-Cluster bei Kick/Drums)
    by_step: dict[int, dict[str, float]] = {}
    for n in norm_notes:
        st_idx = max(0, min(int(total_steps) - 1, int(round(float(n.get("step", 0.0))))))
        prev = by_step.get(st_idx)
        if prev is None or float(n.get("velocity", 0.8)) > float(prev.get("velocity", 0.8)):
            by_step[st_idx] = n

    if not by_step:
        by_step[0] = {"step": 0.0, "midi": 36.0, "velocity": 0.9}

    # Hit-Dauer begrenzen, damit Tails nicht unkontrolliert in den nächsten Beat schmieren
    avg_dur_steps = (
        sum(max(0.25, float(n.get("dur_steps", 1.5) or 1.5)) for n in by_step.values()) / max(1, len(by_step))
    )
    hit_dur = min(max(0.14, sec_per_step * max(0.85, avg_dur_steps * 0.95)), 0.85)

    with tempfile.TemporaryDirectory(prefix="synaps_drum_") as tmpdir:
        tmp_p = Path(tmpdir)
        for idx, st_idx in enumerate(sorted(by_step.keys())):
            n = by_step[st_idx]
            vel = max(0.15, min(1.0, float(n.get("velocity", 0.85))))
            seg_params = _apply_note_to_params(
                base_overrides, n.get("midi", 36.0), vel, manifest_specs, role=role
            )
            if "level" in seg_params:
                seg_params["level"] = round(max(0.05, min(1.35, seg_params["level"] * (0.65 + 0.35 * vel))), 4)

            seg_wav = tmp_p / f"hit_{idx:03d}.wav"
            seg_seed = (seed + st_idx * 7919 + idx * 101) & 0xFFFFFFFF
            if not _run_host_segment(so_path, seg_wav, seg_seed, hit_dur, seg_params, max_params):
                continue

            parsed = _read_riff_wav(seg_wav)
            if parsed is None:
                continue
            fmt_info, data_bytes = parsed
            if len(fmt_info) == 4:
                fmt_tag, ch, seg_sr, bits = fmt_info
            else:
                fmt_tag = fmt_info[0]
                ch = fmt_info[1]
                seg_sr = fmt_info[2]
                bits = fmt_info[4] if len(fmt_info) > 4 else 32
            if fmt_tag != 3 or seg_sr != sr or bits != 32 or ch < 1:
                continue

            n_samp = len(data_bytes) // 4
            vals = struct.unpack(f"<{n_samp}f", data_bytes[: n_samp * 4])
            seg_frames = n_samp // ch
            fade_n = min(64, seg_frames // 4)

            offset = int(round(st_idx * sec_per_step * sr))
            for f in range(seg_frames):
                dst = offset + f
                if dst >= total_frames:
                    break
                env = 1.0
                if fade_n > 0:
                    if f < fade_n:
                        env *= f / float(fade_n)
                    if f >= seg_frames - fade_n:
                        env *= (seg_frames - f) / float(fade_n)
                l_val = vals[f * ch] * env
                r_val = vals[f * ch + (1 if ch > 1 else 0)] * env
                mix_l[dst] += l_val
                mix_r[dst] += r_val

    peak = max(max((abs(x) for x in mix_l), default=0.0), max((abs(x) for x in mix_r), default=0.0))
    if peak > 1.25:
        gain = 0.98 / peak
        mix_l = [x * gain for x in mix_l]
        mix_r = [x * gain for x in mix_r]

    interleaved = [0.0] * (total_frames * 2)
    for i in range(total_frames):
        interleaved[2 * i] = mix_l[i]
        interleaved[2 * i + 1] = mix_r[i]

    fmt_tuple = (3, 2, sr, 32)
    return _write_riff_wav(wav_out, fmt_tuple, struct.pack(f"<{len(interleaved)}f", *interleaved))


def _concat_wav_segments(segment_paths: list[Path], out_wav: Path) -> bool:
    if not segment_paths:
        return False
    if len(segment_paths) == 1:
        shutil.copyfile(segment_paths[0], out_wav)
        return out_wav.exists()

    first = _read_riff_wav(segment_paths[0])
    if first is None:
        return False
    base_fmt, first_data = first
    frames_all = bytearray(_apply_short_edge_fade(first_data, base_fmt))

    for sp in segment_paths[1:]:
        parsed = _read_riff_wav(sp)
        if parsed is None:
            return False
        seg_fmt, seg_data = parsed
        if seg_fmt != base_fmt:
            return False
        frames_all.extend(_apply_short_edge_fade(seg_data, base_fmt))

    return _write_riff_wav(out_wav, base_fmt, bytes(frames_all))


def _apply_melody_lift(params: dict[str, float], vel_val: float, manifest_specs: dict[str, dict[str, float]]) -> dict[str, float]:
    out = dict(params)
    vel_norm = max(0.0, min(1.0, float(vel_val)))
    if "cutoff_hz" in out:
        hi_cut = manifest_specs.get("cutoff_hz", {}).get("max", 6400.0)
        target_cut = 2800.0 + vel_norm * 2400.0
        out["cutoff_hz"] = round(min(hi_cut, max(out["cutoff_hz"], target_cut)), 2)
    if "root_hz" in out:
        hi_root = manifest_specs.get("root_hz", {}).get("max", 260.0)
        target_root = min(hi_root, hi_root * (0.78 + 0.22 * vel_norm))
        out["root_hz"] = round(max(out["root_hz"], target_root), 2)
    if "base_hz" in out or "base_hz" in manifest_specs:
        lo_base = manifest_specs.get("base_hz", {}).get("min", 45.0)
        hi_base = manifest_specs.get("base_hz", {}).get("max", 440.0)
        target_base = 220.0 + vel_norm * 140.0
        cur_base = float(out.get("base_hz", target_base))
        while cur_base < 190.0 and (cur_base * 2.0) <= hi_base:
            cur_base *= 2.0
        out["base_hz"] = round(min(hi_base, max(lo_base, cur_base, target_base)), 2)
    if "trans" in out or "trans" in manifest_specs:
        lo_tr = manifest_specs.get("trans", {}).get("min", -24.0)
        hi_tr = manifest_specs.get("trans", {}).get("max", 24.0)
        target_tr = 12.0 + vel_norm * 6.0
        cur_tr = float(out.get("trans", 0.0)) + 12.0
        out["trans"] = round(min(hi_tr, max(lo_tr, cur_tr, target_tr)), 2)
    if "warmth" in out:
        out["warmth"] = round(min(float(out["warmth"]), 0.45), 3)
    return out


def _apply_note_to_params(
    base_params: dict[str, float],
    midi_val: float,
    vel_val: float,
    manifest_specs: dict[str, dict[str, float]],
    role: str = "",
) -> dict[str, float]:
    seg_p = dict(base_params)
    effective_midi = float(midi_val)
    if role.lower() == "melody":
        while effective_midi < 60.0:
            effective_midi += 12.0
        if effective_midi > 84.0:
            effective_midi = 72.0 + ((effective_midi - 72.0) % 12.0)

    if "note" in manifest_specs or "note" in seg_p:
        seg_p["note"] = _scale_to_target("note", "midi", effective_midi, manifest_specs.get("note"))
    if "root_hz" in manifest_specs or "root_hz" in seg_p:
        scaled_root = _scale_to_target("root_hz", "midi", effective_midi, manifest_specs.get("root_hz"))
        seg_p["root_hz"] = scaled_root
    if "base_hz" in manifest_specs or "base_hz" in seg_p:
        seg_p["base_hz"] = _scale_to_target("base_hz", "midi", effective_midi, manifest_specs.get("base_hz"))
    if role.lower() == "melody":
        seg_p = _apply_melody_lift(seg_p, vel_val, manifest_specs)
    if "root" in manifest_specs and manifest_specs["root"].get("unit") == "st":
        seg_p["root"] = _scale_to_target("root", "midi", effective_midi, manifest_specs.get("root"))
    if "drive" in manifest_specs or "drive" in seg_p:
        seg_p["drive"] = _scale_to_target("drive", "velocity", vel_val, manifest_specs.get("drive"))
    if ("trans" in manifest_specs or "trans" in seg_p) and role.lower() != "melody":
        seg_p["trans"] = _scale_to_target("trans", "midi", effective_midi, manifest_specs.get("trans"))
    return seg_p


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline-WAV-Wrapper um dsp_test_host mit Preset-, Manifest- und Event-Sequenz-Support")
    parser.add_argument("--pattern-json", required=True)
    parser.add_argument("--wav-out", required=True)
    parser.add_argument("--max-params", type=int, default=32)
    parser.add_argument("--so-path", default="")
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
    style = str(project.get("style") or target.get("style") or "deep_techno")
    so_path = _resolve_so(dsp_module, role, str(target.get("so_path") or args.so_path or ""))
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

    manifest_specs, presets = _load_manifest_info(so_path)
    preset_params = _load_preset_params(presets, seed, role, style)
    base_overrides = _collect_param_overrides(
        candidate=candidate,
        pattern=pattern,
        bars=bars,
        beats_per_bar=beats_per_bar,
        dsp_module=dsp_module,
        role=role,
        manifest_specs=manifest_specs,
        preset_params=preset_params,
    )

    wav_out = Path(args.wav_out)
    wav_out.parent.mkdir(parents=True, exist_ok=True)

    norm_notes = _normalize_events_to_notes(pattern, bars, beats_per_bar)
    steps_per_beat = 4
    total_steps = float(bars * beats_per_bar * steps_per_beat)
    sec_per_step = duration_sec / max(1.0, total_steps)

    if role.lower() in {"kick", "hat", "perc"} and norm_notes:
        if _render_drum_grid_wav(
            so_path=so_path,
            wav_out=wav_out,
            norm_notes=norm_notes,
            base_overrides=base_overrides,
            manifest_specs=manifest_specs,
            role=role,
            seed=seed,
            duration_sec=duration_sec,
            total_steps=total_steps,
            max_params=args.max_params,
        ):
            return 0

    # Wenn mehrere Noten/Events vorliegen, zeitliche Segmente bauen
    if len(norm_notes) >= 2:
        segments: list[tuple[float, float, dict[str, float], int]] = []
        cursor_step = 0.0
        for idx, n in enumerate(norm_notes):
            st = max(cursor_step, n["step"])
            if st > cursor_step + 0.05:
                # Kurze Pause/Rest mit abgesenktem Level oder Preset-Basis
                rest_p = dict(base_overrides)
                if role.lower() == "melody":
                    rest_p = _apply_melody_lift(rest_p, 0.5, manifest_specs)
                if "level" in rest_p:
                    rest_p["level"] = round(max(0.0, rest_p["level"] * (0.35 if role.lower() == "melody" else 0.15)), 4)
                segments.append((cursor_step * sec_per_step, (st - cursor_step) * sec_per_step, rest_p, seed + idx * 101 + 7))
            next_st = norm_notes[idx + 1]["step"] if idx + 1 < len(norm_notes) else total_steps
            seg_end = min(total_steps, max(st + 0.25, min(next_st, st + n["dur_steps"])))
            seg_dur = max(0.04, (seg_end - st) * sec_per_step)
            note_p = _apply_note_to_params(base_overrides, n["midi"], n["velocity"], manifest_specs, role=role)
            segments.append((st * sec_per_step, seg_dur, note_p, seed + idx * 101))
            cursor_step = seg_end

        if cursor_step < total_steps - 0.05:
            tail_p = dict(base_overrides)
            if role.lower() == "melody":
                tail_p = _apply_melody_lift(tail_p, 0.5, manifest_specs)
            if "level" in tail_p:
                tail_p["level"] = round(max(0.0, tail_p["level"] * (0.45 if role.lower() == "melody" else 0.25)), 4)
            segments.append((cursor_step * sec_per_step, (total_steps - cursor_step) * sec_per_step, tail_p, seed + 999))

        # Gesamtdauer auf duration_sec normieren
        raw_sum = sum(s[1] for s in segments)
        if raw_sum > 0:
            scale = duration_sec / raw_sum
            segments = [(s[0], max(0.03, s[1] * scale), s[2], s[3]) for s in segments]

        with tempfile.TemporaryDirectory(prefix="synaps_seg_") as tmpdir:
            tmp_p = Path(tmpdir)
            seg_files: list[Path] = []
            for s_idx, (_, s_dur, s_params, s_seed) in enumerate(segments[:24]):
                sp = tmp_p / f"seg_{s_idx:03d}.wav"
                if _run_host_segment(so_path, sp, s_seed, s_dur, s_params, args.max_params):
                    seg_files.append(sp)
            if seg_files and _concat_wav_segments(seg_files, wav_out):
                return 0

    fallback_params = _apply_melody_lift(base_overrides, 0.75, manifest_specs) if role.lower() == "melody" else dict(base_overrides)
    if role.lower() == "melody":
        rng = random.Random(int(seed))
        fallback_params = dict(fallback_params)
        for key, delta in (("note", 0.14), ("pitch", 0.14), ("timbre", 0.22), ("morph", 0.22), ("harmonics", 0.18), ("cutoff", 0.16), ("cutoff_hz", 180.0)):
            if key in fallback_params:
                val = float(fallback_params[key]) + rng.uniform(-delta, delta)
                spec = manifest_specs.get(key) if isinstance(manifest_specs, dict) else None
                if isinstance(spec, dict):
                    lo = spec.get("min")
                    hi = spec.get("max")
                    if isinstance(lo, (int, float)) and not isinstance(lo, bool):
                        val = max(float(lo), val)
                    if isinstance(hi, (int, float)) and not isinstance(hi, bool):
                        val = min(float(hi), val)
                elif key != "cutoff_hz":
                    val = max(0.0, min(1.0, val))
                else:
                    val = max(40.0, min(8000.0, val))
                fallback_params[key] = round(val, 4)
    if not _run_host_segment(so_path, wav_out, seed, duration_sec, fallback_params, args.max_params):
        print(f"[render_offline] dsp_test_host fehlgeschlagen für {so_path}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
