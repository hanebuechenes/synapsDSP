CC ?= gcc
CFLAGS := -O2 -Wall -Wextra -std=c11 -Iinclude
CXX ?= g++
CXXFLAGS := -O2 -Wall -Wextra -std=c++17 -Iinclude
LDFLAGS_HOST := -ldl -lm
LDFLAGS_MOD := -fPIC -shared -lm

HOST_BIN := build/bin/linux_x86_64/dsp_test_host
DELAY_SO := modules/stereo_delay.synapsdsp/bin/linux_x86_64/libstereo_delay.so
TEST_WAV := build/test_out.wav
BIORHYTHM_SO := modules/biorhythm.synapsdsp/bin/linux_x86_64/libbiorhythm.so
MAGMA_SO := modules/magma.synapsdsp/bin/linux_x86_64/libmagma.so
BIOLUMINESZENZ_SO := modules/biolumineszenz.synapsdsp/bin/linux_x86_64/libbiolumineszenz.so
ATOMIC_SO := modules/atomic.synapsdsp/bin/linux_x86_64/libatomic.so
AIR_SO := modules/air.synapsdsp/bin/linux_x86_64/libair.so
BOTANICA_SO := modules/botanica.synapsdsp/bin/linux_x86_64/libbotanica.so
AETHER_SO := modules/aether.synapsdsp/bin/linux_x86_64/libaether.so
TECTONIC_SO := modules/tectonic.synapsdsp/bin/linux_x86_64/libtectonic.so

.PHONY: all run clean

PLAITS_VOICE_SO := modules/plaits_voice.synapsdsp/bin/linux_x86_64/libplaits_voice.so


SUBTERRANEA_SO := modules/subterranea.synapsdsp/bin/linux_x86_64/libsubterranea.so
JUNGLE_SO := modules/jungle.synapsdsp/bin/linux_x86_64/libjungle.so
GLACIER_SO := modules/glacier.synapsdsp/bin/linux_x86_64/libglacier.so
MECHANICA_SO := modules/mechanica.synapsdsp/bin/linux_x86_64/libmechanica.so
PLANETENSYNTH_SO := modules/planetensynth.synapsdsp/bin/linux_x86_64/libplanetensynth.so
PLANET_SO := modules/planet.synapsdsp/bin/linux_x86_64/libplanet.so
RESONATOR_BANK_SO := modules/resonator_bank.synapsdsp/bin/linux_x86_64/libresonator_bank.so
BIRD_SO := modules/bird.synapsdsp/bin/linux_x86_64/libbird.so
CANTOR_GITTER_SO := modules/cantor_gitter.synapsdsp/bin/linux_x86_64/libcantor_gitter.so
CHAOS_LAB_SO := modules/chaos_lab.synapsdsp/bin/linux_x86_64/libchaos_lab.so
CHRONO_DRIFT_SO := modules/chrono_drift.synapsdsp/bin/linux_x86_64/libchrono_drift.so
CYMATICS_SO := modules/cymatics.synapsdsp/bin/linux_x86_64/libcymatics.so
DIFFUS_KAMMER_SO := modules/diffus_kammer.synapsdsp/bin/linux_x86_64/libdiffus_kammer.so
DUB_CHORD_SO     := modules/dub_chord.synapsdsp/bin/linux_x86_64/libdub_chord.so
DUB_SIREN_SO     := modules/dub_siren.synapsdsp/bin/linux_x86_64/libdub_siren.so
CHAIN_COMP_SO    := modules/chain_comp.synapsdsp/bin/linux_x86_64/libchain_comp.so
CHAIN_DUCK_SO    := modules/chain_duck.synapsdsp/bin/linux_x86_64/libchain_duck.so
CHAIN_BITCRUSHER_SO := modules/chain_bitcrusher.synapsdsp/bin/linux_x86_64/libchain_bitcrusher.so
CHAIN_CHORUS_SO  := modules/chain_chorus.synapsdsp/bin/linux_x86_64/libchain_chorus.so
CHAIN_PHASER_SO  := modules/chain_phaser.synapsdsp/bin/linux_x86_64/libchain_phaser.so
CHAIN_SATURATOR_SO := modules/chain_saturator.synapsdsp/bin/linux_x86_64/libchain_saturator.so
CHAIN_DELAY_SO   := modules/chain_delay.synapsdsp/bin/linux_x86_64/libchain_delay.so
CHAIN_REVERB_SO  := modules/chain_reverb.synapsdsp/bin/linux_x86_64/libchain_reverb.so
CHAIN_FILTER_SO  := modules/chain_filter.synapsdsp/bin/linux_x86_64/libchain_filter.so
RESO_BLEEP_SO    := modules/reso_bleep.synapsdsp/bin/linux_x86_64/libreso_bleep.so
TAPE_ECHO_SO     := modules/tape_echo.synapsdsp/bin/linux_x86_64/libtape_echo.so
PULSE_SEQ_SO     := modules/pulse_seq.synapsdsp/bin/linux_x86_64/libpulse_seq.so
METAL_PERC_SO    := modules/metal_perc.synapsdsp/bin/linux_x86_64/libmetal_perc.so
GRANULAR_CLOUD_SO := modules/granular_cloud.synapsdsp/bin/linux_x86_64/libgranular_cloud.so
CHORD_STAB_SO    := modules/chord_stab.synapsdsp/bin/linux_x86_64/libchord_stab.so
NOISE_TEXTURE_SO := modules/noise_texture.synapsdsp/bin/linux_x86_64/libnoise_texture.so
FM_BLIP_SO       := modules/fm_blip.synapsdsp/bin/linux_x86_64/libfm_blip.so
DARK_PAD_DRONE_SO := modules/dark_pad_drone.synapsdsp/bin/linux_x86_64/libdark_pad_drone.so
SUB_VOICE_SO     := modules/sub_voice.synapsdsp/bin/linux_x86_64/libsub_voice.so
HYPNOTIC_ARP_SO  := modules/hypnotic_arp.synapsdsp/bin/linux_x86_64/libhypnotic_arp.so
ELECTRONIC_SO := modules/electronic.synapsdsp/bin/linux_x86_64/libelectronic.so
ELEKTRO_STATIK_SO := modules/elektro_statik.synapsdsp/bin/linux_x86_64/libelektro_statik.so
FERROFLUID_SO := modules/ferrofluid.synapsdsp/bin/linux_x86_64/libferrofluid.so
GLITCH_SO := modules/glitch.synapsdsp/bin/linux_x86_64/libglitch.so
HYDRO_AKUSTIK_SO := modules/hydro_akustik.synapsdsp/bin/linux_x86_64/libhydro_akustik.so
KASKADEN_IMPULS_SO := modules/kaskaden_impuls.synapsdsp/bin/linux_x86_64/libkaskaden_impuls.so
KOCH_KANTE_SO := modules/koch_kante.synapsdsp/bin/linux_x86_64/libkoch_kante.so
KRYO_GLAS_SO := modules/kryo_glas.synapsdsp/bin/linux_x86_64/libkryo_glas.so
LORENZ_RAUSCHEN_SO := modules/lorenz_rauschen.synapsdsp/bin/linux_x86_64/liblorenz_rauschen.so
MAGNETBAND_SO := modules/magnetband.synapsdsp/bin/linux_x86_64/libmagnetband.so
MANDEL_ORBIT_SO := modules/mandel_orbit.synapsdsp/bin/linux_x86_64/libmandel_orbit.so
MEMBRAN_FELD_SO := modules/membran_feld.synapsdsp/bin/linux_x86_64/libmembran_feld.so
MYCELIUM_SO := modules/mycelium.synapsdsp/bin/linux_x86_64/libmycelium.so
PHASOR_FIELD_SO := modules/phasor_field.synapsdsp/bin/linux_x86_64/libphasor_field.so
PULSAR_SO := modules/pulsar.synapsdsp/bin/linux_x86_64/libpulsar.so
QUANTUM_RADIO_SO := modules/quantum_radio.synapsdsp/bin/linux_x86_64/libquantum_radio.so
RESONATOR_SO := modules/resonator.synapsdsp/bin/linux_x86_64/libresonator.so
SCHUMANN_SO := modules/schumann.synapsdsp/bin/linux_x86_64/libschumann.so
SOLARIS_SO := modules/solaris.synapsdsp/bin/linux_x86_64/libsolaris.so
SPACEDRONE_SO := modules/spacedrone.synapsdsp/bin/linux_x86_64/libspacedrone.so
SPEKTRAL_STREUUNG_SO := modules/spektral_streuung.synapsdsp/bin/linux_x86_64/libspektral_streuung.so
STOCHASTIK_REGEN_SO := modules/stochastik_regen.synapsdsp/bin/linux_x86_64/libstochastik_regen.so
TECHNO_DRUM_SO := modules/techno_drum.synapsdsp/bin/linux_x86_64/libtechno_drum.so
TIBETAN_BOWLS_SO := modules/tibetan_bowls.synapsdsp/bin/linux_x86_64/libtibetan_bowls.so
WATER_SO := modules/water.synapsdsp/bin/linux_x86_64/libwater.so
WATER_BACH_SO := modules/water_bach.synapsdsp/bin/linux_x86_64/libwater_bach.so
WATER_CORE_SO := modules/water_core.synapsdsp/bin/linux_x86_64/libwater_core.so
WATER_MEER_SO := modules/water_meer.synapsdsp/bin/linux_x86_64/libwater_meer.so
WATER_REGEN_SO := modules/water_regen.synapsdsp/bin/linux_x86_64/libwater_regen.so
WATER_TROPFEN_SO := modules/water_tropfen.synapsdsp/bin/linux_x86_64/libwater_tropfen.so
WATER_WASSERFALL_SO := modules/water_wasserfall.synapsdsp/bin/linux_x86_64/libwater_wasserfall.so
ZETA_SO := modules/zeta.synapsdsp/bin/linux_x86_64/libzeta.so
SPARK_SO := modules/spark.synapsdsp/bin/linux_x86_64/libspark.so
WATER_DSCHUNGEL_SO := modules/water_dschungel.synapsdsp/bin/linux_x86_64/libwater_dschungel.so

$(HOST_BIN): src/host/dsp_test_host.c include/synaps_dsp.h | build/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_HOST)

.PHONY: all
all:  \
	$(HOST_BIN) \
	$(DELAY_SO) \
	$(BIORHYTHM_SO) \
	$(MAGMA_SO) \
	$(BIOLUMINESZENZ_SO) \
	$(ATOMIC_SO) \
	$(AIR_SO) \
	$(BOTANICA_SO) \
	$(AETHER_SO) \
	$(TECTONIC_SO) \
	$(SUBTERRANEA_SO) \
	$(JUNGLE_SO) \
	$(GLACIER_SO) \
	$(MECHANICA_SO) \
	$(PLANETENSYNTH_SO) \
	$(PLANET_SO) \
	$(RESONATOR_BANK_SO) \
	$(BIRD_SO) \
	$(CANTOR_GITTER_SO) \
	$(CHAOS_LAB_SO) \
	$(CHRONO_DRIFT_SO) \
	$(CYMATICS_SO) \
	$(DIFFUS_KAMMER_SO) \
	$(ELECTRONIC_SO) \
	$(ELEKTRO_STATIK_SO) \
	$(FERROFLUID_SO) \
	$(GLITCH_SO) \
	$(HYDRO_AKUSTIK_SO) \
	$(KASKADEN_IMPULS_SO) \
	$(KOCH_KANTE_SO) \
	$(KRYO_GLAS_SO) \
	$(LORENZ_RAUSCHEN_SO) \
	$(MAGNETBAND_SO) \
	$(MANDEL_ORBIT_SO) \
	$(MEMBRAN_FELD_SO) \
	$(MYCELIUM_SO) \
	$(PHASOR_FIELD_SO) \
	$(PULSAR_SO) \
	$(QUANTUM_RADIO_SO) \
	$(RESONATOR_SO) \
	$(SCHUMANN_SO) \
	$(SOLARIS_SO) \
	$(SPACEDRONE_SO) \
	$(SPEKTRAL_STREUUNG_SO) \
	$(STOCHASTIK_REGEN_SO) \
	$(TECHNO_DRUM_SO) \
	$(TIBETAN_BOWLS_SO) \
	$(WATER_SO) \
	$(WATER_BACH_SO) \
	$(WATER_CORE_SO) \
	$(WATER_MEER_SO) \
	$(WATER_REGEN_SO) \
	$(WATER_TROPFEN_SO) \
	$(WATER_WASSERFALL_SO) \
	$(ZETA_SO) \
	$(SPARK_SO) \
	$(WATER_DSCHUNGEL_SO) \
	$(PLAITS_VOICE_SO) \
	$(DEEP_KICK_SO) \
	$(DEEP_SUB_SO) \
	$(DEEP_HAT_SO) \
	$(DEEP_PERC_SO) \
	$(DEEP_SNARE_SO)

$(DELAY_SO): src/modules/stereo_delay/stereo_delay_mod.c include/synaps_dsp.h | modules/stereo_delay.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

build/bin/linux_x86_64:
	mkdir -p $@

run: all
	./$(HOST_BIN) ./$(AIR_SO) $(TEST_WAV)

clean:
	rm -rf build $(PLAITS_VOICE_SO) modules/*.synapsdsp/bin/linux_x86_64/*.so

$(AETHER_SO): src/modules/aether/aether_mod.c include/synaps_dsp.h | modules/aether.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/aether.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(BOTANICA_SO): src/modules/botanica/botanica_mod.c include/synaps_dsp.h include/synaps_adda.h | modules/botanica.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/botanica.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(AIR_SO): src/modules/air/air_mod.c include/synaps_dsp.h | modules/air.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/air.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(ATOMIC_SO): src/modules/atomic/atomic_mod.c include/synaps_dsp.h | modules/atomic.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/atomic.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(BIOLUMINESZENZ_SO): src/modules/biolumineszenz/biolumineszenz_mod.c include/synaps_dsp.h | modules/biolumineszenz.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/biolumineszenz.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(BIORHYTHM_SO): src/modules/biorhythm/biorhythm_mod.c include/synaps_dsp.h | modules/biorhythm.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/biorhythm.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MAGMA_SO): src/modules/magma/magma_mod.c include/synaps_dsp.h | modules/magma.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/magma.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(TECTONIC_SO): src/modules/tectonic/tectonic_mod.c include/synaps_dsp.h | modules/tectonic.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/tectonic.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SUBTERRANEA_SO): src/modules/subterranea/subterranea_mod.c include/synaps_dsp.h | modules/subterranea.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/subterranea.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(JUNGLE_SO): src/modules/jungle/jungle_mod.c include/synaps_dsp.h | modules/jungle.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/jungle.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(GLACIER_SO): src/modules/glacier/glacier_mod.c include/synaps_dsp.h | modules/glacier.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/glacier.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MECHANICA_SO): src/modules/mechanica/mechanica_mod.c include/synaps_dsp.h | modules/mechanica.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/mechanica.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(PLANETENSYNTH_SO): src/modules/planetensynth/planetensynth_mod.c include/synaps_dsp.h | modules/planetensynth.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

$(PLANET_SO): src/modules/planet/planet_mod.c include/synaps_dsp.h | modules/planet.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

$(RESONATOR_BANK_SO): src/modules/resonator_bank/resonator_bank_mod.c include/synaps_dsp.h | modules/resonator_bank.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/planetensynth.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(BIRD_SO): src/modules/bird/bird_mod.c include/synaps_dsp.h | modules/bird.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/bird.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CANTOR_GITTER_SO): src/modules/cantor_gitter/cantor_gitter_mod.c include/synaps_dsp.h | modules/cantor_gitter.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/cantor_gitter.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAOS_LAB_SO): src/modules/chaos_lab/chaos_lab_mod.c include/synaps_dsp.h | modules/chaos_lab.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chaos_lab.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHRONO_DRIFT_SO): src/modules/chrono_drift/chrono_drift_mod.c include/synaps_dsp.h | modules/chrono_drift.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chrono_drift.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

	mkdir -p $@

$(CYMATICS_SO): src/modules/cymatics/cymatics_mod.c include/synaps_dsp.h | modules/cymatics.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/cymatics.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(DIFFUS_KAMMER_SO): src/modules/diffus_kammer/diffus_kammer_mod.c include/synaps_dsp.h | modules/diffus_kammer.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/diffus_kammer.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(ELECTRONIC_SO): src/modules/electronic/electronic_mod.c include/synaps_dsp.h | modules/electronic.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/electronic.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(ELEKTRO_STATIK_SO): src/modules/elektro_statik/elektro_statik_mod.c include/synaps_dsp.h | modules/elektro_statik.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/elektro_statik.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(FERROFLUID_SO): src/modules/ferrofluid/ferrofluid_mod.c include/synaps_dsp.h | modules/ferrofluid.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/ferrofluid.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(GLITCH_SO): src/modules/glitch/glitch_mod.c include/synaps_dsp.h | modules/glitch.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/glitch.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(HYDRO_AKUSTIK_SO): src/modules/hydro_akustik/hydro_akustik_mod.c include/synaps_dsp.h | modules/hydro_akustik.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/hydro_akustik.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(KASKADEN_IMPULS_SO): src/modules/kaskaden_impuls/kaskaden_impuls_mod.c include/synaps_dsp.h | modules/kaskaden_impuls.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/kaskaden_impuls.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(KOCH_KANTE_SO): src/modules/koch_kante/koch_kante_mod.c include/synaps_dsp.h | modules/koch_kante.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/koch_kante.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(KRYO_GLAS_SO): src/modules/kryo_glas/kryo_glas_mod.c include/synaps_dsp.h | modules/kryo_glas.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/kryo_glas.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(LORENZ_RAUSCHEN_SO): src/modules/lorenz_rauschen/lorenz_rauschen_mod.c include/synaps_dsp.h | modules/lorenz_rauschen.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/lorenz_rauschen.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MAGNETBAND_SO): src/modules/magnetband/magnetband_mod.c include/synaps_dsp.h | modules/magnetband.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/magnetband.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MANDEL_ORBIT_SO): src/modules/mandel_orbit/mandel_orbit_mod.c include/synaps_dsp.h | modules/mandel_orbit.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/mandel_orbit.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MEMBRAN_FELD_SO): src/modules/membran_feld/membran_feld_mod.c include/synaps_dsp.h | modules/membran_feld.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/membran_feld.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(MYCELIUM_SO): src/modules/mycelium/mycelium_mod.c include/synaps_dsp.h | modules/mycelium.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/mycelium.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(PHASOR_FIELD_SO): src/modules/phasor_field/phasor_field_mod.c include/synaps_dsp.h | modules/phasor_field.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/phasor_field.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(PULSAR_SO): src/modules/pulsar/pulsar_mod.c include/synaps_dsp.h | modules/pulsar.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/pulsar.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(QUANTUM_RADIO_SO): src/modules/quantum_radio/quantum_radio_mod.c include/synaps_dsp.h | modules/quantum_radio.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/quantum_radio.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(RESONATOR_SO): src/modules/resonator/resonator_mod.c include/synaps_dsp.h | modules/resonator.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/resonator.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SCHUMANN_SO): src/modules/schumann/schumann_mod.c include/synaps_dsp.h | modules/schumann.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/schumann.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SOLARIS_SO): src/modules/solaris/solaris_mod.c include/synaps_dsp.h | modules/solaris.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/solaris.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SPACEDRONE_SO): src/modules/spacedrone/spacedrone_mod.c include/synaps_dsp.h | modules/spacedrone.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/spacedrone.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SPEKTRAL_STREUUNG_SO): src/modules/spektral_streuung/spektral_streuung_mod.c include/synaps_dsp.h | modules/spektral_streuung.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/spektral_streuung.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(STOCHASTIK_REGEN_SO): src/modules/stochastik_regen/stochastik_regen_mod.c include/synaps_dsp.h | modules/stochastik_regen.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/stochastik_regen.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(TECHNO_DRUM_SO): src/modules/techno_drum/techno_drum_mod.c include/synaps_dsp.h | modules/techno_drum.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/techno_drum.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(TIBETAN_BOWLS_SO): src/modules/tibetan_bowls/tibetan_bowls_mod.c include/synaps_dsp.h | modules/tibetan_bowls.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/tibetan_bowls.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_SO): src/modules/water/water_mod.c include/synaps_dsp.h | modules/water.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_BACH_SO): src/modules/water_bach/water_bach_mod.c include/synaps_dsp.h | modules/water_bach.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_bach.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_CORE_SO): src/modules/water_core/water_core_mod.c include/synaps_dsp.h | modules/water_core.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_core.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_MEER_SO): src/modules/water_meer/water_meer_mod.c include/synaps_dsp.h | modules/water_meer.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_meer.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_REGEN_SO): src/modules/water_regen/water_regen_mod.c include/synaps_dsp.h | modules/water_regen.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_regen.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_TROPFEN_SO): src/modules/water_tropfen/water_tropfen_mod.c include/synaps_dsp.h | modules/water_tropfen.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_tropfen.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_WASSERFALL_SO): src/modules/water_wasserfall/water_wasserfall_mod.c include/synaps_dsp.h | modules/water_wasserfall.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_wasserfall.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(ZETA_SO): src/modules/zeta/zeta_mod.c include/synaps_dsp.h | modules/zeta.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/zeta.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SPARK_SO): src/modules/spark/spark_mod.c include/synaps_dsp.h | modules/spark.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/spark.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(WATER_DSCHUNGEL_SO): src/modules/water_dschungel/water_dschungel_mod.c include/synaps_dsp.h | modules/water_dschungel.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/water_dschungel.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

# --- Plaits Voice (C++17 + stmlib/plaits) ---
CXX ?= g++
PLAITS_VOICE_SO := modules/plaits_voice.synapsdsp/bin/linux_x86_64/libplaits_voice.so
PLAITS_VOICE_SRCS := src/modules/plaits_voice/plaits_voice_mod.cpp \
	$(sort $(shell find third_party/plaits_src/plaits third_party/plaits_src/stmlib -name '*.cc'))
PLAITS_VOICE_OBJS := $(patsubst %.cpp,build/plaits_voice_obj/%.cpp.o,$(filter %.cpp,$(PLAITS_VOICE_SRCS))) \
	$(patsubst %.cc,build/plaits_voice_obj/%.cc.o,$(filter %.cc,$(PLAITS_VOICE_SRCS)))
PLAITS_VOICE_CXXFLAGS := -O2 -std=c++17 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-unused-local-typedefs -Iinclude -Ithird_party/plaits_src
PLAITS_VOICE_LDFLAGS := -shared -lm -lstdc++

.PHONY: plaits_voice
plaits_voice: $(PLAITS_VOICE_SO)

build/plaits_voice_obj/%.cpp.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(PLAITS_VOICE_CXXFLAGS) -c $< -o $@

build/plaits_voice_obj/%.cc.o: %.cc
	@mkdir -p $(dir $@)
	$(CXX) $(PLAITS_VOICE_CXXFLAGS) -c $< -o $@

$(PLAITS_VOICE_SO): $(PLAITS_VOICE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $^ $(PLAITS_VOICE_LDFLAGS) -o $@

# --- Deep Techno Einzelstimmen (C++17) ---
CXX ?= g++
DEEP_CXXFLAGS := -O2 -std=c++17 -fPIC -Wall -Wextra -Wno-unused-parameter -Iinclude
DEEP_LDFLAGS := -shared -lm

DEEP_KICK_SO := modules/deep_kick.synapsdsp/bin/linux_x86_64/libdeep_kick.so
DEEP_SUB_SO  := modules/deep_sub.synapsdsp/bin/linux_x86_64/libdeep_sub.so
DEEP_HAT_SO  := modules/deep_hat.synapsdsp/bin/linux_x86_64/libdeep_hat.so
DEEP_PERC_SO  := modules/deep_perc.synapsdsp/bin/linux_x86_64/libdeep_perc.so
DEEP_SNARE_SO := modules/deep_snare.synapsdsp/bin/linux_x86_64/libdeep_snare.so

DEEP_DRUMS_TARGETS := $(DEEP_KICK_SO) $(DEEP_SUB_SO) $(DEEP_HAT_SO) $(DEEP_PERC_SO) $(DEEP_SNARE_SO)

.PHONY: deep_drums deep_kick deep_sub deep_hat deep_perc deep_snare
deep_drums: $(DEEP_DRUMS_TARGETS)
deep_kick: $(DEEP_KICK_SO)
deep_sub:  $(DEEP_SUB_SO)
deep_hat:  $(DEEP_HAT_SO)
deep_perc: $(DEEP_PERC_SO)
deep_snare: $(DEEP_SNARE_SO)

$(DEEP_SNARE_SO): src/modules/deep_snare/deep_snare_mod.cpp src/modules/deep_drums/deep_drum_common.h include/synaps_dsp.h
	@mkdir -p $(dir $@)
	$(CXX) -O2 -std=c++17 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
		-Iinclude -Isrc/modules/deep_drums $< -shared -lm -o $@

$(DEEP_KICK_SO): src/modules/deep_kick/deep_kick_mod.cpp src/modules/deep_drums/deep_drum_common.h
	@mkdir -p $(dir $@)
	$(CXX) $(DEEP_CXXFLAGS) $< $(DEEP_LDFLAGS) -o $@

$(DEEP_SUB_SO): src/modules/deep_sub/deep_sub_mod.cpp src/modules/deep_drums/deep_drum_common.h
	@mkdir -p $(dir $@)
	$(CXX) $(DEEP_CXXFLAGS) $< $(DEEP_LDFLAGS) -o $@

$(DEEP_HAT_SO): src/modules/deep_hat/deep_hat_mod.cpp src/modules/deep_drums/deep_drum_common.h
	@mkdir -p $(dir $@)
	$(CXX) $(DEEP_CXXFLAGS) $< $(DEEP_LDFLAGS) -o $@

$(DEEP_PERC_SO): src/modules/deep_perc/deep_perc_mod.cpp src/modules/deep_drums/deep_drum_common.h
	@mkdir -p $(dir $@)
	$(CXX) $(DEEP_CXXFLAGS) $< $(DEEP_LDFLAGS) -o $@

$(DUB_CHORD_SO): src/modules/dub_chord/dub_chord_mod.c include/synaps_dsp.h | modules/dub_chord.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/dub_chord.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(HYPNOTIC_ARP_SO): src/modules/hypnotic_arp/hypnotic_arp_mod.c include/synaps_dsp.h | modules/hypnotic_arp.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/hypnotic_arp.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(DUB_SIREN_SO): src/modules/dub_siren/dub_siren_mod.c include/synaps_dsp.h | modules/dub_siren.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/dub_siren.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(SUB_VOICE_SO): src/modules/sub_voice/sub_voice_mod.c include/synaps_dsp.h | modules/sub_voice.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/sub_voice.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(DARK_PAD_DRONE_SO): src/modules/dark_pad_drone/dark_pad_drone_mod.c include/synaps_dsp.h | modules/dark_pad_drone.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/dark_pad_drone.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(FM_BLIP_SO): src/modules/fm_blip/fm_blip_mod.c include/synaps_dsp.h | modules/fm_blip.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/fm_blip.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(NOISE_TEXTURE_SO): src/modules/noise_texture/noise_texture_mod.c include/synaps_dsp.h | modules/noise_texture.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/noise_texture.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(RESO_BLEEP_SO): src/modules/reso_bleep/reso_bleep_mod.c include/synaps_dsp.h | modules/reso_bleep.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/reso_bleep.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHORD_STAB_SO): src/modules/chord_stab/chord_stab_mod.c include/synaps_dsp.h | modules/chord_stab.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chord_stab.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(GRANULAR_CLOUD_SO): src/modules/granular_cloud/granular_cloud_mod.c include/synaps_dsp.h | modules/granular_cloud.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/granular_cloud.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(METAL_PERC_SO): src/modules/metal_perc/metal_perc_mod.c include/synaps_dsp.h | modules/metal_perc.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/metal_perc.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(PULSE_SEQ_SO): src/modules/pulse_seq/pulse_seq_mod.c include/synaps_dsp.h | modules/pulse_seq.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/pulse_seq.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(TAPE_ECHO_SO): src/modules/tape_echo/tape_echo_mod.c include/synaps_dsp.h | modules/tape_echo.synapsdsp/bin/linux_x86_64
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/tape_echo.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_FILTER_SO): src/modules/chain_filter/chain_filter_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_filter.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_filter.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_REVERB_SO): src/modules/chain_reverb/chain_reverb_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_reverb.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_reverb.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_DELAY_SO): src/modules/chain_delay/chain_delay_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_delay.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_delay.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_SATURATOR_SO): src/modules/chain_saturator/chain_saturator_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_saturator.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_saturator.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_COMP_SO): src/modules/chain_comp/chain_comp_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_comp.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_comp.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_PHASER_SO): src/modules/chain_phaser/chain_phaser_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_phaser.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_phaser.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_CHORUS_SO): src/modules/chain_chorus/chain_chorus_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_chorus.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_chorus.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_BITCRUSHER_SO): src/modules/chain_bitcrusher/chain_bitcrusher_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_bitcrusher.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_bitcrusher.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

$(CHAIN_DUCK_SO): src/modules/chain_duck/chain_duck_mod.cpp include/synaps_dsp.h include/synaps_dsp_core.hpp | modules/chain_duck.synapsdsp/bin/linux_x86_64
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS_MOD)

modules/chain_duck.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/air_synth.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/deep_hat.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/deep_kick.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/deep_perc.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/deep_sub.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/plaits_voice.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/planet.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/resonator_bank.synapsdsp/bin/linux_x86_64:
	mkdir -p $@

modules/stereo_delay.synapsdsp/bin/linux_x86_64:
	mkdir -p $@
