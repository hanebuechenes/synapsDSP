#ifndef SYNAPS_DSP_H
#define SYNAPS_DSP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYNAPS_DSP_ABI_VERSION_MAJOR 1u
#define SYNAPS_DSP_ABI_VERSION_MINOR 0u

#define SYNAPS_DSP_MAX_NAME_LEN 64
#define SYNAPS_DSP_MAX_UNIT_LEN 16
#define SYNAPS_DSP_MAX_GROUP_LEN 64

typedef struct synaps_dsp_instance synaps_dsp_instance_t;

typedef enum synaps_dsp_status {
    SYNAPS_DSP_OK = 0,
    SYNAPS_DSP_ERR_INVALID_ARG = -1,
    SYNAPS_DSP_ERR_ALLOC = -2,
    SYNAPS_DSP_ERR_UNSUPPORTED = -3
} synaps_dsp_status_t;

typedef enum synaps_dsp_param_curve {
    SYNAPS_DSP_CURVE_LINEAR = 0,
    SYNAPS_DSP_CURVE_LOG = 1,
    SYNAPS_DSP_CURVE_EXP = 2
} synaps_dsp_param_curve_t;

typedef enum synaps_dsp_param_flags {
    SYNAPS_DSP_PARAM_NONE = 0,
    SYNAPS_DSP_PARAM_READONLY = 1u << 0,
    SYNAPS_DSP_PARAM_INTEGER = 1u << 1,
    SYNAPS_DSP_PARAM_TRIGGER = 1u << 2
} synaps_dsp_param_flags_t;

typedef struct synaps_dsp_param_info {
    uint32_t index;
    char id[SYNAPS_DSP_MAX_NAME_LEN];
    char name[SYNAPS_DSP_MAX_NAME_LEN];
    char unit[SYNAPS_DSP_MAX_UNIT_LEN];
    char group[SYNAPS_DSP_MAX_GROUP_LEN];
    float min_val;
    float max_val;
    float default_val;
    float step_val;
    uint32_t curve;
    uint32_t flags;
} synaps_dsp_param_info_t;

typedef enum synaps_dsp_event_type {
    SYNAPS_DSP_EVENT_NOTE_ON = 1,
    SYNAPS_DSP_EVENT_NOTE_OFF = 2,
    SYNAPS_DSP_EVENT_GATE = 3,
    SYNAPS_DSP_EVENT_PITCH_CV = 4,
    SYNAPS_DSP_EVENT_CC = 5
} synaps_dsp_event_type_t;

typedef struct synaps_dsp_event {
    uint32_t sample_offset;
    uint32_t type;
    int32_t channel;
    int32_t data1;
    int32_t data2;
    float value;
} synaps_dsp_event_t;

typedef struct synaps_dsp_io_spec {
    uint32_t audio_inputs;
    uint32_t audio_outputs;
    uint32_t mod_inputs;
    uint32_t mod_outputs;
    uint32_t max_block_size;
} synaps_dsp_io_spec_t;

typedef struct synaps_dsp_process_ctx {
    const float* const* audio_in;
    float* const* audio_out;
    const float* const* mod_in;
    float* const* mod_out;
    const synaps_dsp_event_t* events;
    uint32_t num_events;
    uint32_t num_frames;
    double sample_rate;
} synaps_dsp_process_ctx_t;

typedef synaps_dsp_status_t (*synaps_dsp_create_fn)(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t** out_instance
);
typedef void (*synaps_dsp_destroy_fn)(synaps_dsp_instance_t* instance);
typedef synaps_dsp_status_t (*synaps_dsp_reset_fn)(
    synaps_dsp_instance_t* instance,
    uint64_t seed
);
typedef synaps_dsp_status_t (*synaps_dsp_set_sample_rate_fn)(
    synaps_dsp_instance_t* instance,
    double sample_rate,
    uint32_t max_block_size
);
typedef void (*synaps_dsp_get_io_spec_fn)(
    const synaps_dsp_instance_t* instance,
    synaps_dsp_io_spec_t* out_spec
);
typedef uint32_t (*synaps_dsp_get_param_count_fn)(const synaps_dsp_instance_t* instance);
typedef synaps_dsp_status_t (*synaps_dsp_get_param_info_fn)(
    const synaps_dsp_instance_t* instance,
    uint32_t index,
    synaps_dsp_param_info_t* out_info
);
typedef synaps_dsp_status_t (*synaps_dsp_set_param_fn)(
    synaps_dsp_instance_t* instance,
    uint32_t index,
    float value
);
typedef float (*synaps_dsp_get_param_fn)(
    const synaps_dsp_instance_t* instance,
    uint32_t index
);
typedef synaps_dsp_status_t (*synaps_dsp_process_fn)(
    synaps_dsp_instance_t* instance,
    const synaps_dsp_process_ctx_t* ctx
);

typedef struct synaps_dsp_api {
    uint32_t abi_major;
    uint32_t abi_minor;
    synaps_dsp_create_fn create;
    synaps_dsp_destroy_fn destroy;
    synaps_dsp_reset_fn reset;
    synaps_dsp_set_sample_rate_fn set_sample_rate;
    synaps_dsp_get_io_spec_fn get_io_spec;
    synaps_dsp_get_param_count_fn get_param_count;
    synaps_dsp_get_param_info_fn get_param_info;
    synaps_dsp_set_param_fn set_param;
    synaps_dsp_get_param_fn get_param;
    synaps_dsp_process_fn process;
} synaps_dsp_api_t;

#if defined(_WIN32)
  #define SYNAPS_DSP_EXPORT __declspec(dllexport)
#else
  #define SYNAPS_DSP_EXPORT __attribute__((visibility("default")))
#endif

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void);

#ifdef __cplusplus
}
#endif

#endif /* SYNAPS_DSP_H */
