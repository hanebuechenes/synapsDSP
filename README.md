# synapsDSP

Modulare DSP-Engine und Bundle-Architektur für **synapsLABS** (`61` verifizierte Module unter `modules/*.synapsdsp`, getestet gegen `dsp_test_host` mit Bit-Identitäts- und `NaN/Inf`-Prüfung).

## Architektur & Überblick

- **Host & Plugin-ABI:** `include/synaps_dsp.h` definiert die C-ABI (`synaps_dsp_api_t` / `synaps_dsp_get_api`), geladen durch den Test-Host `src/host/dsp_test_host.c` (`build/bin/linux_x86_64/dsp_test_host`).
- **C11-Module:** Der Großteil der Module liegt unter `src/modules/<name>/<name>_mod.c` und wird mit `gcc` (`-O2 -Wall -Wextra -std=c11 -fPIC -shared -lm`) als Shared Library (`lib<name>.so`) in das jeweilige `.synapsdsp`-Bundle gebaut.
- **C++17-Spezialmodule:**
  - `plaits_voice` (`src/modules/plaits_voice/plaits_voice_mod.cpp` + `third_party/plaits_src/plaits` & `stmlib`): Mutable-Instruments-Plaits-Stimme mit C-ABI-Export (`extern "C"`), gebaut in C++17.
  - `deep_kick`, `deep_sub`, `deep_hat`, `deep_perc`: C++17-Einzelstimmen mit gemeinsamen Grundlagen aus `src/modules/deep_drums/deep_drum_common.h`.
- **Bundle-Struktur (`modules/<name>.synapsdsp/`):**
  - `manifest.json` (Metadaten, I/O-, Parameter- und Bundle-Beschreibung)
  - `bin/linux_x86_64/lib<name>.so` (kompiliertes Modul-Binary)
  - `presets/` (optionale Presets, z. B. bei `plaits_voice`)

## Verzeichnisstruktur

```text
synapsDSP/
├── include/               # Gemeinsame DSP-Host/Modul-Header (synaps_dsp.h)
├── src/
│   ├── host/              # dsp_test_host.c
│   └── modules/           # Modul-Quellen (C11 und C++17) + deep_drums/
├── third_party/
│   └── plaits_src/        # Importierte Mutable-Instruments-Quellen (plaits, stmlib)
├── modules/               # Auslieferungs-Bundles (*.synapsdsp)
├── build/                 # Build-Artefakte und Host-Binary
├── tools/                 # Hilfsskripte und Werkzeuge
├── import/                # Import- und Rohdaten
├── fetch_plaits_dsp.sh    # Hilfsskript für Plaits-Quellen
└── Makefile               # Zentrales Build-System (all, plaits_voice, deep_drums, run, clean)
