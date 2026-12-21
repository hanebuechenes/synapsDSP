#!/usr/bin/env python3
import ctypes, glob, math, os, sys

def db(x: float) -> float:
    return -120.0 if x <= 1e-12 else 20.0 * math.log10(x)

def main() -> int:
    pattern = sys.argv[1] if len(sys.argv) > 1 else "modules/deep_*.synapsdsp/bin/linux_x86_64/libdeep_*.so"
    sos = sorted(glob.glob(pattern, recursive=True))
    if not sos:
        print(f"Keine .so fuer Muster gefunden: {pattern}")
        return 1

    SR, MAX_BLOCK, FRAMES = 48000.0, 512, 4096

    class Event(ctypes.Structure):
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
            ("mod_out", ctypes.POINTER(ctypes.c_float)),
            ("events", ctypes.c_void_p),
            ("num_events", ctypes.c_uint32),
            ("num_frames", ctypes.c_uint32),
            ("sample_rate", ctypes.c_double),
        ]

    class Api(ctypes.Structure):
        _fields_ = [
            ("abi_major", ctypes.c_uint32),
            ("abi_minor", ctypes.c_uint32),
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

    il = (ctypes.c_float * FRAMES)()
    ir = (ctypes.c_float * FRAMES)()
    ol = (ctypes.c_float * FRAMES)()
    orr = (ctypes.c_float * FRAMES)()
    for i in range(FRAMES):
        il[i] = ir[i] = 0.25 * math.sin(2.0 * math.pi * 140.0 * i / SR)

    ctx = ProcessCtx(
        (ctypes.POINTER(ctypes.c_float) * 2)(il, ir),
        (ctypes.POINTER(ctypes.c_float) * 2)(ol, orr),
        None, None, None, 0, FRAMES, SR,
    )

    print(f"{'MODULE':22s} {'PEAK_dB':8s} {'RMS_dB':8s} {'CREST':6s} {'CORR':6s} {'DC_ABS':9s} {'HF_RAT':7s}")
    for so in sos:
        lib = ctypes.CDLL(so)
        lib.synaps_dsp_get_api.restype = ctypes.POINTER(Api)
        api = lib.synaps_dsp_get_api().contents
        inst = ctypes.c_void_p()
        if api.create(SR, MAX_BLOCK, ctypes.byref(inst)) != 0:
            print(f"{os.path.basename(so):22s} CREATE_FAIL")
            continue
        if api.reset:
            api.reset(inst, 42)
        ctypes.memset(ol, 0, FRAMES * 4)
        ctypes.memset(orr, 0, FRAMES * 4)
        rc_proc = api.process(inst, ctypes.byref(ctx))
        if rc_proc != 0:
            api.destroy(inst)
            print(f"{os.path.basename(so):22s} PROC_FAIL")
            continue
        # SYNAPS_EVENT_FALLBACK
        if max(max(abs(v) for v in ol), max(abs(v) for v in orr)) < 1e-6:
            ev_arr = (Event * 2)(
                Event(0, 1, 0, 48, 120, 1.0),
                Event(0, 3, 0, 48, 127, 1.0),
            )
            orig_ev, orig_n = ctx.events, ctx.num_events
            ctx.events = ctypes.cast(ev_arr, ctypes.c_void_p)
            ctx.num_events = 2
            ctypes.memset(ol, 0, FRAMES * 4)
            ctypes.memset(orr, 0, FRAMES * 4)
            api.process(inst, ctypes.byref(ctx))
            ctx.events, ctx.num_events = orig_ev, orig_n

        l_vals = [v if math.isfinite(v) else 0.0 for v in ol]
        r_vals = [v if math.isfinite(v) else 0.0 for v in orr]
        peak = max(max(abs(v) for v in l_vals), max(abs(v) for v in r_vals))
        rms_l = math.sqrt(sum(v * v for v in l_vals) / FRAMES)
        rms_r = math.sqrt(sum(v * v for v in r_vals) / FRAMES)
        rms = 0.5 * (rms_l + rms_r)
        crest = (peak / rms) if rms > 1e-12 else 0.0

        mean_l = sum(l_vals) / FRAMES
        mean_r = sum(r_vals) / FRAMES
        dc_abs = 0.5 * (abs(mean_l) + abs(mean_r))

        num = sum((a - mean_l) * (b - mean_r) for a, b in zip(l_vals, r_vals))
        den = math.sqrt(sum((a - mean_l) ** 2 for a in l_vals) * sum((b - mean_r) ** 2 for b in r_vals))
        corr = (num / den) if den > 1e-15 else 1.0

        diff_l = sum(abs(l_vals[i] - l_vals[i - 1]) for i in range(1, FRAMES)) / FRAMES
        abs_l = sum(abs(v) for v in l_vals) / FRAMES
        hf_ratio = (diff_l / abs_l) if abs_l > 1e-12 else 0.0

        print(f"{os.path.basename(so):22s} {db(peak):8.2f} {db(rms):8.2f} {crest:6.2f} {corr:6.2f} {dc_abs:9.2e} {hf_ratio:7.3f}")
        api.destroy(inst)
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
