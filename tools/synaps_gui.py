#!/usr/bin/env python3
import argparse
import ctypes
import json
import math
import random
import shutil
import struct
import subprocess
import sys
import threading
import wave
from pathlib import Path
import tkinter as tk
from tkinter import filedialog, messagebox, ttk


THEME = {
    "bg_app": "#0b0f14",
    "bg_panel": "#121821",
    "bg_card": "#17202c",
    "bg_input": "#0d131b",
    "border": "#263344",
    "border_hi": "#38bdf8",
    "fg": "#e6edf3",
    "fg_muted": "#8b9bb0",
    "accent": "#38bdf8",
    "accent_2": "#34d399",
    "warn": "#f59e0b",
    "err": "#f87171",
    "trough": "#0a0e14",
    "thumb": "#38bdf8",
    "thumb_active": "#7dd3fc",
}


# === SYNAPS_ATMO_SHIM_HOOK ===
try:
    from tools.host_shim_snippet import HostAtmoShimController as _HostAtmoShimController
except Exception:
    _HostAtmoShimController = None
_ATMO_SHIM_CTRL = _HostAtmoShimController() if _HostAtmoShimController else None


class SynapsDspEvent(ctypes.Structure):
    _fields_ = [
        ("sample_offset", ctypes.c_uint32),
        ("type", ctypes.c_uint32),
        ("channel", ctypes.c_uint16),
        ("data1", ctypes.c_int32),
        ("data2", ctypes.c_int32),
        ("value", ctypes.c_float),
    ]


class SynapsDspProcessCtx(ctypes.Structure):
    _fields_ = [
        ("audio_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("audio_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_in", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("mod_out", ctypes.POINTER(ctypes.POINTER(ctypes.c_float))),
        ("events", ctypes.POINTER(SynapsDspEvent)),
        ("num_events", ctypes.c_uint32),
        ("num_frames", ctypes.c_uint32),
        ("sample_rate", ctypes.c_double),
    ]


class SynapsDspIoSpec(ctypes.Structure):
    _fields_ = [
        ("audio_inputs", ctypes.c_uint32),
        ("audio_outputs", ctypes.c_uint32),
        ("mod_inputs", ctypes.c_uint32),
        ("mod_outputs", ctypes.c_uint32),
        ("max_block_size", ctypes.c_uint32),
    ]


class SynapsDspApi(ctypes.Structure):
    _fields_ = [
        ("abi_major", ctypes.c_uint32),
        ("abi_minor", ctypes.c_uint32),
        ("create", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_double, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p))),
        ("destroy", ctypes.CFUNCTYPE(None, ctypes.c_void_p)),
        ("reset", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64)),
        ("set_sample_rate", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_double, ctypes.c_uint32)),
        ("get_io_spec", ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(SynapsDspIoSpec))),
        ("get_param_count", ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)),
        ("get_param_info", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p)),
        ("set_param", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_float)),
        ("get_param", ctypes.CFUNCTYPE(ctypes.c_float, ctypes.c_void_p, ctypes.c_uint32)),
        ("process", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(SynapsDspProcessCtx))),
    ]


class SynapsDspModule:
    def __init__(self, manifest_path: Path, sample_rate: float = 48000.0, block_size: int = 256):
        self.manifest_path = manifest_path.resolve()
        self.module_dir = self.manifest_path.parent
        self.manifest = json.loads(self.manifest_path.read_text(encoding="utf-8"))

        entry_rel = None
        entry_cfg = self.manifest.get("entry")
        if isinstance(entry_cfg, dict):
            entry_rel = entry_cfg.get("linux_x86_64") or entry_cfg.get("linux") or entry_cfg.get("x86_64")
        elif isinstance(entry_cfg, str) and entry_cfg.strip():
            entry_rel = entry_cfg.strip()

        if not entry_rel:
            targets_cfg = self.manifest.get("targets")
            if isinstance(targets_cfg, dict):
                entry_rel = targets_cfg.get("linux_x86_64") or targets_cfg.get("linux") or targets_cfg.get("x86_64")

        if not entry_rel:
            for key in ("library", "so", "binary", "module_path"):
                val = self.manifest.get(key)
                if isinstance(val, str) and val.strip():
                    entry_rel = val.strip()
                    break

        if entry_rel:
            cand = (self.module_dir / entry_rel).resolve()
            if not cand.exists():
                bin_cand = (self.module_dir / "bin" / "linux_x86_64" / Path(entry_rel).name).resolve()
                if bin_cand.exists():
                    cand = bin_cand
            self.so_path = cand
        else:
            candidates = sorted(self.module_dir.glob("bin/**/lib*.so")) + sorted(self.module_dir.glob("*.so"))
            if not candidates:
                raise ValueError(f"Kein .so-Pfad in {manifest_path}")
            self.so_path = candidates[0].resolve()

        if not self.so_path.exists():
            raise FileNotFoundError(f"Shared library nicht gefunden: {self.so_path}")

        self.sample_rate = float(sample_rate)
        self.block_size = int(block_size)
        self.lib = ctypes.CDLL(str(self.so_path))
        self.lib.synaps_dsp_get_api.restype = ctypes.POINTER(SynapsDspApi)
        self.api = self.lib.synaps_dsp_get_api().contents

        self.instance = ctypes.c_void_p()
        if _ATMO_SHIM_CTRL is not None and self.instance:
            _ATMO_SHIM_CTRL.register(id(self), getattr(getattr(self, 'module_dir', None), 'name', '').removesuffix('.synapsdsp'), self.api, self.instance)
        rc = self.api.create(self.sample_rate, self.block_size, ctypes.byref(self.instance))
        if rc != 0 or not self.instance:
            raise RuntimeError(f"synaps_dsp create fehlgeschlagen (rc={rc})")

        self.io_spec = SynapsDspIoSpec()
        self.api.get_io_spec(self.instance, ctypes.byref(self.io_spec))

        self.params = self.manifest.get("params", [])
        self.id_to_index = {p["id"]: int(p["index"]) for p in self.params if "id" in p and "index" in p}
        self._lock = threading.Lock()

    def reset(self, seed: int) -> None:
        with self._lock:
            rc = self.api.reset(self.instance, ctypes.c_uint64(seed & 0xFFFFFFFFFFFFFFFF))
            if rc != 0:
                raise RuntimeError(f"synaps_dsp reset fehlgeschlagen (rc={rc})")

    def set_param(self, index: int, value: float) -> None:
        with self._lock:
            rc = self.api.set_param(self.instance, ctypes.c_uint32(index), ctypes.c_float(value))
            if rc != 0:
                raise RuntimeError(f"synaps_dsp set_param({index}) fehlgeschlagen (rc={rc})")

    def get_param(self, index: int) -> float:
        with self._lock:
            return float(self.api.get_param(self.instance, ctypes.c_uint32(index)))

    def apply_preset(self, preset_path: Path) -> dict:
        data = json.loads(preset_path.resolve().read_text(encoding="utf-8"))
        values = data.get("params", {})
        for pid, val in values.items():
            if pid in self.id_to_index:
                self.set_param(self.id_to_index[pid], float(val))
        if _ATMO_SHIM_CTRL is not None and getattr(self, 'instance', None):
            _ATMO_SHIM_CTRL.on_preset_loaded(id(self), self.api, self.instance)
        return data

    def render_stereo(self, duration_sec: float, seed: int) -> tuple[list[float], list[float], float, int]:
        self.reset(seed)
        total_frames = max(1, int(round(duration_sec * self.sample_rate)))
        out_ch = max(2, int(self.io_spec.audio_outputs or 2))

        bufs = [(ctypes.c_float * self.block_size)() for _ in range(out_ch)]
        buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)

        out_l: list[float] = []
        out_r: list[float] = []
        peak = 0.0
        bad_samples = 0
        done = 0

        while done < total_frames:
            n = min(self.block_size, total_frames - done)
            ctx = SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, n, self.sample_rate)
            with self._lock:
                if _ATMO_SHIM_CTRL is not None and getattr(self, 'instance', None):
                    _ATMO_SHIM_CTRL.before_process(id(self), self.api, self.instance, int(getattr(ctx, 'num_frames', 256)), float(getattr(self, 'sample_rate', 48000.0)))
                rc = self.api.process(self.instance, ctypes.byref(ctx))
            if rc != 0:
                raise RuntimeError(f"synaps_dsp process fehlgeschlagen (rc={rc})")

            for i in range(n):
                l_val = float(bufs[0][i])
                r_val = float(bufs[1][i]) if out_ch > 1 else l_val
                if not (math.isfinite(l_val) and math.isfinite(r_val)):
                    bad_samples += 1
                    l_val = 0.0
                    r_val = 0.0
                peak = max(peak, abs(l_val), abs(r_val))
                out_l.append(max(-1.0, min(1.0, l_val)))
                out_r.append(max(-1.0, min(1.0, r_val)))
            done += n

        return out_l, out_r, peak, bad_samples

    def render_block_pcm16(self, num_frames: int | None = None) -> tuple[bytes, float, int]:
        n = int(num_frames or self.block_size)
        out_ch = max(2, int(self.io_spec.audio_outputs or 2))
        bufs = [(ctypes.c_float * n)() for _ in range(out_ch)]
        buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)
        ctx = SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, n, self.sample_rate)

        with self._lock:
            if not getattr(self, "instance", None):
                return b"", 0.0, 0
            rc = self.api.process(self.instance, ctypes.byref(ctx))
            if rc != 0:
                raise RuntimeError(f"synaps_dsp process fehlgeschlagen (rc={rc})")

        peak = 0.0
        bad = 0
        pcm = bytearray(n * 4)
        for i in range(n):
            l_val = float(bufs[0][i])
            r_val = float(bufs[1][i]) if out_ch > 1 else l_val
            if not (math.isfinite(l_val) and math.isfinite(r_val)):
                bad += 1
                l_val = 0.0
                r_val = 0.0
            peak = max(peak, abs(l_val), abs(r_val))
            li = int(max(-32767, min(32767, round(max(-1.0, min(1.0, l_val)) * 32767.0))))
            ri = int(max(-32767, min(32767, round(max(-1.0, min(1.0, r_val)) * 32767.0))))
            struct.pack_into("<hh", pcm, i * 4, li, ri)
        return bytes(pcm), peak, bad

    def close(self) -> None:
        with self._lock:
            if getattr(self, "instance", None):
                self.api.destroy(self.instance)
                self.instance = ctypes.c_void_p()


def write_wav_16bit_stereo(path: Path, left: list[float], right: list[float], sample_rate: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(int(sample_rate))
        frames = bytearray()
        for l_s, r_s in zip(left, right):
            li = int(max(-32767, min(32767, round(l_s * 32767.0))))
            ri = int(max(-32767, min(32767, round(r_s * 32767.0))))
            frames.extend(struct.pack("<hh", li, ri))
        wf.writeframes(bytes(frames))


MODULE_CATEGORIES: dict[str, str] = {
    "deep_kick.synapsdsp": "drum",
    "deep_perc.synapsdsp": "drum",
    "deep_hat.synapsdsp": "drum",
    "deep_snare.synapsdsp": "drum",
    "deep_sub.synapsdsp": "bass",
    "mycelium.synapsdsp": "atmo",
    "tectonic.synapsdsp": "atmo",
    "glacier.synapsdsp": "atmo",
    "subterranea.synapsdsp": "atmo",
    "magma.synapsdsp": "atmo",
    "spacedrone.synapsdsp": "pad",
    "magnetband.synapsdsp": "effekt",
    "diffus_kammer.synapsdsp": "effekt",
}

def _normalize_category(raw: object, module_name: str) -> str:
    val = str(raw or "").strip().lower()
    mapping = {
        "drum": "drum",
        "drums": "drum",
        "perc": "drum",
        "percussion synth": "drum",
        "bass": "bass",
        "sub": "bass",
        "atmo": "atmo",
        "atmosphere": "atmo",
        "ambient": "atmo",
        "generator": "atmo",
        "texture synth": "atmo",
        "pad": "pad",
        "drone": "pad",
        "synth": "synth",
        "synth voice": "synth",
        "sequencer synth": "synth",
        "dub & siren": "synth",
        "effekt": "effekt",
        "effect": "effekt",
        "effects": "effekt",
        "fx": "effekt",
        "chain fx": "effekt",
        "chord & echo": "effekt",
        "delay & echo": "effekt",
    }
    if val in mapping:
        return mapping[val]
    return MODULE_CATEGORIES.get(module_name, "atmo")

# === SYNAPS_GUI_STYLE_PROJECT_EXTENSION ===
MUSIC_STYLES = [
    "Deep Techno",
    "Dub Techno",
    "Minimal",
    "Ambient / Drone",
    "Experimental",
]
DEFAULT_PROJECT = "SamplePack1"
META_FILE = Path(__file__).resolve().parent / "synaps_gui_meta.json"



def _enable_ftz_daz() -> None:
    """Aktiviert Flush-to-Zero und Denormals-Are-Zero auf x86_64 (best-effort)."""
    try:
        import ctypes, platform
        if platform.machine().lower() not in ("x86_64", "amd64"):
            return
        libc = ctypes.CDLL(None)
        for sym in ("_mm_getcsr",):
            if hasattr(libc, sym):
                fn = getattr(libc, sym)
                fn.restype = ctypes.c_uint
                csr = fn()
                csr |= (1 << 15) | (1 << 6)  # FTZ | DAZ
                set_fn = getattr(libc, "_mm_setcsr", None)
                if set_fn:
                    set_fn.argtypes = [ctypes.c_uint]
                    set_fn(csr)
    except Exception:
        pass


class _DcBlocker:
    """Leichter First-Order-DC-Blocker fuer Mehrkanal-/Summenpfade."""
    def __init__(self, r: float = 0.995) -> None:
        self.r = float(r)
        self.x1_l = 0.0
        self.y1_l = 0.0
        self.x1_r = 0.0
        self.y1_r = 0.0

    def reset(self) -> None:
        self.x1_l = self.y1_l = 0.0
        self.x1_r = self.y1_r = 0.0

    def process_sample(self, lv: float, rv: float) -> tuple[float, float, int]:
        bad = 0
        if not (lv == lv and abs(lv) < 1e30):
            lv = 0.0
            bad += 1
        if not (rv == rv and abs(rv) < 1e30):
            rv = 0.0
            bad += 1
        yl = lv - self.x1_l + self.r * self.y1_l
        yr = rv - self.x1_r + self.r * self.y1_r
        self.x1_l, self.y1_l = lv, yl
        self.x1_r, self.y1_r = rv, yr
        return yl, yr, bad

def load_gui_meta() -> dict:
    if META_FILE.exists():
        try:
            data = json.loads(META_FILE.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                data.setdefault("projects", [DEFAULT_PROJECT])
                if DEFAULT_PROJECT not in data["projects"]:
                    data["projects"].insert(0, DEFAULT_PROJECT)
                data.setdefault("engines", {})
                return data
        except Exception:
            pass
    return {"projects": [DEFAULT_PROJECT], "engines": {}}


def save_gui_meta(meta: dict) -> None:
    META_FILE.write_text(json.dumps(meta, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


def _sync_for_engine(eid: str, meta: dict, style_var: tk.StringVar, proj_var: tk.StringVar) -> None:
    rec = meta.get("engines", {}).get(eid)
    if isinstance(rec, dict):
        if rec.get("style") in MUSIC_STYLES:
            style_var.set(rec["style"])
        proj_var.set(rec.get("project") or DEFAULT_PROJECT)
    else:
        style_var.set(MUSIC_STYLES[0])
        proj_var.set(DEFAULT_PROJECT)


class SynapsGuiApp(tk.Tk):
    def __init__(self, repo_root: Path, initial_manifest: Path | None = None):
        super().__init__()
        self.repo_root = repo_root
        self.modules_dir = repo_root / "modules"
        self.dsp: SynapsDspModule | None = None
        self.param_vars: dict[int, tk.DoubleVar] = {}
        self.param_labels: dict[int, tk.Label] = {}
        self.preset_map: dict[str, Path] = {}
        self.manifest_by_label: dict[str, Path] = {}
        self.type_by_label: dict[str, str] = {}
        self._play_thread: threading.Thread | None = None
        self._play_stop_event = threading.Event()
        self._play_proc: subprocess.Popen | None = None
        self.play_btn_var = tk.StringVar(value="▶ Play")

        self.title("synapsLABS // synapsDSP Studio")
        self.geometry("1840x1520")
        self.minsize(780, 560)
        self.configure(bg=THEME["bg_app"])

        self._setup_styles()

        self.seed_var = tk.StringVar(value="424242")
        self.duration_var = tk.StringVar(value="3.0")
        self.status_var = tk.StringVar(value="Bereit")
        self.badge_var = tk.StringVar(value="ABI — | 48.0 kHz")
        self.category_choice_var = tk.StringVar(value="Alle")
        self.type_filter_var = tk.StringVar(value="Alle")
        self.style_choice_var = tk.StringVar(value="Alle")
        self.module_choice_var = tk.StringVar()
        self.preset_choice_var = tk.StringVar()

        self._build_header()
        self._build_patch_bar()
        self._build_transport_bar()
        self._build_fx_chain_bar()
        self._build_params_area()
        self._build_status_bar()

        if not hasattr(self, '_gui_meta'):
            self._gui_meta = load_gui_meta()
        if not hasattr(self, 'style_filter_var'):
            self.style_filter_var = tk.StringVar(value='Alle Stile')
        if not hasattr(self, 'project_filter_var'):
            self.project_filter_var = tk.StringVar(value='Alle Projekte')
        if not hasattr(self, 'engine_style_var'):
            self.engine_style_var = tk.StringVar(value=MUSIC_STYLES[0])
        if not hasattr(self, 'engine_project_var'):
            self.engine_project_var = tk.StringVar(value=DEFAULT_PROJECT)
        if not hasattr(self, 'new_project_var'):
            self.new_project_var = tk.StringVar()
        if not hasattr(self, '_gui_meta'):
            self._gui_meta = load_gui_meta()
        if not hasattr(self, 'category_var'):
            self.category_var = tk.StringVar(value='Alle')
        if not hasattr(self, 'style_filter_var'):
            self.style_filter_var = tk.StringVar(value='Alle Stile')
        if not hasattr(self, 'project_filter_var'):
            self.project_filter_var = tk.StringVar(value='Alle Projekte')
        if not hasattr(self, 'status_filter_var'):
            self.status_filter_var = tk.StringVar(value='Alle')
        if not hasattr(self, 'engine_style_var'):
            self.engine_style_var = tk.StringVar(value=MUSIC_STYLES[0])
        if not hasattr(self, 'engine_project_var'):
            self.engine_project_var = tk.StringVar(value=DEFAULT_PROJECT)
        if not hasattr(self, 'engine_ready_var'):
            self.engine_ready_var = tk.BooleanVar(value=True)
        if not hasattr(self, 'new_project_var'):
            self.new_project_var = tk.StringVar()
        self.after_idle(self._double_win_once)
        self._discover_modules(initial_manifest)
        self.protocol("WM_DELETE_WINDOW", self._on_close)

    def _setup_styles(self) -> None:
        style = ttk.Style(self)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass

        style.configure("App.TFrame", background=THEME["bg_app"])
        style.configure("Panel.TFrame", background=THEME["bg_panel"])
        style.configure("Card.TFrame", background=THEME["bg_card"])

        style.configure(
            "Panel.TLabelframe",
            background=THEME["bg_panel"],
            foreground=THEME["accent"],
            bordercolor=THEME["border"],
            relief="solid",
            borderwidth=1,
        )
        style.configure(
            "Panel.TLabelframe.Label",
            background=THEME["bg_panel"],
            foreground=THEME["accent"],
            font=("DejaVu Sans", 9, "bold"),
        )

        style.configure("TLabel", background=THEME["bg_panel"], foreground=THEME["fg"], font=("DejaVu Sans", 9))
        style.configure("Muted.TLabel", background=THEME["bg_panel"], foreground=THEME["fg_muted"], font=("DejaVu Sans", 8))
        style.configure("Card.TLabel", background=THEME["bg_card"], foreground=THEME["fg"], font=("DejaVu Sans", 9))
        style.configure("Group.TLabel", background=THEME["bg_card"], foreground=THEME["accent_2"], font=("DejaVu Sans", 8, "bold"))

        style.configure(
            "TButton",
            background=THEME["bg_card"],
            foreground=THEME["fg"],
            bordercolor=THEME["border"],
            focusthickness=1,
            focuscolor=THEME["accent"],
            padding=(10, 4),
            font=("DejaVu Sans", 9),
        )
        style.map(
            "TButton",
            background=[("active", "#223042"), ("pressed", "#1a2534")],
            bordercolor=[("active", THEME["accent"])],
        )

        style.configure(
            "Accent.TButton",
            background="#123246",
            foreground="#e0f2fe",
            bordercolor=THEME["accent"],
            padding=(11, 4),
            font=("DejaVu Sans", 9, "bold"),
        )
        style.map(
            "Accent.TButton",
            background=[("active", "#184561"), ("pressed", "#0e2737")],
        )

        style.configure(
            "TCombobox",
            fieldbackground=THEME["bg_input"],
            background=THEME["bg_card"],
            foreground=THEME["fg"],
            arrowcolor=THEME["accent"],
            bordercolor=THEME["border"],
            selectbackground=THEME["bg_input"],
            selectforeground=THEME["fg"],
        )
        style.map(
            "TCombobox",
            fieldbackground=[("readonly", THEME["bg_input"])],
            selectbackground=[("readonly", THEME["bg_input"])],
            selectforeground=[("readonly", THEME["fg"])],
        )

        style.configure(
            "TEntry",
            fieldbackground=THEME["bg_input"],
            foreground=THEME["accent_2"],
            insertcolor=THEME["accent"],
            bordercolor=THEME["border"],
        )

        style.configure(
            "Vertical.TScrollbar",
            background=THEME["bg_card"],
            troughcolor=THEME["trough"],
            bordercolor=THEME["border"],
            arrowcolor=THEME["fg_muted"],
        )

    def _build_header(self) -> None:
        hdr = tk.Frame(self, bg=THEME["bg_app"], padx=12, pady=8)
        hdr.pack(fill=tk.X)

        tk.Label(
            hdr,
            text="synapsLABS",
            bg=THEME["bg_app"],
            fg=THEME["accent"],
            font=("DejaVu Sans Mono", 13, "bold"),
        ).pack(side=tk.LEFT)

        tk.Label(
            hdr,
            text=" / DSP STUDIO",
            bg=THEME["bg_app"],
            fg=THEME["fg_muted"],
            font=("DejaVu Sans Mono", 11, "bold"),
        ).pack(side=tk.LEFT)

        tk.Label(
            hdr,
            textvariable=self.badge_var,
            bg=THEME["bg_card"],
            fg=THEME["accent_2"],
            font=("DejaVu Sans Mono", 8, "bold"),
            padx=8,
            pady=3,
        ).pack(side=tk.RIGHT)

    def _double_win_once(self) -> None:
        try:
            self.update_idletasks()
            sw = max(1280, self.winfo_screenwidth())
            sh = max(800, self.winfo_screenheight())
            w = min(int(sw * 0.92), 1760)
            h = min(int(sh * 0.92), 1040)
            self.geometry(f"{w}x{h}")
        except Exception:
            pass

    def _ensure_meta_vars(self) -> None:
        if not hasattr(self, "_gui_meta") or not isinstance(self._gui_meta, dict):
            self._gui_meta = load_gui_meta()
        if not hasattr(self, "status_filter_var"):
            self.status_filter_var = tk.StringVar(value="Fertig")
        if not hasattr(self, "category_var"):
            self.category_var = tk.StringVar(value="Alle")

    def _build_patch_bar(self) -> None:
        self._ensure_meta_vars()
        top = ttk.LabelFrame(self, text="MODUL & PRESET", style="Panel.TLabelframe", padding=8)
        top.pack(fill=tk.X, padx=12, pady=(0, 6))

        ttk.Label(top, text="Status").grid(row=0, column=0, sticky=tk.W, padx=(0, 6))
        self.status_combo = ttk.Combobox(
            top,
            textvariable=self.status_filter_var,
            values=["Alle", "Fertig", "WIP"],
            state="readonly",
            width=10,
        )
        self.status_combo.grid(row=0, column=1, sticky=tk.W, padx=(0, 12))
        self.status_combo.bind("<<ComboboxSelected>>", lambda _e: self._refresh_module_combo())

        ttk.Label(top, text="Typ").grid(row=0, column=2, sticky=tk.W, padx=(0, 6))
        self.type_combo = ttk.Combobox(
            top,
            textvariable=self.type_filter_var,
            values=["Alle", "synthesizer", "effect"],
            state="readonly",
            width=12,
        )
        self.type_combo.grid(row=0, column=3, sticky=tk.W, padx=(0, 12))
        self.type_combo.bind("<<ComboboxSelected>>", lambda _e: self._refresh_module_combo())

        ttk.Label(top, text="Kategorie").grid(row=0, column=4, sticky=tk.W, padx=(0, 6))
        self.category_combo = ttk.Combobox(top, textvariable=self.category_choice_var, state="readonly", width=12)
        self.category_combo.grid(row=0, column=5, sticky=tk.W, padx=(0, 12))
        self.category_combo.bind("<<ComboboxSelected>>", lambda _e: self._on_category_selected())

        ttk.Label(top, text="Stil").grid(row=0, column=6, sticky=tk.W, padx=(0, 6))
        style_values = ["Alle", "deep_techno", "filter", "none"]
        for rec in self._gui_meta.get("engines", {}).values():
            if isinstance(rec, dict):
                st = str(rec.get("style") or "").strip()
                if st and st not in style_values:
                    style_values.append(st)
        self.style_combo = ttk.Combobox(
            top,
            textvariable=self.style_choice_var,
            values=style_values,
            state="readonly",
            width=14,
        )
        self.style_combo.grid(row=0, column=7, sticky=tk.W, padx=(0, 12))
        self.style_combo.bind("<<ComboboxSelected>>", lambda _e: (self._refresh_module_combo(), self._apply_style_to_active_dsp(self.style_choice_var.get())))

        ttk.Label(top, text="Modul").grid(row=0, column=8, sticky=tk.W, padx=(0, 6))
        self.module_combo = ttk.Combobox(top, textvariable=self.module_choice_var, state="readonly", width=28)
        self.module_combo.grid(row=0, column=9, sticky=tk.W, padx=(0, 6))
        self.module_combo.bind("<<ComboboxSelected>>", lambda _e: self._load_selected_module())

        ttk.Button(top, text="manifest.json...", command=self._open_manifest_dialog).grid(row=0, column=10, padx=(0, 14))

        ttk.Label(top, text="Preset").grid(row=0, column=11, sticky=tk.W, padx=(0, 6))
        self.preset_combo = ttk.Combobox(top, textvariable=self.preset_choice_var, state="readonly", width=24)
        self.preset_combo.grid(row=0, column=12, sticky=tk.W, padx=(0, 6))
        self.preset_combo.bind("<<ComboboxSelected>>", lambda _e: self._apply_selected_preset())

        ttk.Button(top, text="Defaults", command=self._reset_defaults).grid(row=0, column=13, padx=(4, 4))
        ttk.Button(top, text="Save Preset", command=self._save_preset_dialog).grid(row=0, column=30, padx=(0, 0))

        if not hasattr(self, "_gui_meta"):
            self._gui_meta = load_gui_meta()
        if not hasattr(self, "style_filter_var"):
            self.style_filter_var = tk.StringVar(value="Alle Stile")
        if not hasattr(self, "project_filter_var"):
            self.project_filter_var = tk.StringVar(value="Alle Projekte")
        if not hasattr(self, "engine_style_var"):
            self.engine_style_var = tk.StringVar(value=MUSIC_STYLES[0])
        if not hasattr(self, "engine_project_var"):
            self.engine_project_var = tk.StringVar(value=DEFAULT_PROJECT)
        if not hasattr(self, "new_project_var"):
            self.new_project_var = tk.StringVar()

        parent_box = getattr(self, "patch_bar", None) or getattr(self, "patch_frame", None) or self

    def _build_transport_bar(self) -> None:
        tr = ttk.LabelFrame(self, text="SEED, RESET & RENDER", style="Panel.TLabelframe", padding=8)
        tr.pack(fill=tk.X, padx=12, pady=(0, 6))

        ttk.Label(tr, text="Seed").grid(row=0, column=0, sticky=tk.W, padx=(0, 6))
        ttk.Entry(tr, textvariable=self.seed_var, width=15, font=("DejaVu Sans Mono", 9)).grid(
            row=0, column=1, sticky=tk.W, padx=(0, 6)
        )
        ttk.Button(tr, text="Reset", command=self._reset_seed).grid(row=0, column=2, padx=(0, 4))
        ttk.Button(tr, text="Random", command=self._random_seed).grid(row=0, column=3, padx=(0, 16))

        ttk.Label(tr, text="Dauer (s)").grid(row=0, column=4, sticky=tk.W, padx=(0, 6))
        ttk.Entry(tr, textvariable=self.duration_var, width=7, font=("DejaVu Sans Mono", 9)).grid(
            row=0, column=5, sticky=tk.W, padx=(0, 16)
        )

        self.play_btn = ttk.Button(
            tr,
            textvariable=self.play_btn_var,
            style="Accent.TButton",
            command=self._toggle_playback,
        )
        self.play_btn.grid(row=0, column=6, padx=(0, 6))
        ttk.Button(tr, text="Determinismus", command=self._test_determinism).grid(row=0, column=7, padx=(0, 6))
        ttk.Button(tr, text="WAV rendern", command=self._render_wav_dialog).grid(row=0, column=8)

    def _build_params_area(self) -> None:
        outer = ttk.LabelFrame(self, text="PARAMETER", style="Panel.TLabelframe", padding=6)
        outer.pack(fill=tk.BOTH, expand=True, padx=12, pady=(0, 6))

        self.canvas = tk.Canvas(
            outer,
            bg=THEME["bg_panel"],
            highlightthickness=0,
            bd=0,
        )
        scrollbar = ttk.Scrollbar(outer, orient=tk.VERTICAL, command=self.canvas.yview)
        self.inner_frame = tk.Frame(self.canvas, bg=THEME["bg_panel"])

        self.inner_frame.bind(
            "<Configure>",
            lambda _e: self.canvas.configure(scrollregion=self.canvas.bbox("all")),
        )
        self.canvas_window = self.canvas.create_window((0, 0), window=self.inner_frame, anchor=tk.NW)
        self.canvas.bind(
            "<Configure>",
            lambda e: self.canvas.itemconfigure(self.canvas_window, width=e.width),
        )
        self.canvas.configure(yscrollcommand=scrollbar.set)

        self.canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        scrollbar.pack(side=tk.RIGHT, fill=tk.Y)

        self.canvas.bind_all("<MouseWheel>", self._on_mousewheel)
        self.canvas.bind_all("<Button-4>", lambda _e: self.canvas.yview_scroll(-3, "units"))
        self.canvas.bind_all("<Button-5>", lambda _e: self.canvas.yview_scroll(3, "units"))

    def _on_mousewheel(self, event: tk.Event) -> None:
        if getattr(event, "delta", 0):
            self.canvas.yview_scroll(int(-1 * (event.delta / 120)), "units")

    def _build_status_bar(self) -> None:
        bar = tk.Frame(self, bg=THEME["bg_card"], padx=10, pady=5)
        bar.pack(fill=tk.X, side=tk.BOTTOM)

        tk.Frame(bar, bg=THEME["accent"], width=6, height=12).pack(side=tk.LEFT, padx=(0, 8))
        tk.Label(
            bar,
            textvariable=self.status_var,
            bg=THEME["bg_card"],
            fg=THEME["fg"],
            font=("DejaVu Sans Mono", 8),
            anchor=tk.W,
        ).pack(side=tk.LEFT, fill=tk.X, expand=True)

    def _discover_modules(self, initial_manifest: Path | None) -> None:
        self._ensure_meta_vars()

        mod_root = getattr(self, "modules_dir", None)
        if not isinstance(mod_root, Path) or not mod_root.exists():
            mod_root = self.repo_root / "modules"
            self.modules_dir = mod_root

        all_manifests = sorted(mod_root.glob("*.synapsdsp/manifest.json"))
        manifests = []
        for m in all_manifests:
            m_dir = m.parent
            so_cands = (
                list(m_dir.glob("bin/**/lib*.so"))
                + list(m_dir.glob("bin/**/*.so"))
                + list(m_dir.glob("build/**/lib*.so"))
                + list(m_dir.glob("*.so"))
            )
            if so_cands or (initial_manifest and m.resolve() == Path(initial_manifest).resolve()):
                manifests.append(m)
        if not manifests:
            manifests = all_manifests

        self.manifest_by_label = {m.parent.name: m for m in manifests}
        self.type_by_label = {}
        self.category_by_label = {}
        categories = ["Alle"]

        engines_meta = self._gui_meta.setdefault("engines", {})
        for m in manifests:
            mod_name = m.parent.name
            try:
                data = json.loads(m.read_text(encoding="utf-8"))
                raw_type = str(data.get("type") or ("effect" if mod_name.startswith("chain_") else "synthesizer")).strip().lower()
                mtype = "effect" if raw_type in ("effect", "effects", "effekt", "fx") else "synthesizer"
                raw_cat = data.get("category") or data.get("type") or "generator"
                cat = _normalize_category(raw_cat, mod_name)
            except Exception:
                mtype = "effect" if mod_name.startswith("chain_") else "synthesizer"
                cat = _normalize_category(None, mod_name)
            self.type_by_label[mod_name] = mtype
            self.category_by_label[mod_name] = cat
            if cat not in categories:
                categories.append(cat)

            rec = engines_meta.get(mod_name)
            if not isinstance(rec, dict):
                engines_meta[mod_name] = {"ready": True}
            else:
                rec.setdefault("ready", True)

        save_gui_meta(self._gui_meta)

        if hasattr(self, "_refresh_fx_slot_combos"):
            self._refresh_fx_slot_combos()
        if hasattr(self, "category_combo"):
            self.category_combo["values"] = categories

        self.status_filter_var.set("Fertig")
        self.category_var.set("Alle")
        if hasattr(self, "category_choice_var"):
            self.category_choice_var.set("Alle")
        self._refresh_module_combo(select_preferred=False)

        target_manifest = None
        if initial_manifest:
            p_init = Path(initial_manifest).resolve()
            if p_init.exists():
                target_manifest = p_init
        if target_manifest is None:
            for preferred in ("magnetband.synapsdsp", "diffus_kammer.synapsdsp", "spacedrone.synapsdsp"):
                if preferred in self.manifest_by_label:
                    target_manifest = self.manifest_by_label[preferred]
                    break
        if target_manifest is None and manifests:
            target_manifest = manifests[0]

        if target_manifest is not None:
            if hasattr(self, "module_var"):
                self.module_var.set(target_manifest.parent.name)
            self._load_manifest(target_manifest)

    def _refresh_module_combo(self, select_preferred: bool = True) -> None:
        self._ensure_meta_vars()
        labels = list(getattr(self, "manifest_by_label", {}).keys())
        stat_f = self.status_filter_var.get()
        type_f = self.type_filter_var.get() if hasattr(self, "type_filter_var") else "Alle"
        cat_f = self.category_var.get()
        style_f = self.style_choice_var.get() if hasattr(self, "style_choice_var") else "Alle"
        eng_meta = self._gui_meta.get("engines", {})

        items = []
        for name in labels:
            mtype = getattr(self, "type_by_label", {}).get(name, "synthesizer")
            if type_f and type_f != "Alle" and mtype != type_f:
                continue
            cat = getattr(self, "category_by_label", {}).get(name, "generator")
            if cat_f and cat_f != "Alle" and cat != cat_f:
                continue
            mod_style = str(eng_meta.get(name, {}).get("style") or "none").strip().lower()
            if style_f and style_f != "Alle":
                sf = style_f.strip().lower()
                if sf == "filter":
                    if "filter" not in name.lower() and "filter" not in mod_style:
                        continue
                elif sf == "none":
                    if mod_style not in ("", "none"):
                        continue
                elif mod_style != sf:
                    continue
            is_ready = bool(eng_meta.get(name, {}).get("ready", True))
            if stat_f == "Fertig" and not is_ready:
                continue
            if stat_f == "WIP" and is_ready:
                continue
            items.append(name)

        if hasattr(self, "module_combo"):
            self.module_combo["values"] = items

        if items and hasattr(self, "module_var"):
            cur = self.module_var.get()
            if cur not in items:
                self.module_var.set(items[0])
                if select_preferred and items[0] in self.manifest_by_label:
                    self._load_manifest(self.manifest_by_label[items[0]])
        elif hasattr(self, "module_var"):
            self.module_var.set("")
        if hasattr(self, "status_var") and style_f and style_f != "Alle":
            self.status_var.set(f"Stil '{style_f}': {len(items)} Module")

    def _apply_style_to_active_dsp(self, style_name: str) -> None:
        style_key = (style_name or "").strip().lower()
        if not style_key or style_key == "alle":
            return
        inst = getattr(self, "dsp", None)
        if inst is None or not getattr(inst, "params", None):
            return

        # Zielwerte (0..1 normiert, auf Parameter-Min/Max skaliert) je Stil
        style_targets: dict[str, dict[str, float]] = {
            "deep_techno": {
                "cutoff": 0.28,
                "filter": 0.28,
                "res": 0.42,
                "reso": 0.42,
                "drive": 0.55,
                "decay": 0.50,
                "aurora": 0.22,
                "shimmer": 0.25,
                "space": 0.45,
                "whistler": 0.35,
                "solar": 0.60,
                "stereo": 0.75,
            },
            "filter": {
                "cutoff": 0.35,
                "filter": 0.35,
                "res": 0.55,
                "reso": 0.55,
                "drive": 0.30,
                "aurora": 0.35,
                "shimmer": 0.40,
                "space": 0.55,
                "whistler": 0.50,
                "solar": 0.45,
                "stereo": 0.80,
            },
            "none": {
                "cutoff": 0.75,
                "filter": 0.75,
                "res": 0.15,
                "reso": 0.15,
                "drive": 0.15,
                "aurora": 0.33,
                "shimmer": 0.60,
                "space": 0.70,
                "whistler": 0.52,
                "solar": 0.45,
                "stereo": 0.85,
            },
        }
        targets = style_targets.get(style_key, {"cutoff": 0.45, "filter": 0.45, "res": 0.30})
        applied: list[str] = []

        raw_items = (
            sorted(inst.params.items())
            if isinstance(inst.params, dict)
            else list(enumerate(inst.params))
        )
        for fallback_idx, p_info in raw_items:
            if not isinstance(p_info, dict):
                continue
            p_idx = int(p_info.get("index", fallback_idx))
            p_name = str(p_info.get("name") or p_info.get("id") or f"p{p_idx}").lower()
            p_min = float(p_info.get("min", 0.0))
            p_max = float(p_info.get("max", 1.0))
            if not (math.isfinite(p_min) and math.isfinite(p_max)):
                p_min, p_max = 0.0, 1.0
            if p_max <= p_min:
                p_max = p_min + 1.0
            for token, norm_val in targets.items():
                if token in p_name:
                    val = p_min + max(0.0, min(1.0, norm_val)) * (p_max - p_min)
                    try:
                        fval = float(val)
                        inst.set_param(p_idx, fval)
                        p_vars = getattr(self, "param_vars", None)
                        if isinstance(p_vars, dict) and p_idx in p_vars:
                            entry = p_vars[p_idx]
                            if isinstance(entry, dict) and "var" in entry:
                                entry["var"].set(fval)
                            elif hasattr(entry, "set"):
                                entry.set(fval)
                        applied.append(f"{p_info.get('name') or p_info.get('id') or p_name}={fval:.2f}")
                    except Exception:
                        pass
                    break

        extra_fx_targets: dict[str, dict[str, float]] = {
            "deep_techno": {
                "mix": 0.45,
                "wet": 0.45,
                "feedback": 0.48,
                "fb": 0.48,
                "time": 0.38,
                "delay": 0.38,
            },
            "filter": {
                "mix": 0.65,
                "wet": 0.65,
                "feedback": 0.30,
                "fb": 0.30,
                "time": 0.25,
                "delay": 0.25,
            },
            "none": {
                "mix": 0.20,
                "wet": 0.20,
                "feedback": 0.15,
                "fb": 0.15,
                "time": 0.20,
                "delay": 0.20,
            },
        }
        fx_targets = dict(targets)
        fx_targets.update(extra_fx_targets.get(style_key, {}))

        fx_chain_on = bool(
            getattr(self, "fx_chain_enabled_var").get()
            if getattr(self, "fx_chain_enabled_var", None) is not None
            else True
        )
        fx_applied: list[str] = []
        slots = getattr(self, "fx_slots", []) or []
        p_vars_all = getattr(self, "fx_param_vars", {}) or {}

        if fx_chain_on and isinstance(slots, list):
            for s_idx, slot in enumerate(slots):
                if not isinstance(slot, dict):
                    continue
                b_var = slot.get("bypass_var")
                if b_var is not None and bool(b_var.get()):
                    continue
                fx_inst = slot.get("dsp")
                if fx_inst is None or not getattr(fx_inst, "params", None):
                    continue
                s_pvars = p_vars_all.get(s_idx, {}) if isinstance(p_vars_all, dict) else {}
                fx_raw_items = (
                    sorted(fx_inst.params.items())
                    if isinstance(fx_inst.params, dict)
                    else list(enumerate(fx_inst.params))
                )
                for fb_idx, p_info in fx_raw_items:
                    if not isinstance(p_info, dict):
                        continue
                    p_idx = int(p_info.get("index", fb_idx))
                    p_id = str(p_info.get("id") or f"p{p_idx}")
                    p_name = str(p_info.get("name") or p_id).lower()
                    p_min = float(p_info.get("min", 0.0))
                    p_max = float(p_info.get("max", 1.0))
                    if not (math.isfinite(p_min) and math.isfinite(p_max)):
                        p_min, p_max = 0.0, 1.0
                    if p_max <= p_min:
                        p_max = p_min + 1.0
                    for token, norm_val in fx_targets.items():
                        if token in p_name or token in p_id.lower():
                            fval = float(p_min + max(0.0, min(1.0, norm_val)) * (p_max - p_min))
                            try:
                                fx_inst.set_param(p_idx, fval)
                                entry = s_pvars.get(p_id) or s_pvars.get(p_name)
                                if isinstance(entry, dict):
                                    if "var" in entry and hasattr(entry["var"], "set"):
                                        entry["var"].set(fval)
                                    if "label_var" in entry and hasattr(entry["label_var"], "set"):
                                        entry["label_var"].set(f"{fval:.3f}")
                                fx_applied.append(f"FX{s_idx+1}.{p_info.get('name') or p_id}={fval:.2f}")
                            except Exception:
                                pass
                            break

        if hasattr(self, "status_var"):
            parts = []
            if applied:
                parts.append(", ".join(applied[:3]))
            if fx_applied:
                parts.append(", ".join(fx_applied[:3]))
            if parts:
                self.status_var.set(f"Stil '{style_name}': {' | '.join(parts)}")

    def _on_category_selected(self) -> None:
        if hasattr(self, "category_choice_var") and hasattr(self, "category_var"):
            self.category_var.set(self.category_choice_var.get() or "Alle")
        if hasattr(self, "_refresh_module_combo"):
            self._refresh_module_combo(select_preferred=True)

    def _open_manifest_dialog(self) -> None:
        chosen = filedialog.askopenfilename(
            title="manifest.json auswählen",
            initialdir=str(self.modules_dir if self.modules_dir.exists() else self.repo_root),
            filetypes=[("JSON Manifest", "manifest.json"), ("JSON Dateien", "*.json"), ("Alle Dateien", "*.*")],
        )
        if chosen:
            path = Path(chosen).resolve()
            label = path.parent.name
            if label in self.manifest_by_label:
                self.module_choice_var.set(label)
            self._load_manifest(path)

    def _load_selected_module(self) -> None:
        label = self.module_choice_var.get()
        if label in self.manifest_by_label:
            self._load_manifest(self.manifest_by_label[label])

    def _load_manifest(self, manifest_path: Path) -> None:
        self._stop_playback()
        self._close_fx_chain()
        try:
            if self.dsp:
                self.dsp.close()
                self.dsp = None
            self.dsp = SynapsDspModule(manifest_path)

            det = self.dsp.manifest.get("determinism", {})
            if isinstance(det, dict) and det.get("default_seed") is not None:
                self.seed_var.set(str(int(det["default_seed"])))

            _cur_mod = self.module_var.get().strip() if hasattr(self, 'module_var') else ''
            if not _cur_mod:
                _cur_mod = manifest_path.parent.name
            _sync_for_engine(_cur_mod, self._gui_meta, self.engine_style_var, self.engine_project_var)
            if hasattr(self, 'engine_ready_var'):
                self.engine_ready_var.set(bool(self._gui_meta.get('engines', {}).get(_cur_mod, {}).get('ready', True)))
            self._populate_presets()
            self._rebuild_param_widgets()
            self._reset_seed()

            mod_name = self.dsp.manifest.get("name", manifest_path.parent.name)
            abi_str = f"ABI {self.dsp.api.abi_major}.{self.dsp.api.abi_minor}"
            self.badge_var.set(f"{abi_str} | {self.dsp.sample_rate / 1000.0:.1f} kHz | {self.dsp.so_path.name}")
            self.status_var.set(f"Geladen: {mod_name} ({len(self.dsp.params)} Parameter)")
        except Exception as exc:
            messagebox.showerror("Fehler beim Laden des Moduls", str(exc))
            self.status_var.set(f"Fehler: {exc}")

    def _populate_presets(self) -> None:
        self.preset_map.clear()
        preset_names: list[str] = []
        if self.dsp:
            candidate_files: list[Path] = []
            for rel in self.dsp.manifest.get("presets", []):
                p = (self.dsp.module_dir / rel).resolve()
                if p.exists() and p not in candidate_files:
                    candidate_files.append(p)
            presets_dir = self.dsp.manifest.get("presets_dir")
            pdirs: list[Path] = []
            if isinstance(presets_dir, str) and presets_dir.strip():
                pdirs.append((self.dsp.module_dir / presets_dir.strip()).resolve())
            default_pdir = (self.dsp.module_dir / "presets").resolve()
            if default_pdir not in pdirs:
                pdirs.append(default_pdir)
            for pdir in pdirs:
                if pdir.is_dir():
                    for f in sorted(pdir.glob("*.json")):
                        if f.resolve() not in candidate_files:
                            candidate_files.append(f.resolve())
            for p in candidate_files:
                try:
                    pdata = json.loads(p.read_text(encoding="utf-8"))
                    label = pdata.get("name") or p.stem
                except Exception:
                    label = p.stem
                if label in self.preset_map:
                    label = f"{label} ({p.stem})"
                self.preset_map[label] = p
                preset_names.append(label)

        self.preset_combo["values"] = preset_names
        if preset_names:
            self.preset_choice_var.set(preset_names[0])
        else:
            self.preset_choice_var.set("")

    def _apply_selected_preset(self) -> None:
        if not self.dsp:
            return
        name = self.preset_choice_var.get()
        path = self.preset_map.get(name)
        if not path:
            return
        try:
            self.dsp.apply_preset(path)
            for p in self.dsp.params:
                idx = int(p["index"])
                val = self.dsp.get_param(idx)
                if idx in self.param_vars:
                    self.param_vars[idx].set(val)
                self._update_param_label(idx, val)
            self.status_var.set(f"Preset aktiv: {name}")
        except Exception as exc:
            messagebox.showerror("Preset-Fehler", str(exc))

    def _create_fader(
        self,
        parent: tk.Widget,
        idx: int,
        lo: float,
        hi: float,
        step: float,
        var: tk.DoubleVar,
        unit: str,
        default_val: float | None = None,
    ) -> tk.Canvas:
        c = tk.Canvas(
            parent,
            height=22,
            bg=THEME["bg_card"],
            highlightthickness=0,
            bd=0,
        )
        span = hi - lo if hi > lo else 1.0

        def snap(raw_val: float) -> float:
            clamped = max(lo, min(hi, raw_val))
            snapped = lo + round((clamped - lo) / step) * step
            return max(lo, min(hi, round(snapped, 6)))

        def redraw(_event: tk.Event | None = None) -> None:
            c.delete("all")
            w = max(80, c.winfo_width())
            h = max(22, c.winfo_height())
            cy = h // 2
            pad_x = 8
            track_l = pad_x
            track_r = w - pad_x
            track_w = max(1, track_r - track_l)

            val = snap(float(var.get()))
            norm = (val - lo) / span
            x_thumb = track_l + norm * track_w

            # Track background
            c.create_rectangle(
                track_l, cy - 3, track_r, cy + 3,
                fill=THEME["trough"], outline=THEME["border"], width=1
            )
            # Active fill
            if x_thumb > track_l:
                c.create_rectangle(
                    track_l, cy - 3, x_thumb, cy + 3,
                    fill=THEME["accent"], outline=""
                )
            # Thumb handle
            c.create_rectangle(
                x_thumb - 6, cy - 8, x_thumb + 6, cy + 8,
                fill=THEME["thumb_active"], outline="#082f49", width=1
            )

        def set_from_x(x_px: float) -> None:
            w = max(80, c.winfo_width())
            pad_x = 8
            track_l = pad_x
            track_r = w - pad_x
            track_w = max(1, track_r - track_l)
            norm = max(0.0, min(1.0, (x_px - track_l) / track_w))
            new_val = snap(lo + norm * span)
            var.set(new_val)
            self._on_slider_change(idx, new_val)
            self._update_param_label(idx, new_val, unit)
            redraw()

        def on_wheel(event: tk.Event) -> str:
            delta = 0
            if getattr(event, "num", None) == 4 or getattr(event, "delta", 0) > 0:
                delta = 1
            elif getattr(event, "num", None) == 5 or getattr(event, "delta", 0) < 0:
                delta = -1
            if delta != 0:
                new_val = snap(float(var.get()) + delta * step)
                var.set(new_val)
                self._on_slider_change(idx, new_val)
                self._update_param_label(idx, new_val, unit)
                redraw()
            return "break"

        def reset_to_default(_event: tk.Event) -> str:
            raw_def = default_val
            if raw_def is None and getattr(self, "dsp", None):
                for prm in getattr(self.dsp, "params", []):
                    if int(prm.get("index", -1)) == idx and prm.get("default") is not None:
                        raw_def = float(prm["default"])
                        break
            target = snap(float(raw_def) if raw_def is not None else lo)
            var.set(target)
            self._on_slider_change(idx, target)
            self._update_param_label(idx, target, unit)
            redraw()
            return "break"

        c.bind("<Configure>", redraw)
        c.bind("<Button-1>", lambda e: set_from_x(e.x))
        c.bind("<B1-Motion>", lambda e: set_from_x(e.x))
        c.bind("<Double-Button-1>", reset_to_default)
        c.bind("<MouseWheel>", on_wheel)
        c.bind("<Button-4>", on_wheel)
        c.bind("<Button-5>", on_wheel)
        var.trace_add("write", lambda *_args: redraw())
        redraw()
        return c

    def _rebuild_param_widgets(self) -> None:
        for child in self.inner_frame.winfo_children():
            child.destroy()
        self.param_vars.clear()
        self.param_labels.clear()

        if not self.dsp:
            return

        grouped: dict[str, list[dict]] = {}
        group_order: list[str] = []
        for p in self.dsp.params:
            grp = str(p.get("group") or "General")
            if grp not in grouped:
                grouped[grp] = []
                group_order.append(grp)
            grouped[grp].append(p)

        for grp in group_order:
            card = tk.Frame(
                self.inner_frame,
                bg=THEME["bg_card"],
                highlightbackground=THEME["border"],
                highlightthickness=1,
                padx=10,
                pady=6,
            )
            card.pack(fill=tk.X, padx=2, pady=(0, 8))

            tk.Label(
                card,
                text=grp.upper(),
                bg=THEME["bg_card"],
                fg=THEME["accent_2"],
                font=("DejaVu Sans Mono", 8, "bold"),
                anchor=tk.W,
            ).grid(row=0, column=0, columnspan=3, sticky=tk.W, pady=(0, 4))

            for r_idx, p in enumerate(grouped[grp], start=1):
                idx = int(p["index"])
                name = p.get("name", p.get("id", f"param_{idx}"))
                unit = p.get("unit", "")
                lo = float(p.get("min", 0.0))
                hi = float(p.get("max", 1.0))
                step = float(p.get("step", 0.01))
                cur_val = self.dsp.get_param(idx)

                var = tk.DoubleVar(value=cur_val)
                self.param_vars[idx] = var

                tk.Label(
                    card,
                    text=name,
                    bg=THEME["bg_card"],
                    fg=THEME["fg"],
                    font=("DejaVu Sans", 9),
                    width=22,
                    anchor=tk.W,
                ).grid(row=r_idx, column=0, sticky=tk.W, padx=(0, 10), pady=2)

                fader = self._create_fader(
                    parent=card,
                    idx=idx,
                    lo=lo,
                    hi=hi,
                    step=step if step > 0 else 0.01,
                    var=var,
                    unit=unit,
                )
                fader.grid(row=r_idx, column=1, sticky=tk.EW, padx=(0, 10), pady=3)
                card.columnconfigure(1, weight=1)

                val_lbl = tk.Label(
                    card,
                    bg=THEME["bg_input"],
                    fg=THEME["accent"],
                    font=("DejaVu Sans Mono", 9, "bold"),
                    width=14,
                    anchor=tk.E,
                    padx=6,
                    pady=1,
                )
                val_lbl.grid(row=r_idx, column=2, sticky=tk.E, pady=2)
                self.param_labels[idx] = val_lbl
                self._update_param_label(idx, cur_val, unit)

    def _update_param_label(self, idx: int, val: float, unit: str | None = None) -> None:
        if unit is None and self.dsp:
            for p in self.dsp.params:
                if int(p["index"]) == idx:
                    unit = p.get("unit", "")
                    break
        suffix = f" {unit}" if unit else ""
        lbl = self.param_labels.get(idx)
        if lbl:
            lbl.config(text=f"{val:.3f}{suffix}")

    def _on_slider_change(self, idx: int, val: float) -> None:
        if not self.dsp:
            return
        self.dsp.set_param(idx, val)
        actual = self.dsp.get_param(idx)
        self._update_param_label(idx, actual)

    def _reset_defaults(self) -> None:
        if not self.dsp:
            return
        for p in self.dsp.params:
            idx = int(p["index"])
            dval = float(p.get("default", p.get("min", 0.0)))
            self.dsp.set_param(idx, dval)
            if idx in self.param_vars:
                self.param_vars[idx].set(dval)
            self._update_param_label(idx, dval)
        self.status_var.set("Parameter auf Default-Werte gesetzt")

    def _presets_target_dir(self) -> Path:
        assert self.dsp is not None
        pdir_rel = self.dsp.manifest.get("presets_dir")
        if isinstance(pdir_rel, str) and pdir_rel.strip():
            return (self.dsp.module_dir / pdir_rel.strip()).resolve()
        return (self.dsp.module_dir / "presets").resolve()

    def _save_preset_dialog(self) -> None:
        if not self.dsp:
            return
        presets_dir = self._presets_target_dir()
        presets_dir.mkdir(parents=True, exist_ok=True)

        mod_short = str(self.dsp.manifest.get("id", self.dsp.module_dir.name)).split(".")[-1]
        out_file = filedialog.asksaveasfilename(
            title="Preset als JSON speichern",
            initialdir=str(presets_dir),
            initialfile=f"{mod_short}_custom.json",
            defaultextension=".json",
            filetypes=[("JSON Preset", "*.json"), ("Alle Dateien", "*.*")],
        )
        if not out_file:
            return

        out_path = Path(out_file).resolve()
        preset_name = out_path.stem.replace("_", " ").strip().title() or out_path.stem

        params_out: dict[str, float] = {}
        for param in self.dsp.params:
            idx = int(param["index"])
            pid = str(param.get("id") or f"param_{idx}")
            val = self.dsp.get_param(idx)
            params_out[pid] = round(float(val), 6)

        try:
            seed_val: int | None = self._current_seed()
        except Exception:
            seed_val = None

        payload = {
            "schema_version": 1,
            "name": preset_name,
            "module_id": self.dsp.manifest.get("id", self.dsp.module_dir.name),
            "seed": seed_val,
            "params": params_out,
        }

        try:
            out_path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            self._populate_presets()
            for label, p_path in self.preset_map.items():
                if p_path.resolve() == out_path:
                    self.preset_choice_var.set(label)
                    break
            self.status_var.set(f"Preset gespeichert: {out_path.name} ({len(params_out)} Params)")
        except Exception as exc:
            messagebox.showerror("Preset-Speicherfehler", str(exc))

    def _current_seed(self) -> int:
        raw = self.seed_var.get().strip()
        return int(raw, 0) if raw.startswith(("0x", "0X")) else int(raw)

    def _current_duration(self) -> float:
        dur = float(self.duration_var.get().strip().replace(",", "."))
        if not math.isfinite(dur) or dur <= 0.0:
            raise ValueError("Dauer muss größer als 0 sein.")
        return dur

    def _reset_seed(self) -> None:
        if not self.dsp:
            return
        try:
            seed = self._current_seed()
            self.dsp.reset(seed)
            self._reset_fx_chain(seed)
            self.status_var.set(f"Reset @ Seed {seed}")
        except Exception as exc:
            messagebox.showerror("Seed-Fehler", str(exc))

    def _random_seed(self) -> None:
        seed = random.randint(1, 2_147_483_647)
        self.seed_var.set(str(seed))
        self._reset_seed()

    def _test_determinism(self) -> None:
        if not self.dsp:
            return
        try:
            seed = self._current_seed()
            dur = min(self._current_duration(), 5.0)
            l1, r1, peak1, bad1 = self.dsp.render_stereo(dur, seed)
            l2, r2, peak2, bad2 = self.dsp.render_stereo(dur, seed)

            max_diff = 0.0
            diff_count = 0
            for a1, a2, b1, b2 in zip(l1, l2, r1, r2):
                dl = abs(a1 - a2)
                dr = abs(b1 - b2)
                d = max(dl, dr)
                if d > max_diff:
                    max_diff = d
                if dl > 0.0 or dr > 0.0:
                    diff_count += 1

            self.status_var.set(
                f"Seed {seed} | MaxDiff={max_diff:.2e} | DiffSamples={diff_count} | Peak={max(peak1, peak2):.4f} | Bad={bad1 + bad2}"
            )
        except Exception as exc:
            messagebox.showerror("Determinismus-Test fehlgeschlagen", str(exc))

    def _render_wav_dialog(self) -> None:
        if not self.dsp:
            return
        try:
            seed = self._current_seed()
            dur = self._current_duration()
        except Exception as exc:
            messagebox.showerror("Eingabefehler", str(exc))
            return

        default_name = f"{self.dsp.manifest.get('id', 'module').split('.')[-1]}_seed{seed}.wav"
        out_file = filedialog.asksaveasfilename(
            title="WAV speichern",
            initialdir=str(self.repo_root / "build"),
            initialfile=default_name,
            defaultextension=".wav",
            filetypes=[("WAV Audio", "*.wav"), ("Alle Dateien", "*.*")],
        )
        if not out_file:
            return

        try:
            left, right, peak, bad = self.render_chain_stereo(dur, seed)
            out_path = Path(out_file)
            write_wav_16bit_stereo(out_path, left, right, self.dsp.sample_rate)
            self.status_var.set(f"WAV: {out_path.name} | Frames={len(left)} | Peak={peak:.4f} | Bad={bad}")
        except Exception as exc:
            messagebox.showerror("Render-Fehler", str(exc))

    def _toggle_playback(self) -> None:
        if self._play_thread and self._play_thread.is_alive():
            self._stop_playback()
            self.status_var.set("Wiedergabe gestoppt")
        else:
            self._start_playback()

    def _start_playback(self) -> None:
        if not self.dsp:
            return
        if not shutil.which("aplay"):
            messagebox.showerror("Audio-Backend fehlt", "Es wurde kein 'aplay' (ALSA) im PATH gefunden.")
            return
        try:
            seed = self._current_seed()
        except Exception as exc:
            messagebox.showerror("Seed-Fehler", str(exc))
            return

        self._stop_playback()
        self.dsp.reset(seed)
        self._play_stop_event.clear()

        sr = int(round(self.dsp.sample_rate))
        cmd = [
            "aplay",
            "-q",
            "-t", "raw",
            "-f", "S16_LE",
            "-c", "2",
            "-r", str(sr),
        ]
        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
        except Exception as exc:
            messagebox.showerror("Audio-Start fehlgeschlagen", str(exc))
            return

        self._play_proc = proc
        self.play_btn_var.set("■ Stop")
        self.status_var.set(f"Live @ {sr} Hz | Seed {seed}")

        def worker() -> None:
            peak_live = 0.0
            bad_live = 0
            try:
                while not self._play_stop_event.is_set() and self.dsp is not None:
                    if proc.poll() is not None:
                        break
                    pcm, pk, bd = self.render_chain_block_pcm16()
                    if not pcm:
                        break
                    peak_live = max(peak_live * 0.92, pk)
                    bad_live += bd
                    if proc.stdin:
                        proc.stdin.write(pcm)
                        proc.stdin.flush()
                    active_fx = [
                        f"FX{i+1}:{s.get('loaded_name') or s['module_var'].get()}"
                        for i, s in enumerate(getattr(self, "fx_slots", []))
                        if getattr(self, "fx_chain_enabled_var", None)
                        and self.fx_chain_enabled_var.get()
                        and s["module_var"].get() != "(Kein FX)"
                        and not s["bypass_var"].get()
                        and s.get("dsp") is not None
                    ]
                    fx_txt = ",".join(active_fx) if active_fx else "OFF/BYPASS"
                    self.after_idle(
                        lambda p_val=peak_live, b_val=bad_live, f_txt=fx_txt: self.status_var.set(
                            f"Live @ {sr} Hz | Peak={p_val:.4f} | Bad={b_val} | FX=[{f_txt}]"
                        )
                    )
            except (BrokenPipeError, OSError):
                pass
            except Exception as exc:
                self.after_idle(lambda err=str(exc): self.status_var.set(f"Audio-Fehler: {err}"))
            finally:
                try:
                    if proc.stdin:
                        proc.stdin.close()
                except Exception:
                    pass
                try:
                    proc.terminate()
                    proc.wait(timeout=0.5)
                except Exception:
                    pass
                if self._play_proc is proc:
                    self._play_proc = None
                self.after_idle(lambda: self.play_btn_var.set("▶ Play"))

        self._play_thread = threading.Thread(target=worker, daemon=True)
        self._play_thread.start()

    def _stop_playback(self) -> None:
        self._play_stop_event.set()
        proc = self._play_proc
        self._play_proc = None
        if proc is not None:
            try:
                if proc.stdin:
                    proc.stdin.close()
            except Exception:
                pass
            try:
                proc.terminate()
                proc.wait(timeout=0.5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        t = self._play_thread
        self._play_thread = None
        if t and t.is_alive() and t is not threading.current_thread():
            t.join(timeout=0.5)
        if hasattr(self, "play_btn_var"):
            self.play_btn_var.set("▶ Play")

    def _on_close(self) -> None:
        self._stop_playback()
        if self.dsp:
            self.dsp.close()
            self.dsp = None
        self.destroy()


    def _available_fx_labels(self) -> list[str]:
        all_labels = list(getattr(self, "manifest_by_label", {}).keys())
        fx = [
            lbl for lbl in all_labels
            if getattr(self, "type_by_label", {}).get(lbl) == "effect"
            or lbl.startswith("chain_")
        ]
        return ["(Kein FX)"] + fx

    def _ensure_fx_chain_state(self) -> None:
        if not hasattr(self, "fx_chain_enabled_var"):
            self.fx_chain_enabled_var = tk.BooleanVar(value=True)
        if not hasattr(self, "fx_slots"):
            # Jeder Slot: {"module_var": StringVar, "bypass_var": BooleanVar, "dsp": SynapsDspModule | None, "loaded_name": str}
            self.fx_slots: list[dict] = []
            for idx in range(4):
                self.fx_slots.append({
                    "index": idx,
                    "module_var": tk.StringVar(value="(Kein FX)"),
                    "bypass_var": tk.BooleanVar(value=False),
                    "dsp": None,
                    "loaded_name": "",
                })

    def _build_fx_chain_bar(self) -> None:
        self._ensure_fx_chain_state()
        box = ttk.LabelFrame(self, text="SERIELLE FX-CHAIN (SLOT 1 -> 2 -> 3 -> 4)", style="Panel.TLabelframe", padding=8)
        box.pack(fill=tk.X, padx=12, pady=(0, 6))

        ttk.Checkbutton(
            box,
            text="Chain aktiv",
            variable=self.fx_chain_enabled_var,
        ).grid(row=0, column=0, sticky=tk.W, padx=(0, 14))

        fx_values = self._available_fx_labels()
        for idx, slot in enumerate(self.fx_slots):
            col_base = 1 + idx * 3
            ttk.Label(box, text=f"FX{idx+1}").grid(row=0, column=col_base, sticky=tk.W, padx=(0, 4))
            cb = ttk.Combobox(
                box,
                textvariable=slot["module_var"],
                values=fx_values,
                state="readonly",
                width=18,
            )
            cb.grid(row=0, column=col_base + 1, sticky=tk.W, padx=(0, 4))
            cb.bind("<<ComboboxSelected>>", lambda _e, s_idx=idx: self._sync_fx_slot(s_idx))
            slot["combo"] = cb

            ttk.Checkbutton(
                box,
                text="Bypass",
                variable=slot["bypass_var"],
            ).grid(row=0, column=col_base + 2, sticky=tk.W, padx=(0, 10))

        ttk.Button(box, text="Chain Clear", command=self._clear_fx_chain).grid(row=0, column=13, padx=(4, 0))

        if hasattr(self, "_ensure_fx_chain_state"):
            self._ensure_fx_chain_state()
        if hasattr(self, "_ensure_fx_param_state"):
            self._ensure_fx_param_state()
        if not hasattr(self, "fx_selected_slot_var") or getattr(self, "fx_selected_slot_var") is None:
            self.fx_selected_slot_var = tk.StringVar(value="FX1")
        elif str(self.fx_selected_slot_var.get() or "") not in ("FX1", "FX2", "FX3", "FX4"):
            self.fx_selected_slot_var.set("FX1")

        if hasattr(self, "_ensure_fx_chain_state"):
            self._ensure_fx_chain_state()
        if hasattr(self, "_ensure_fx_param_state"):
            self._ensure_fx_param_state()
        if not hasattr(self, "fx_selected_slot_var") or getattr(self, "fx_selected_slot_var") is None:
            self.fx_selected_slot_var = tk.StringVar(value="FX1")
        elif str(self.fx_selected_slot_var.get() or "") not in ("FX1", "FX2", "FX3", "FX4"):
            self.fx_selected_slot_var.set("FX1")

        ttk.Label(box, text="Regler:").grid(row=0, column=14, sticky=tk.W, padx=(14, 4))
        slot_sel = ttk.Combobox(
            box,
            textvariable=self.fx_selected_slot_var,
            values=["FX1", "FX2", "FX3", "FX4"],
            state="readonly",
            width=5,
        )
        slot_sel.grid(row=0, column=15, sticky=tk.W, padx=(0, 6))
        slot_sel.bind("<<ComboboxSelected>>", lambda _e: self._rebuild_fx_param_controls())
        self.fx_slot_selector_combo = slot_sel

        ttk.Button(box, text="FX Reset", command=self._reset_selected_fx_slot_params).grid(row=0, column=16, padx=(0, 4))
        ttk.Button(box, text="FX Save", command=self._save_fx_chain_preset).grid(row=0, column=17, padx=(6, 2))
        ttk.Button(box, text="FX Load", command=self._load_fx_chain_preset).grid(row=0, column=18, padx=(2, 0))

        param_box = ttk.LabelFrame(self, text="FX-SLOT PARAMETER", style="Panel.TLabelframe", padding=6)
        param_box.pack(fill=tk.X, padx=12, pady=(0, 6))
        self.fx_param_panel_frame = tk.Frame(param_box, bg=THEME["bg_panel"])
        self.fx_param_panel_frame.pack(fill=tk.X)
        self._rebuild_fx_param_controls()

    def _refresh_fx_slot_combos(self) -> None:
        self._ensure_fx_chain_state()
        fx_values = self._available_fx_labels()
        for slot in self.fx_slots:
            cb = slot.get("combo")
            if cb is not None:
                cb["values"] = fx_values
            cur = slot["module_var"].get()
            if cur not in fx_values:
                slot["module_var"].set("(Kein FX)")
                self._sync_fx_slot(slot["index"])

    def _sync_fx_slot(self, slot_idx: int) -> None:
        self._ensure_fx_chain_state()
        slot = self.fx_slots[slot_idx]
        chosen = slot["module_var"].get()
        if slot.get("dsp") is not None:
            try:
                slot["dsp"].close()
            except Exception:
                pass
            slot["dsp"] = None
            slot["loaded_name"] = ""

        if not chosen or chosen == "(Kein FX)":
            return

        mpath = getattr(self, "manifest_by_label", {}).get(chosen)
        if not mpath or not Path(mpath).exists():
            self.status_var.set(f"FX Slot {slot_idx+1}: Manifest nicht gefunden ({chosen})")
            slot["module_var"].set("(Kein FX)")
            return

        try:
            sr = self.dsp.sample_rate if self.dsp else 48000.0
            bs = self.dsp.block_size if self.dsp else 128
            inst = SynapsDspModule(Path(mpath), sample_rate=sr, block_size=bs)
            slot["dsp"] = inst
            slot["loaded_name"] = chosen
            self.status_var.set(f"FX Slot {slot_idx+1} geladen: {chosen}")
        except Exception as exc:
            slot["dsp"] = None
            slot["loaded_name"] = ""
            slot["module_var"].set("(Kein FX)")
            messagebox.showerror(f"FX Slot {slot_idx+1} Fehler", str(exc))
        self._rebuild_fx_param_controls()

    def _clear_fx_chain(self) -> None:
        self._ensure_fx_chain_state()
        for idx, slot in enumerate(self.fx_slots):
            slot["module_var"].set("(Kein FX)")
            slot["bypass_var"].set(False)
            self._sync_fx_slot(idx)
        self.status_var.set("FX-Chain geleert")
        self._rebuild_fx_param_controls()

    def _reset_fx_chain(self, seed: int) -> None:
        self._ensure_fx_chain_state()
        for idx, slot in enumerate(self.fx_slots):
            inst = slot.get("dsp")
            if inst is not None:
                inst.reset((seed + (idx + 1) * 7919) & 0xFFFFFFFFFFFFFFFF)

    def _close_fx_chain(self) -> None:
        if not hasattr(self, "fx_slots"):
            return
        for slot in self.fx_slots:
            inst = slot.get("dsp")
            if inst is not None:
                try:
                    inst.close()
                except Exception:
                    pass
                slot["dsp"] = None
            slot["loaded_name"] = ""

    def _process_fx_chain_block(
        self,
        in_l: list[float],
        in_r: list[float],
        n: int,
        sample_rate: float,
    ) -> tuple[list[float], list[float], float, int]:
        self._ensure_fx_chain_state()
        cur_l = list(in_l[:n])
        cur_r = list(in_r[:n])
        peak = 0.0
        bad = 0

        if not self.fx_chain_enabled_var.get():
            for i in range(n):
                lv = cur_l[i] if math.isfinite(cur_l[i]) else 0.0
                rv = cur_r[i] if math.isfinite(cur_r[i]) else 0.0
                if not (math.isfinite(cur_l[i]) and math.isfinite(cur_r[i])):
                    bad += 1
                lv = max(-1.0, min(1.0, lv))
                rv = max(-1.0, min(1.0, rv))
                cur_l[i] = lv
                cur_r[i] = rv
                peak = max(peak, abs(lv), abs(rv))
            return cur_l, cur_r, peak, bad

        for slot in self.fx_slots:
            if slot["bypass_var"].get():
                continue
            inst: SynapsDspModule | None = slot.get("dsp")
            if inst is None:
                continue

            in_ch = max(2, int(inst.io_spec.audio_inputs or 2))
            out_ch = max(2, int(inst.io_spec.audio_outputs or 2))

            in_bufs = [(ctypes.c_float * n)() for _ in range(in_ch)]
            for ch in range(in_ch):
                src_arr = cur_l if (ch % 2 == 0) else cur_r
                for i in range(n):
                    in_bufs[ch][i] = float(src_arr[i])
            in_ptrs = (ctypes.POINTER(ctypes.c_float) * in_ch)(*in_bufs)

            out_bufs = [(ctypes.c_float * n)() for _ in range(out_ch)]
            out_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*out_bufs)

            ctx = SynapsDspProcessCtx(in_ptrs, out_ptrs, None, None, None, 0, n, sample_rate)
            with inst._lock:
                rc = inst.api.process(inst.instance, ctypes.byref(ctx))
            if rc != 0:
                raise RuntimeError(f"FX Slot {slot['index']+1} ({slot['loaded_name']}) process fehlgeschlagen (rc={rc})")

            for i in range(n):
                lv = float(out_bufs[0][i])
                rv = float(out_bufs[1][i]) if out_ch > 1 else lv
                if not (math.isfinite(lv) and math.isfinite(rv)):
                    bad += 1
                    lv = 0.0
                    rv = 0.0
                cur_l[i] = max(-1.0, min(1.0, lv))
                cur_r[i] = max(-1.0, min(1.0, rv))

        for i in range(n):
            peak = max(peak, abs(cur_l[i]), abs(cur_r[i]))

        return cur_l, cur_r, peak, bad

    def render_chain_stereo(self, duration_sec: float, seed: int) -> tuple[list[float], list[float], float, int]:
        _enable_ftz_daz()
        if not self.dsp:
            raise RuntimeError("Kein Basis-Modul geladen.")
        self.dsp.reset(seed)
        self._reset_fx_chain(seed)

        total_frames = max(1, int(round(duration_sec * self.dsp.sample_rate)))
        bs = int(self.dsp.block_size)
        out_ch = max(2, int(self.dsp.io_spec.audio_outputs or 2))
        bufs = [(ctypes.c_float * bs)() for _ in range(out_ch)]
        buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)

        out_l: list[float] = []
        out_r: list[float] = []
        peak = 0.0
        bad_samples = 0
        done = 0

        while done < total_frames:
            n = min(bs, total_frames - done)
            ctx = SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, n, self.dsp.sample_rate)
            with self.dsp._lock:
                rc = self.dsp.api.process(self.dsp.instance, ctypes.byref(ctx))
            if rc != 0:
                raise RuntimeError(f"synaps_dsp process fehlgeschlagen (rc={rc})")

            blk_l = [float(bufs[0][i]) for i in range(n)]
            blk_r = [float(bufs[1][i]) if out_ch > 1 else float(bufs[0][i]) for i in range(n)]
            fx_l, fx_r, fx_pk, fx_bad = self._process_fx_chain_block(blk_l, blk_r, n, self.dsp.sample_rate)

            out_l.extend(fx_l)
            out_r.extend(fx_r)
            peak = max(peak, fx_pk)
            bad_samples += fx_bad
            done += n


        def _apply_dc_and_sanitize(samples_l: list[float], samples_r: list[float]) -> tuple[list[float], list[float], float, int]:
            blocker = _DcBlocker(r=0.995)
            clean_l: list[float] = []
            clean_r: list[float] = []
            peak_val = 0.0
            bad_cnt = 0
            n = min(len(samples_l), len(samples_r))
            for idx in range(n):
                yl, yr, b = blocker.process_sample(float(samples_l[idx]), float(samples_r[idx]))
                clean_l.append(yl)
                clean_r.append(yr)
                bad_cnt += b
                mag = max(abs(yl), abs(yr))
                if mag > peak_val:
                    peak_val = mag
            return clean_l, clean_r, peak_val, bad_cnt
        out_l, out_r, peak, dc_bad = _apply_dc_and_sanitize(out_l, out_r)
        bad_samples += dc_bad
        if '_LAST_RENDER_STATS' in globals():
            _LAST_RENDER_STATS['bad_samples'] = bad_samples
            _LAST_RENDER_STATS['peak'] = peak
        return out_l, out_r, peak, bad_samples
    def render_chain_block_pcm16(self, num_frames: int | None = None) -> tuple[bytes, float, int]:
        if not self.dsp:
            return b"", 0.0, 0
        n = int(num_frames or self.dsp.block_size)
        out_ch = max(2, int(self.dsp.io_spec.audio_outputs or 2))
        bufs = [(ctypes.c_float * n)() for _ in range(out_ch)]
        buf_ptrs = (ctypes.POINTER(ctypes.c_float) * out_ch)(*bufs)
        ctx = SynapsDspProcessCtx(None, buf_ptrs, None, None, None, 0, n, self.dsp.sample_rate)
        with self.dsp._lock:
            rc = self.dsp.api.process(self.dsp.instance, ctypes.byref(ctx))
        if rc != 0:
            raise RuntimeError(f"synaps_dsp process fehlgeschlagen (rc={rc})")

        blk_l = [float(bufs[0][i]) for i in range(n)]
        blk_r = [float(bufs[1][i]) if out_ch > 1 else float(bufs[0][i]) for i in range(n)]
        fx_l, fx_r, peak, bad = self._process_fx_chain_block(blk_l, blk_r, n, self.dsp.sample_rate)

        pcm = bytearray(n * 4)
        for i in range(n):
            li = int(max(-32768.0, min(32767.0, fx_l[i] * 32767.0)))
            ri = int(max(-32768.0, min(32767.0, fx_r[i] * 32767.0)))
            struct.pack_into("<hh", pcm, i * 4, li, ri)
        return bytes(pcm), peak, bad


    def _ensure_fx_param_state(self) -> None:
        self._ensure_fx_chain_state()
        if not hasattr(self, "fx_selected_slot_var"):
            self.fx_selected_slot_var = tk.StringVar(value="FX1")
        if not hasattr(self, "fx_param_vars"):
            # pro Slot-Index: {param_key: {"var": tk.DoubleVar, "index": int, "min": float, "max": float, "default": float, "label_var": tk.StringVar}}
            self.fx_param_vars: dict[int, dict[str, dict]] = {}
        if not hasattr(self, "fx_param_panel_frame"):
            self.fx_param_panel_frame = None
        if not hasattr(self, "fx_slot_selector_combo"):
            self.fx_slot_selector_combo = None

    def _selected_fx_slot_index(self) -> int:
        self._ensure_fx_param_state()
        raw = str(self.fx_selected_slot_var.get() or "FX1").strip().upper()
        if raw.startswith("FX") and raw[2:].isdigit():
            idx = int(raw[2:]) - 1
            if 0 <= idx < len(self.fx_slots):
                return idx
        return 0

    def _fx_param_meta_list(self, inst: SynapsDspModule) -> list[dict]:
        out: list[dict] = []
        raw_params = getattr(inst, "params", None) or []
        for pos, p in enumerate(raw_params):
            if not isinstance(p, dict):
                continue
            idx = int(p.get("index", pos))
            pid = str(p.get("id") or p.get("name") or f"param_{idx}")
            name = str(p.get("name") or p.get("label") or pid)
            p_min = float(p.get("min", 0.0))
            p_max = float(p.get("max", 1.0))
            if p_max <= p_min:
                p_max = p_min + 1.0
            try:
                cur_val = float(inst.get_param(idx))
                if not math.isfinite(cur_val):
                    cur_val = float(p.get("default", p_min))
            except Exception:
                cur_val = float(p.get("default", p_min))
            cur_val = max(p_min, min(p_max, cur_val))
            p_def = max(p_min, min(p_max, float(p.get("default", cur_val))))
            out.append({
                "key": f"{idx}:{pid}",
                "id": pid,
                "name": name,
                "index": idx,
                "min": p_min,
                "max": p_max,
                "default": p_def,
                "value": cur_val,
            })
        return out

    def _sync_fx_slot_params_to_dsp(self, slot_idx: int) -> None:
        self._ensure_fx_param_state()
        slot = self.fx_slots[slot_idx]
        inst: SynapsDspModule | None = slot.get("dsp")
        p_map = self.fx_param_vars.get(slot_idx, {})
        if inst is None or not p_map:
            return
        for entry in p_map.values():
            try:
                val = float(entry["var"].get())
                val = max(entry["min"], min(entry["max"], val))
                inst.set_param(entry["index"], val)
            except Exception:
                pass

    def _on_fx_fader_change(self, slot_idx: int, p_key: str, raw_val: str | float) -> None:
        self._ensure_fx_param_state()
        p_map = self.fx_param_vars.get(slot_idx, {})
        entry = p_map.get(p_key)
        if not entry:
            return
        val = max(entry["min"], min(entry["max"], float(raw_val)))
        entry["var"].set(val)
        entry["label_var"].set(f"{val:.3f}")
        inst: SynapsDspModule | None = self.fx_slots[slot_idx].get("dsp")
        if inst is not None:
            try:
                inst.set_param(entry["index"], val)
            except Exception as exc:
                self.status_var.set(f"FX{slot_idx+1} Param-Fehler: {exc}")

    def _reset_selected_fx_slot_params(self) -> None:
        slot_idx = self._selected_fx_slot_index()
        p_map = self.fx_param_vars.get(slot_idx, {})
        for key, entry in p_map.items():
            self._on_fx_fader_change(slot_idx, key, entry["default"])
        self.status_var.set(f"FX{slot_idx+1} Parameter auf Default gesetzt")

    def _rebuild_fx_param_controls(self) -> None:
        self._ensure_fx_param_state()
        parent = self.fx_param_panel_frame
        if parent is None:
            return
        for child in parent.winfo_children():
            child.destroy()

        slot_idx = self._selected_fx_slot_index()
        slot = self.fx_slots[slot_idx]
        inst: SynapsDspModule | None = slot.get("dsp")

        if inst is None:
            ttk.Label(
                parent,
                text=f"Slot FX{slot_idx+1}: Kein Effektmodul geladen.",
            ).grid(row=0, column=0, sticky=tk.W, pady=2)
            return

        metas = self._fx_param_meta_list(inst)
        if not metas:
            ttk.Label(
                parent,
                text=f"Slot FX{slot_idx+1} ({slot.get('loaded_name')}): Keine Parameter im Manifest definiert.",
            ).grid(row=0, column=0, sticky=tk.W, pady=2)
            self.fx_param_vars[slot_idx] = {}
            return

        old_vals = {
            k: float(v["var"].get())
            for k, v in self.fx_param_vars.get(slot_idx, {}).items()
        }
        new_map: dict[str, dict] = {}

        for row_i, m in enumerate(metas):
            init_val = old_vals.get(m["key"], m["value"])
            init_val = max(m["min"], min(m["max"], init_val))
            dvar = tk.DoubleVar(value=init_val)
            lvar = tk.StringVar(value=f"{init_val:.3f}")

            ttk.Label(parent, text=m["name"], width=22, anchor=tk.W).grid(
                row=row_i, column=0, sticky=tk.W, padx=(0, 8), pady=2
            )
            scale = tk.Scale(
                parent,
                from_=m["min"],
                to=m["max"],
                resolution=max((m["max"] - m["min"]) / 1000.0, 0.0001),
                orient=tk.HORIZONTAL,
                variable=dvar,
                showvalue=False,
                bg=THEME["bg_panel"],
                fg=THEME["fg"],
                troughcolor=THEME["bg_card"],
                highlightthickness=0,
                length=260,
                command=lambda v, s_i=slot_idx, pk=m["key"]: self._on_fx_fader_change(s_i, pk, v),
            )
            scale.grid(row=row_i, column=1, sticky=tk.EW, padx=(0, 8), pady=2)
            ttk.Label(parent, textvariable=lvar, width=8, anchor=tk.E).grid(
                row=row_i, column=2, sticky=tk.E, pady=2
            )

            try:
                inst.set_param(m["index"], init_val)
            except Exception:
                pass

            new_map[m["key"]] = {
                "var": dvar,
                "label_var": lvar,
                "index": m["index"],
                "min": m["min"],
                "max": m["max"],
                "default": m["default"],
            }

        parent.columnconfigure(1, weight=1)
        self.fx_param_vars[slot_idx] = new_map


    def _fx_preset_dir(self) -> Path:
        base = getattr(self, "repo_root", Path.cwd()) / "presets" / "fx_chains"
        base.mkdir(parents=True, exist_ok=True)
        return base

    def _collect_fx_chain_preset_data(self) -> dict:
        self._ensure_fx_param_state()
        slots_payload: list[dict] = []
        for idx, slot in enumerate(self.fx_slots):
            mod_label = str(slot.get("module_var").get() if slot.get("module_var") else "(Kein FX)")
            bypass_val = bool(slot.get("bypass_var").get() if slot.get("bypass_var") else False)
            params_payload: dict[str, float] = {}
            inst: SynapsDspModule | None = slot.get("dsp")
            p_map = self.fx_param_vars.get(idx, {})
            if inst is not None:
                metas = self._fx_param_meta_list(inst)
                for m in metas:
                    entry = p_map.get(m["key"])
                    if entry is not None:
                        val = float(entry["var"].get())
                    else:
                        val = float(inst.get_param(m["index"]))
                    if math.isfinite(val):
                        params_payload[m["id"]] = float(val)
                        params_payload[f"#{m['index']}"] = float(val)
            slots_payload.append({
                "slot": idx + 1,
                "module": mod_label,
                "bypass": bypass_val,
                "params": params_payload,
            })

        return {
            "format": "synaps_fx_chain_preset",
            "version": 1,
            "enabled": bool(self.fx_chain_enabled_var.get() if getattr(self, "fx_chain_enabled_var", None) else True),
            "selected_slot": str(self.fx_selected_slot_var.get() or "FX1"),
            "slots": slots_payload,
        }

    def _apply_fx_chain_preset_data(self, data: dict) -> None:
        self._ensure_fx_param_state()
        if not isinstance(data, dict):
            raise ValueError("Ungültiges FX-Chain-Preset-Format.")

        slots_data = data.get("slots")
        if not isinstance(slots_data, list):
            raise ValueError("Preset enthält keine gültige 'slots'-Liste.")

        enabled_val = bool(data.get("enabled", True))
        if hasattr(self, "fx_chain_enabled_var"):
            self.fx_chain_enabled_var.set(enabled_val)

        for idx in range(len(self.fx_slots)):
            item = slots_data[idx] if idx < len(slots_data) and isinstance(slots_data[idx], dict) else {}
            mod_name = str(item.get("module") or "(Kein FX)")
            if mod_name != "(Kein FX)" and hasattr(self, "manifest_by_label"):
                if mod_name not in self.manifest_by_label:
                    raise ValueError(f"FX-Modul in Slot {idx+1} nicht gefunden: {mod_name}")

            self.fx_slots[idx]["module_var"].set(mod_name)
            self.fx_slots[idx]["bypass_var"].set(bool(item.get("bypass", False)))
            self._sync_fx_slot(idx)

            inst: SynapsDspModule | None = self.fx_slots[idx].get("dsp")
            raw_params = item.get("params") if isinstance(item.get("params"), dict) else {}
            if inst is not None and raw_params:
                metas = self._fx_param_meta_list(inst)
                p_map: dict[str, dict] = {}
                for m in metas:
                    target_val = m["value"]
                    if m["id"] in raw_params:
                        target_val = float(raw_params[m["id"]])
                    elif f"#{m['index']}" in raw_params:
                        target_val = float(raw_params[f"#{m['index']}"])
                    target_val = max(m["min"], min(m["max"], target_val))
                    inst.set_param(m["index"], target_val)
                    p_map[m["key"]] = {
                        "var": tk.DoubleVar(value=target_val),
                        "label_var": tk.StringVar(value=f"{target_val:.3f}"),
                        "index": m["index"],
                        "min": m["min"],
                        "max": m["max"],
                        "default": m["default"],
                    }
                self.fx_param_vars[idx] = p_map

        sel_slot = str(data.get("selected_slot") or "FX1")
        if hasattr(self, "fx_selected_slot_var"):
            self.fx_selected_slot_var.set(sel_slot if sel_slot in ("FX1", "FX2", "FX3", "FX4") else "FX1")
        self._rebuild_fx_param_controls()

    def _save_fx_chain_preset(self) -> None:
        try:
            from tkinter import filedialog
            initial_dir = str(self._fx_preset_dir())
            path_str = filedialog.asksaveasfilename(
                title="FX-Chain-Preset speichern",
                initialdir=initial_dir,
                defaultextension=".json",
                filetypes=[("JSON Preset", "*.json"), ("Alle Dateien", "*.*")],
            )
            if not path_str:
                return
            out_path = Path(path_str)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            payload = self._collect_fx_chain_preset_data()
            out_path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            self.status_var.set(f"FX-Chain Preset gespeichert: {out_path.name}")
        except Exception as exc:
            messagebox.showerror("FX-Preset Speicherfehler", str(exc))

    def _load_fx_chain_preset(self) -> None:
        try:
            from tkinter import filedialog
            initial_dir = str(self._fx_preset_dir())
            path_str = filedialog.askopenfilename(
                title="FX-Chain-Preset laden",
                initialdir=initial_dir,
                filetypes=[("JSON Preset", "*.json"), ("Alle Dateien", "*.*")],
            )
            if not path_str:
                return
            in_path = Path(path_str)
            data = json.loads(in_path.read_text(encoding="utf-8"))
            self._apply_fx_chain_preset_data(data)
            self.status_var.set(f"FX-Chain Preset geladen: {in_path.name}")
        except Exception as exc:
            messagebox.showerror("FX-Preset Ladefehler", str(exc))


def main() -> int:
    parser = argparse.ArgumentParser(description="synapsLABS synapsDSP Studio GUI")
    parser.add_argument("--manifest", type=Path, default=None, help="Pfad zu einer manifest.json")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    app = SynapsGuiApp(repo_root=repo_root, initial_manifest=args.manifest)
    app.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())


# === SYNAPS_GUI_MAIN_HOOK ===
