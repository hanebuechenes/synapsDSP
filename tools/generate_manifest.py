#!/usr/bin/env python3
"""Erzeugt manifest.json und Taxonomie-Eintraege fuer synapsDSP-Module."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import tools.synaps_gui as gui_mod  # noqa: E402

ROLE_RULES: list[tuple[tuple[str, ...], str, str]] = [
    (("kick", "snare", "hat", "hihat", "perc", "clap", "tom", "drum", "trigger"), "drum", "percussion"),
    (("sub", "bass", "acid", "303"), "bass", "synth"),
    (("delay", "echo", "verb", "reverb", "phaser", "flanger", "chorus", "duck", "chain_"), "fx", "spatial_time"),
    (("wash", "pad", "drone", "amb", "air", "botanica", "bio", "caustic"), "texture", "generative"),
]


def infer_role_family(module_slug: str) -> tuple[str, str]:
    low = module_slug.lower()
    for keys, role, family in ROLE_RULES:
        if any(k in low for k in keys):
            return role, family
    return "synth", "oscillator"


def find_library_rel(mod_dir: Path) -> str:
    candidates = sorted(mod_dir.glob("bin/linux_x86_64/*.so"))
    if candidates:
        return candidates[0].relative_to(mod_dir).as_posix()
    return f"bin/linux_x86_64/lib{mod_dir.name.replace('-', '_')}.so"


def build_manifest(
    mod_dir: Path,
    name: str | None = None,
    role: str | None = None,
    family: str | None = None,
    sample_rate: int = 48000,
    block_size: int = 256,
    audio_inputs: int = 0,
    audio_outputs: int = 2,
    param_count: int = 1,
) -> dict:
    slug = mod_dir.name.removesuffix(".synapsdsp")
    inferred_role, inferred_family = infer_role_family(slug)
    final_role = role or inferred_role
    final_family = family or inferred_family

    params = [
        {
            "index": i,
            "name": "gain" if i == 0 else f"param_{i}",
            "min": 0.0,
            "max": 1.0,
            "default": 0.5 if i == 0 else 0.0,
        }
        for i in range(max(0, param_count))
    ]

    return {
        "abi_version": "1.0",
        "id": slug,
        "name": name or slug.replace("_", " ").title(),
        "library": find_library_rel(mod_dir),
        "role": final_role,
        "family": final_family,
        "io": {
            "audio_inputs": audio_inputs,
            "audio_outputs": audio_outputs,
            "sample_rate": sample_rate,
            "block_size": block_size,
        },
        "parameters": params,
    }


def update_taxonomy_meta(
    meta_path: Path,
    module_dir_name: str,
    role: str,
    family: str,
    audit: str,
    force_meta: bool,
) -> None:
    if meta_path.exists():
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
    else:
        meta = {}

    engines = meta.setdefault("engines", {})
    if not isinstance(engines, dict):
        engines = {}
        meta["engines"] = engines

    existing = engines.get(module_dir_name)
    if not isinstance(existing, dict):
        engines[module_dir_name] = {
            "role": role,
            "family": family,
            "audit": audit,
        }
    else:
        if force_meta or "role" not in existing:
            existing["role"] = role
        if force_meta or "family" not in existing:
            existing["family"] = family
        if force_meta or "audit" not in existing:
            existing["audit"] = audit

    meta_path.write_text(
        json.dumps(meta, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Erzeugt manifest.json und Taxonomie-Eintraege fuer synapsDSP-Module."
    )
    parser.add_argument(
        "targets",
        nargs="+",
        help="Modulnamen (ohne .synapsdsp), Ordnernamen oder Pfade unter modules/.",
    )
    parser.add_argument("--name", type=str, default=None, help="Anzeigename (bei Einzelmodul).")
    parser.add_argument("--role", type=str, default=None, help="Rolle (z. B. drum, bass, synth, fx, texture).")
    parser.add_argument("--family", type=str, default=None, help="Familie (z. B. percussion, oscillator).")
    parser.add_argument("--audit", type=str, default="pending", help="Audit-Status in synaps_gui_meta.json.")
    parser.add_argument("--sample-rate", type=int, default=48000)
    parser.add_argument("--block-size", type=int, default=256)
    parser.add_argument("--audio-inputs", type=int, default=0)
    parser.add_argument("--audio-outputs", type=int, default=2)
    parser.add_argument("--params", type=int, default=1, help="Anzahl Basis-Parameter in manifest.json.")
    parser.add_argument("--overwrite", action="store_true", help="Bestehende manifest.json ueberschreiben.")
    parser.add_argument("--force-meta", action="store_true", help="Bestehende Taxonomie-Felder ueberschreiben.")
    parser.add_argument(
        "--meta-path",
        type=Path,
        default=REPO_ROOT / "tools" / "synaps_gui_meta.json",
    )
    args = parser.parse_args()

    modules_dir = REPO_ROOT / "modules"
    modules_dir.mkdir(parents=True, exist_ok=True)

    for raw in args.targets:
        candidate = Path(raw)
        if candidate.exists() and candidate.is_dir():
            mod_dir = candidate.resolve()
        else:
            dirname = raw if raw.endswith(".synapsdsp") else f"{raw}.synapsdsp"
            mod_dir = (modules_dir / dirname).resolve()

        mod_dir.mkdir(parents=True, exist_ok=True)
        (mod_dir / "bin" / "linux_x86_64").mkdir(parents=True, exist_ok=True)

        manifest_path = mod_dir / "manifest.json"
        manifest = build_manifest(
            mod_dir=mod_dir,
            name=args.name if len(args.targets) == 1 else None,
            role=args.role,
            family=args.family,
            sample_rate=args.sample_rate,
            block_size=args.block_size,
            audio_inputs=args.audio_inputs,
            audio_outputs=args.audio_outputs,
            param_count=args.params,
        )

        if not manifest_path.exists() or args.overwrite:
            manifest_path.write_text(
                json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
                encoding="utf-8",
            )
            action = "geschrieben"
        else:
            action = "uebersprungen (existiert)"

        update_taxonomy_meta(
            meta_path=args.meta_path,
            module_dir_name=mod_dir.name,
            role=manifest["role"],
            family=manifest["family"],
            audit=args.audit,
            force_meta=args.force_meta,
        )
        print(f"[{action}] {mod_dir.name}/manifest.json (role={manifest['role']}, family={manifest['family']})")

    # Falls gui_mod eine eigene Save-Hilfsfunktion nutzt, Konsistenz pruefen
    if hasattr(gui_mod, "load_gui_meta"):
        _ = gui_mod.load_gui_meta()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
