/**
 * The one producer of the audio ring (DESIGN.md §14). Every AUDIO_TICK_CYCLES
 * of virtual time, on a fixed grid from 0, each registered source adds its
 * 5 ms of sound to one stereo mix, which is clamped to 16 bits and written to
 * the ring as float.
 *
 * Sources are the audio services: audout, and audren when it lands. The core
 * makes sound in virtual time only. The host's sound clock never reaches the
 * guest: the consumer adapts to the ring (§14, rate control), and a run is
 * the same whether anybody listens or not.
 *
 * While no source is playing there are no ticks to make, nothing is written,
 * the ring's `active` word is 0 and no scheduler deadline is set.
 */
#ifndef SWITCH_AUDIO_AUDIO_OUTPUT_H
#define SWITCH_AUDIO_AUDIO_OUTPUT_H

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_dsp.h"
#include "common/result.h"
#include "common/virtual_time.h"

#define AUDIO_TICK_CYCLES (VT_CPU_HZ / AUDIO_TICK_HZ)
_Static_assert(VT_CPU_HZ % AUDIO_TICK_HZ == 0u, "ticks must not drift");

#define AUDIO_OUTPUT_SOURCES 2u
#define AUDIO_OUTPUT_MIX_SAMPLES (AUDIO_TICK_FRAMES * 2u)

typedef struct Audio_Source {
  /* True while it needs ticks: started, whether or not it has any sound. */
  bool (*is_playing)(const void *instance);
  /* Adds one tick to `mix` (interleaved stereo, audio_dsp.h scale) and
   * signals the guest events the tick causes. Only while is_playing. */
  void (*render)(void *instance, int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]);
  void *instance;
} Audio_Source;

typedef struct Audio_Output {
  Audio_Source sources[AUDIO_OUTPUT_SOURCES];
  uint32_t source_count;
  uint64_t tick_count; /* ticks on the grid so far */
} Audio_Output;

void audio_output_init(Audio_Output *output);
/* On program unload: the grid starts again and `active` is cleared. Sources
 * stay registered. Frames still in the ring play out. */
void audio_output_reset(Audio_Output *output);
/* RESULT_INVALID_ARGUMENT for a missing function; RESULT_OUT_OF_MEMORY when
 * all AUDIO_OUTPUT_SOURCES are taken. */
Error audio_output_add_source(Audio_Output *output, Audio_Source source);

/* Makes the tick due at virtual time `now`, if there is one. From the
 * scheduler's round handler. After an idle spell, during which nothing
 * played, the grid moves on without sound. */
void audio_output_update(Audio_Output *output, uint64_t now);
/* The next tick while a source is playing, else SCHEDULER_NO_DEADLINE. So a
 * program that sleeps while its music plays is not taken for a deadlock. */
uint64_t audio_output_next_deadline(const Audio_Output *output, uint64_t now);

#endif /* SWITCH_AUDIO_AUDIO_OUTPUT_H */
