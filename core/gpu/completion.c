#include "gpu/completion.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

typedef _Atomic uint32_t Counter;

static Counter *index_at(const Memory_Layout *layout, uint32_t offset) {
  return (Counter *)(uintptr_t)(layout->gpu_completion_ring_base + offset);
}

static void *record_at(const Memory_Layout *layout, uint32_t index) {
  return (void *)(uintptr_t)(layout->gpu_completion_ring_base + COMPLETION_RECORDS_OFFSET +
                             (uint64_t)(index % COMPLETION_RING_CAPACITY) * COMPLETION_RECORD_BYTES);
}

/* The acquire load pairs with the consumer's release store, so it has read
 * the record that used to be in a slot before the slot is written again. */
static bool has_space(const Memory_Layout *layout, uint32_t records, uint32_t *out_write) {
  const uint32_t write =
      atomic_load_explicit(index_at(layout, COMPLETION_WRITE_INDEX_OFFSET), memory_order_relaxed);
  const uint32_t read =
      atomic_load_explicit(index_at(layout, COMPLETION_READ_INDEX_OFFSET), memory_order_acquire);
  *out_write = write;
  return records <= COMPLETION_RING_CAPACITY - (write - read);
}

/* Ends the driver's Atomics.wait if nothing is runnable (section 6). A
 * native driver polls. */
static void wake_driver(const Memory_Layout *layout) {
  Counter *word = (Counter *)(uintptr_t)layout->control_region_base + LAYOUT_CONTROL_WAKE_WORD;
  atomic_fetch_add_explicit(word, 1u, memory_order_release);
#ifdef __EMSCRIPTEN__
  __builtin_wasm_memory_atomic_notify((int *)(void *)word, 1);
#endif
}

bool completion_push(Completion_Record record) {
  const Memory_Layout *layout = layout_get();
  uint32_t write = 0;
  if (!layout || !has_space(layout, 1, &write)) return false;
  memcpy(record_at(layout, write), &record, sizeof record);
  atomic_store_explicit(index_at(layout, COMPLETION_WRITE_INDEX_OFFSET), write + 1u,
                        memory_order_release);
  wake_driver(layout);
  return true;
}

bool completion_has_space(uint32_t records) {
  const Memory_Layout *layout = layout_get();
  uint32_t write = 0;
  return layout && has_space(layout, records, &write);
}

bool completion_pop(Completion_Record *out) {
  const Memory_Layout *layout = layout_get();
  if (!layout || !out) return false;
  const uint32_t read =
      atomic_load_explicit(index_at(layout, COMPLETION_READ_INDEX_OFFSET), memory_order_relaxed);
  const uint32_t write =
      atomic_load_explicit(index_at(layout, COMPLETION_WRITE_INDEX_OFFSET), memory_order_acquire);
  if (read == write) return false;
  memcpy(out, record_at(layout, read), sizeof *out);
  atomic_store_explicit(index_at(layout, COMPLETION_READ_INDEX_OFFSET), read + 1u,
                        memory_order_release);
  return true;
}
