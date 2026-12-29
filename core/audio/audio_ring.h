/**
 * The audio ring (DESIGN.md §14): 48 kHz stereo float frames from the core to
 * whatever plays them. One producer (audio_output.h, on the thread that runs
 * the guest) and one consumer: the AudioWorkletProcessor on web, a drainer or
 * voland-cli's capture on native. Neither ever waits for the other.
 *
 * Region (layout.h, `audio_ring_base`), little-endian 32-bit words, atomic:
 *   +0   write index   producer; in frames, counts up and wraps at 2^32
 *   +4   read index    consumer; likewise
 *   +8   active        producer; 1 while a program is playing something
 *   +12  dropped       producer; frames lost because the ring was full
 *   +16  underruns     consumer; times it ran dry while `active` was 1
 *   +20  reserved, 0
 *   +64  AUDIO_RING_CAPACITY_FRAMES frames of two floats, L R
 * Frame n is in slot n % capacity, a power of two. The producer stores the
 * samples, then the write index with release order; the consumer copies them
 * out, then stores the read index the same way.
 *
 * A full ring drops the new frames. That is the normal state when nobody
 * consumes, as before the page may play sound: the guest never notices.
 *
 * The consumer's index is not trusted: a fill above the capacity counts as
 * full, so a bad index costs sound, never a write outside the region.
 */
#ifndef SWITCH_AUDIO_AUDIO_RING_H
#define SWITCH_AUDIO_AUDIO_RING_H

#include <stdbool.h>
#include <stdint.h>

#include "common/layout.h"

#define AUDIO_RING_SAMPLE_RATE_HZ 48000u
#define AUDIO_RING_CHANNELS ((uint32_t)LAYOUT_AUDIO_RING_CHANNELS)
#define AUDIO_RING_CAPACITY_FRAMES ((uint32_t)LAYOUT_AUDIO_RING_CAPACITY_FRAMES)

#define AUDIO_RING_WRITE_OFFSET 0u
#define AUDIO_RING_READ_OFFSET 4u
#define AUDIO_RING_ACTIVE_OFFSET 8u
#define AUDIO_RING_DROPPED_OFFSET 12u
#define AUDIO_RING_UNDERRUNS_OFFSET 16u
#define AUDIO_RING_DATA_OFFSET 64u

_Static_assert((AUDIO_RING_CAPACITY_FRAMES & (AUDIO_RING_CAPACITY_FRAMES - 1u)) == 0u,
               "a wrapping index needs a power of two");

typedef struct Audio_Ring_Status {
  uint32_t fill_frames; /* 0 to AUDIO_RING_CAPACITY_FRAMES */
  uint32_t dropped_frames;
  uint32_t underruns;
  bool active;
} Audio_Ring_Status;

/* All of these do nothing, or return 0, while no layout is live. */

/* Producer. Appends up to `frames` interleaved frames and returns how many
 * fitted; the rest are counted as dropped. */
uint32_t audio_ring_write(const float *samples, uint32_t frames);
void audio_ring_set_active(bool active);

/* Consumer, for native code; the worklet does the same in TypeScript
 * (bindings/audio_ring.ts). Moves up to `frames` frames out and returns how
 * many there were. It counts no underrun: only a real-time drainer knows
 * one. */
uint32_t audio_ring_read(float *out, uint32_t frames);

Audio_Ring_Status audio_ring_status(void);

#endif /* SWITCH_AUDIO_AUDIO_RING_H */
