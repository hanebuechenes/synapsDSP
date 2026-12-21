import math
from dataclasses import dataclass, field


@dataclass
class ShimTarget:
    param_idx: int
    min_val: float
    max_val: float
    base_val: float
    delta_on: float
    delta_accent: float = 0.0
    is_hz: bool = False


@dataclass
class AtmoEventShim:
    targets: list[ShimTarget] = field(default_factory=list)
    gate_high: bool = False
    gate_env: float = 0.0
    accent_env: float = 0.0
    note_semi_offset: float = 0.0
    last_applied: dict[int, float] = field(default_factory=dict)

    def reset(self) -> None:
        self.gate_high = False
        self.gate_env = 0.0
        self.accent_env = 0.0
        self.note_semi_offset = 0.0
        self.last_applied.clear()

    def sync_base_from_instance(self, api, inst) -> None:
        self.last_applied.clear()
        for t in self.targets:
            try:
                v = float(api.get_param(inst, t.param_idx))
                if math.isfinite(v):
                    t.base_val = max(t.min_val, min(t.max_val, v))
            except Exception:
                pass

    def handle_event(self, ev_type: int, data1: int, data2: int, value: float, base_midi: float = 60.0) -> None:
        if ev_type == 1:  # SYNAPS_DSP_EVENT_NOTE_ON
            if data2 > 0:
                vel = max(0.0, min(1.0, data2 / 127.0))
                self.gate_high = True
                self.accent_env = max(self.accent_env, 0.35 * vel)
                self.note_semi_offset = max(-6.0, min(6.0, (data1 - base_midi) * 0.25))
            else:
                self.gate_high = False
        elif ev_type == 2:  # SYNAPS_DSP_EVENT_NOTE_OFF
            self.gate_high = False
        elif ev_type == 3:  # SYNAPS_DSP_EVENT_GATE
            high = (value > 0.5) or (data2 > 0)
            if high and not self.gate_high:
                self.accent_env = max(self.accent_env, 0.2)
            self.gate_high = high
        elif ev_type == 4:  # SYNAPS_DSP_EVENT_PITCH_CV
            if math.isfinite(value):
                self.note_semi_offset = max(-12.0, min(12.0, value * 3.0))

    def step_and_apply(self, api, inst, num_frames: int, sample_rate: float) -> None:
        sr = sample_rate if sample_rate > 0.0 else 48000.0
        n = max(1, num_frames)

        target_gate = 1.0 if self.gate_high else 0.0
        tau_gate = 0.015 if self.gate_high else 0.22
        self.gate_env += (target_gate - self.gate_env) * (1.0 - math.exp(-n / (tau_gate * sr)))
        # Schnellerer Decay, damit Hz-Offsets nach NOTE_OFF sauber zurueckfallen
        self.accent_env *= math.exp(-n / (0.045 * sr))
        if not self.gate_high:
            self.note_semi_offset *= math.exp(-n / (0.12 * sr))

        for t in self.targets:
            if t.is_hz:
                ratio = 2.0 ** (self.note_semi_offset / 12.0)
                # delta_accent bei is_hz als relativer Faktor (z.B. 0.18 = +18% bei vollem Accent)
                val = t.base_val * ratio * (1.0 + t.delta_accent * self.accent_env)
            else:
                val = t.base_val + t.delta_on * self.gate_env + t.delta_accent * self.accent_env
            val = max(t.min_val, min(t.max_val, float(val)))
            prev = self.last_applied.get(t.param_idx)
            if prev is None or abs(val - prev) > 1e-4:
                api.set_param(inst, t.param_idx, val)
                self.last_applied[t.param_idx] = val


def make_shim(mod_name: str) -> AtmoEventShim:
    profiles = {
        "bubbles": [ShimTarget(0, 0.5, 36.0, 6.0, 1.0, 2.5)],
        "cloud_reverb": [ShimTarget(3, 400.0, 9000.0, 3400.0, 0.0, 0.22, is_hz=True)],
        "formant_choir_dub": [
            ShimTarget(0, 24.0, 72.0, 48.0, 0.0, 1.0),
            ShimTarget(1, 0.0, 1.0, 0.45, 0.03, 0.08),
        ],
        "formant_pad_lead": [ShimTarget(0, 120.0, 9000.0, 1900.0, 0.0, 0.25, is_hz=True)],
        "leafs": [ShimTarget(0, 0.0, 1.0, 0.55, 0.04, 0.09)],
        "sub_harmonic_drone": [ShimTarget(0, 28.0, 140.0, 48.0, 0.0, 0.15, is_hz=True)],
        "sub_pump_duck": [ShimTarget(0, 0.0, 1.0, 0.75, 0.0, 0.08)],
        "tape_dub_echo": [ShimTarget(3, 350.0, 8500.0, 2600.0, 0.0, 0.20, is_hz=True)],
    }
    return AtmoEventShim(targets=[ShimTarget(**vars(t)) for t in profiles.get(mod_name, [])])
