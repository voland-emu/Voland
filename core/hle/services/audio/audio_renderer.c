#include "hle/services/audio/audio_renderer.h"

#include <string.h>

#include "common/log.h"
#include "hle/services/audio/audio_result.h"

#define RATE_32_KHZ 32000u
#define RATE_48_KHZ 48000u
#define POOLS_PER_VOICE 4u
#define NO_BUFFER UINT32_MAX
#define SAMPLE_BYTES ((uint64_t)sizeof(int16_t))
/* Input samples read at a time, and the largest step (Q15 input samples per
 * result) for which that many make at least one result. */
#define CHUNK_SAMPLES 1024u
#define MAX_STEP ((uint32_t)(CHUNK_SAMPLES / 2u) << 15)

typedef enum Deviation {
  DEVIATION_EFFECT = 0,
  DEVIATION_SPLITTER,
  DEVIATION_FORMAT,
  DEVIATION_CYCLE,
  DEVIATION_CIRCULAR_SINK,
  DEVIATION_READ,
  DEVIATION_WAVE_BUFFER,
} Deviation;

static void log_once(Audio_Renderer *renderer, Deviation deviation, const char *what) {
  const uint32_t bit = 1u << deviation;
  if (renderer->logged & bit) return;
  renderer->logged |= bit;
  log_warn("[audren] %s; logged once", what);
}

/* ------------------------------------------------------------------ */
/* Configuration.                                                      */
/* ------------------------------------------------------------------ */

HLE_Service_Result audio_renderer_check(const Audren_Parameter *config) {
  const uint32_t revision = (config->revision - AUDREN_REVISION_MAGIC) >> AUDREN_REVISION_SHIFT;
  const bool is_revision =
      config->revision == AUDREN_REVISION_MAGIC + (revision << AUDREN_REVISION_SHIFT);
  if (!is_revision || revision == 0 || revision > AUDREN_REVISION_MAX ||
      config->execution_mode != 0) {
    log_warn("[audren] revision 0x%08x, execution mode %u: not supported", config->revision,
             config->execution_mode);
    return AUDIO_RESULT_NOT_SUPPORTED;
  }
  if ((config->sample_rate != RATE_32_KHZ && config->sample_rate != RATE_48_KHZ) ||
      config->sample_count != config->sample_rate / AUDIO_TICK_HZ) {
    return AUDIO_RESULT_INVALID_SAMPLE_RATE;
  }
  if (config->voice_count == 0 || config->voice_count > AUDIO_RENDERER_MAX_VOICES ||
      config->mix_buffer_count == 0 ||
      config->mix_buffer_count > AUDIO_RENDERER_MAX_MIX_BUFFERS || config->sink_count == 0 ||
      config->sink_count > AUDIO_RENDERER_MAX_SINKS ||
      config->submix_count >= AUDIO_RENDERER_MAX_MIXES ||
      config->effect_count > AUDIO_RENDERER_MAX_EFFECTS) {
    log_warn("[audren] %u voices, %u mix buffers, %u submixes, %u sinks, %u effects: refused",
             config->voice_count, config->mix_buffer_count, config->submix_count,
             config->sink_count, config->effect_count);
    return AUDIO_RESULT_OUT_OF_RESOURCE;
  }
  return HLE_RESULT_SUCCESS;
}

void audio_renderer_init(Audio_Renderer *renderer, const Audren_Parameter *config) {
  memset(renderer, 0, sizeof(*renderer));
  renderer->config = *config;
}

static uint32_t pool_count(const Audren_Parameter *config) {
  return POOLS_PER_VOICE * config->voice_count + config->effect_count;
}

static uint32_t mix_count(const Audren_Parameter *config) { return config->submix_count + 1u; }

/* ------------------------------------------------------------------ */
/* Updates: where things are.                                          */
/* ------------------------------------------------------------------ */

typedef struct Update {
  const IPC_Request *req;
  const IPC_Buffer *in;
  /* Offsets of the sections. */
  uint64_t pools, channels, voices, mixes, sinks;
  bool has_effects;
} Update;

static HLE_Service_Result read_entry(const Update *update, uint64_t section, uint32_t index,
                                     void *out, uint32_t size) {
  return ipc_buffer_read(update->req, update->in, section + (uint64_t)index * size, out, size);
}

static HLE_Service_Result find_sections(const Audio_Renderer *renderer, Update *update) {
  const Audren_Parameter *config = &renderer->config;
  Audren_Update_Header header;
  const HLE_Service_Result result =
      ipc_buffer_read(update->req, update->in, 0, &header, sizeof header);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (header.revision != config->revision || header.behavior_size != sizeof(Audren_Behavior_In) ||
      header.memory_pools_size != pool_count(config) * sizeof(Audren_Pool_In) ||
      header.channels_size != config->voice_count * sizeof(Audren_Channel_In) ||
      header.voices_size != config->voice_count * sizeof(Audren_Voice_In) ||
      header.mixes_size != mix_count(config) * sizeof(Audren_Mix_In) ||
      header.sinks_size != config->sink_count * sizeof(Audren_Sink_In)) {
    return AUDIO_RESULT_INVALID_UPDATE_INFO;
  }
  update->pools = sizeof header + header.behavior_size;
  update->channels = update->pools + header.memory_pools_size;
  update->voices = update->channels + header.channels_size;
  /* What the total has beyond the named sections is the splitters'. */
  const uint64_t effects_end = update->voices + header.voices_size + header.effects_size;
  const uint64_t after =
      (uint64_t)header.mixes_size + header.sinks_size + header.performance_size;
  if (header.total_size > update->in->size || header.total_size < effects_end + after) {
    return AUDIO_RESULT_INVALID_UPDATE_INFO;
  }
  update->mixes = header.total_size - after;
  update->sinks = update->mixes + header.mixes_size;
  update->has_effects = header.effects_size != 0;
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Updates: the check, which changes nothing.                          */
/* ------------------------------------------------------------------ */

static bool is_new_id(bool *seen, uint32_t id, uint32_t count) {
  if (id >= count || seen[id]) return false;
  seen[id] = true;
  return true;
}

static HLE_Service_Result check_channels(const Audren_Parameter *config, const Update *update) {
  bool seen[AUDIO_RENDERER_MAX_VOICES] = {false};
  for (uint32_t i = 0; i < config->voice_count; i++) {
    Audren_Channel_In channel;
    const HLE_Service_Result result =
        read_entry(update, update->channels, i, &channel, sizeof channel);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (channel.in_use && !is_new_id(seen, channel.id, config->voice_count)) {
      return AUDIO_RESULT_INVALID_UPDATE_INFO;
    }
  }
  return HLE_RESULT_SUCCESS;
}

static bool is_valid_voice(const Audren_Parameter *config, const Audren_Voice_In *voice) {
  if (voice->channel_count == 0 || voice->channel_count > AUDREN_WIRE_VOICE_CHANNELS) return false;
  for (uint32_t i = 0; i < voice->channel_count; i++) {
    if (voice->channel_ids[i] >= config->voice_count) return false;
  }
  return voice->mix_id == AUDREN_UNUSED_MIX_ID || voice->mix_id < mix_count(config);
}

static HLE_Service_Result check_voices(const Audren_Parameter *config, const Update *update) {
  bool seen[AUDIO_RENDERER_MAX_VOICES] = {false};
  for (uint32_t i = 0; i < config->voice_count; i++) {
    Audren_Voice_In voice;
    const HLE_Service_Result result = read_entry(update, update->voices, i, &voice, sizeof voice);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (voice.in_use && (!is_new_id(seen, voice.id, config->voice_count) ||
                         !is_valid_voice(config, &voice))) {
      return AUDIO_RESULT_INVALID_UPDATE_INFO;
    }
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result check_mixes(const Audren_Parameter *config, const Update *update) {
  bool seen[AUDIO_RENDERER_MAX_MIXES] = {false};
  uint64_t buffers = 0;
  for (uint32_t i = 0; i < mix_count(config); i++) {
    Audren_Mix_In mix;
    const HLE_Service_Result result = read_entry(update, update->mixes, i, &mix, sizeof mix);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (!mix.in_use) continue;
    const bool has_destination = mix.destination_mix_id != AUDREN_UNUSED_MIX_ID;
    if (!is_new_id(seen, mix.mix_id, mix_count(config)) ||
        mix.buffer_count > AUDREN_WIRE_MIX_BUFFERS ||
        (has_destination && mix.destination_mix_id >= mix_count(config))) {
      return AUDIO_RESULT_INVALID_UPDATE_INFO;
    }
    buffers += mix.buffer_count;
  }
  return buffers <= config->mix_buffer_count ? HLE_RESULT_SUCCESS
                                             : AUDIO_RESULT_INVALID_UPDATE_INFO;
}

static HLE_Service_Result check_sinks(const Audren_Parameter *config, const Update *update) {
  for (uint32_t i = 0; i < config->sink_count; i++) {
    Audren_Sink_In sink;
    const HLE_Service_Result result = read_entry(update, update->sinks, i, &sink, sizeof sink);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (sink.in_use && sink.type == AUDREN_SINK_DEVICE &&
        (sink.input_count == 0 || sink.input_count > AUDREN_WIRE_VOICE_CHANNELS)) {
      return AUDIO_RESULT_INVALID_UPDATE_INFO;
    }
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result check_update(const Audio_Renderer *renderer, const Update *update) {
  const Audren_Parameter *config = &renderer->config;
  /* The pools' own fields are free; they only have to be there. */
  uint8_t last;
  const uint64_t pools_end =
      update->pools + (uint64_t)pool_count(config) * sizeof(Audren_Pool_In);
  HLE_Service_Result result = ipc_buffer_read(update->req, update->in, pools_end - 1u, &last, 1);
  if (result == HLE_RESULT_SUCCESS) result = check_channels(config, update);
  if (result == HLE_RESULT_SUCCESS) result = check_voices(config, update);
  if (result == HLE_RESULT_SUCCESS) result = check_mixes(config, update);
  if (result == HLE_RESULT_SUCCESS) result = check_sinks(config, update);
  return result;
}

/* ------------------------------------------------------------------ */
/* Updates: the change.                                                */
/* ------------------------------------------------------------------ */

static HLE_Service_Result take_channels(Audio_Renderer *renderer, const Update *update) {
  memset(renderer->channels, 0, sizeof renderer->channels);
  for (uint32_t i = 0; i < renderer->config.voice_count; i++) {
    Audren_Channel_In channel;
    const HLE_Service_Result result =
        read_entry(update, update->channels, i, &channel, sizeof channel);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (!channel.in_use) continue;
    int32_t *gains = renderer->channels[channel.id].gains;
    for (uint32_t b = 0; b < AUDREN_WIRE_MIX_BUFFERS; b++) {
      gains[b] = audio_gain_from_float(channel.mix[b]);
    }
  }
  return HLE_RESULT_SUCCESS;
}

/* The wave buffer being played is done. */
static void consume(Audio_Renderer_Voice *voice) {
  voice->wave_buffers[voice->current].queued = false;
  voice->current = (voice->current + 1u) % AUDREN_WIRE_WAVE_BUFFERS;
  voice->position = 0;
  voice->consumed++;
}

static void take_voice(Audio_Renderer *renderer, const Update *update, const Audren_Voice_In *in) {
  Audio_Renderer_Voice *voice = &renderer->voices[in->id];
  if (in->is_new || !voice->wire.in_use) {
    memset(voice, 0, sizeof(*voice));
    voice->current = in->wave_buffer_head % AUDREN_WIRE_WAVE_BUFFERS;
  } else if (in->play_state == AUDREN_PLAY_STOPPED &&
             voice->wire.play_state != AUDREN_PLAY_STOPPED) {
    while (voice->wave_buffers[voice->current].queued) consume(voice);
  }
  if (in->mix_id != voice->wire.mix_id) voice->has_last_gains = false;
  const bool new_coefficients = in->parameters_address != voice->wire.parameters_address;
  voice->wire = *in;
  for (uint32_t i = 0; i < AUDREN_WIRE_WAVE_BUFFERS; i++) {
    if (in->wave_buffers[i].sent) continue;
    voice->wave_buffers[i] =
        (Audio_Renderer_Wave_Buffer){.wire = in->wave_buffers[i], .queued = true};
    if (i == voice->current) voice->position = 0;
  }
  if (in->sample_format != AUDREN_FORMAT_ADPCM || !new_coefficients) return;
  const IPC_Buffer coefficients = {in->parameters_address, sizeof voice->adpcm_coefficients};
  if (ipc_buffer_read(update->req, &coefficients, 0, voice->adpcm_coefficients,
                      sizeof voice->adpcm_coefficients) != HLE_RESULT_SUCCESS) {
    memset(voice->adpcm_coefficients, 0, sizeof voice->adpcm_coefficients);
    log_once(renderer, DEVIATION_READ, "sound data cannot be read: silence");
  }
}

static HLE_Service_Result take_voices(Audio_Renderer *renderer, const Update *update) {
  bool used[AUDIO_RENDERER_MAX_VOICES] = {false};
  for (uint32_t i = 0; i < renderer->config.voice_count; i++) {
    Audren_Voice_In voice;
    const HLE_Service_Result result = read_entry(update, update->voices, i, &voice, sizeof voice);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (!voice.in_use) continue;
    used[voice.id] = true;
    take_voice(renderer, update, &voice);
  }
  for (uint32_t i = 0; i < renderer->config.voice_count; i++) {
    if (!used[i]) memset(&renderer->voices[i], 0, sizeof renderer->voices[i]);
  }
  return HLE_RESULT_SUCCESS;
}

static void take_mix(Audio_Renderer *renderer, const Audren_Mix_In *in, uint32_t first_buffer) {
  Audio_Renderer_Mix *mix = &renderer->mixes[in->mix_id];
  const bool is_first = !mix->in_use || mix->destination != in->destination_mix_id;
  mix->in_use = true;
  mix->destination = in->destination_mix_id;
  mix->first_buffer = first_buffer;
  mix->buffer_count = in->buffer_count;
  mix->volume = audio_gain_from_float(in->volume);
  for (uint32_t from = 0; from < AUDREN_WIRE_MIX_BUFFERS; from++) {
    for (uint32_t to = 0; to < AUDREN_WIRE_MIX_BUFFERS; to++) {
      mix->gains[from][to] = audio_gain_from_float(in->mix[from][to]);
    }
  }
  if (is_first) {
    mix->last_volume = mix->volume;
    memcpy(mix->last_gains, mix->gains, sizeof mix->gains);
  }
  const bool to_splitter = in->destination_mix_id == AUDREN_UNUSED_MIX_ID &&
                           in->destination_splitter_id != AUDREN_UNUSED_SPLITTER_ID;
  if (to_splitter && in->mix_id != AUDREN_FINAL_MIX_ID) {
    log_once(renderer, DEVIATION_SPLITTER, "sound goes to a splitter: silence");
  }
}

/* How many mixes are between this one and the end of its chain, or
 * NO_BUFFER if the chain has none. */
static uint32_t chain_length(const Audio_Renderer *renderer, uint32_t id) {
  for (uint32_t length = 0; length < AUDIO_RENDERER_MAX_MIXES; length++) {
    const Audio_Renderer_Mix *mix = &renderer->mixes[id];
    if (id == AUDREN_FINAL_MIX_ID || !mix->in_use || mix->destination == AUDREN_UNUSED_MIX_ID) {
      return length;
    }
    id = mix->destination;
  }
  return NO_BUFFER;
}

/* Sources first: by falling distance from the end. */
static void order_mixes(Audio_Renderer *renderer) {
  uint32_t lengths[AUDIO_RENDERER_MAX_MIXES];
  renderer->mix_order_count = 0;
  for (uint32_t id = 1; id < mix_count(&renderer->config); id++) {
    if (!renderer->mixes[id].in_use) continue;
    lengths[id] = chain_length(renderer, id);
    if (lengths[id] == NO_BUFFER) {
      log_once(renderer, DEVIATION_CYCLE, "submixes feed each other in a circle: silence");
      continue;
    }
    uint32_t at = renderer->mix_order_count++;
    for (; at > 0 && lengths[renderer->mix_order[at - 1u]] < lengths[id]; at--) {
      renderer->mix_order[at] = renderer->mix_order[at - 1u];
    }
    renderer->mix_order[at] = id;
  }
}

static HLE_Service_Result take_mixes(Audio_Renderer *renderer, const Update *update) {
  bool used[AUDIO_RENDERER_MAX_MIXES] = {false};
  uint32_t first_buffer = 0;
  for (uint32_t i = 0; i < mix_count(&renderer->config); i++) {
    Audren_Mix_In mix;
    const HLE_Service_Result result = read_entry(update, update->mixes, i, &mix, sizeof mix);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (!mix.in_use) continue;
    used[mix.mix_id] = true;
    take_mix(renderer, &mix, first_buffer);
    first_buffer += mix.buffer_count;
  }
  for (uint32_t i = 0; i < AUDIO_RENDERER_MAX_MIXES; i++) {
    if (!used[i]) memset(&renderer->mixes[i], 0, sizeof renderer->mixes[i]);
  }
  order_mixes(renderer);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result take_sinks(Audio_Renderer *renderer, const Update *update) {
  renderer->sink.type = AUDREN_SINK_INVALID;
  for (uint32_t i = 0; i < renderer->config.sink_count; i++) {
    Audren_Sink_In sink;
    const HLE_Service_Result result = read_entry(update, update->sinks, i, &sink, sizeof sink);
    if (result != HLE_RESULT_SUCCESS) return result;
    if (!sink.in_use) continue;
    if (sink.type == AUDREN_SINK_CIRCULAR_BUFFER) {
      log_once(renderer, DEVIATION_CIRCULAR_SINK, "a circular buffer sink is ignored");
    } else if (sink.type == AUDREN_SINK_DEVICE && renderer->sink.type == AUDREN_SINK_INVALID) {
      renderer->sink = sink;
    }
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result take_update(Audio_Renderer *renderer, const Update *update) {
  HLE_Service_Result result = take_channels(renderer, update);
  if (result == HLE_RESULT_SUCCESS) result = take_voices(renderer, update);
  if (result == HLE_RESULT_SUCCESS) result = take_mixes(renderer, update);
  if (result == HLE_RESULT_SUCCESS) result = take_sinks(renderer, update);
  if (update->has_effects) {
    log_once(renderer, DEVIATION_EFFECT, "effects are not applied: sound passes through");
  }
  return result;
}

/* ------------------------------------------------------------------ */
/* Updates: the reply.                                                 */
/* ------------------------------------------------------------------ */

static Audren_Update_Header reply_header(const Audio_Renderer *renderer, const Update *update) {
  const Audren_Parameter *config = &renderer->config;
  Audren_Update_Header header = {
      .revision = config->revision,
      .behavior_size = AUDREN_WIRE_BEHAVIOR_OUT_BYTES,
      .memory_pools_size = pool_count(config) * (uint32_t)sizeof(Audren_Pool_Out),
      .voices_size = config->voice_count * (uint32_t)sizeof(Audren_Voice_Out),
      /* libnx sends no effects even if it asked for some, and then expects
       * none back. */
      .effects_size = update->has_effects ? config->effect_count * AUDREN_WIRE_EFFECT_OUT_BYTES : 0,
      .sinks_size = config->sink_count * (uint32_t)sizeof(Audren_Sink_Out),
      .performance_size = AUDREN_WIRE_PERFORMANCE_OUT_BYTES,
  };
  header.total_size = (uint32_t)sizeof header + header.behavior_size + header.memory_pools_size +
                      header.voices_size + header.effects_size + header.sinks_size +
                      header.performance_size;
  return header;
}

/* All of it, so that a reply that cannot be written changes nothing. */
static HLE_Service_Result clear_reply(const IPC_Request *req, const IPC_Buffer *out,
                                      uint32_t size) {
  static const uint8_t k_zero[256];
  if (out->size < size) return AUDIO_RESULT_INSUFFICIENT_BUFFER;
  for (uint32_t at = 0; at < size; at += (uint32_t)sizeof k_zero) {
    const uint32_t left = size - at;
    const uint32_t count = left < sizeof k_zero ? left : (uint32_t)sizeof k_zero;
    const HLE_Service_Result result = ipc_buffer_write(req, out, at, k_zero, count);
    if (result != HLE_RESULT_SUCCESS) return result;
  }
  return HLE_RESULT_SUCCESS;
}

static uint32_t next_pool_state(uint32_t state) {
  if (state == AUDREN_POOL_REQUEST_ATTACH) return AUDREN_POOL_ATTACHED;
  if (state == AUDREN_POOL_REQUEST_DETACH) return AUDREN_POOL_DETACHED;
  return AUDREN_POOL_INVALID;
}

static HLE_Service_Result write_reply(const Audio_Renderer *renderer, const Update *update,
                                      const IPC_Buffer *out, const Audren_Update_Header *header) {
  HLE_Service_Result result = ipc_buffer_write(update->req, out, 0, header, sizeof *header);
  for (uint32_t i = 0; i < pool_count(&renderer->config); i++) {
    if (result != HLE_RESULT_SUCCESS) return result;
    Audren_Pool_In pool;
    result = read_entry(update, update->pools, i, &pool, sizeof pool);
    if (result != HLE_RESULT_SUCCESS) return result;
    const Audren_Pool_Out reply = {.state = next_pool_state(pool.state)};
    if (reply.state == AUDREN_POOL_INVALID) continue;
    result = ipc_buffer_write(update->req, out, sizeof *header + (uint64_t)i * sizeof reply, &reply,
                              sizeof reply);
  }
  const uint64_t voices = sizeof *header + header->memory_pools_size;
  for (uint32_t i = 0; i < renderer->config.voice_count; i++) {
    if (result != HLE_RESULT_SUCCESS) return result;
    const Audio_Renderer_Voice *voice = &renderer->voices[i];
    if (!voice->wire.in_use) continue;
    const Audren_Voice_Out reply = {.played_samples = voice->played_samples,
                                    .wave_buffers_consumed = voice->consumed};
    result = ipc_buffer_write(update->req, out, voices + (uint64_t)i * sizeof reply, &reply,
                              sizeof reply);
  }
  return result;
}

HLE_Service_Result audio_renderer_request_update(Audio_Renderer *renderer, const IPC_Request *req,
                                                 const IPC_Buffer *in, const IPC_Buffer *out) {
  Update update = {.req = req, .in = in};
  HLE_Service_Result result = find_sections(renderer, &update);
  if (result != HLE_RESULT_SUCCESS) return result;
  result = check_update(renderer, &update);
  if (result != HLE_RESULT_SUCCESS) return result;
  const Audren_Update_Header header = reply_header(renderer, &update);
  result = clear_reply(req, out, header.total_size);
  if (result != HLE_RESULT_SUCCESS) return result;
  result = take_update(renderer, &update);
  if (result != HLE_RESULT_SUCCESS) return result;
  return write_reply(renderer, &update, out, &header);
}

/* ------------------------------------------------------------------ */
/* Voices: samples from their wave buffers.                            */
/* ------------------------------------------------------------------ */

typedef struct Reader {
  Audio_Renderer *renderer;
  Audio_Renderer_Voice *voice;
  VMM_Context *vmm;
} Reader;

static bool read_guest(const Reader *reader, uint64_t gva, void *out, uint64_t size) {
  if (error_is_ok(vmm_read_block(reader->vmm, gva, out, size))) return true;
  log_once(reader->renderer, DEVIATION_READ, "sound data cannot be read: silence");
  memset(out, 0, size);
  return false;
}

/* Whether the samples it names are within its bytes. */
static bool is_playable(const Audren_Voice_In *voice, const Audren_Wave_Buffer_In *buffer) {
  if (buffer->start_sample < 0 || buffer->end_sample <= buffer->start_sample) return false;
  const uint64_t end = (uint64_t)buffer->end_sample;
  if (voice->sample_format == AUDREN_FORMAT_INT16) {
    return end * voice->channel_count * SAMPLE_BYTES <= buffer->size;
  }
  const uint64_t whole = end / AUDIO_ADPCM_FRAME_SAMPLES * AUDIO_ADPCM_FRAME_BYTES;
  const uint64_t rest = end % AUDIO_ADPCM_FRAME_SAMPLES;
  /* The last frame may be cut after the byte with its last sample. */
  return whole + (rest ? 1u + (rest + 1u) / 2u : 0u) <= buffer->size;
}

typedef struct Adpcm_Context {
  uint16_t header;
  int16_t history[2];
} Adpcm_Context;

/* Where the ADPCM decoder starts in a wave buffer. */
static void start_adpcm(const Reader *reader, const Audren_Wave_Buffer_In *buffer, bool repeats) {
  Audio_Renderer_Voice *voice = reader->voice;
  Adpcm_Context context = {0};
  if (buffer->context_address != 0 && buffer->context_size >= sizeof context) {
    (void)read_guest(reader, buffer->context_address, &context, sizeof context);
  } else if (!repeats) {
    return;
  }
  memcpy(voice->adpcm.history, context.history, sizeof context.history);
}

/* `count` samples of one ADPCM frame, from the voice's position on. */
static void read_adpcm(const Reader *reader, const Audren_Wave_Buffer_In *buffer, uint32_t sample,
                       int16_t *out, uint32_t count) {
  Audio_Renderer_Voice *voice = reader->voice;
  const uint32_t skip = sample % AUDIO_ADPCM_FRAME_SAMPLES;
  const uint64_t offset =
      (uint64_t)(sample / AUDIO_ADPCM_FRAME_SAMPLES) * AUDIO_ADPCM_FRAME_BYTES;
  const uint64_t left = buffer->size - offset;
  uint8_t frame[AUDIO_ADPCM_FRAME_BYTES] = {0};
  (void)read_guest(reader, buffer->address + offset, frame,
                   left < sizeof frame ? left : sizeof frame);
  Audio_Adpcm_State state = voice->adpcm;
  int16_t samples[AUDIO_ADPCM_FRAME_SAMPLES];
  audio_adpcm_decode(&state, voice->adpcm_coefficients, frame, samples);
  memcpy(out, samples + skip, count * sizeof samples[0]);
  /* A frame left in the middle is decoded again from its start. */
  if (skip + count == AUDIO_ADPCM_FRAME_SAMPLES) voice->adpcm = state;
}

/* Up to `frames` frames of the wave buffer that plays; at least one. */
static uint32_t read_wave_buffer(const Reader *reader, const Audren_Wave_Buffer_In *buffer,
                                 int16_t *out, uint32_t frames) {
  Audio_Renderer_Voice *voice = reader->voice;
  const uint32_t channels = voice->wire.channel_count;
  const uint32_t sample = (uint32_t)buffer->start_sample + voice->position;
  const uint32_t left = (uint32_t)buffer->end_sample - sample;
  uint32_t count = frames < left ? frames : left;
  if (voice->wire.sample_format == AUDREN_FORMAT_INT16) {
    const uint64_t frame_bytes = channels * SAMPLE_BYTES;
    (void)read_guest(reader, buffer->address + sample * frame_bytes, out, count * frame_bytes);
    return count;
  }
  const uint32_t in_frame = AUDIO_ADPCM_FRAME_SAMPLES - sample % AUDIO_ADPCM_FRAME_SAMPLES;
  if (count > in_frame) count = in_frame;
  read_adpcm(reader, buffer, sample, out, count);
  return count;
}

/* `frames` interleaved frames; silence once nothing is queued. */
static void read_voice(const Reader *reader, int16_t *out, uint32_t frames) {
  Audio_Renderer_Voice *voice = reader->voice;
  const uint32_t channels = voice->wire.channel_count;
  uint32_t done = 0;
  while (done < frames && voice->wave_buffers[voice->current].queued) {
    const Audren_Wave_Buffer_In *buffer = &voice->wave_buffers[voice->current].wire;
    if (!is_playable(&voice->wire, buffer)) {
      log_once(reader->renderer, DEVIATION_WAVE_BUFFER, "a wave buffer without samples: skipped");
      consume(voice);
      continue;
    }
    const bool is_adpcm = voice->wire.sample_format == AUDREN_FORMAT_ADPCM;
    if (is_adpcm && voice->position == 0) start_adpcm(reader, buffer, false);
    const uint32_t count =
        read_wave_buffer(reader, buffer, out + (size_t)done * channels, frames - done);
    done += count;
    voice->position += count;
    voice->played_samples += count;
    if (voice->position < (uint32_t)(buffer->end_sample - buffer->start_sample)) continue;
    if (buffer->looping) {
      voice->position = 0;
      if (is_adpcm) start_adpcm(reader, buffer, true);
    } else {
      consume(voice);
    }
  }
  memset(out + (size_t)done * channels, 0, (size_t)(frames - done) * channels * sizeof(int16_t));
}

/* ------------------------------------------------------------------ */
/* Voices: into the mix buffers.                                       */
/* ------------------------------------------------------------------ */

/* Q15 input samples per result. */
static uint32_t voice_step(const Audren_Voice_In *voice, uint32_t rate) {
  const double step = (double)voice->sample_rate * voice->pitch * AUDIO_RESAMPLE_STEP_ONE / rate;
  if (!(step > 0.0)) return 0; /* NaN too */
  return step < MAX_STEP ? (uint32_t)(step + 0.5) : MAX_STEP;
}

typedef int32_t Tick_Samples[AUDIO_TICK_FRAMES];

/* A tick of the voice at the renderer's rate, by channel. */
static void make_voice(const Reader *reader, Tick_Samples *out) {
  Audio_Renderer_Voice *voice = reader->voice;
  const uint32_t channels = voice->wire.channel_count;
  const uint32_t total = reader->renderer->config.sample_count;
  const uint32_t step = voice_step(&voice->wire, reader->renderer->config.sample_rate);
  int16_t interleaved[CHUNK_SAMPLES * AUDREN_WIRE_VOICE_CHANNELS];
  int32_t samples[CHUNK_SAMPLES];
  for (uint32_t done = 0; done < total;) {
    /* All channels are at the same place. */
    const Audio_Resampler *position = &voice->channels[0].resampler;
    uint32_t count = total - done;
    while (audio_resample_input_count(position, step, count) > CHUNK_SAMPLES) {
      count = (count + 1u) / 2u;
    }
    const uint32_t needed = audio_resample_input_count(position, step, count);
    read_voice(reader, interleaved, needed);
    for (uint32_t c = 0; c < channels; c++) {
      for (uint32_t i = 0; i < needed; i++) samples[i] = interleaved[(size_t)i * channels + c];
      audio_resample(&voice->channels[c].resampler, step, samples, out[c] + done, count);
    }
    done += count;
  }
}

static void filter_voice(Audio_Renderer_Voice *voice, uint32_t channel, int32_t *samples,
                         uint32_t count) {
  for (uint32_t i = 0; i < AUDREN_WIRE_BIQUADS; i++) {
    const Audren_Biquad_In *in = &voice->wire.biquads[i];
    if (!in->enabled) continue;
    Audio_Biquad filter;
    memcpy(filter.numerator, in->numerator, sizeof filter.numerator);
    memcpy(filter.denominator, in->denominator, sizeof filter.denominator);
    audio_biquad(&voice->channels[channel].biquads[i], &filter, samples, count);
  }
}

static int32_t scale_gain(int32_t a, int32_t b) {
  const int64_t gain = ((int64_t)a * b) / AUDIO_GAIN_ONE;
  if (gain > AUDIO_GAIN_MAX) return AUDIO_GAIN_MAX;
  return gain < -AUDIO_GAIN_MAX ? -AUDIO_GAIN_MAX : (int32_t)gain;
}

static bool is_audible(Audio_Renderer *renderer, const Audren_Voice_In *voice) {
  if (voice->mix_id == AUDREN_UNUSED_MIX_ID) {
    if (voice->splitter_id != AUDREN_UNUSED_SPLITTER_ID) {
      log_once(renderer, DEVIATION_SPLITTER, "sound goes to a splitter: silence");
    }
    return false;
  }
  return renderer->mixes[voice->mix_id].in_use;
}

static bool is_decodable(Audio_Renderer *renderer, const Audren_Voice_In *voice) {
  if (voice->sample_format == AUDREN_FORMAT_INT16) return true;
  if (voice->sample_format == AUDREN_FORMAT_ADPCM && voice->channel_count == 1) return true;
  log_once(renderer, DEVIATION_FORMAT, "a voice's sample format is not supported: silence");
  return false;
}

/* A voice that nobody hears still plays, so its program goes on. */
static void render_voice(const Reader *reader) {
  Audio_Renderer *renderer = reader->renderer;
  Audio_Renderer_Voice *voice = reader->voice;
  const uint32_t count = renderer->config.sample_count;
  if (!is_decodable(renderer, &voice->wire)) {
    while (voice->wave_buffers[voice->current].queued) consume(voice);
    return;
  }
  Tick_Samples samples[AUDREN_WIRE_VOICE_CHANNELS];
  make_voice(reader, samples);
  if (!is_audible(renderer, &voice->wire)) return;
  const Audio_Renderer_Mix *mix = &renderer->mixes[voice->wire.mix_id];
  const int32_t volume = audio_gain_from_float(voice->wire.volume);
  for (uint32_t c = 0; c < voice->wire.channel_count; c++) {
    filter_voice(voice, c, samples[c], count);
    const int32_t *gains = renderer->channels[voice->wire.channel_ids[c]].gains;
    int32_t *last_gains = voice->channels[c].last_gains;
    for (uint32_t b = 0; b < mix->buffer_count; b++) {
      const int32_t gain = scale_gain(volume, gains[b]);
      const int32_t from = voice->has_last_gains ? last_gains[b] : gain;
      audio_mix_ramp(renderer->mix_buffers[mix->first_buffer + b], samples[c], count, from, gain);
      last_gains[b] = gain;
    }
  }
  voice->has_last_gains = true;
}

/* ------------------------------------------------------------------ */
/* Mixes and the sink.                                                 */
/* ------------------------------------------------------------------ */

static void render_submix(Audio_Renderer *renderer, Audio_Renderer_Mix *mix) {
  const bool has_destination =
      mix->destination != AUDREN_UNUSED_MIX_ID && renderer->mixes[mix->destination].in_use;
  if (has_destination) {
    const Audio_Renderer_Mix *to = &renderer->mixes[mix->destination];
    for (uint32_t i = 0; i < mix->buffer_count; i++) {
      for (uint32_t j = 0; j < to->buffer_count; j++) {
        audio_mix_ramp(renderer->mix_buffers[to->first_buffer + j],
                       renderer->mix_buffers[mix->first_buffer + i], renderer->config.sample_count,
                       scale_gain(mix->last_volume, mix->last_gains[i][j]),
                       scale_gain(mix->volume, mix->gains[i][j]));
      }
    }
  }
  mix->last_volume = mix->volume;
  memcpy(mix->last_gains, mix->gains, sizeof mix->gains);
}

/* The sink's channel at 48 kHz: buffer `input` of the final mix, at its
 * volume. */
static void render_sink_channel(Audio_Renderer *renderer, uint32_t channel, Tick_Samples out) {
  const Audio_Renderer_Mix *final = &renderer->mixes[AUDREN_FINAL_MIX_ID];
  const uint32_t input = renderer->sink.inputs[channel];
  const uint32_t count = renderer->config.sample_count;
  memset(out, 0, sizeof(Tick_Samples));
  if (!final->in_use || input >= final->buffer_count) return;
  Tick_Samples level = {0};
  audio_mix_ramp(level, renderer->mix_buffers[final->first_buffer + input], count,
                 final->last_volume, final->volume);
  if (count == AUDIO_TICK_FRAMES) {
    memcpy(out, level, sizeof(Tick_Samples));
    return;
  }
  /* The step is rounded up, so a tick takes exactly the samples there are;
   * starting each at a whole sample keeps it so. */
  const uint32_t step =
      (count * AUDIO_RESAMPLE_STEP_ONE + AUDIO_TICK_FRAMES - 1u) / AUDIO_TICK_FRAMES;
  Audio_Resampler *resampler = &renderer->sink_resamplers[channel];
  resampler->fraction = 0;
  audio_resample(resampler, step, level, out, AUDIO_TICK_FRAMES);
}

static void render_sink(Audio_Renderer *renderer, int32_t gain,
                        int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  if (renderer->sink.type != AUDREN_SINK_DEVICE) return;
  const uint32_t channels = renderer->sink.input_count;
  int32_t interleaved[AUDIO_TICK_FRAMES * AUDREN_WIRE_VOICE_CHANNELS];
  for (uint32_t c = 0; c < channels; c++) {
    Tick_Samples samples;
    render_sink_channel(renderer, c, samples);
    for (uint32_t i = 0; i < AUDIO_TICK_FRAMES; i++) {
      interleaved[(size_t)i * channels + c] = samples[i];
    }
  }
  int32_t stereo[AUDIO_OUTPUT_MIX_SAMPLES] = {0};
  audio_add_as_stereo(stereo, interleaved, channels, AUDIO_TICK_FRAMES);
  audio_mix_ramp(mix, stereo, AUDIO_OUTPUT_MIX_SAMPLES, gain, gain);
}

void audio_renderer_render(Audio_Renderer *renderer, VMM_Context *vmm, int32_t gain,
                           int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  memset(renderer->mix_buffers, 0,
         renderer->config.mix_buffer_count * sizeof renderer->mix_buffers[0]);
  for (uint32_t i = 0; i < renderer->config.voice_count; i++) {
    Audio_Renderer_Voice *voice = &renderer->voices[i];
    if (!voice->wire.in_use || voice->wire.play_state != AUDREN_PLAY_STARTED) continue;
    render_voice(&(Reader){.renderer = renderer, .voice = voice, .vmm = vmm});
  }
  for (uint32_t i = 0; i < renderer->mix_order_count; i++) {
    render_submix(renderer, &renderer->mixes[renderer->mix_order[i]]);
  }
  render_sink(renderer, gain, mix);
  Audio_Renderer_Mix *final = &renderer->mixes[AUDREN_FINAL_MIX_ID];
  final->last_volume = final->volume;
}
