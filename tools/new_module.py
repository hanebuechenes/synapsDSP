#!/usr/bin/env python3
"""Legt ein neues .synapsdsp-Modulgeruest inkl. C-Quelle, Manifest, Preset und Makefile-Target an."""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path


def slugify(name: str) -> str:
    s = re.sub(r"[^a-z0-9]+", "_", name.strip().lower()).strip("_")
    if not s or not re.match(r"^[a-z]", s):
        raise ValueError(f"Ungueltiger Modulname: {name!r}")
    return s


def title_from_slug(slug: str) -> str:
    return " ".join(part.capitalize() for part in slug.split("_"))


def main() -> int:
    parser = argparse.ArgumentParser(description="Erzeugt ein neues synapsDSP-Modulgeruest.")
    parser.add_argument("name", help="Modulname / Slug, z. B. aether oder resonator")
    parser.add_argument("--category", choices=["generator", "effect", "processor"], default="generator")
    parser.add_argument("--audio-in", type=int, default=None)
    parser.add_argument("--audio-out", type=int, default=2)
    parser.add_argument("--mod-in", type=int, default=1)
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    slug = slugify(args.name)
    title = title_from_slug(slug)
    audio_in = args.audio_in if args.audio_in is not None else (0 if args.category == "generator" else 2)
    audio_out = max(1, args.audio_out)
    mod_in = max(0, args.mod_in)

    root = Path(__file__).resolve().parent.parent
    src_dir = root / "src" / "modules" / slug
    bundle_dir = root / "modules" / f"{slug}.synapsdsp"
    bin_dir = bundle_dir / "bin" / "linux_x86_64"
    preset_dir = bundle_dir / "presets"

    c_path = src_dir / f"{slug}_mod.c"
    manifest_path = bundle_dir / "manifest.json"
    preset_path = preset_dir / "default.json"

    for target in (c_path, manifest_path, preset_path):
        if target.exists() and not args.force:
            raise FileExistsError(f"Datei existiert bereits (--force zum Ueberschreiben): {target}")

    src_dir.mkdir(parents=True, exist_ok=True)
    bin_dir.mkdir(parents=True, exist_ok=True)
    preset_dir.mkdir(parents=True, exist_ok=True)

    manifest = {
        "schema_version": 1,
        "id": f"org.synapslabs.dsp.{slug}",
        "name": title,
        "version": "0.1.0",
        "category": args.category,
        "tags": [slug, "synapsneuro", "procedural"],
        "entry_symbol": "synaps_dsp_get_api",
        "determinism": {
            "supports_seed": True,
            "default_seed": 1337,
        },
        "io": {
            "audio_inputs": audio_in,
            "audio_outputs": audio_out,
            "mod_inputs": [
                {"index": i, "id": f"mod_{i}", "name": f"Mod {i}", "range": [-1.0, 1.0]}
                for i in range(mod_in)
            ],
            "mod_outputs": [],
            "events": ["gate", "note_on", "note_off", "cc"],
        },
        "params": [
            {
                "index": 0,
                "id": "drive",
                "name": "Drive",
                "group": "Core",
                "unit": "",
                "min": 0.0,
                "max": 1.0,
                "default": 0.5,
                "step": 0.0,
                "curve": "linear",
            }
        ],
        "targets": {
            "linux_x86_64": f"bin/linux_x86_64/lib{slug}.so",
        },
        "presets_dir": "presets",
    }
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    preset = {
        "schema_version": 1,
        "module_id": f"org.synapslabs.dsp.{slug}",
        "name": "Default",
        "seed": 1337,
        "params": {"drive": 0.5},
    }
    preset_path.write_text(json.dumps(preset, indent=2) + "\n", encoding="utf-8")

    c_code = f"""#include "synaps_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {{
    PARAM_DRIVE = 0,
    PARAM_COUNT = 1
}};

struct synaps_dsp_instance {{
    double sample_rate;
    uint32_t max_block_size;
    float params[PARAM_COUNT];
    uint64_t rng_state;
}};

static uint64_t next_u64(uint64_t* state) {{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}}

static synaps_dsp_status_t mod_reset(synaps_dsp_instance_t* inst, uint64_t seed) {{
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->rng_state = (seed != 0ULL) ? seed : 1337ULL;
    return SYNAPS_DSP_OK;
}}

static synaps_dsp_status_t mod_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t** out_instance
) {{
    if (!out_instance || sample_rate <= 0.0 || max_block_size == 0) {{
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }}
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = sample_rate;
    inst->max_block_size = max_block_size;
    inst->params[PARAM_DRIVE] = 0.5f;
    mod_reset(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}}

static void mod_destroy(synaps_dsp_instance_t* inst) {{
    free(inst);
}}

static synaps_dsp_status_t mod_set_sample_rate(
    synaps_dsp_instance_t* inst,
    double sample_rate,
    uint32_t max_block_size
) {{
    if (!inst || sample_rate <= 0.0 || max_block_size == 0) {{
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }}
    inst->sample_rate = sample_rate;
    inst->max_block_size = max_block_size;
    return SYNAPS_DSP_OK;
}}

static void mod_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out_spec) {{
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = {audio_in}u;
    out_spec->audio_outputs = {audio_out}u;
    out_spec->mod_inputs = {mod_in}u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block_size : 0u;
}}

static uint32_t mod_get_param_count(const synaps_dsp_instance_t* inst) {{
    (void)inst;
    return PARAM_COUNT;
}}

static synaps_dsp_status_t mod_get_param_info(
    const synaps_dsp_instance_t* inst,
    uint32_t index,
    synaps_dsp_param_info_t* out_info
) {{
    (void)inst;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    snprintf(out_info->id, sizeof(out_info->id), "drive");
    snprintf(out_info->name, sizeof(out_info->name), "Drive");
    snprintf(out_info->group, sizeof(out_info->group), "Core");
    out_info->min_val = 0.0f;
    out_info->max_val = 1.0f;
    out_info->default_val = 0.5f;
    out_info->curve = SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}}

static synaps_dsp_status_t mod_set_param(synaps_dsp_instance_t* inst, uint32_t index, float value) {{
    if (!inst || index >= PARAM_COUNT || isnan(value) || isinf(value)) {{
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }}
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    inst->params[index] = value;
    return SYNAPS_DSP_OK;
}}

static float mod_get_param(const synaps_dsp_instance_t* inst, uint32_t index) {{
    if (!inst || index >= PARAM_COUNT) return 0.0f;
    return inst->params[index];
}}

static synaps_dsp_status_t mod_process(
    synaps_dsp_instance_t* inst,
    const synaps_dsp_process_ctx_t* ctx
) {{
    if (!inst || !ctx || !ctx->audio_out) return SYNAPS_DSP_ERR_INVALID_ARG;
    if (ctx->num_frames == 0) return SYNAPS_DSP_OK;

    float drive = inst->params[PARAM_DRIVE];
    for (uint32_t ch = 0; ch < {audio_out}u; ++ch) {{
        float* out = ctx->audio_out[ch];
        const float* in = {"(ctx->audio_in && ch < " + str(audio_in) + "u) ? ctx->audio_in[ch] : NULL" if audio_in > 0 else "NULL"};
        if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {{
            float base = in ? in[i] : (((float)((next_u64(&inst->rng_state) >> 32)) / 2147483648.0f) - 1.0f) * 0.05f;
            out[i] = tanhf(base * (1.0f + drive * 3.0f));
        }}
    }}
    return SYNAPS_DSP_OK;
}}

static const synaps_dsp_api_t g_api = {{
    .abi_major = SYNAPS_DSP_ABI_VERSION_MAJOR,
    .abi_minor = SYNAPS_DSP_ABI_VERSION_MINOR,
    .create = mod_create,
    .destroy = mod_destroy,
    .reset = mod_reset,
    .set_sample_rate = mod_set_sample_rate,
    .get_io_spec = mod_get_io_spec,
    .get_param_count = mod_get_param_count,
    .get_param_info = mod_get_param_info,
    .set_param = mod_set_param,
    .get_param = mod_get_param,
    .process = mod_process
}};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {{
    return &g_api;
}}
"""
    c_path.write_text(c_code, encoding="utf-8")

    # Makefile automatisch erweitern, falls noch nicht registriert
    makefile_path = root / "Makefile"
    if makefile_path.exists():
        mk = makefile_path.read_text(encoding="utf-8")
        so_var = f"{slug.upper()}_SO := modules/{slug}.synapsdsp/bin/linux_x86_64/lib{slug}.so"
        rule = (
            f"$({slug.upper()}_SO): src/modules/{slug}/{slug}_mod.c include/synaps_dsp.h "
            f"| modules/{slug}.synapsdsp/bin/linux_x86_64\n"
            f"\t$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)\n\n"
            f"modules/{slug}.synapsdsp/bin/linux_x86_64:\n"
            f"\tmkdir -p $@\n"
        )
        if so_var not in mk:
            mk = mk.replace(
                "TEST_WAV := build/test_out.wav",
                f"TEST_WAV := build/test_out.wav\n{so_var}",
                1,
            )
            mk = mk.replace(
                "all: $(HOST_BIN) $(AIR_SO) $(DELAY_SO)",
                f"all: $(HOST_BIN) $(AIR_SO) $(DELAY_SO) $({slug.upper()}_SO)",
                1,
            )
            mk = mk + "\n" + rule
            makefile_path.write_text(mk, encoding="utf-8")

    print(f"Erstellt: {bundle_dir}")
    print(f"Quelle:   {c_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
