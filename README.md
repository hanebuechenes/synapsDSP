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


## Module (`61` `.synapsdsp`-Bundles)

Alle Module liegen unter `modules/<name>.synapsdsp/bin/linux_x86_64/lib<name>.so` und werden über `make -j$(nproc) all` gebaut.

### Wasser & Hydroakustik (`8`)
- `water` (`libwater.so`)
- `water_bach` (`libwater_bach.so`)
- `water_core` (`libwater_core.so`)
- `water_dschungel` (`libwater_dschungel.so`)
- `water_meer` (`libwater_meer.so`)
- `water_regen` (`libwater_regen.so`)
- `water_tropfen` (`libwater_tropfen.so`)
- `water_wasserfall` (`libwater_wasserfall.so`)
- `hydro_akustik` (`libhydro_akustik.so`) *(Hinweis: zusammen mit den 8 `water_*`-Modulen sind es 9 wasserbezogene Bundles)*

### Natur, Erde & Kosmos (`17`)
- `aether` (`libaether.so`)
- `air` (`libair.so`)
- `atomic` (`libatomic.so`)
- `biolumineszenz` (`libbiolumineszenz.so`)
- `biorhythm` (`libbiorhythm.so`)
- `bird` (`libbird.so`)
- `botanica` (`libbotanica.so`)
- `glacier` (`libglacier.so`)
- `jungle` (`libjungle.so`)
- `magma` (`libmagma.so`)
- `mycelium` (`libmycelium.so`)
- `planet` (`libplanet.so`)
- `planetensynth` (`libplanetensynth.so`)
- `pulsar` (`libpulsar.so`)
- `schumann` (`libschumann.so`)
- `solaris` (`libsolaris.so`)
- `spacedrone` (`libspacedrone.so`)
- `subterranea` (`libsubterranea.so`)
- `tectonic` (`libtectonic.so`)

### Synth, Drums, Resonatoren & FX (`13`)
- `deep_hat` (`libdeep_hat.so`) *(C++17)*
- `deep_kick` (`libdeep_kick.so`) *(C++17)*
- `deep_perc` (`libdeep_perc.so`) *(C++17)*
- `deep_sub` (`libdeep_sub.so`) *(C++17)*
- `magnetband` (`libmagnetband.so`)
- `membran_feld` (`libmembran_feld.so`)
- `phasor_field` (`libphasor_field.so`)
- `plaits_voice` (`libplaits_voice.so`) *(C++17 + Plaits/stmlib)*
- `resonator` (`libresonator.so`)
- `resonator_bank` (`libresonator_bank.so`)
- `stereo_delay` (`libstereo_delay.so`)
- `techno_drum` (`libtechno_drum.so`)
- `tibetan_bowls` (`libtibetan_bowls.so`)

### Chaos, Mathematik, Fraktale & Experimente (`22`)
- `cantor_gitter` (`libcantor_gitter.so`)
- `chaos_lab` (`libchaos_lab.so`)
- `chrono_drift` (`libchrono_drift.so`)
- `cymatics` (`libcymatics.so`)
- `diffus_kammer` (`libdiffus_kammer.so`)
- `elektro_statik` (`libelektro_statik.so`)
- `electronic` (`libelectronic.so`)
- `ferrofluid` (`libferrofluid.so`)
- `glitch` (`libglitch.so`)
- `kaskaden_impuls` (`libkaskaden_impuls.so`)
- `koch_kante` (`libkoch_kante.so`)
- `kryo_glas` (`libkryo_glas.so`)
- `lorenz_rauschen` (`liblorenz_rauschen.so`)
- `mandel_orbit` (`libmandel_orbit.so`)
- `mechanica` (`libmechanica.so`)
- `quantum_radio` (`libquantum_radio.so`)
- `spark` (`libspark.so`)
- `spektral_streuung` (`libspektral_streuung.so`)
- `stochastik_regen` (`libstochastik_regen.so`)
- `zeta` (`libzeta.so`)
