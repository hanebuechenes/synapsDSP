import ctypes, faulthandler, json, math, subprocess, sys
from pathlib import Path

faulthandler.enable()

class ParamInfo(ctypes.Structure):
    _fields_ = [
        ("index", ctypes.c_uint32),
        ("id", ctypes.c_char * 64),
        ("name", ctypes.c_char * 64),
        ("unit", ctypes.c_char * 16),
        ("group", ctypes.c_char * 64),
        ("min_val", ctypes.c_float),
        ("max_val", ctypes.c_float),
        ("default_val", ctypes.c_float),
        ("step_val", ctypes.c_float),
        ("curve", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
    ]

class IoSpec(ctypes.Structure):
    _fields_ = [
        ("audio_inputs", ctypes.c_uint32),
        ("audio_outputs", ctypes.c_uint32),
        ("mod_inputs", ctypes.c_uint32),
        ("mod_outputs", ctypes.c_uint32),
        ("max_block_size", ctypes.c_uint32),
    ]

class DspEvent(ctypes.Structure):
    _fields_ = [
        ("sample_offset", ctypes.c_uint32),
        ("type", ctypes.c_uint32),
        ("channel", ctypes.c_int32),
        ("data1", ctypes.c_int32),
        ("data2", ctypes.c_int32),
        ("value", ctypes.c_float),
    ]

class ProcessCtx(ctypes.Structure):
    _fields_ = [
        ("audio_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("audio_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("events", ctypes.POINTER(DspEvent)),
        ("num_events", ctypes.c_uint32),
        ("num_frames", ctypes.c_uint32),
        ("sample_rate", ctypes.c_double),
    ]

class DspApi(ctypes.Structure):
    _fields_ = [
        ("abi_major", ctypes.c_uint32),
        ("abi_minor", ctypes.c_uint32),
        ("create", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_double, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p))),
        ("destroy", ctypes.CFUNCTYPE(None, ctypes.c_void_p)),
        ("reset", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64)),
        ("set_sample_rate", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_double, ctypes.c_uint32)),
        ("get_io_spec", ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(IoSpec))),
        ("get_param_count", ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)),
        ("get_param_info", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ParamInfo))),
        ("set_param", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_float)),
        ("get_param", ctypes.CFUNCTYPE(ctypes.c_float, ctypes.c_void_p, ctypes.c_uint32)),
        ("process", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ProcessCtx))),
    ]

def analyze_channel(samples, ctrl_indices):
    n = len(samples)
    peak = dc_sum = 0.0
    nan_inf = near_clip = 0
    diffs = []
    prev = None
    for idx, x in enumerate(samples):
        if math.isnan(x) or math.isinf(x):
            nan_inf += 1
            continue
        ax = abs(x)
        if ax > peak:
            peak = ax
        if ax >= 0.98:
            near_clip += 1
        dc_sum += x
        if prev is not None:
            diffs.append((idx, abs(x - prev)))
        prev = x
    mags = sorted(d for _, d in diffs)
    p90 = mags[int(0.90 * (len(mags) - 1))] if mags else 1e-5
    trans_thresh = max(0.22, p90 * 5.0)
    ctrl_thresh = max(0.08, p90 * 3.0)
    clicks = sum(1 for _, d in diffs if d > trans_thresh)
    ctrl_clicks = sum(1 for idx, d in diffs if idx in ctrl_indices and d > ctrl_thresh)
    max_jump = mags[-1] if mags else 0.0
    max_ctrl_jump = max((d for idx, d in diffs if idx in ctrl_indices), default=0.0)
    return peak, dc_sum / max(1, n), nan_inf, near_clip, clicks, ctrl_clicks, max_jump, max_ctrl_jump


def resolve_so(mp: Path, man: dict):
    so_rel = man.get("targets", {}).get("linux_x86_64")
    if so_rel:
        cand = mp.parent / so_rel
        if cand.exists():
            return cand
    sos = sorted((mp.parent / "bin/linux_x86_64").glob("*.so"))
    return sos[0] if sos else None

def make_bus_array(count: int, block: int):
    fp = ctypes.POINTER(ctypes.c_float)
    n = max(1, count)
    bufs = [(ctypes.c_float * block)() for _ in range(n)]
    ptrs = (fp * n)(*[ctypes.cast(b, fp) for b in bufs])
    return bufs, ptrs, ctypes.cast(ptrs, ctypes.POINTER(fp))

def check_single(mp: Path):
    sr, block, total = 48000, 256, 48000 * 2
    man = json.loads(mp.read_text(encoding="utf-8"))
    name = mp.parent.name
    so = resolve_so(mp, man)
    if not so:
        print(f"{name:26s} | NO_SO", flush=True)
        return
    lib = ctypes.CDLL(str(so))
    lib.synaps_dsp_get_api.restype = ctypes.POINTER(DspApi)
    api = lib.synaps_dsp_get_api().contents
    keep = [lib]
    note_on_ev = (DspEvent * 1)(DspEvent(0, 1, 0, 60, 100, 0.8))
    note_off_ev = (DspEvent * 1)(DspEvent(0, 2, 0, 60, 0, 0.0))
    keep.extend([note_on_ev, note_off_ev])

    presets = sorted((mp.parent / "presets").glob("*.json"))[:6] or [None]
    tc = tcc = tn = tclip = 0
    mpv = mdc = mjv = mcjv = 0.0

    for p_idx, pr in enumerate(presets):
        inst = ctypes.c_void_p()
        if api.create(float(sr), block, ctypes.byref(inst)) != 0 or not inst:
            continue
        spec = IoSpec(2, 2, 4, 2, block)
        api.get_io_spec(inst, ctypes.byref(spec))
        ain_b, ain_p, ain_arg = make_bus_array(spec.audio_inputs, block)
        aout_b, aout_p, aout_arg = make_bus_array(spec.audio_outputs, block)
        min_b, min_p, min_arg = make_bus_array(spec.mod_inputs, block)
        mout_b, mout_p, mout_arg = make_bus_array(spec.mod_outputs, block)
        keep.extend([ain_b, ain_p, aout_b, aout_p, min_b, min_p, mout_b, mout_p])

        param_items = []
        idx_map = {}
        for i in range(api.get_param_count(inst)):
            info = ParamInfo()
            if api.get_param_info(inst, i, ctypes.byref(info)) == 0:
                pid = bytes(info.id).split(b"\x00", 1)[0].decode("utf-8", "ignore")
                idx_map[pid] = i
                param_items.append((i, info.min_val, info.max_val, info.default_val))

        seed, params = 1337, {}
        if pr is not None:
            d = json.loads(pr.read_text(encoding="utf-8"))
            seed = int(d.get("seed", 1337))
            params = d.get("params", {})
        api.reset(inst, ctypes.c_uint64(seed))
        for k, v in params.items():
            if k in idx_map:
                api.set_param(inst, idx_map[k], ctypes.c_float(float(v)))

        out_chans = [[] for _ in range(max(1, spec.audio_outputs))]
        ctrl_indices = set()
        done = 0
        blk_num = 0
        while done < total:
            n = min(block, total - done)
            ev_ptr = None
            ev_cnt = 0
            if blk_num == 1:
                ev_ptr = note_on_ev
                ev_cnt = 1
                ctrl_indices.add(done)
            elif blk_num == 180:
                ev_ptr = note_off_ev
                ev_cnt = 1
                ctrl_indices.add(done)
            elif blk_num == 90 and param_items:
                p_i, p_min, p_max, p_def = param_items[p_idx % len(param_items)]
                mid_v = 0.5 * (p_min + p_max)
                api.set_param(inst, p_i, ctypes.c_float(mid_v))
                ctrl_indices.add(done)

            ctx = ProcessCtx(ain_arg, aout_arg, min_arg, mout_arg, ev_ptr, ev_cnt, n, float(sr))
            if api.process(inst, ctypes.byref(ctx)) != 0:
                break
            for c in range(max(1, spec.audio_outputs)):
                out_chans[c].extend(aout_b[c][:n])
            done += n
            blk_num += 1

        for ch in out_chans:
            pk, dc, ni, nc, cl, ccl, mj, mcj = analyze_channel(ch, ctrl_indices)
            mpv = max(mpv, pk)
            mdc = max(mdc, abs(dc))
            mjv = max(mjv, mj)
            mcjv = max(mcjv, mcj)
            tn += ni
            tclip += nc
            tc += cl
            tcc += ccl
        api.destroy(inst)

    keep.clear()
    print(
        f"{name:26s} | peak={mpv:.3f} | clicks={tc:4d} | ctrl_clicks={tcc:2d} | "
        f"max_jump={mjv:.3f} | ctrl_jump={mcjv:.3f} | dc={mdc:.5f} | clip={tclip} | nan={tn}",
        flush=True,
    )

if __name__ == "__main__":
    root = Path("/home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP")
    if len(sys.argv) == 2:
        check_single(Path(sys.argv[1]))
    else:
        for mf in sorted(root.glob("modules/*.synapsdsp/manifest.json")):
            r = subprocess.run([sys.executable, __file__, str(mf)], capture_output=True, text=True)
            if r.returncode == 0 and r.stdout.strip():
                print(r.stdout.strip(), flush=True)
            else:
                tail = [ln for ln in r.stderr.splitlines() if ln.strip()]
                msg = tail[-1] if tail else ""
                print(f"{mf.parent.name:26s} | ERR rc={r.returncode} | {msg}", flush=True)
