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
            self.so_path = (self.module_dir / entry_rel).resolve()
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
        self._play_thread: threading.Thread | None = None
        self._play_stop_event = threading.Event()
        self._play_proc: subprocess.Popen | None = None
        self.play_btn_var = tk.StringVar(value="▶ Play")

        self.title("synapsLABS // synapsDSP Studio")
        self.geometry("920x760")
        self.minsize(780, 560)
        self.configure(bg=THEME["bg_app"])

        self._setup_styles()

        self.seed_var = tk.StringVar(value="424242")
        self.duration_var = tk.StringVar(value="3.0")
        self.status_var = tk.StringVar(value="Bereit")
        self.badge_var = tk.StringVar(value="ABI — | 48.0 kHz")
        self.module_choice_var = tk.StringVar()
        self.preset_choice_var = tk.StringVar()

        self._build_header()
        self._build_patch_bar()
        self._build_transport_bar()
        self._build_params_area()
        self._build_status_bar()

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

    def _build_patch_bar(self) -> None:
        top = ttk.LabelFrame(self, text="MODUL & PRESET", style="Panel.TLabelframe", padding=8)
        top.pack(fill=tk.X, padx=12, pady=(0, 6))

        ttk.Label(top, text="Modul").grid(row=0, column=0, sticky=tk.W, padx=(0, 6))
        self.module_combo = ttk.Combobox(top, textvariable=self.module_choice_var, state="readonly", width=34)
        self.module_combo.grid(row=0, column=1, sticky=tk.W, padx=(0, 6))
        self.module_combo.bind("<<ComboboxSelected>>", lambda _e: self._load_selected_module())

        ttk.Button(top, text="manifest.json...", command=self._open_manifest_dialog).grid(row=0, column=2, padx=(0, 18))

        ttk.Label(top, text="Preset").grid(row=0, column=3, sticky=tk.W, padx=(0, 6))
        self.preset_combo = ttk.Combobox(top, textvariable=self.preset_choice_var, state="readonly", width=28)
        self.preset_combo.grid(row=0, column=4, sticky=tk.W, padx=(0, 6))
        self.preset_combo.bind("<<ComboboxSelected>>", lambda _e: self._apply_selected_preset())

        ttk.Button(top, text="Defaults", command=self._reset_defaults).grid(row=0, column=5, padx=(4, 4))
        ttk.Button(top, text="Save Preset", command=self._save_preset_dialog).grid(row=0, column=6, padx=(0, 0))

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
        manifests = sorted(self.modules_dir.glob("*.synapsdsp/manifest.json"))
        labels = [m.parent.name for m in manifests]
        self.manifest_by_label = dict(zip(labels, manifests))
        self.module_combo["values"] = labels

        if initial_manifest and initial_manifest.exists():
            label = initial_manifest.resolve().parent.name
            if label in self.manifest_by_label:
                self.module_choice_var.set(label)
            self._load_manifest(initial_manifest)
        elif "botanica.synapsdsp" in labels:
            self.module_choice_var.set("botanica.synapsdsp")
            self._load_manifest(self.manifest_by_label["botanica.synapsdsp"])
        elif labels:
            self.module_choice_var.set(labels[0])
            self._load_manifest(self.manifest_by_label[labels[0]])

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
        try:
            if self.dsp:
                self.dsp.close()
                self.dsp = None
            self.dsp = SynapsDspModule(manifest_path)

            det = self.dsp.manifest.get("determinism", {})
            if isinstance(det, dict) and det.get("default_seed") is not None:
                self.seed_var.set(str(int(det["default_seed"])))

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
            if isinstance(presets_dir, str) and presets_dir.strip():
                pdir = (self.dsp.module_dir / presets_dir.strip()).resolve()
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
            left, right, peak, bad = self.dsp.render_stereo(dur, seed)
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
                    pcm, pk, bd = self.dsp.render_block_pcm16()
                    if not pcm:
                        break
                    peak_live = max(peak_live * 0.92, pk)
                    bad_live += bd
                    if proc.stdin:
                        proc.stdin.write(pcm)
                        proc.stdin.flush()
                    self.after_idle(
                        lambda p_val=peak_live, b_val=bad_live: self.status_var.set(
                            f"Live @ {sr} Hz | Peak={p_val:.4f} | Bad={b_val}"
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
