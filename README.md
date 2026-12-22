# synapsDSP

Modulares C/C++-DSP-System fuer synapsLABS (synapsSAMPLE und synaps_gui.py) mit 135 gebauten .so-Modulen unter modules/*.synapsdsp/bin/linux_x86_64/.

## Architektur und Build
- ABI und Core: include/synaps_dsp.h, include/synaps_dsp_core.hpp, Build ueber Makefile und Makefile.welle4.
- Quellen: src/modules/<modul>/ (C11 und C++17 Shared Libraries).
- GUI: tools/synaps_gui.py (./start_gui.sh).
- Audits: tools/dc_audit.py, tools/audit_modules.py, tools/stress_test_modules.py.

## Stereo- und Phasenstatus (Dezember 2026)
- Geprueft: 135/135 .so-Module ohne Crash im isolierten fork()-Check.
- Kern-Fixes umgesetzt und neu gebaut:
  - pulse_seq: echtes, mono-kompatibles Stereo (side=0.0284047, corr=+0.9838, mono_loss=-0.77 dB).
  - minimal_perc_engine: instanzgebundene Stereo-Differenzierung (side=0.0124999, corr=+0.9996, mono_loss=-0.32 dB).
  - rydberg_click: Gegenphase im clk-Pfad behoben (side=0.0469891, corr=+0.1316, mono_loss=-2.95 dB).
- Effekt-/Chain-Gruppe: chain_*, cloud_reverb, stereo_delay, sub_pump_duck und tape_dub_echo sind stereo-durchlaessig.
- Unberuehrt: mi_*, daisysp_ladder_bass und plaits_voice.
- Voices: Trigger-/Gate-Voices benoetigen Events (SYNAPS_DSP_EVENT_NOTE_ON / SYNAPS_DSP_EVENT_GATE); resonator_bank blieb im Harness stumm.

## Checks und GUI
python3 tools/dc_audit.py --frames 1024 --checkpoints 1 --timeout 5 --json-out reports/dc_audit_latest.json
./start_gui.sh
