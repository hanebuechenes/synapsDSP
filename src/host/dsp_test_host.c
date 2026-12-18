#include "synaps_dsp.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef const synaps_dsp_api_t* (*get_api_fn)(void);

typedef struct param_override {
    char id[SYNAPS_DSP_MAX_NAME_LEN];
    float value;
} param_override_t;

typedef struct loaded_mod {
    const char* path;
    void* handle;
    const synaps_dsp_api_t* api;
    synaps_dsp_instance_t* inst;
    synaps_dsp_io_spec_t io;
} loaded_mod_t;

typedef struct host_opts {
    const char* so_path;
    const char* chain_so_path;
    const char* wav_path;
    const char* preset_path;
    const char* chain_preset_path;
    uint64_t seed;
    int seed_explicit;
    int no_preset_bias;
    double duration_sec;
    double sample_rate;
    double tone_hz;
    uint32_t block_size;
    int check_determinism;
    param_override_t overrides[64];
    uint32_t num_overrides;
} host_opts_t;

typedef struct run_stats {
    uint32_t frames_written;
    uint32_t nan_count;
    float peak;
    float* interleaved;
} run_stats_t;

static int parse_u64(const char* s, uint64_t* out) {
    char* end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_double(const char* s, double* out) {
    char* end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || isnan(v) || isinf(v)) return -1;
    *out = v;
    return 0;
}

static int add_override(host_opts_t* opts, const char* id, float val) {
    if (!id || id[0] == '\0' || strlen(id) >= SYNAPS_DSP_MAX_NAME_LEN) return -1;
    for (uint32_t i = 0; i < opts->num_overrides; ++i) {
        if (strcmp(opts->overrides[i].id, id) == 0) {
            opts->overrides[i].value = val;
            return 0;
        }
    }
    if (opts->num_overrides >= 64u) return -1;
    snprintf(opts->overrides[opts->num_overrides].id, SYNAPS_DSP_MAX_NAME_LEN, "%s", id);
    opts->overrides[opts->num_overrides].value = val;
    ++opts->num_overrides;
    return 0;
}

static int parse_param_override(const char* arg, param_override_t* out) {
    const char* eq = strchr(arg, '=');
    if (!eq || eq == arg || *(eq + 1) == '\0') return -1;
    size_t id_len = (size_t)(eq - arg);
    if (id_len >= SYNAPS_DSP_MAX_NAME_LEN) return -1;

    memcpy(out->id, arg, id_len);
    out->id[id_len] = '\0';

    double val = 0.0;
    if (parse_double(eq + 1, &val) != 0) return -1;
    out->value = (float)val;
    return 0;
}

static const char* skip_ws(const char* p) {
    while (*p && isspace((unsigned char)*p)) ++p;
    return p;
}

static const char* parse_json_string(const char* p, char* out, size_t out_cap) {
    p = skip_ws(p);
    if (*p != '"') return NULL;
    ++p;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && *(p + 1) != '\0') {
            ++p;
        }
        if (n + 1 < out_cap) {
            out[n++] = *p;
        }
        ++p;
    }
    if (*p != '"') return NULL;
    out[n] = '\0';
    return p + 1;
}

static const char* skip_json_value(const char* p) {
    p = skip_ws(p);
    if (!*p) return p;
    if (*p == '"') {
        char tmp[16];
        return parse_json_string(p, tmp, sizeof(tmp));
    }
    if (*p == '{') {
        const char* start = p;
        int depth = 0;
        int in_str = 0;
        while (*p) {
            if (*p == '"' && (p == start || *(p - 1) != '\\')) in_str = !in_str;
            if (!in_str) {
                if (*p == '{') ++depth;
                else if (*p == '}') {
                    --depth;
                    if (depth == 0) return p + 1;
                }
            }
            ++p;
        }
        return p;
    }
    if (*p == '[') {
        const char* start = p;
        int depth = 0;
        int in_str = 0;
        while (*p) {
            if (*p == '"' && (p == start || *(p - 1) != '\\')) in_str = !in_str;
            if (!in_str) {
                if (*p == '[') ++depth;
                else if (*p == ']') {
                    --depth;
                    if (depth == 0) return p + 1;
                }
            }
            ++p;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
        ++p;
    }
    return p;
}

static char* read_entire_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || sz > 16 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

static float clamp_param_value(const synaps_dsp_param_info_t* info, float v) {
    if (!info) return v;
    if (info->max_val > info->min_val) {
        if (v < info->min_val) v = info->min_val;
        if (v > info->max_val) v = info->max_val;
    }
    return v;
}

static int apply_preset_to_instance(const synaps_dsp_api_t* api, synaps_dsp_instance_t* inst, const char* path, uint64_t* out_seed, int allow_seed) {
    char* raw = read_entire_file(path);
    if (!raw) {
        fprintf(stderr, "Preset-Datei nicht lesbar: %s\n", path);
        return -1;
    }

    const char* p = skip_ws(raw);
    if (*p != '{') {
        fprintf(stderr, "Ungueltiges Preset-JSON (kein Objekt): %s\n", path);
        free(raw);
        return -1;
    }
    ++p;

    uint32_t param_count = api->get_param_count(inst);

    while (*p) {
        p = skip_ws(p);
        if (*p == '}') break;
        if (*p == ',') {
            ++p;
            continue;
        }

        char key[SYNAPS_DSP_MAX_NAME_LEN];
        p = parse_json_string(p, key, sizeof(key));
        if (!p) {
            fprintf(stderr, "JSON-Parsefehler (Key) in %s\n", path);
            free(raw);
            return -1;
        }
        p = skip_ws(p);
        if (*p != ':') {
            fprintf(stderr, "JSON-Parsefehler (erwartet ':') in %s\n", path);
            free(raw);
            return -1;
        }
        ++p;
        p = skip_ws(p);

        if (strcmp(key, "seed") == 0 && allow_seed && out_seed) {
            char num_buf[64];
            size_t k = 0;
            while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p) && k + 1 < sizeof(num_buf)) {
                num_buf[k++] = *p++;
            }
            num_buf[k] = '\0';
            uint64_t s = 0;
            if (parse_u64(num_buf, &s) == 0) {
                *out_seed = s;
            }
        } else if (strcmp(key, "params") == 0 && *p == '{') {
            ++p;
            while (*p) {
                p = skip_ws(p);
                if (*p == '}') {
                    ++p;
                    break;
                }
                if (*p == ',') {
                    ++p;
                    continue;
                }
                char pid[SYNAPS_DSP_MAX_NAME_LEN];
                p = parse_json_string(p, pid, sizeof(pid));
                if (!p) {
                    fprintf(stderr, "JSON-Parsefehler in params von %s\n", path);
                    free(raw);
                    return -1;
                }
                p = skip_ws(p);
                if (*p != ':') {
                    fprintf(stderr, "JSON-Parsefehler in params (':') in %s\n", path);
                    free(raw);
                    return -1;
                }
                ++p;
                p = skip_ws(p);

                char val_buf[64];
                size_t k = 0;
                while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p) && k + 1 < sizeof(val_buf)) {
                    val_buf[k++] = *p++;
                }
                val_buf[k] = '\0';
                double dv = 0.0;
                if (parse_double(val_buf, &dv) == 0) {
                    for (uint32_t idx = 0; idx < param_count; ++idx) {
                        synaps_dsp_param_info_t info;
                        if (api->get_param_info(inst, idx, &info) == SYNAPS_DSP_OK &&
                            strcmp(info.id, pid) == 0) {
                            api->set_param(inst, idx, clamp_param_value(&info, (float)dv));
                            break;
                        }
                    }
                }
            }
        } else {
            p = skip_json_value(p);
        }
    }

    free(raw);
    return 0;
}

static int parse_args(int argc, char** argv, host_opts_t* opts) {
    memset(opts, 0, sizeof(*opts));
    opts->wav_path = "build/test_out.wav";
    opts->seed = 424242ULL;
    opts->duration_sec = 3.0;
    opts->sample_rate = 48000.0;
    opts->tone_hz = 0.0;
    opts->block_size = 256;
    opts->check_determinism = 1;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "--seed") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &opts->seed) != 0) {
                fprintf(stderr, "Ungueltiger --seed Wert\n");
                return -1;
            }
            opts->seed_explicit = 1;
        } else if (strcmp(a, "--chain") == 0 && i + 1 < argc) {
            opts->chain_so_path = argv[++i];
        } else if (strcmp(a, "--preset") == 0 && i + 1 < argc) {
            opts->preset_path = argv[++i];
        } else if (strcmp(a, "--chain-preset") == 0 && i + 1 < argc) {
            opts->chain_preset_path = argv[++i];
        } else if (strcmp(a, "--duration") == 0 && i + 1 < argc) {
            if (parse_double(argv[++i], &opts->duration_sec) != 0 || opts->duration_sec <= 0.0) {
                fprintf(stderr, "Ungueltiger --duration Wert\n");
                return -1;
            }
        } else if (strcmp(a, "--sr") == 0 && i + 1 < argc) {
            if (parse_double(argv[++i], &opts->sample_rate) != 0 || opts->sample_rate <= 0.0) {
                fprintf(stderr, "Ungueltiger --sr Wert\n");
                return -1;
            }
        } else if (strcmp(a, "--tone") == 0 && i + 1 < argc) {
            if (parse_double(argv[++i], &opts->tone_hz) != 0 || opts->tone_hz < 0.0) {
                fprintf(stderr, "Ungueltiger --tone Wert\n");
                return -1;
            }
        } else if (strcmp(a, "--block") == 0 && i + 1 < argc) {
            uint64_t b = 0;
            if (parse_u64(argv[++i], &b) != 0 || b == 0 || b > 65536u) {
                fprintf(stderr, "Ungueltiger --block Wert\n");
                return -1;
            }
            opts->block_size = (uint32_t)b;
        } else if (strcmp(a, "--no-preset-bias") == 0) {
            opts->no_preset_bias = 1;
        } else if (strcmp(a, "--no-det-check") == 0) {
            opts->check_determinism = 0;
        } else if (strcmp(a, "--param") == 0 && i + 1 < argc) {
            param_override_t po;
            if (parse_param_override(argv[++i], &po) != 0 || add_override(opts, po.id, po.value) != 0) {
                fprintf(stderr, "Ungueltiger --param Wert (erwartet id=zahl)\n");
                return -1;
            }
        } else if (a[0] == '-') {
            fprintf(stderr, "Unbekannte Option: %s\n", a);
            return -1;
        } else if (!opts->so_path) {
            opts->so_path = a;
        } else {
            opts->wav_path = a;
        }
    }

    if (!opts->so_path) {
        fprintf(stderr,
                "Usage: %s <libmod.so> [out.wav] [--chain <libmod2.so>] [--preset file.json] [--chain-preset file.json] [--seed N] [--duration SEC] [--sr HZ] [--tone HZ] [--block N] [--param id=val] [--no-preset-bias] [--no-det-check]\n",
                argv[0]);
        return -1;
    }

    return 0;
}

static int write_wav_f32(const char* path, const float* interleaved, uint32_t frames, uint32_t channels, uint32_t sr) {
    FILE* f = fopen(path, "wb");
    if (!f) return -1;

    uint32_t data_bytes = frames * channels * (uint32_t)sizeof(float);
    uint32_t byte_rate = sr * channels * (uint32_t)sizeof(float);
    uint16_t block_align = (uint16_t)(channels * (uint32_t)sizeof(float));
    uint32_t riff_size = 36u + data_bytes;
    uint16_t audio_format = 3;
    uint16_t bits_per_sample = 32;
    uint32_t fmt_size = 16;

    fwrite("RIFF", 1, 4, f);
    fwrite(&riff_size, 4, 1, f);
    fwrite("WAVE", 1, 4, f);

    fwrite("fmt ", 1, 4, f);
    fwrite(&fmt_size, 4, 1, f);
    fwrite(&audio_format, 2, 1, f);
    fwrite(&channels, 2, 1, f);
    fwrite(&sr, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits_per_sample, 2, 1, f);

    fwrite("data", 1, 4, f);
    fwrite(&data_bytes, 4, 1, f);
    fwrite(interleaved, sizeof(float), (size_t)frames * channels, f);

    fclose(f);
    return 0;
}

static int load_module(const char* path, double sr, uint32_t block_size, loaded_mod_t* out) {
    memset(out, 0, sizeof(*out));
    out->path = path;

    out->handle = dlopen(path, RTLD_NOW);
    if (!out->handle) {
        fprintf(stderr, "dlopen(%s) fehlgeschlagen: %s\n", path, dlerror());
        return -1;
    }

    get_api_fn get_api = (get_api_fn)dlsym(out->handle, "synaps_dsp_get_api");
    if (!get_api) {
        fprintf(stderr, "Symbol synaps_dsp_get_api fehlt in %s: %s\n", path, dlerror());
        dlclose(out->handle);
        out->handle = NULL;
        return -1;
    }

    out->api = get_api();
    if (!out->api || out->api->abi_major != SYNAPS_DSP_ABI_VERSION_MAJOR) {
        fprintf(stderr, "Inkompatible ABI-Version in %s: %u.%u\n",
                path,
                out->api ? out->api->abi_major : 0u,
                out->api ? out->api->abi_minor : 0u);
        dlclose(out->handle);
        out->handle = NULL;
        return -1;
    }

    if (out->api->create(sr, block_size, &out->inst) != SYNAPS_DSP_OK || !out->inst) {
        fprintf(stderr, "create() fehlgeschlagen fuer %s\n", path);
        dlclose(out->handle);
        out->handle = NULL;
        return -1;
    }

    out->api->get_io_spec(out->inst, &out->io);
    return 0;
}

static void unload_module(loaded_mod_t* m) {
    if (!m) return;
    if (m->inst && m->api && m->api->destroy) {
        m->api->destroy(m->inst);
        m->inst = NULL;
    }
    if (m->handle) {
        dlclose(m->handle);
        m->handle = NULL;
    }
}

static void apply_overrides(const loaded_mod_t* m, const host_opts_t* opts) {
    if (opts->no_preset_bias && opts->preset_path) {
        fprintf(stderr, "Preset-Schutz aktiv (--no-preset-bias): Overrides bei --preset uebersprungen\n");
        return;
    }
    uint32_t count = m->api->get_param_count(m->inst);
    for (uint32_t o = 0; o < opts->num_overrides; ++o) {
        for (uint32_t p = 0; p < count; ++p) {
            synaps_dsp_param_info_t info;
            if (m->api->get_param_info(m->inst, p, &info) == SYNAPS_DSP_OK &&
                strcmp(info.id, opts->overrides[o].id) == 0) {
                m->api->set_param(m->inst, p, clamp_param_value(&info, opts->overrides[o].value));
                break;
            }
        }
    }
}

static int run_pass(
    loaded_mod_t* m1,
    loaded_mod_t* m2,
    const host_opts_t* opts,
    uint32_t total_frames,
    run_stats_t* out_stats
) {
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->interleaved = (float*)malloc((size_t)total_frames * 2u * sizeof(float));
    if (!out_stats->interleaved) return -1;

    float* in_l = (float*)calloc(opts->block_size, sizeof(float));
    float* in_r = (float*)calloc(opts->block_size, sizeof(float));
    float* m1_l = (float*)malloc(opts->block_size * sizeof(float));
    float* m1_r = (float*)malloc(opts->block_size * sizeof(float));
    float* m2_l = (float*)malloc(opts->block_size * sizeof(float));
    float* m2_r = (float*)malloc(opts->block_size * sizeof(float));
    float* mod0 = (float*)calloc(opts->block_size, sizeof(float));
    float* mod1 = (float*)calloc(opts->block_size, sizeof(float));
    float* mod2 = (float*)calloc(opts->block_size, sizeof(float));
    float* mod3 = (float*)calloc(opts->block_size, sizeof(float));

    if (!in_l || !in_r || !m1_l || !m1_r || !m2_l || !m2_r || !mod0 || !mod1 || !mod2 || !mod3) {
        free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
        free(m2_r);
        free(m2_l);
        free(m1_r);
        free(m1_l);
        free(in_r);
        free(in_l);
        free(out_stats->interleaved);
        out_stats->interleaved = NULL;
        return -1;
    }

    const float* in_ptrs[2] = { in_l, in_r };
    float* m1_out_ptrs[2] = { m1_l, m1_r };
    const float* m1_to_m2_ptrs[2] = { m1_l, m1_r };
    float* m2_out_ptrs[2] = { m2_l, m2_r };
    const float* mod_ptrs[4] = { mod0, mod1, mod2, mod3 };

    if (m1->api->reset(m1->inst, opts->seed) != SYNAPS_DSP_OK) {
        free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
        free(m2_r);
        free(m2_l);
        free(m1_r);
        free(m1_l);
        free(in_r);
        free(in_l);
        free(out_stats->interleaved);
        out_stats->interleaved = NULL;
        return -1;
    }
    if (m2 && m2->api->reset(m2->inst, opts->seed) != SYNAPS_DSP_OK) {
        free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
        free(m2_r);
        free(m2_l);
        free(m1_r);
        free(m1_l);
        free(in_r);
        free(in_l);
        free(out_stats->interleaved);
        out_stats->interleaved = NULL;
        return -1;
    }

    uint32_t written = 0;
    while (written < total_frames) {
        uint32_t n = total_frames - written;
        if (n > opts->block_size) n = opts->block_size;

        for (uint32_t i = 0; i < n; ++i) {
            double t = (double)(written + i) / opts->sample_rate;
            mod0[i] = 0.5f * sinf((float)(2.0 * M_PI * 0.25 * t));

            if (opts->tone_hz > 0.0 && fmod(t, 1.0) < 0.2) {
                float env = (float)sin(M_PI * (fmod(t, 1.0) / 0.2));
                float s = 0.25f * env * sinf((float)(2.0 * M_PI * opts->tone_hz * t));
                in_l[i] = s;
                in_r[i] = s * 0.5f;
            } else {
                in_l[i] = 0.0f;
                in_r[i] = 0.0f;
            }
        }

        synaps_dsp_event_t ev;
        uint32_t num_ev = 0;
        if (written == 0) {
            ev.sample_offset = 0;
            ev.type = SYNAPS_DSP_EVENT_GATE;
            ev.channel = 0;
            ev.data1 = 0;
            ev.data2 = 0;
            ev.value = 1.0f;
            num_ev = 1;
        }

        synaps_dsp_process_ctx_t ctx1 = {
            .audio_in = (m1->io.audio_inputs > 0) ? in_ptrs : NULL,
            .audio_out = m1_out_ptrs,
            .mod_in = (m1->io.mod_inputs > 0) ? mod_ptrs : NULL,
            .mod_out = NULL,
            .events = (num_ev > 0) ? &ev : NULL,
            .num_events = num_ev,
            .num_frames = n,
            .sample_rate = opts->sample_rate
        };

        if (m1->api->process(m1->inst, &ctx1) != SYNAPS_DSP_OK) {
            fprintf(stderr, "process() Fehler in Modul 1 bei Frame %u\n", written);
            free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
            free(m2_r);
            free(m2_l);
            free(m1_r);
            free(m1_l);
            free(in_r);
            free(in_l);
            free(out_stats->interleaved);
            out_stats->interleaved = NULL;
            return -1;
        }

        float* final_l = m1_l;
        float* final_r = m1_r;

        if (m2) {
            synaps_dsp_process_ctx_t ctx2 = {
                .audio_in = (m2->io.audio_inputs > 0) ? m1_to_m2_ptrs : NULL,
                .audio_out = m2_out_ptrs,
                .mod_in = (m2->io.mod_inputs > 0) ? mod_ptrs : NULL,
                .mod_out = NULL,
                .events = NULL,
                .num_events = 0,
                .num_frames = n,
                .sample_rate = opts->sample_rate
            };

            if (m2->api->process(m2->inst, &ctx2) != SYNAPS_DSP_OK) {
                fprintf(stderr, "process() Fehler in Modul 2 bei Frame %u\n", written);
                free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
                free(m2_r);
                free(m2_l);
                free(m1_r);
                free(m1_l);
                free(in_r);
                free(in_l);
                free(out_stats->interleaved);
                out_stats->interleaved = NULL;
                return -1;
            }
            final_l = m2_l;
            final_r = m2_r;
        }

        for (uint32_t i = 0; i < n; ++i) {
            float l = final_l[i];
            float r = final_r[i];
            if (isnan(l) || isinf(l) || isnan(r) || isinf(r)) {
                ++out_stats->nan_count;
                l = 0.0f;
                r = 0.0f;
            }
            float al = fabsf(l);
            float ar = fabsf(r);
            if (al > out_stats->peak) out_stats->peak = al;
            if (ar > out_stats->peak) out_stats->peak = ar;

            out_stats->interleaved[(written + i) * 2u + 0u] = l;
            out_stats->interleaved[(written + i) * 2u + 1u] = r;
        }

        written += n;
    }

    out_stats->frames_written = written;
    free(mod3);
        free(mod2);
        free(mod1);
        free(mod0);
    free(m2_r);
    free(m2_l);
    free(m1_r);
    free(m1_l);
    free(in_r);
    free(in_l);
    return 0;
}

int main(int argc, char** argv) {
    host_opts_t opts;
    if (parse_args(argc, argv, &opts) != 0) {
        return 1;
    }

    loaded_mod_t m1;
    loaded_mod_t m2;
    memset(&m1, 0, sizeof(m1));
    memset(&m2, 0, sizeof(m2));

    if (load_module(opts.so_path, opts.sample_rate, opts.block_size, &m1) != 0) {
        return 1;
    }

    if (opts.chain_so_path) {
        if (load_module(opts.chain_so_path, opts.sample_rate, opts.block_size, &m2) != 0) {
            unload_module(&m1);
            return 1;
        }
    }

    if (opts.preset_path) {
        uint64_t preset_seed = opts.seed;
        if (apply_preset_to_instance(m1.api, m1.inst, opts.preset_path, &preset_seed, !opts.seed_explicit) != 0) {
            unload_module(&m2);
            unload_module(&m1);
            return 1;
        }
        if (!opts.seed_explicit) {
            opts.seed = preset_seed;
        }
    }

    if (m2.inst && opts.chain_preset_path) {
        if (apply_preset_to_instance(m2.api, m2.inst, opts.chain_preset_path, NULL, 0) != 0) {
            unload_module(&m2);
            unload_module(&m1);
            return 1;
        }
    }

    apply_overrides(&m1, &opts);
    if (m2.inst) {
        apply_overrides(&m2, &opts);
    }

    uint64_t raw_frames = (uint64_t)llround(opts.duration_sec * opts.sample_rate);
    if (raw_frames == 0ULL || raw_frames > 4000000000ULL) {
        fprintf(stderr, "Ungueltige Frame-Anzahl\n");
        unload_module(&m2);
        unload_module(&m1);
        return 1;
    }
    uint32_t total_frames = (uint32_t)raw_frames;

    if (m2.inst) {
        printf("Kette: [%s] (%u/%u Audio) -> [%s] (%u/%u Audio) | Seed: %llu | Dauer: %.2fs\n",
               m1.path, m1.io.audio_inputs, m1.io.audio_outputs,
               m2.path, m2.io.audio_inputs, m2.io.audio_outputs,
               (unsigned long long)opts.seed, opts.duration_sec);
    } else {
        printf("Geladen: ABI %u.%u | Audio In/Out: %u/%u | Mod In/Out: %u/%u | Params: %u | Seed: %llu | Dauer: %.2fs\n",
               m1.api->abi_major, m1.api->abi_minor,
               m1.io.audio_inputs, m1.io.audio_outputs,
               m1.io.mod_inputs, m1.io.mod_outputs,
               m1.api->get_param_count(m1.inst),
               (unsigned long long)opts.seed,
               opts.duration_sec);
    }

    run_stats_t run1;
    if (run_pass(&m1, m2.inst ? &m2 : NULL, &opts, total_frames, &run1) != 0) {
        unload_module(&m2);
        unload_module(&m1);
        return 1;
    }

    int det_ok = 1;
    double max_diff = 0.0;
    uint32_t diff_samples = 0;

    if (opts.check_determinism) {
        run_stats_t run2;
        if (run_pass(&m1, m2.inst ? &m2 : NULL, &opts, total_frames, &run2) != 0) {
            free(run1.interleaved);
            unload_module(&m2);
            unload_module(&m1);
            return 1;
        }

        size_t total_floats = (size_t)total_frames * 2u;
        for (size_t i = 0; i < total_floats; ++i) {
            double d = fabs((double)run1.interleaved[i] - (double)run2.interleaved[i]);
            if (d > max_diff) max_diff = d;
            if (d != 0.0) {
                if (diff_samples < 10u) {
                    fprintf(stderr, "  diff[%u] idx=%zu frame=%zu ch=%c r1=%.8g r2=%.8g d=%.3e\n",
                            diff_samples, i, i / 2u, (i % 2u) ? 'R' : 'L',
                            (double)run1.interleaved[i], (double)run2.interleaved[i], d);
                }
                ++diff_samples;
                det_ok = 0;
            }
        }

        printf("Determinismus-Check: %s | MaxDiff: %.2e | Abweichende Samples: %u\n",
               det_ok ? "OK (bit-identisch)" : "FEHLER",
               max_diff,
               diff_samples);

        free(run2.interleaved);
    }

    printf("Fertig: %u Frames | NaN/Inf: %u | Peak: %.4f\n",
           run1.frames_written, run1.nan_count, run1.peak);

    if (write_wav_f32(opts.wav_path, run1.interleaved, run1.frames_written, 2u, (uint32_t)opts.sample_rate) == 0) {
        printf("WAV geschrieben: %s\n", opts.wav_path);
    }

    free(run1.interleaved);
    unload_module(&m2);
    unload_module(&m1);

    if (run1.nan_count > 0) return 2;
    if (!det_ok) return 3;
    return 0;
}
