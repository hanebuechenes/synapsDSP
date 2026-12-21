#!/usr/bin/env python3
from __future__ import annotations

import ctypes
import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

import tools.synaps_gui as gui_mod  # noqa: E402


def guess_taxonomy(name: str, mtype: str, cat: str) -> tuple[str, str]:
    low = name.lower()
    if mtype == "effect" or low.startswith("chain_"):
        if any(k in low for k in ("delay", "echo", "reverb", "chamber", "space")):
            return "fx_time", "dub_space"
        if any(k in low for k in ("comp", "duck", "satur", "crush", "drive")):
            return "fx_dynamics", "analog_emulation"
        if any(k in low for k in ("filter", "phaser", "chorus")):
            return "fx_spectral", "analog_emulation"
        return "fx_utility", "dub_space"

    if any(k in low for k in ("kick", "snare", "hat", "perc", "drum", "blip", "bleep")):
        return "voice_drum", "analog_emulation"
    if any(k in low for k in ("sub", "bass")):
        return "voice_bass", "analog_emulation"
    if any(k in low for k in ("chord", "stab", "arp", "seq", "siren", "voice", "plaits")):
        return "voice_lead", "fm_pm"
    if any(k in low for k in ("pad", "drone", "space", "glacier", "tectonic", "magnetband")):
        return "voice_pad", "wavetable_granular"
    return "voice_texture", "noise_field"


def main() -> int:
    meta = gui_mod.load_gui_meta()
    engines = meta.get("engines", {}) if isinstance(meta, dict) else {}
    manifests = sorted((ROOT / "modules").glob("*.synapsdsp/manifest.json"))

    report: list[dict] = []
    counts = {"rt_safe": 0, "rough": 0, "stub": 0}

    for mpath in manifests:
        mod_name = mpath.parent.name
        issues: list[str] = []
        mtype = "unknown"
        cat = ""
        param_count = 0

        try:
            manifest = json.loads(mpath.read_text(encoding="utf-8"))
            mtype = str(manifest.get("type") or "unknown")
            cat = str(manifest.get("category") or "")
            params = manifest.get("parameters") or manifest.get("params") or []
            if isinstance(params, list):
                param_count = len(params)
                for i, p in enumerate(params):
                    if not isinstance(p, dict):
                        issues.append(f"param[{i}] kein dict")
                        continue
                    pmin = p.get("min", 0.0)
                    pmax = p.get("max", 1.0)
                    if not (isinstance(pmin, (int, float)) and isinstance(pmax, (int, float)) and pmax > pmin):
                        issues.append(f"param[{i}] bounds ungueltig ({pmin}..{pmax})")
        except Exception as e:
            issues.append(f"manifest_err:{e}")

        peak = 0.0
        rms_acc = 0.0
        samples = 0
        bad = 0
        dc_sum = 0.0
        dsp = None

        try:
            dsp = gui_mod.SynapsDspModule(mpath)
            dsp.reset(42)
            sr = float(dsp.sample_rate or 48000.0)
            bs = int(dsp.block_size or 256)
            out_ch = max(2, int(getattr(dsp.io_spec, "audio_outputs", 2) or 2))
            bufs = [(ctypes.c_float * bs)() for _ in range(out_ch)]
            buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)
            total = int(sr * 0.5)
            done = 0
            while done < total:
                cur_n = min(bs, total - done)
                ctx = gui_mod.SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, cur_n, sr)
                with dsp._lock:
                    dsp.api.process(dsp.instance, ctypes.byref(ctx))
                for k in range(cur_n):
                    lv = float(bufs[0][k])
                    rv = float(bufs[1][k]) if out_ch > 1 else lv
                    if not (math.isfinite(lv) and math.isfinite(rv)):
                        bad += 1
                        continue
                    peak = max(peak, abs(lv), abs(rv))
                    rms_acc += 0.5 * (lv * lv + rv * rv)
                    dc_sum += 0.5 * (lv + rv)
                    samples += 1
                done += cur_n
        except Exception as e:
            issues.append(f"dsp_err:{e}")

        rms = math.sqrt(rms_acc / max(1, samples))
        dc = abs(dc_sum / max(1, samples))
        if bad > 0:
            issues.append(f"non_finite:{bad}")
        trig_peak = 0.0
        trig_rms = 0.0
        if mtype == "synthesizer" and rms < 1e-6 and dsp is not None:
            try:
                for p_idx in range(min(8, len(getattr(dsp, "params", []) or []))):
                    try:
                        dsp.set_param(p_idx, 1.0)
                    except Exception:
                        pass
                t_acc = 0.0
                t_cnt = 0
                done = 0
                total = int(sr * 0.25)
                while done < total:
                    cur_n = min(bs, total - done)
                    ctx = gui_mod.SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, cur_n, sr)
                    with dsp._lock:
                        dsp.api.process(dsp.instance, ctypes.byref(ctx))
                    for k in range(cur_n):
                        lv = float(bufs[0][k])
                        rv = float(bufs[1][k]) if out_ch > 1 else lv
                        if math.isfinite(lv) and math.isfinite(rv):
                            trig_peak = max(trig_peak, abs(lv), abs(rv))
                            t_acc += 0.5 * (lv * lv + rv * rv)
                            t_cnt += 1
                    done += cur_n
                trig_rms = math.sqrt(t_acc / max(1, t_cnt))
            except Exception:
                pass
            if trig_rms < 1e-6 and hasattr(gui_mod, "SynapsDspEvent"):
                ev_arr = (gui_mod.SynapsDspEvent * 1)()
                for ev_type in (1, 2, 3, 4, 5, 6, 7, 8):
                    try:
                        dsp.reset(42)
                        ev_arr[0].sample_offset = 0
                        ev_arr[0].type = ev_type
                        ev_arr[0].channel = 0
                        ev_arr[0].data1 = 60
                        ev_arr[0].data2 = 100
                        ev_arr[0].value = 1.0
                        t_acc = 0.0
                        t_cnt = 0
                        done = 0
                        total = int(sr * 0.25)
                        while done < total:
                            cur_n = min(bs, total - done)
                            ev_ptr = ev_arr if done == 0 else None
                            ev_cnt = 1 if done == 0 else 0
                            ctx = gui_mod.SynapsDspProcessCtx(None, buf_ptrs, None, None, ev_ptr, ev_cnt, cur_n, sr)
                            with dsp._lock:
                                dsp.api.process(dsp.instance, ctypes.byref(ctx))
                            for k in range(cur_n):
                                lv = float(bufs[0][k])
                                rv = float(bufs[1][k]) if out_ch > 1 else lv
                                if math.isfinite(lv) and math.isfinite(rv):
                                    trig_peak = max(trig_peak, abs(lv), abs(rv))
                                    t_acc += 0.5 * (lv * lv + rv * rv)
                                    t_cnt += 1
                            done += cur_n
                        trig_rms = math.sqrt(t_acc / max(1, t_cnt))
                        if trig_rms >= 1e-6:
                            issues.append(f"triggered_by_ev_type={ev_type}(rms={trig_rms:.4f})")
                            break
                    except Exception:
                        pass
            if trig_rms < 1e-6:
                issues.append("silent_synth")
            else:
                issues.append(f"triggered_only(rms={trig_rms:.4f})")
        if dc > 0.05:
            issues.append(f"dc_offset:{dc:.3f}")
        if dsp is not None:
            try:
                dsp.close()
            except Exception:
                pass

        if any(x.startswith(("manifest_err", "dsp_err", "non_finite")) for x in issues):
            audit_status = "stub"
        elif issues:
            audit_status = "rough"
        else:
            audit_status = "rt_safe"
        counts[audit_status] += 1

        role, family = guess_taxonomy(mod_name, mtype, cat)
        meta_rec = engines.get(mod_name, {}) if isinstance(engines, dict) else {}

        report.append({
            "module": mod_name,
            "type": mtype,
            "category": cat,
            "suggested_role": role,
            "suggested_family": family,
            "audit": audit_status,
            "meta_style": meta_rec.get("style"),
            "meta_ready": bool(meta_rec.get("ready", False)),
            "params": param_count,
            "peak": round(peak, 6),
            "rms": round(rms, 6),
            "bad_samples": bad,
            "issues": issues,
        })

    
# synaps_wave3_metrics
def _compute_acoustic_metrics(row):
    peak = float(row.get("peak") or 0.0)
    rms = float(row.get("rms") or 0.0)
    if rms <= 1e-12:
        return None, None, None
    import math
    crest_db = round(20.0 * math.log10(max(peak, 1e-12) / rms), 2)
    samples = row.get("samples_l") or []
    samples_r = row.get("samples_r") or []
    if len(samples) < 2:
        return crest_db, None, None
    diff_e = 0.0
    tot_e = samples[0] * samples[0]
    prev = samples[0]
    for v in samples[1:]:
        tot_e += v * v
        d = v - prev
        diff_e += d * d
        prev = v
    hf_ratio = round(min(1.0, (diff_e / max(tot_e, 1e-12)) * 0.25), 4)
    lr_corr = None
    if len(samples_r) == len(samples):
        n = len(samples)
        ml = sum(samples) / n
        mr = sum(samples_r) / n
        num = dl = dr = 0.0
        for a, b in zip(samples, samples_r):
            da, db = a - ml, b - mr
            num += da * db; dl += da * da; dr += db * db
        den = math.sqrt(dl * dr)
        if den > 1e-12:
            lr_corr = round(max(-1.0, min(1.0, num / den)), 4)
    return crest_db, lr_corr, hf_ratio
    for _r in report:
        _c, _l, _h = _compute_acoustic_metrics(_r)
        _r["crest_db"] = _c
        _r["lr_corr"] = _l
        _r["high_band_ratio"] = _h
    out_path = ROOT / "audit_report.json"
    out_path.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"Geprueft: {len(report)} | rt_safe={counts['rt_safe']} | rough={counts['rough']} | stub={counts['stub']}")
    for row in report:
        if row["issues"]:
            print(f"  [{row['audit']:7s}] {row['module']:30s} -> {', '.join(row['issues'])}")
    print(f"Bericht geschrieben: {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
