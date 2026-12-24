#include "gpu/frame_slots.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/atomic.h>
#endif

typedef _Atomic uint32_t Frame_Counter;

_Static_assert(sizeof(Frame_Counter) == FRAME_SLOTS_CONSUME_OFFSET - FRAME_SLOTS_PUBLISH_OFFSET,
               "each counter is one 32-bit word (§6)");
_Static_assert(FRAME_SLOTS_METADATA_OFFSET + FRAME_SLOT_COUNT * FRAME_SLOTS_METADATA_BYTES <=
                   LAYOUT_FRAMEBUFFER_HEADER_BYTES,
               "counters and metadata fit in the header");
_Static_assert(LAYOUT_FRAMEBUFFER_HEADER_BYTES + FRAME_SLOT_COUNT * LAYOUT_FRAMEBUFFER_SLOT_BYTES ==
                   LAYOUT_FRAMEBUFFER_REGION_SIZE,
               "layout.h reserves FRAME_SLOT_COUNT slots");

#define BAD_ARGS(what) ERR(RESULT_INVALID_ARGUMENT, what ": NULL argument or no live layout")

/* NULL when no layout is live. */
static uint8_t* region(void) {
  const Memory_Layout* layout = layout_get();
  return layout ? (uint8_t*)(uintptr_t)layout->framebuffer_slot_base : NULL;
}

static Frame_Counter* publish_counter(uint8_t* base) {
  return (Frame_Counter*)(void*)(base + FRAME_SLOTS_PUBLISH_OFFSET);
}

static Frame_Counter* consume_counter(uint8_t* base) {
  return (Frame_Counter*)(void*)(base + FRAME_SLOTS_CONSUME_OFFSET);
}

/* `frame` counts from 0: the frame that raises the publish counter from
 * `frame` to `frame + 1`. */
static uint8_t* slot_metadata(uint8_t* base, uint32_t frame) {
  return base + FRAME_SLOTS_METADATA_OFFSET + (frame % FRAME_SLOT_COUNT) * FRAME_SLOTS_METADATA_BYTES;
}

static uint8_t* slot_pixels(uint8_t* base, uint32_t frame) {
  return base + FRAME_SLOTS_PIXELS_OFFSET +
         (size_t)(frame % FRAME_SLOT_COUNT) * (size_t)LAYOUT_FRAMEBUFFER_SLOT_BYTES;
}

/* Producer side. The acquire pairs with frame_slots_release: once the
 * consumer's store is seen, its reads of the freed slot are over. */
static bool slot_is_free(uint8_t* base, uint32_t published) {
  const uint32_t consumed = atomic_load_explicit(consume_counter(base), memory_order_acquire);
  return published - consumed < FRAME_SLOT_COUNT;
}

Error frame_slots_begin(uint8_t** out_pixels) {
  uint8_t* base = region();
  if (!base || !out_pixels) return BAD_ARGS("frame_slots_begin");

  const uint32_t published = atomic_load_explicit(publish_counter(base), memory_order_relaxed);
  *out_pixels = slot_is_free(base, published) ? slot_pixels(base, published) : NULL;
  return OK;
}

Error frame_slots_publish(const Frame_Info* info) {
  uint8_t* base = region();
  if (!base || !info) return BAD_ARGS("frame_slots_publish");
  if (info->width == 0 || info->width > FRAME_SLOT_MAX_WIDTH || info->height == 0 ||
      info->height > FRAME_SLOT_MAX_HEIGHT) {
    return ERR(RESULT_INVALID_ARGUMENT, "frame_slots_publish: dimensions out of range");
  }
  if (info->format != FRAME_FORMAT_RGBA8) {
    return ERR(RESULT_INVALID_ARGUMENT, "frame_slots_publish: unknown pixel format");
  }

  Frame_Counter* publish = publish_counter(base);
  const uint32_t published = atomic_load_explicit(publish, memory_order_relaxed);
  if (!slot_is_free(base, published)) {
    return ERR(RESULT_INVALID_ARGUMENT, "frame_slots_publish: no free slot");
  }

  uint8_t* metadata = slot_metadata(base, published);
  const uint32_t format = (uint32_t)info->format;
  memcpy(metadata + FRAME_METADATA_WIDTH_OFFSET, &info->width, sizeof info->width);
  memcpy(metadata + FRAME_METADATA_HEIGHT_OFFSET, &info->height, sizeof info->height);
  memcpy(metadata + FRAME_METADATA_FORMAT_OFFSET, &format, sizeof format);

  /* Release: the pixels and metadata are visible before the count is. */
  atomic_store_explicit(publish, published + 1u, memory_order_release);
#if defined(__EMSCRIPTEN__)
  /* One wasm instruction, not a call into JS. It also resolves the GPU
   * worker's Atomics.waitAsync. Native consumers do not wait here. */
  emscripten_atomic_notify((void*)publish, EMSCRIPTEN_NOTIFY_ALL_WAITERS);
#endif
  return OK;
}

Error frame_slots_acquire_newest(Frame_View* out, bool* out_available) {
  uint8_t* base = region();
  if (!base || !out || !out_available) return BAD_ARGS("frame_slots_acquire_newest");

  const uint32_t published = atomic_load_explicit(publish_counter(base), memory_order_acquire);
  const uint32_t consumed = atomic_load_explicit(consume_counter(base), memory_order_relaxed);
  *out_available = published != consumed;
  if (!*out_available) return OK;

  const uint32_t frame = published - 1u;
  const uint8_t* metadata = slot_metadata(base, frame);
  uint32_t format;
  memcpy(&out->info.width, metadata + FRAME_METADATA_WIDTH_OFFSET, sizeof out->info.width);
  memcpy(&out->info.height, metadata + FRAME_METADATA_HEIGHT_OFFSET, sizeof out->info.height);
  memcpy(&format, metadata + FRAME_METADATA_FORMAT_OFFSET, sizeof format);
  out->info.format = (Frame_Format)format;
  out->pixels = slot_pixels(base, frame);
  out->sequence = published;
  return OK;
}

Error frame_slots_release(uint32_t sequence) {
  uint8_t* base = region();
  if (!base) return BAD_ARGS("frame_slots_release");

  Frame_Counter* consume = consume_counter(base);
  const uint32_t published = atomic_load_explicit(publish_counter(base), memory_order_relaxed);
  const uint32_t consumed = atomic_load_explicit(consume, memory_order_relaxed);
  const uint32_t advance = sequence - consumed;
  if (advance == 0 || advance > published - consumed) {
    return ERR(RESULT_INVALID_ARGUMENT, "frame_slots_release: not an unreleased published frame");
  }
  /* Release: this consumer's reads of the slot end before it is free. */
  atomic_store_explicit(consume, sequence, memory_order_release);
  return OK;
}
