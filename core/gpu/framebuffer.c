#include "gpu/framebuffer.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#include "common/layout.h"

_Static_assert(sizeof(Framebuffer_Info) == FRAMEBUFFER_INFO_BYTES,
               "Framebuffer_Info is a wire format (bindings/framebuffer.ts)");
_Static_assert(FRAMEBUFFER_INFO_OFFSET + FRAMEBUFFER_SLOT_COUNT * FRAMEBUFFER_INFO_BYTES <=
                   LAYOUT_FRAMEBUFFER_HEADER_BYTES,
               "counters and slot metadata must fit the region's header");

typedef _Atomic uint32_t Counter;

static uint8_t *region_at(const Memory_Layout *layout, uint64_t offset) {
  return (uint8_t *)(uintptr_t)(layout->framebuffer_slot_base + offset);
}

static Counter *counter_at(const Memory_Layout *layout, uint64_t offset) {
  return (Counter *)(void *)region_at(layout, offset);
}

static uint8_t *slot_info(const Memory_Layout *layout, uint32_t slot) {
  return region_at(layout, FRAMEBUFFER_INFO_OFFSET + (uint64_t)slot * FRAMEBUFFER_INFO_BYTES);
}

static uint8_t *slot_pixels(const Memory_Layout *layout, uint32_t slot) {
  return region_at(layout, LAYOUT_FRAMEBUFFER_HEADER_BYTES + (uint64_t)slot * LAYOUT_FRAMEBUFFER_SLOT_BYTES);
}

/* Producer side: true and the current publish count if a slot is free. The
 * acquire load pairs with the consumer's release store, so its reads of the
 * slot are over before the producer writes there. */
static bool slot_free(const Memory_Layout *layout, uint32_t *out_publish) {
  const uint32_t publish =
      atomic_load_explicit(counter_at(layout, FRAMEBUFFER_PUBLISH_OFFSET), memory_order_relaxed);
  const uint32_t consume =
      atomic_load_explicit(counter_at(layout, FRAMEBUFFER_CONSUME_OFFSET), memory_order_acquire);
  *out_publish = publish;
  return publish - consume < FRAMEBUFFER_SLOT_COUNT;
}

/* Wakes the GPU worker's Atomics.waitAsync. A native consumer polls. */
static void notify_consumer(Counter *publish) {
#ifdef __EMSCRIPTEN__
  __builtin_wasm_memory_atomic_notify((int *)(void *)publish, 1);
#else
  (void)publish;
#endif
}

uint8_t *framebuffer_begin(void) {
  const Memory_Layout *layout = layout_get();
  uint32_t publish = 0;
  if (!layout || !slot_free(layout, &publish)) return NULL;
  return slot_pixels(layout, publish % FRAMEBUFFER_SLOT_COUNT);
}

Error framebuffer_publish(const Framebuffer_Info *info) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish: no live layout");
  if (!info) return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish: NULL info");
  if (info->width == 0 || info->width > LAYOUT_FRAMEBUFFER_MAX_WIDTH || info->height == 0 ||
      info->height > LAYOUT_FRAMEBUFFER_MAX_HEIGHT) {
    return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish: size out of range");
  }
  if (info->format != FRAMEBUFFER_FORMAT_RGBA8) {
    return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish: unknown format");
  }
  uint32_t publish = 0;
  if (!slot_free(layout, &publish)) {
    return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish: no free slot");
  }
  memcpy(slot_info(layout, publish % FRAMEBUFFER_SLOT_COUNT), info, sizeof *info);
  Counter *counter = counter_at(layout, FRAMEBUFFER_PUBLISH_OFFSET);
  atomic_store_explicit(counter, publish + 1u, memory_order_release);
  notify_consumer(counter);
  return OK;
}

Error framebuffer_publish_test_frame(void) {
  static const uint8_t quadrants[4][LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL] = {
      {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
  uint8_t *pixel = framebuffer_begin();
  if (!pixel) {
    return ERR(RESULT_INVALID_ARGUMENT, "framebuffer_publish_test_frame: no live layout or free slot");
  }
  for (uint32_t y = 0; y < FRAMEBUFFER_TEST_FRAME_HEIGHT; y++) {
    for (uint32_t x = 0; x < FRAMEBUFFER_TEST_FRAME_WIDTH; x++) {
      const uint32_t quadrant = (y >= FRAMEBUFFER_TEST_FRAME_HEIGHT / 2u ? 2u : 0u) +
                                (x >= FRAMEBUFFER_TEST_FRAME_WIDTH / 2u ? 1u : 0u);
      memcpy(pixel, quadrants[quadrant], sizeof quadrants[quadrant]);
      pixel += sizeof quadrants[quadrant];
    }
  }
  const Framebuffer_Info info = {.width = FRAMEBUFFER_TEST_FRAME_WIDTH,
                                 .height = FRAMEBUFFER_TEST_FRAME_HEIGHT,
                                 .format = FRAMEBUFFER_FORMAT_RGBA8};
  return framebuffer_publish(&info);
}

bool framebuffer_acquire(Framebuffer_Info *out_info, const uint8_t **out_pixels,
                         uint32_t *out_ticket) {
  const Memory_Layout *layout = layout_get();
  if (!layout || !out_info || !out_pixels || !out_ticket) return false;
  const uint32_t publish =
      atomic_load_explicit(counter_at(layout, FRAMEBUFFER_PUBLISH_OFFSET), memory_order_acquire);
  const uint32_t consume =
      atomic_load_explicit(counter_at(layout, FRAMEBUFFER_CONSUME_OFFSET), memory_order_relaxed);
  if (publish == consume) return false;
  const uint32_t slot = (publish - 1u) % FRAMEBUFFER_SLOT_COUNT;
  memcpy(out_info, slot_info(layout, slot), sizeof *out_info);
  *out_pixels = slot_pixels(layout, slot);
  *out_ticket = publish;
  return true;
}

uint32_t framebuffer_published_count(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return 0;
  return atomic_load_explicit(counter_at(layout, FRAMEBUFFER_PUBLISH_OFFSET), memory_order_acquire);
}

void framebuffer_consume(uint32_t ticket) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return;
  atomic_store_explicit(counter_at(layout, FRAMEBUFFER_CONSUME_OFFSET), ticket, memory_order_release);
}
