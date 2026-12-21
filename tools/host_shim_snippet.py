import sys
sys.path.insert(0, "/home/cyrano/data/cloud.local.lan/3CODE/apps/synapsDSP/tools")
from atmo_event_shim import make_shim


class HostAtmoShimController:
    def __init__(self):
        self._shims = {}

    def register(self, slot_key, mod_name: str, api, inst):
        shim = make_shim(mod_name)
        if shim.targets:
            shim.sync_base_from_instance(api, inst)
            self._shims[slot_key] = shim

    def on_preset_loaded(self, slot_key, api, inst):
        shim = self._shims.get(slot_key)
        if shim:
            shim.sync_base_from_instance(api, inst)

    def push_events(self, slot_key, events, base_midi: float = 60.0):
        shim = self._shims.get(slot_key)
        if not shim or not events:
            return
        for ev in events:
            ev_type = int(getattr(ev, "type", ev[1] if isinstance(ev, (tuple, list)) else 0))
            data1 = int(getattr(ev, "data1", ev[3] if isinstance(ev, (tuple, list)) else 0))
            data2 = int(getattr(ev, "data2", ev[4] if isinstance(ev, (tuple, list)) else 0))
            val = float(getattr(ev, "value", ev[5] if isinstance(ev, (tuple, list)) else 0.0))
            shim.handle_event(ev_type, data1, data2, val, base_midi=base_midi)

    def before_process(self, slot_key, api, inst, num_frames: int, sample_rate: float):
        shim = self._shims.get(slot_key)
        if shim:
            shim.step_and_apply(api, inst, num_frames, sample_rate)
