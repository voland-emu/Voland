/**
 * What an audio renderer client sends and gets back: the parameters of
 * OpenAudioRenderer and the sections of RequestUpdate (DESIGN.md §12, item
 * 10; layout from libnx's audren.h and switchbrew, "Audio services").
 *
 * An update is one input buffer and one output buffer, each a header and then
 * these sections, with one entry per configured object:
 *   in:  behavior, memory pools, channels, voices, effects, splitters, mixes,
 *        sinks, performance
 *   out: memory pools, voices, effects, sinks, performance, behavior
 * The header gives each section's size, splitters excepted.
 *
 * Revisions. A client states the revision it was built for. Voland takes
 * REV1 to REV4, which have the layout below; libnx asks for REV4 on every
 * firmware since 4.0. Later ones change it and are for a later change.
 */
#ifndef SWITCH_HLE_SERVICES_AUDIO_AUDREN_WIRE_H
#define SWITCH_HLE_SERVICES_AUDIO_AUDREN_WIRE_H

#include <stdint.h>

#define AUDREN_REVISION_MAGIC 0x30564552u /* "REV0"; REVn adds n << 24 */
#define AUDREN_REVISION_SHIFT 24u
#define AUDREN_REVISION_MAX 4u

#define AUDREN_WIRE_MIX_BUFFERS 24u /* columns of every gain table */
#define AUDREN_WIRE_BIQUADS 2u
#define AUDREN_WIRE_WAVE_BUFFERS 4u
#define AUDREN_WIRE_VOICE_CHANNELS 6u
#define AUDREN_WIRE_DEVICE_NAME_BYTES 0x100u

#define AUDREN_FINAL_MIX_ID 0u
#define AUDREN_UNUSED_MIX_ID 0x7FFFFFFFu
#define AUDREN_UNUSED_SPLITTER_ID 0xFFFFFFFFu

typedef struct Audren_Parameter {
  uint32_t sample_rate;  /* 32000 or 48000 */
  uint32_t sample_count; /* 160 or 240: 5 ms */
  uint32_t mix_buffer_count;
  uint32_t submix_count; /* the final mix not counted */
  uint32_t voice_count;
  uint32_t sink_count;
  uint32_t effect_count;
  uint32_t performance_frame_count;
  uint8_t voice_drop_enabled;
  uint8_t padding[3];
  uint32_t splitter_count;
  uint32_t splitter_send_channel_count;
  uint32_t execution_mode; /* 0: automatic */
  uint32_t revision;
} Audren_Parameter;
_Static_assert(sizeof(Audren_Parameter) == 0x34, "wire format");

typedef struct Audren_Update_Header {
  uint32_t revision;
  uint32_t behavior_size;
  uint32_t memory_pools_size;
  uint32_t voices_size;
  uint32_t channels_size;
  uint32_t effects_size;
  uint32_t mixes_size;
  uint32_t sinks_size;
  uint32_t performance_size;
  uint32_t reserved[6];
  uint32_t total_size;
} Audren_Update_Header;
_Static_assert(sizeof(Audren_Update_Header) == 0x40, "wire format");

typedef struct Audren_Behavior_In {
  uint32_t revision;
  uint32_t padding;
  uint64_t flags;
} Audren_Behavior_In;
_Static_assert(sizeof(Audren_Behavior_In) == 0x10, "wire format");

typedef enum Audren_Pool_State {
  AUDREN_POOL_INVALID = 0, /* in a reply: no change */
  AUDREN_POOL_NEW,
  AUDREN_POOL_REQUEST_DETACH,
  AUDREN_POOL_DETACHED,
  AUDREN_POOL_REQUEST_ATTACH,
  AUDREN_POOL_ATTACHED,
  AUDREN_POOL_RELEASED,
} Audren_Pool_State;

typedef struct Audren_Pool_In {
  uint64_t address;
  uint64_t size;
  uint32_t state;
  uint32_t padding[3];
} Audren_Pool_In;
_Static_assert(sizeof(Audren_Pool_In) == 0x20, "wire format");

typedef struct Audren_Channel_In {
  uint32_t id;
  float mix[AUDREN_WIRE_MIX_BUFFERS];
  uint8_t in_use;
  uint8_t padding[11];
} Audren_Channel_In;
_Static_assert(sizeof(Audren_Channel_In) == 0x70, "wire format");

typedef struct Audren_Biquad_In {
  uint8_t enabled;
  uint8_t padding;
  int16_t numerator[3];
  int16_t denominator[2];
} Audren_Biquad_In;

typedef struct Audren_Wave_Buffer_In {
  uint64_t address;
  uint64_t size;
  int32_t start_sample;
  int32_t end_sample; /* one past the last */
  uint8_t looping;
  uint8_t end_of_stream;
  uint8_t sent; /* 0: new in this update */
  uint8_t padding[5];
  uint64_t context_address; /* ADPCM: header and history to start from */
  uint64_t context_size;
  uint64_t padding2;
} Audren_Wave_Buffer_In;
_Static_assert(sizeof(Audren_Wave_Buffer_In) == 0x38, "wire format");

typedef enum Audren_Play_State {
  AUDREN_PLAY_STARTED = 0,
  AUDREN_PLAY_STOPPED,
  AUDREN_PLAY_PAUSED,
} Audren_Play_State;

typedef enum Audren_Sample_Format {
  AUDREN_FORMAT_INT16 = 2,
  AUDREN_FORMAT_ADPCM = 6,
} Audren_Sample_Format;

typedef struct Audren_Voice_In {
  uint32_t id;
  uint32_t node_id;
  uint8_t is_new;
  uint8_t in_use;
  uint8_t play_state;
  uint8_t sample_format;
  uint32_t sample_rate;
  uint32_t priority;
  uint32_t sorting_order;
  uint32_t channel_count;
  float pitch;
  float volume;
  Audren_Biquad_In biquads[AUDREN_WIRE_BIQUADS];
  uint32_t wave_buffer_count;
  uint16_t wave_buffer_head;
  uint16_t padding1;
  uint32_t padding2;
  uint64_t parameters_address; /* ADPCM: 16 coefficients */
  uint64_t parameters_size;
  uint32_t mix_id;
  uint32_t splitter_id;
  Audren_Wave_Buffer_In wave_buffers[AUDREN_WIRE_WAVE_BUFFERS];
  uint32_t channel_ids[AUDREN_WIRE_VOICE_CHANNELS];
  uint8_t padding3[24];
} Audren_Voice_In;
_Static_assert(sizeof(Audren_Voice_In) == 0x170, "wire format");

typedef struct Audren_Mix_In {
  float volume;
  uint32_t sample_rate;
  uint32_t buffer_count;
  uint8_t in_use;
  uint8_t padding1[3];
  uint32_t mix_id;
  uint32_t effect_count;
  uint32_t node_id;
  uint32_t padding2[2];
  float mix[AUDREN_WIRE_MIX_BUFFERS][AUDREN_WIRE_MIX_BUFFERS]; /* [from][to] */
  uint32_t destination_mix_id;
  uint32_t destination_splitter_id;
  uint32_t padding3;
} Audren_Mix_In;
_Static_assert(sizeof(Audren_Mix_In) == 0x930, "wire format");

typedef enum Audren_Sink_Type {
  AUDREN_SINK_INVALID = 0,
  AUDREN_SINK_DEVICE,
  AUDREN_SINK_CIRCULAR_BUFFER,
} Audren_Sink_Type;

typedef struct Audren_Sink_In {
  uint8_t type;
  uint8_t in_use;
  uint8_t padding1[2];
  uint32_t node_id;
  uint64_t padding2[3];
  /* A device sink; a circular buffer sink uses the bytes differently. */
  char device_name[AUDREN_WIRE_DEVICE_NAME_BYTES];
  uint32_t input_count;
  uint8_t inputs[AUDREN_WIRE_VOICE_CHANNELS]; /* final mix buffers, by channel */
  uint8_t padding3;
  uint8_t downmix_enabled;
  uint8_t downmix_coefficients[16];
  uint8_t padding4[4];
} Audren_Sink_In;
_Static_assert(sizeof(Audren_Sink_In) == 0x140, "wire format");

#define AUDREN_WIRE_PERFORMANCE_IN_BYTES 0x10u

typedef struct Audren_Pool_Out {
  uint32_t state;
  uint32_t padding[3];
} Audren_Pool_Out;

typedef struct Audren_Voice_Out {
  uint64_t played_samples; /* of the voice's own rate */
  uint32_t wave_buffers_consumed;
  uint32_t dropped; /* always 0 */
} Audren_Voice_Out;

typedef struct Audren_Sink_Out {
  uint32_t last_written_offset;
  uint32_t padding[7];
} Audren_Sink_Out;

/* All zero in Voland's replies. */
#define AUDREN_WIRE_EFFECT_OUT_BYTES 0x10u
#define AUDREN_WIRE_PERFORMANCE_OUT_BYTES 0x10u
#define AUDREN_WIRE_BEHAVIOR_OUT_BYTES 0xB0u /* error reports */

_Static_assert(sizeof(Audren_Pool_Out) == 0x10, "wire format");
_Static_assert(sizeof(Audren_Voice_Out) == 0x10, "wire format");
_Static_assert(sizeof(Audren_Sink_Out) == 0x20, "wire format");

#endif /* SWITCH_HLE_SERVICES_AUDIO_AUDREN_WIRE_H */
