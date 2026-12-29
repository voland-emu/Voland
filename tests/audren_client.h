/**
 * An audio renderer client: a small configuration and its update, laid out as
 * libnx's audrv does it. The structures are audren_wire.h's; audio_renderer_test
 * holds them against libnx's offsets.
 */
#ifndef VOLAND_TESTS_AUDREN_CLIENT_H
#define VOLAND_TESTS_AUDREN_CLIENT_H

#include "hle/services/audio/audio_renderer.h"
#include "libnx_client.h"

#define VOICES 4u
#define MIXES 4u
#define SINKS 2u
#define POOLS (4u * VOICES)
#define REV4 0x34564552u
#define NO_MIX 0x7FFFFFFFu
#define NO_SPLITTER 0xFFFFFFFFu

#define UPDATE_GVA (g_scratch + 0x0000u)
#define REPLY_GVA (g_scratch + 0x8000u)
#define SAMPLES_GVA (g_scratch + 0x10000u)

typedef struct Client_Update {
  Audren_Update_Header header;
  Audren_Behavior_In behavior;
  Audren_Pool_In pools[POOLS];
  Audren_Channel_In channels[VOICES];
  Audren_Voice_In voices[VOICES];
  Audren_Mix_In mixes[MIXES];
  Audren_Sink_In sinks[SINKS];
  uint8_t performance[16];
} Client_Update;

typedef struct Client_Reply {
  Audren_Update_Header header;
  Audren_Pool_Out pools[POOLS];
  Audren_Voice_Out voices[VOICES];
  Audren_Sink_Out sinks[SINKS];
  uint8_t performance[16];
  uint8_t behavior[0xB0];
} Client_Reply;

static Client_Update g_update;
static Client_Reply g_reply;

static inline Audren_Parameter client_config(uint32_t rate) {
  return (Audren_Parameter){.sample_rate = rate, .sample_count = rate / 200, .mix_buffer_count = 8,
                            .submix_count = MIXES - 1, .voice_count = VOICES, .sink_count = SINKS,
                            .revision = REV4};
}

/* A stereo final mix and a stereo sink on it; no voice. */
static inline void client_reset(void) {
  memset(&g_update, 0, sizeof g_update);
  g_update.header = (Audren_Update_Header){
      .revision = REV4,
      .behavior_size = sizeof g_update.behavior,
      .memory_pools_size = sizeof g_update.pools,
      .voices_size = sizeof g_update.voices,
      .channels_size = sizeof g_update.channels,
      .mixes_size = sizeof g_update.mixes,
      .sinks_size = sizeof g_update.sinks,
      .performance_size = sizeof g_update.performance,
      .total_size = sizeof g_update};
  g_update.behavior.revision = REV4;
  for (uint32_t i = 0; i < POOLS; i++) g_update.pools[i].state = 6; /* released */
  for (uint32_t i = 0; i < VOICES; i++) g_update.channels[i].id = i;
  g_update.mixes[0] = (Audren_Mix_In){.volume = 1.0f, .buffer_count = 2, .in_use = 1,
                                      .destination_mix_id = NO_MIX,
                                      .destination_splitter_id = NO_SPLITTER};
  g_update.sinks[0] = (Audren_Sink_In){.type = 1, .in_use = 1, .device_name = "MainAudioOut",
                                       .input_count = 2, .inputs = {0, 1}};
}

/* A started voice into the final mix: channel c, with gain 1, to buffer c. */
static inline Audren_Voice_In *client_voice(uint32_t id, uint32_t channels, uint32_t rate) {
  Audren_Voice_In *voice = &g_update.voices[id];
  memset(voice, 0, sizeof *voice);
  voice->id = id;
  voice->is_new = 1;
  voice->in_use = 1;
  voice->sample_format = 2;
  voice->sample_rate = rate;
  voice->channel_count = channels;
  voice->pitch = 1.0f;
  voice->volume = 1.0f;
  voice->splitter_id = NO_SPLITTER;
  for (uint32_t i = 0; i < 4; i++) voice->wave_buffers[i].sent = 1;
  for (uint32_t c = 0; c < channels; c++) {
    Audren_Channel_In *channel = &g_update.channels[id + c];
    memset(channel->mix, 0, sizeof channel->mix);
    channel->in_use = 1;
    channel->mix[c] = 1.0f;
    voice->channel_ids[c] = id + c;
  }
  return voice;
}

/* Samples `start` to `end` at `offset` bytes, to be sent with the next
 * update. */
static inline Audren_Wave_Buffer_In *client_wave_buffer(Audren_Voice_In *voice, uint32_t slot,
                                                        uint64_t offset, int32_t start,
                                                        int32_t end) {
  Audren_Wave_Buffer_In *buffer = &voice->wave_buffers[slot];
  *buffer = (Audren_Wave_Buffer_In){.address = SAMPLES_GVA + offset,
                                    .size = (uint64_t)end * voice->channel_count * 2u,
                                    .start_sample = start, .end_sample = end};
  return buffer;
}

/* What audrvUpdate does once an update went through. */
static inline void client_sent(void) {
  read_guest(REPLY_GVA, &g_reply, sizeof g_reply);
  for (uint32_t i = 0; i < VOICES; i++) {
    g_update.voices[i].is_new = 0;
    for (uint32_t k = 0; k < 4; k++) g_update.voices[i].wave_buffers[k].sent = 1;
  }
}

/* Mono sample i is i + 1. */
static inline void client_write_ramp(void) {
  static int16_t samples[8192];
  for (uint32_t i = 0; i < 8192; i++) samples[i] = (int16_t)(i + 1);
  write_guest(SAMPLES_GVA, samples, sizeof samples);
}

#endif /* VOLAND_TESTS_AUDREN_CLIENT_H */
