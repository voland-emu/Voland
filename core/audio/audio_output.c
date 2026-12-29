#include "audio/audio_output.h"

#include <string.h>

#include "audio/audio_ring.h"
#include "hle/kernel/scheduler.h"

_Static_assert(AUDIO_TICK_FRAMES * AUDIO_TICK_HZ == AUDIO_RING_SAMPLE_RATE_HZ,
               "a tick is 5 ms of the ring's rate");
_Static_assert(AUDIO_OUTPUT_MIX_SAMPLES == AUDIO_TICK_FRAMES * AUDIO_RING_CHANNELS,
               "the mix is what the ring takes");

#define FULL_SCALE 32768.0f

void audio_output_init(Audio_Output *output) { memset(output, 0, sizeof(*output)); }

void audio_output_reset(Audio_Output *output) {
  output->tick_count = 0;
  audio_ring_set_active(false);
}

Error audio_output_add_source(Audio_Output *output, Audio_Source source) {
  if (!output || !source.is_playing || !source.render) {
    return ERR(RESULT_INVALID_ARGUMENT, "audio_output_add_source: missing function");
  }
  if (output->source_count == AUDIO_OUTPUT_SOURCES) {
    return ERR(RESULT_OUT_OF_MEMORY, "audio_output_add_source: no room");
  }
  output->sources[output->source_count++] = source;
  return OK;
}

static bool any_playing(const Audio_Output *output) {
  for (uint32_t i = 0; i < output->source_count; i++) {
    if (output->sources[i].is_playing(output->sources[i].instance)) return true;
  }
  return false;
}

static float to_float(int32_t sample) {
  const int32_t limited = sample > INT16_MAX ? INT16_MAX : sample < INT16_MIN ? INT16_MIN : sample;
  return (float)limited / FULL_SCALE;
}

static void make_tick(Audio_Output *output) {
  int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES] = {0};
  for (uint32_t i = 0; i < output->source_count; i++) {
    const Audio_Source *source = &output->sources[i];
    if (source->is_playing(source->instance)) source->render(source->instance, mix);
  }
  float samples[AUDIO_OUTPUT_MIX_SAMPLES];
  for (uint32_t i = 0; i < AUDIO_OUTPUT_MIX_SAMPLES; i++) samples[i] = to_float(mix[i]);
  (void)audio_ring_write(samples, AUDIO_TICK_FRAMES); /* a full ring counts what it drops */
}

void audio_output_update(Audio_Output *output, uint64_t now) {
  const uint64_t due = now / AUDIO_TICK_CYCLES;
  const bool playing = any_playing(output);
  audio_ring_set_active(playing);
  if (due == output->tick_count) return;
  output->tick_count = due;
  if (playing) make_tick(output);
}

uint64_t audio_output_next_deadline(const Audio_Output *output, uint64_t now) {
  if (!any_playing(output)) return SCHEDULER_NO_DEADLINE;
  return (now / AUDIO_TICK_CYCLES + 1u) * AUDIO_TICK_CYCLES;
}
