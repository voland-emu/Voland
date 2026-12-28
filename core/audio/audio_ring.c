#include "audio/audio_ring.h"

#include <stdatomic.h>
#include <string.h>

_Static_assert(AUDIO_RING_DATA_OFFSET == LAYOUT_AUDIO_RING_HEADER_BYTES,
               "the frames follow the region's header");

#define CAPACITY_MASK (AUDIO_RING_CAPACITY_FRAMES - 1u)

typedef _Atomic uint32_t Word;

static Word *word_at(const Memory_Layout *layout, uint32_t offset) {
  return (Word *)(void *)(uintptr_t)(layout->audio_ring_base + offset);
}

static float *frame_at(const Memory_Layout *layout, uint32_t index) {
  float *frames = (float *)(void *)(uintptr_t)(layout->audio_ring_base + AUDIO_RING_DATA_OFFSET);
  return frames + (size_t)(index & CAPACITY_MASK) * AUDIO_RING_CHANNELS;
}

/* A read index that makes no sense counts as a full ring. */
static uint32_t fill_of(uint32_t write, uint32_t read) {
  const uint32_t fill = write - read;
  return fill < AUDIO_RING_CAPACITY_FRAMES ? fill : AUDIO_RING_CAPACITY_FRAMES;
}

/* The frames from `index` to the end of the ring's memory, at most `frames`. */
static uint32_t until_wrap(uint32_t index, uint32_t frames) {
  const uint32_t left = AUDIO_RING_CAPACITY_FRAMES - (index & CAPACITY_MASK);
  return frames < left ? frames : left;
}

static size_t bytes_of(uint32_t frames) {
  return (size_t)frames * AUDIO_RING_CHANNELS * sizeof(float);
}

uint32_t audio_ring_write(const float *samples, uint32_t frames) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return 0;
  Word *write_word = word_at(layout, AUDIO_RING_WRITE_OFFSET);
  const uint32_t write = atomic_load_explicit(write_word, memory_order_relaxed);
  /* Pairs with the consumer's release store: it is done with those slots. */
  const uint32_t read =
      atomic_load_explicit(word_at(layout, AUDIO_RING_READ_OFFSET), memory_order_acquire);
  const uint32_t space = AUDIO_RING_CAPACITY_FRAMES - fill_of(write, read);
  const uint32_t count = frames < space ? frames : space;
  const uint32_t first = until_wrap(write, count);
  memcpy(frame_at(layout, write), samples, bytes_of(first));
  memcpy(frame_at(layout, write + first), samples + (size_t)first * AUDIO_RING_CHANNELS,
         bytes_of(count - first));
  atomic_store_explicit(write_word, write + count, memory_order_release);
  if (count < frames) {
    atomic_fetch_add_explicit(word_at(layout, AUDIO_RING_DROPPED_OFFSET), frames - count,
                              memory_order_relaxed);
  }
  return count;
}

void audio_ring_set_active(bool active) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return;
  atomic_store_explicit(word_at(layout, AUDIO_RING_ACTIVE_OFFSET), active ? 1u : 0u,
                        memory_order_relaxed);
}

uint32_t audio_ring_read(float *out, uint32_t frames) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return 0;
  Word *read_word = word_at(layout, AUDIO_RING_READ_OFFSET);
  const uint32_t read = atomic_load_explicit(read_word, memory_order_relaxed);
  const uint32_t write =
      atomic_load_explicit(word_at(layout, AUDIO_RING_WRITE_OFFSET), memory_order_acquire);
  const uint32_t fill = fill_of(write, read);
  const uint32_t count = frames < fill ? frames : fill;
  const uint32_t first = until_wrap(read, count);
  memcpy(out, frame_at(layout, read), bytes_of(first));
  memcpy(out + (size_t)first * AUDIO_RING_CHANNELS, frame_at(layout, read + first),
         bytes_of(count - first));
  atomic_store_explicit(read_word, read + count, memory_order_release);
  return count;
}

Audio_Ring_Status audio_ring_status(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return (Audio_Ring_Status){0};
  const uint32_t read =
      atomic_load_explicit(word_at(layout, AUDIO_RING_READ_OFFSET), memory_order_acquire);
  const uint32_t write =
      atomic_load_explicit(word_at(layout, AUDIO_RING_WRITE_OFFSET), memory_order_acquire);
  return (Audio_Ring_Status){
      .fill_frames = fill_of(write, read),
      .dropped_frames =
          atomic_load_explicit(word_at(layout, AUDIO_RING_DROPPED_OFFSET), memory_order_relaxed),
      .underruns =
          atomic_load_explicit(word_at(layout, AUDIO_RING_UNDERRUNS_OFFSET), memory_order_relaxed),
      .active =
          atomic_load_explicit(word_at(layout, AUDIO_RING_ACTIVE_OFFSET), memory_order_relaxed) != 0,
  };
}
