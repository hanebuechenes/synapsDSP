from fastapi import APIRouter
from fastapi.responses import HTMLResponse, JSONResponse, Response
from pathlib import Path
import ctypes, glob, json, math, struct, wave

router = APIRouter()

DSP_ROOT = Path("/opt/synapsDSP")
OUT_DIR = Path("/tmp/synapsdsp_tester")
OUT_DIR.mkdir(parents=True, exist_ok=True)

PARAM_IDX = {
    "core_mix": 0, "pitch_semi": 1, "paraphony_spread": 2, "topology_id": 3,
    "topo_morph": 4, "feedback_amt": 5, "trig_mode": 6, "seed_base": 7,
    "drift_amt": 8, "plock_depth": 9, "phase_smear": 10, "ms_width": 11,
    "sub_mono_hz": 12, "gain": 13, "gate": 14,
}

PRESET_SEQS = {
    "virus_arp_minor": {
        "label": "Virus Arp Minor (8th)",
        "notes": "0,0,3,7,12,10,7,5",
        "step_div": 2,
        "hold_steps": 1,
    },
    "deep_techno_sub_long": {
        "label": "Deep Techno Sub Long (4-Bar Holds)",
        "notes": "0,0,0,0,-5,-5,-5,-5",
        "step_div": 1,
        "hold_steps": 4,
    },
    "acid_303_run": {
        "label": "Acid Run (16th + Slides)",
        "notes": "0,12,0,3,7,12,15,12,0,10,7,5,3,7,12,14",
        "step_div": 4,
        "hold_steps": 1,
    },
    "dub_chord_stabs": {
        "label": "Dub Chord Stabs (Long)",
        "notes": "0,3,7,10,0,3,7,12",
        "step_div": 1,
        "hold_steps": 3,
    },
    "octave_pump_club": {
        "label": "Octave Pump Club",
        "notes": "0,12,0,12,-2,10,-2,10",
        "step_div": 4,
        "hold_steps": 2,
    },
    "cathedral_pad_drone": {
        "label": "Cathedral Pad / Long Notes",
        "notes": "0,7,5,12",
        "step_div": 1,
        "hold_steps": 8,
    },
}

class ProcessCtx(ctypes.Structure):
    _fields_ = [
        ("audio_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("audio_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_out", ctypes.c_float),
        ("events", ctypes.c_void_p),
        ("num_events", ctypes.c_uint32),
        ("num_frames", ctypes.c_uint32),
        ("sample_rate", ctypes.c_double),
    ]

class Api(ctypes.Structure):
    _fields_ = [
        ("abi_major", ctypes.c_uint32), ("abi_minor", ctypes.c_uint32),
        ("create", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_double, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p))),
        ("destroy", ctypes.CFUNCTYPE(None, ctypes.c_void_p)),
        ("reset", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64)),
        ("set_sample_rate", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_double, ctypes.c_uint32)),
        ("get_io_spec", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)),
        ("get_param_count", ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)),
        ("get_param_info", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p)),
        ("set_param", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_float)),
        ("get_param", ctypes.CFUNCTYPE(ctypes.c_float, ctypes.c_void_p, ctypes.c_uint32)),
        ("process", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ProcessCtx))),
    ]

def _list_modules():
    mods = []
    for so in sorted(glob.glob(str(DSP_ROOT / "modules/*.synapsdsp/bin/linux_x86_64/lib*.so"))):
        p = Path(so)
        mod_id = p.parent.parent.parent.name.replace(".synapsdsp", "")
        mods.append({"id": mod_id, "so": str(p)})
    return mods

def _list_presets(mod_id: str):
    pdir = DSP_ROOT / "presets" / mod_id
    if not pdir.exists():
        return []
    return [f.name for f in sorted(pdir.glob("*.json"))]

def _parse_notes(raw):
    if isinstance(raw, list):
        vals = raw
    else:
        vals = [x.strip() for x in str(raw or "").split(",") if x.strip()]
    out = []
    for v in vals:
        try:
            out.append(float(v))
        except ValueError:
            pass
    return out or [0.0, 0.0, 3.0, 7.0, 12.0, 10.0, 7.0, 5.0]

def _f(v, d):
    try:
        x = float(v)
        return x if x == x and abs(x) != float("inf") else d
    except Exception:
        return d

@router.get("/api/tester/modules")
def api_tester_modules():
    mods = _list_modules()
    for m in mods:
        m["presets"] = _list_presets(m["id"])
    return {"modules": mods, "sequences": PRESET_SEQS}

@router.post("/api/tester/render")
def api_tester_render(payload: dict):
    try:
        mod_id = str(payload.get("module", "wurmloch"))
        preset_name = str(payload.get("preset", ""))
        mode = str(payload.get("mode", "note_run"))
        bpm = max(40.0, min(240.0, _f(payload.get("bpm", 134.0), 134.0)))
        bars = max(1, min(16, int(round(_f(payload.get("bars", 4), 4.0)))))
        step_div = max(1, min(8, int(round(_f(payload.get("step_div", 4), 4.0)))))
        hold_steps = max(1, min(16, int(round(_f(payload.get("hold_steps", 1), 1.0)))))
        gate_ratio = max(0.05, min(0.98, _f(payload.get("gate_ratio", 0.70), 0.70)))
        root_semi = max(-48.0, min(48.0, _f(payload.get("root_semi", 0.0), 0.0)))
        notes = _parse_notes(payload.get("notes", "0,0,3,7,12,10,7,5"))
        sr = 48000.0
        overrides = payload.get("params") or {}

        mods = {m["id"]: m["so"] for m in _list_modules()}
        if mod_id not in mods:
            return JSONResponse({"ok": False, "error": f"Unbekanntes Modul: {mod_id}"}, status_code=404)

        lib = ctypes.CDLL(mods[mod_id])
        lib.synaps_dsp_get_api.restype = ctypes.POINTER(Api)
        api = lib.synaps_dsp_get_api().contents

        handle = ctypes.c_void_p()
        if api.create(sr, 512, ctypes.byref(handle)) != 0:
            return JSONResponse({"ok": False, "error": "create() fehlgeschlagen"}, status_code=500)
        api.reset(handle, 0x57524D31)

        merged = {}
        if preset_name:
            pp = DSP_ROOT / "presets" / mod_id / preset_name
            if pp.exists():
                merged.update(json.loads(pp.read_text(encoding="utf-8")).get("params", {}))
        for k, v in overrides.items():
            merged[k] = _f(v, merged.get(k, 0.0))

        base_pitch = _f(merged.get("pitch_semi", 0.0), 0.0)
        for k, v in merged.items():
            if k in PARAM_IDX:
                api.set_param(handle, PARAM_IDX[k], float(v))

        # step_div: 1=Viertel, 2=Achtel, 4=Sechzehntel
        step_frames = max(128, int((60.0 / bpm / step_div) * sr))
        total_steps = bars * (4 * step_div)
        blk = 256
        out_l = (ctypes.c_float * blk)()
        out_r = (ctypes.c_float * blk)()
        out_ptrs = (ctypes.POINTER(ctypes.c_float) * 2)(out_l, out_r)
        ctx = ProcessCtx(None, out_ptrs, None, 0.0, None, 0, blk, sr)

        samples_l, samples_r = [], []
        played_notes = []
        active_note = base_pitch + root_semi
        hold_rem = 0

        for step in range(total_steps):
            if mode == "sustain":
                gate_val = 1.0
                note_semi = base_pitch + root_semi
            elif mode == "note_run":
                if hold_rem <= 0:
                    n_off = notes[(step // hold_steps) % len(notes)]
                    active_note = base_pitch + root_semi + n_off
                    hold_rem = hold_steps
                gate_val = 1.0
                hold_rem -= 1
                note_semi = active_note
            else:
                if hold_rem <= 0:
                    active_note = base_pitch + root_semi
                    hold_rem = hold_steps
                gate_val = 1.0 if (step % hold_steps == 0) else 0.0
                hold_rem -= 1
                note_semi = active_note

            played_notes.append(note_semi)
            api.set_param(handle, PARAM_IDX["pitch_semi"], float(note_semi))
            api.set_param(handle, PARAM_IDX["gate"], float(gate_val))

            gate_on_frames = max(1, int(step_frames * (0.96 if hold_steps > 1 else gate_ratio)))
            rem = step_frames
            fired_off = False
            while rem > 0:
                n = min(blk, rem)
                if mode == "gate_burst" and not fired_off and (step_frames - rem) >= gate_on_frames:
                    api.set_param(handle, PARAM_IDX["gate"], 0.0)
                    fired_off = True
                ctx.num_frames = n
                api.process(handle, ctypes.byref(ctx))
                samples_l.extend(out_l[:n])
                samples_r.extend(out_r[:n])
                rem -= n
        api.destroy(handle)

        wav_path = OUT_DIR / f"{mod_id}_preview.wav"
        with wave.open(str(wav_path), "wb") as wf:
            wf.setnchannels(2); wf.setsampwidth(2); wf.setframerate(int(sr))
            buf = bytearray()
            for l, r in zip(samples_l, samples_r):
                for s in (l, r):
                    buf += struct.pack("<h", max(-32768, min(32767, int(s * 32767.0))))
            wf.writeframes(buf)

        n = max(1, len(samples_l))
        peak = max([1e-9] + [abs(x) for x in samples_l] + [abs(x) for x in samples_r])
        rms = math.sqrt(sum(x*x for x in samples_l) / n)
        dc = sum(samples_l) / n
        return {
            "ok": True,
            "mode": mode,
            "duration_s": round(n / sr, 2),
            "wav_url": f"/api/tester/wav?name={wav_path.name}",
            "peak_db": round(20.0 * math.log10(peak), 2),
            "rms_db": round(20.0 * math.log10(max(1e-9, rms)), 2),
            "dc_abs": float(abs(dc)),
            "notes_preview": played_notes[:24],
            "params": merged,
        }
    except Exception as e:
        return JSONResponse({"ok": False, "error": str(e)}, status_code=500)

@router.get("/api/tester/wav")
def api_tester_wav(name: str = "wurmloch_preview.wav"):
    safe = Path(name.split("?", 1)[0]).name
    fp = OUT_DIR / safe
    if not fp.exists():
        return JSONResponse({"error": "not found", "path": str(fp)}, status_code=404)
    return Response(content=fp.read_bytes(), media_type="audio/wav", headers={"Cache-Control": "no-store"})

@router.get("/tester", response_class=HTMLResponse)
def tester_page():
    return """<!doctype html>
<html lang="de"><head><meta charset="utf-8"><title>synapsDSP – Modul-Tester</title>
<style>
  body{margin:0;background:#0b1015;color:#dbe7f3;font-family:ui-monospace,SFMono-Regular,Menlo,monospace}
  .top{display:flex;gap:8px;align-items:center;padding:10px 14px;border-bottom:1px solid #1f2d3d;background:#0f1720}
  .btn{padding:6px 10px;border:1px solid #2dd4bf;border-radius:6px;background:rgba(45,212,191,.14);color:#99f6e4;text-decoration:none;cursor:pointer;font-size:12px}
  .grid{display:grid;grid-template-columns:360px 1fr;gap:12px;padding:12px}
  .panel{border:1px solid #1f2d3d;border-radius:8px;padding:12px;background:#0f1720}
  label{display:block;font-size:11px;color:#8fa6bd;margin-top:8px}
  select,input{width:100%;box-sizing:border-box;margin-top:4px;padding:6px;background:#0b1015;color:#e2eef8;border:1px solid #293b4f;border-radius:4px}
  .row{display:flex;gap:8px;margin-top:10px;flex-wrap:wrap}
  .meters{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:10px}
  .m{border:1px solid #223244;border-radius:6px;padding:8px;background:#0b1015;font-size:12px}
</style></head><body>
<div class="top">
  <strong>synapsDSP Modul-Tester</strong>
  <a class="btn" href="/">Dashboard</a>
  <a class="btn" href="/styles">Stile-Editor</a>
</div>
<div class="grid">
  <div class="panel">
    <label>Modul</label><select id="mod"></select>
    <label>Preset</label><select id="preset"></select>
    <label>Sequenz-Modus</label>
    <select id="mode">
      <option value="note_run" selected>Note Lauf (Seq + Gate)</option>
      <option value="gate_burst">Gate Burst</option>
      <option value="sustain">Sustain Drone</option>
    </select>
    <label>Notefolgen-Vorlage</label><select id="seq_preset"></select>
    <label>Notenfolge (Semitone-Offsets)</label>
    <input id="notes" type="text" value="0,0,3,7,12,10,7,5">
    <label>Raster (1=Viertel, 2=Achtel, 4=16tel)</label>
    <select id="step_div">
      <option value="1">1/4 (Viertel)</option>
      <option value="2" selected>1/8 (Achtel)</option>
      <option value="4">1/16 (Sechzehntel)</option>
    </select>
    <label>Notenlänge / Hold (Steps pro Note)</label>
    <input id="hold_steps" type="number" value="2" min="1" max="16" step="1">
    <label>Root Semi</label><input id="root_semi" type="number" value="0" step="1">
    <label>BPM</label><input id="bpm" type="number" value="134" min="40" max="240" step="1">
    <label>Bars</label><input id="bars" type="number" value="4" min="1" max="16" step="1">
    <label>Gate Ratio (Gate Burst)</label><input id="ratio" type="number" value="0.70" step="0.05" min="0.05" max="0.98">
    <label>Topology (0-5)</label><input id="topology_id" type="number" value="0" min="0" max="5">
    <label>Phase Smear / Space</label><input id="phase_smear" type="number" value="0.35" step="0.05" min="0" max="1">
    <label>M/S Width</label><input id="ms_width" type="number" value="1.00" step="0.05" min="0" max="2">
    <div class="row">
      <button class="btn" onclick="renderGate(true)">Note Lauf + Play</button>
      <button class="btn" onclick="renderGate(false)">Render WAV</button>
    </div>
  </div>
  <div class="panel">
    <div><strong>Sequenz / Gate Audio-Vorschau</strong></div>
    <audio id="player" controls style="width:100%;margin-top:10px"></audio>
    <div class="meters">
      <div class="m">PEAK: <span id="peak">-</span> dB</div>
      <div class="m">RMS: <span id="rms">-</span> dB</div>
      <div class="m">DC_ABS: <span id="dc">-</span></div>
    </div>
    <pre id="out" style="margin-top:12px;font-size:11px;color:#9fb6cc;white-space:pre-wrap"></pre>
  </div>
</div>
<script>
let MODS = [], SEQS = {};
async function init(){
  const r = await fetch('/api/tester/modules');
  const d = await r.json();
  MODS = d.modules || [];
  SEQS = d.sequences || {};
  const ms = document.getElementById('mod');
  ms.innerHTML = MODS.map(m => `<option value="${m.id}">${m.id}</option>`).join('');
  if (MODS.some(m => m.id === 'wurmloch')) ms.value = 'wurmloch';
  ms.onchange = fillPresets;
  fillPresets();

  const ss = document.getElementById('seq_preset');
  ss.innerHTML = Object.entries(SEQS).map(([k,v]) => `<option value="${k}">${v.label}</option>`).join('');
  ss.onchange = applySeqPreset;
}
function fillPresets(){
  const id = document.getElementById('mod').value;
  const m = MODS.find(x => x.id === id) || {presets:[]};
  const ps = document.getElementById('preset');
  ps.innerHTML = '<option value="">-- none --</option>' + (m.presets||[]).map(p => `<option value="${p}">${p}</option>`).join('');
}
function applySeqPreset(){
  const k = document.getElementById('seq_preset').value;
  const s = SEQS[k];
  if (!s) return;
  document.getElementById('notes').value = s.notes;
  document.getElementById('step_div').value = String(s.step_div || 2);
  document.getElementById('hold_steps').value = String(s.hold_steps || 1);
}
async function renderGate(autoplay){
  const body = {
    module: document.getElementById('mod').value,
    preset: document.getElementById('preset').value,
    mode: document.getElementById('mode').value,
    seq_preset: document.getElementById('seq_preset').value,
    notes: document.getElementById('notes').value,
    step_div: parseInt(document.getElementById('step_div').value, 10) || 2,
    hold_steps: parseInt(document.getElementById('hold_steps').value, 10) || 1,
    root_semi: parseFloat(document.getElementById('root_semi').value) || 0,
    bpm: Math.max(40, Math.min(240, parseFloat(document.getElementById('bpm').value) || 134)),
    bars: Math.max(1, Math.min(16, Math.round(parseFloat(document.getElementById('bars').value) || 4))),
    gate_ratio: parseFloat(document.getElementById('ratio').value) || 0.70,
    params: {
      topology_id: parseFloat(document.getElementById('topology_id').value) || 0,
      phase_smear: parseFloat(document.getElementById('phase_smear').value) || 0.35,
      ms_width: parseFloat(document.getElementById('ms_width').value) || 1.0,
    }
  };
  const r = await fetch('/api/tester/render', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(body)});
  const d = await r.json();
  document.getElementById('out').textContent = JSON.stringify(d, null, 2);
  if (d.ok){
    document.getElementById('peak').textContent = d.peak_db;
    document.getElementById('rms').textContent = d.rms_db;
    document.getElementById('dc').textContent = Number(d.dc_abs).toExponential(2);
    const pl = document.getElementById('player');
    pl.src = d.wav_url + (d.wav_url.includes('?') ? '&' : '?') + 't=' + Date.now();
    if (autoplay) pl.play().catch(()=>{});
  }
}
init();
</script></body></html>"""
