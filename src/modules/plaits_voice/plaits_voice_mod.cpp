#include "synaps_dsp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

#include "plaits/dsp/voice.h"
#include "stmlib/utils/buffer_allocator.h"

#include <csignal>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

namespace {
void crash_handler(int sig) {
    void* array[32];
    size_t size = backtrace(array, 32);
    const char msg[] = "\n--- SIGSEGV/SIGABRT BACKTRACE ---\n";
    write(STDERR_FILENO, msg, sizeof(msg) - 1);
    backtrace_symbols_fd(array, static_cast<int>(size), STDERR_FILENO);
    _exit(128 + sig);
}
void install_crash_handler() {
    static bool installed = false;
    if (!installed) {
        std::signal(SIGSEGV, crash_handler);
        std::signal(SIGABRT, crash_handler);
        installed = true;
    }
}
} // namespace

namespace {

constexpr size_t kPlaitsArenaBytes = 262144u;

enum ParamIndex : uint32_t {
    PARAM_NOTE = 0,
    PARAM_HARMONICS = 1,
    PARAM_TIMBRE = 2,
    PARAM_MORPH = 3,
    PARAM_LPG_COLOUR = 4,
    PARAM_DECAY = 5,
    PARAM_ENGINE = 6,
    PARAM_LEVEL = 7,
    PARAM_COUNT = 8
};

struct PlaitsDspInstance {
    double sample_rate = 48000.0;
    uint32_t max_block_size = 256;
    uint64_t seed = 1337;

    std::array<float, PARAM_COUNT> params{{
        60.0f, // note (MIDI)
        0.5f,  // harmonics
        0.5f,  // timbre
        0.5f,  // morph
        0.5f,  // lpg_colour
        0.5f,  // decay
        0.0f,  // engine
        0.75f  // level
    }};

    bool gate_high = false;
    bool trig_pulse = false;
    float velocity = 0.8f;
    float pitch_cv_semitones = 0.0f;

    alignas(16) uint8_t arena[kPlaitsArenaBytes]{};
    alignas(plaits::Voice) uint8_t voice_storage[sizeof(plaits::Voice)]{};
    alignas(stmlib::BufferAllocator) uint8_t alloc_storage[sizeof(stmlib::BufferAllocator)]{};
    bool voice_constructed = false;
    bool alloc_constructed = false;

    std::vector<plaits::Voice::Frame> voice_frames;

    plaits::Voice* voice_ptr() {
        return reinterpret_cast<plaits::Voice*>(voice_storage);
    }

    stmlib::BufferAllocator* alloc_ptr() {
        return reinterpret_cast<stmlib::BufferAllocator*>(alloc_storage);
    }

    void teardown_dsp() {
        if (voice_constructed) {
            voice_ptr()->~Voice();
            voice_constructed = false;
        }
        if (alloc_constructed) {
            alloc_ptr()->~BufferAllocator();
            alloc_constructed = false;
        }
    }

    ~PlaitsDspInstance() {
        teardown_dsp();
    }

    bool init(double sr, uint32_t max_blk) {
        sample_rate = (sr > 0.0) ? sr : 48000.0;
        max_block_size = (max_blk > 0) ? max_blk : 256;
        voice_frames.assign(max_block_size, plaits::Voice::Frame{0, 0});
        return reset(seed) == SYNAPS_DSP_OK;
    }

    synaps_dsp_status_t reset(uint64_t new_seed) {
        seed = new_seed;
        gate_high = false;
        trig_pulse = false;
        velocity = 0.8f;
        pitch_cv_semitones = 0.0f;

        teardown_dsp();

        std::memset(arena, 0, sizeof(arena));
        std::memset(voice_storage, 0, sizeof(voice_storage));
        std::memset(alloc_storage, 0, sizeof(alloc_storage));
        std::fill(voice_frames.begin(), voice_frames.end(), plaits::Voice::Frame{0, 0});

        new (alloc_storage) stmlib::BufferAllocator(arena, sizeof(arena));
        alloc_constructed = true;

        new (voice_storage) plaits::Voice();
        voice_constructed = true;

        voice_ptr()->Init(alloc_ptr());
        return SYNAPS_DSP_OK;
    }

    static float seed_offset(uint64_t s, uint64_t salt, float span) {
        uint64_t z = s ^ (salt * 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        z ^= (z >> 31);
        const double norm = static_cast<double>(z >> 11) / static_cast<double>(1ULL << 53); // [0.0, 1.0)
        return static_cast<float>((norm * 2.0 - 1.0) * static_cast<double>(span));
    }

    static float clamp_param(uint32_t idx, float val) {
        if (!std::isfinite(val)) {
            return 0.0f;
        }
        switch (idx) {
            case PARAM_NOTE:
                return std::clamp(val, 0.0f, 127.0f);
            case PARAM_ENGINE:
                return std::clamp(std::floor(val + 0.5f), 0.0f, 15.0f);
            case PARAM_HARMONICS:
            case PARAM_TIMBRE:
            case PARAM_MORPH:
            case PARAM_LPG_COLOUR:
            case PARAM_DECAY:
            case PARAM_LEVEL:
            default:
                return std::clamp(val, 0.0f, 1.0f);
        }
    }

    void handle_events(const synaps_dsp_process_ctx_t* ctx) {
        if (!ctx || !ctx->events || ctx->num_events == 0) {
            return;
        }
        for (uint32_t i = 0; i < ctx->num_events; ++i) {
            const synaps_dsp_event_t& ev = ctx->events[i];
            switch (ev.type) {
                case SYNAPS_DSP_EVENT_NOTE_ON:
                    if (ev.data2 > 0) {
                        params[PARAM_NOTE] = std::clamp(static_cast<float>(ev.data1), 0.0f, 127.0f);
                        velocity = std::clamp(static_cast<float>(ev.data2) / 127.0f, 0.0f, 1.0f);
                        gate_high = true;
                        trig_pulse = true;
                    } else {
                        gate_high = false;
                    }
                    break;
                case SYNAPS_DSP_EVENT_NOTE_OFF:
                    gate_high = false;
                    break;
                case SYNAPS_DSP_EVENT_GATE: {
                    const bool high = (ev.value > 0.5f) || (ev.data2 > 0);
                    if (high && !gate_high) {
                        trig_pulse = true;
                    }
                    gate_high = high;
                    if (std::isfinite(ev.value) && ev.value > 0.0f) {
                        velocity = std::clamp(ev.value, 0.0f, 1.0f);
                    }
                    break;
                }
                case SYNAPS_DSP_EVENT_PITCH_CV:
                    if (std::isfinite(ev.value)) {
                        pitch_cv_semitones = std::clamp(ev.value, -48.0f, 48.0f);
                    }
                    break;
                case SYNAPS_DSP_EVENT_CC:
                    if (ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < PARAM_COUNT) {
                        const uint32_t p_idx = static_cast<uint32_t>(ev.data1);
                        params[p_idx] = clamp_param(p_idx, ev.value);
                    }
                    break;
                default:
                    break;
            }
        }
    }

    synaps_dsp_status_t process(const synaps_dsp_process_ctx_t* ctx) {
        if (!ctx || !ctx->audio_out || ctx->num_frames == 0 || !voice_constructed) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }

        float* out_l = ctx->audio_out[0];
        float* out_r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : nullptr;
        if (!out_l) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }

        handle_events(ctx);

        const float mod_pitch = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][0] * 12.0f : 0.0f;
        const float mod_harm = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_timb = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_morph = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float seed_harm = seed_offset(seed, 1ULL, 0.08f);
        const float seed_timb = seed_offset(seed, 2ULL, 0.10f);
        const float seed_morph = seed_offset(seed, 3ULL, 0.10f);

        plaits::Patch patch;
        std::memset(&patch, 0, sizeof(patch));
        patch.note = std::clamp(params[PARAM_NOTE] + pitch_cv_semitones + mod_pitch, 0.0f, 127.0f);
        patch.harmonics = std::clamp(params[PARAM_HARMONICS] + mod_harm + seed_harm, 0.0f, 1.0f);
        patch.timbre = std::clamp(params[PARAM_TIMBRE] + mod_timb + seed_timb, 0.0f, 1.0f);
        patch.morph = std::clamp(params[PARAM_MORPH] + mod_morph + seed_morph, 0.0f, 1.0f);
        patch.lpg_colour = params[PARAM_LPG_COLOUR];
        patch.decay = params[PARAM_DECAY];
        patch.engine = static_cast<int>(params[PARAM_ENGINE]);

        plaits::Modulations modulations;
        std::memset(&modulations, 0, sizeof(modulations));
        modulations.engine = 0.0f;
        modulations.note = 0.0f;
        modulations.harmonics = 0.0f;
        modulations.timbre = 0.0f;
        modulations.morph = 0.0f;
        modulations.trigger = trig_pulse ? 1.0f : 0.0f;
        modulations.level = gate_high ? velocity : 0.0f;
        modulations.trigger_patched = true;
        modulations.level_patched = true;

        constexpr uint32_t kStep = static_cast<uint32_t>(plaits::kBlockSize);
        const float gain = params[PARAM_LEVEL];
        uint32_t offset = 0;

        while (offset < ctx->num_frames) {
            plaits::Voice::Frame chunk[plaits::kBlockSize];
            std::memset(chunk, 0, sizeof(chunk));

            voice_ptr()->Render(patch, modulations, chunk, kStep);
            modulations.trigger = 0.0f;
            trig_pulse = false;

            const uint32_t avail = std::min<uint32_t>(kStep, ctx->num_frames - offset);
            for (uint32_t i = 0; i < avail; ++i) {
                float l = (static_cast<float>(chunk[i].out) / 32768.0f) * gain;
                float r = (static_cast<float>(chunk[i].aux) / 32768.0f) * gain;

                if (!std::isfinite(l)) l = 0.0f;
                if (!std::isfinite(r)) r = 0.0f;

                out_l[offset + i] = std::clamp(l, -1.0f, 1.0f);
                if (out_r) {
                    out_r[offset + i] = std::clamp(r, -1.0f, 1.0f);
                }
            }
            offset += avail;
        }

        return SYNAPS_DSP_OK;
    }
};

synaps_dsp_status_t api_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t** out_instance
) {
    if (!out_instance) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    auto* inst = new (std::nothrow) PlaitsDspInstance();
    if (!inst) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    install_crash_handler();
    if (!inst->init(sample_rate, max_block_size)) {
        delete inst;
        return SYNAPS_DSP_ERR_ALLOC;
    }
    *out_instance = reinterpret_cast<synaps_dsp_instance_t*>(inst);
    return SYNAPS_DSP_OK;
}

void api_destroy(synaps_dsp_instance_t* instance) {
    delete reinterpret_cast<PlaitsDspInstance*>(instance);
}

synaps_dsp_status_t api_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    return reinterpret_cast<PlaitsDspInstance*>(instance)->reset(seed);
}

synaps_dsp_status_t api_set_sample_rate(
    synaps_dsp_instance_t* instance,
    double sample_rate,
    uint32_t max_block_size
) {
    if (!instance || sample_rate <= 0.0 || max_block_size == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    auto* inst = reinterpret_cast<PlaitsDspInstance*>(instance);
    const uint64_t prev_seed = inst->seed;
    if (!inst->init(sample_rate, max_block_size)) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    return inst->reset(prev_seed);
}

void api_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) {
        return;
    }
    const auto* inst = reinterpret_cast<const PlaitsDspInstance*>(instance);
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->mod_inputs = 4;
    out_spec->mod_outputs = 0;
    out_spec->max_block_size = inst ? inst->max_block_size : 256;
}

uint32_t api_get_param_count(const synaps_dsp_instance_t* /*instance*/) {
    return PARAM_COUNT;
}

synaps_dsp_status_t api_get_param_info(
    const synaps_dsp_instance_t* /*instance*/,
    uint32_t index,
    synaps_dsp_param_info_t* out_info
) {
    if (!out_info || index >= PARAM_COUNT) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->curve = SYNAPS_DSP_CURVE_LINEAR;
    out_info->flags = SYNAPS_DSP_PARAM_NONE;

    switch (index) {
        case PARAM_NOTE:
            std::snprintf(out_info->id, sizeof(out_info->id), "note");
            std::snprintf(out_info->name, sizeof(out_info->name), "Note");
            std::snprintf(out_info->group, sizeof(out_info->group), "Pitch");
            out_info->min_val = 0.0f;
            out_info->max_val = 127.0f;
            out_info->default_val = 60.0f;
            out_info->step_val = 1.0f;
            break;
        case PARAM_HARMONICS:
            std::snprintf(out_info->id, sizeof(out_info->id), "harmonics");
            std::snprintf(out_info->name, sizeof(out_info->name), "Harmonics");
            std::snprintf(out_info->group, sizeof(out_info->group), "Timbre");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.5f;
            out_info->step_val = 0.01f;
            break;
        case PARAM_TIMBRE:
            std::snprintf(out_info->id, sizeof(out_info->id), "timbre");
            std::snprintf(out_info->name, sizeof(out_info->name), "Timbre");
            std::snprintf(out_info->group, sizeof(out_info->group), "Timbre");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.5f;
            out_info->step_val = 0.01f;
            break;
        case PARAM_MORPH:
            std::snprintf(out_info->id, sizeof(out_info->id), "morph");
            std::snprintf(out_info->name, sizeof(out_info->name), "Morph");
            std::snprintf(out_info->group, sizeof(out_info->group), "Timbre");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.5f;
            out_info->step_val = 0.01f;
            break;
        case PARAM_LPG_COLOUR:
            std::snprintf(out_info->id, sizeof(out_info->id), "lpg_colour");
            std::snprintf(out_info->name, sizeof(out_info->name), "LPG Colour");
            std::snprintf(out_info->group, sizeof(out_info->group), "Envelope");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.5f;
            out_info->step_val = 0.01f;
            break;
        case PARAM_DECAY:
            std::snprintf(out_info->id, sizeof(out_info->id), "decay");
            std::snprintf(out_info->name, sizeof(out_info->name), "Decay");
            std::snprintf(out_info->group, sizeof(out_info->group), "Envelope");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.5f;
            out_info->step_val = 0.01f;
            break;
        case PARAM_ENGINE:
            std::snprintf(out_info->id, sizeof(out_info->id), "engine");
            std::snprintf(out_info->name, sizeof(out_info->name), "Engine");
            std::snprintf(out_info->group, sizeof(out_info->group), "Core");
            out_info->min_val = 0.0f;
            out_info->max_val = 15.0f;
            out_info->default_val = 0.0f;
            out_info->step_val = 1.0f;
            out_info->flags = SYNAPS_DSP_PARAM_INTEGER;
            break;
        case PARAM_LEVEL:
        default:
            std::snprintf(out_info->id, sizeof(out_info->id), "level");
            std::snprintf(out_info->name, sizeof(out_info->name), "Level");
            std::snprintf(out_info->group, sizeof(out_info->group), "Output");
            out_info->min_val = 0.0f;
            out_info->max_val = 1.0f;
            out_info->default_val = 0.75f;
            out_info->step_val = 0.01f;
            break;
    }
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t api_set_param(
    synaps_dsp_instance_t* instance,
    uint32_t index,
    float value
) {
    if (!instance || index >= PARAM_COUNT || !std::isfinite(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    auto* inst = reinterpret_cast<PlaitsDspInstance*>(instance);
    inst->params[index] = PlaitsDspInstance::clamp_param(index, value);
    return SYNAPS_DSP_OK;
}

float api_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) {
        return 0.0f;
    }
    return reinterpret_cast<const PlaitsDspInstance*>(instance)->params[index];
}

synaps_dsp_status_t api_process(
    synaps_dsp_instance_t* instance,
    const synaps_dsp_process_ctx_t* ctx
) {
    if (!instance) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    return reinterpret_cast<PlaitsDspInstance*>(instance)->process(ctx);
}

const synaps_dsp_api_t g_plaits_voice_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    api_create,
    api_destroy,
    api_reset,
    api_set_sample_rate,
    api_get_io_spec,
    api_get_param_count,
    api_get_param_info,
    api_set_param,
    api_get_param,
    api_process
};

} // namespace

extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_plaits_voice_api;
}
