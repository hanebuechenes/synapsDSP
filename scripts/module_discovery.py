#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import json
import re
import subprocess
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
MODULES_DIR = REPO_ROOT / "modules"
HOST_BIN = REPO_ROOT / "build/bin/linux_x86_64/dsp_test_host"

ROLE_HINTS: dict[str, list[str]] = {
    "kick": ["kick", "punch", "bass_drum", "kick_sub", "techno_drum"],
    "bass": ["sub", "bass", "sub_voice", "tectonic", "subterranea", "magma"],
    "dub_chord": ["dub_chord", "chord", "spacedrone", "dark_pad_drone", "diffus_kammer"],
    "melody": ["spacedrone", "hypnotic_arp", "dub_chord", "plaits_voice", "planet", "solaris", "fm_blip", "reso_bleep", "stab", "arp", "formant", "pad", "bell", "kalimba", "pluck"],
    "perc": ["perc", "hat", "glitch", "impulse", "kaskaden",  "membran", "snare"],
}


def _file_sha256_prefix(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()[:16]


def _probe_host_params(so_path: Path) -> list[str]:
    if not HOST_BIN.exists():
        return []
    for flag in ("--list-params", "--params", "--describe"):
        try:
            proc = subprocess.run(
                [str(HOST_BIN), str(so_path), flag],
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            out = (proc.stdout or "") + "\n" + (proc.stderr or "")
            if proc.returncode == 0 and out.strip():
                names = re.findall(r"\b([a-z][a-z0-9_]{1,31})\b", out)
                filtered = [
                    n for n in dict.fromkeys(names)
                    if n not in {"param", "params", "float", "default", "min", "max", "value", "id", "name"}
                ]
                if filtered:
                    return filtered[:32]
        except Exception:
            continue
    return []


def _preset_stem_to_label(stem: str) -> str:
    if "_" in stem and stem.split("_", 1)[0].isdigit():
        return stem.split("_", 1)[1]
    return stem


def _load_manifest_data(mod_dir: Path) -> tuple[dict[str, Any], list[dict[str, Any]], list[str]]:
    manifest_path = mod_dir / "manifest.json"
    if not manifest_path.exists():
        return {}, [], []
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception:
        return {}, [], []
    if not isinstance(data, dict):
        return {}, [], []

    param_specs: list[dict[str, Any]] = []
    param_ids: list[str] = []
    raw_params = data.get("params")
    if isinstance(raw_params, list):
        for idx, item in enumerate(raw_params):
            if not isinstance(item, dict):
                continue
            pid = str(item.get("id") or "").strip()
            if not pid:
                continue
            spec: dict[str, Any] = {
                "index": int(item["index"]) if isinstance(item.get("index"), (int, float)) else idx,
                "id": pid,
                "name": str(item.get("name") or pid),
                "group": str(item.get("group") or ""),
                "unit": str(item.get("unit") or ""),
                "curve": str(item.get("curve") or "linear"),
            }
            for num_k in ("min", "max", "default", "step"):
                val = item.get(num_k)
                if isinstance(val, (int, float)) and not isinstance(val, bool):
                    spec[num_k] = float(val)
            param_specs.append(spec)
            if pid not in param_ids:
                param_ids.append(pid)

    preset_names: list[str] = []
    raw_presets = data.get("presets")
    if isinstance(raw_presets, list):
        for p_entry in raw_presets:
            if isinstance(p_entry, str) and p_entry.strip():
                stem = Path(p_entry.strip()).stem
                label = _preset_stem_to_label(stem)
                if label and label not in preset_names:
                    preset_names.append(label)

    return data, param_specs, preset_names


def _discover_presets(mod_dir: Path, manifest_presets: list[str]) -> list[str]:
    merged: list[str] = list(manifest_presets)
    presets_dir_name = "presets"
    manifest_path = mod_dir / "manifest.json"
    if manifest_path.exists():
        try:
            mdata = json.loads(manifest_path.read_text(encoding="utf-8"))
            if isinstance(mdata, dict) and isinstance(mdata.get("presets_dir"), str) and mdata["presets_dir"].strip():
                presets_dir_name = mdata["presets_dir"].strip()
        except Exception:
            pass

    p_dir = mod_dir / presets_dir_name
    if p_dir.is_dir():
        for pf in sorted(p_dir.glob("*.json")):
            label = _preset_stem_to_label(pf.stem)
            if label and label not in merged:
                merged.append(label)

    return merged


def _infer_roles(module_name: str, manifest_data: dict[str, Any] | None = None) -> list[str]:
    parts = [module_name.lower()]
    if isinstance(manifest_data, dict):
        cat = manifest_data.get("category")
        if isinstance(cat, str) and cat.strip():
            parts.append(cat.strip().lower())
        tags = manifest_data.get("tags")
        if isinstance(tags, list):
            parts.extend(str(t).strip().lower() for t in tags if isinstance(t, str) and t.strip())
    haystack = " ".join(parts)

    matched: list[str] = []
    for role, keywords in ROLE_HINTS.items():
        if any(kw in haystack for kw in keywords):
            matched.append(role)
    if not matched:
        matched = ["melody", "dub_chord", "perc"]
    return matched


def discover_modules(probe_params: bool = False) -> list[dict[str, Any]]:
    discovered: list[dict[str, Any]] = []
    if not MODULES_DIR.exists():
        return discovered

    for mod_dir in sorted(MODULES_DIR.glob("*.synapsdsp")):
        mod_name = mod_dir.name[: -len(".synapsdsp")]
        so_candidates = sorted(mod_dir.glob("bin/linux_x86_64/lib*.so"))
        if not so_candidates:
            continue
        so_path = so_candidates[0]
        stat = so_path.stat()

        manifest_data, param_specs, manifest_presets = _load_manifest_data(mod_dir)
        presets = _discover_presets(mod_dir, manifest_presets)
        manifest_param_ids = [s["id"] for s in param_specs]

        if manifest_param_ids:
            param_names = manifest_param_ids
        elif probe_params:
            param_names = _probe_host_params(so_path)
        else:
            param_names = []

        discovered.append(
            {
                "module": mod_name,
                "so_path": str(so_path.resolve()),
                "so_rel": str(so_path.relative_to(REPO_ROOT)),
                "manifest_path": str((mod_dir / "manifest.json").resolve()) if (mod_dir / "manifest.json").exists() else None,
                "mtime": stat.st_mtime,
                "size_bytes": stat.st_size,
                "sha256_16": _file_sha256_prefix(so_path),
                "roles": _infer_roles(mod_name, manifest_data),
                "presets": presets,
                "params": param_names,
                "param_specs": param_specs,
            }
        )
    return discovered


def main() -> int:
    mods = discover_modules(probe_params=False)
    print(json.dumps({"count": len(mods), "modules": mods}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
