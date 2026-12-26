#include "gpu/command_stream.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#include "common/log.h"

typedef _Atomic uint32_t Counter;

/* This side's own notes; nothing the other side needs. */
static uint32_t g_reserved_bytes; /* record and padding, not yet committed */
static bool g_consumer_stopped;

static Counter *word_at(const Memory_Layout *layout, uint32_t offset) {
  return (Counter *)(uintptr_t)(layout->gpu_ring_base + offset);
}

static uint32_t ring_offset(uint32_t index) { return index & (GPU_RING_CAPACITY_BYTES - 1u); }

static Gpu_Command_Header *record_at(const Memory_Layout *layout, uint32_t index) {
  return (Gpu_Command_Header *)(uintptr_t)(layout->gpu_ring_base + GPU_RING_RECORDS_OFFSET +
                                           ring_offset(index));
}

static uint32_t align_record(uint32_t bytes) {
  return (bytes + GPU_COMMAND_ALIGNMENT - 1u) & ~(GPU_COMMAND_ALIGNMENT - 1u);
}

/* What has to go in front of a record at `index` so that it does not wrap. */
static uint32_t padding_before(uint32_t index, uint32_t size) {
  const uint32_t to_end = GPU_RING_CAPACITY_BYTES - ring_offset(index);
  return size > to_end ? to_end : 0u;
}

/* The acquire load pairs with the consumer's release store: it is done with
 * the bytes before they are written again. */
static uint32_t free_bytes(const Memory_Layout *layout, uint32_t write) {
  const uint32_t read =
      atomic_load_explicit(word_at(layout, GPU_RING_READ_INDEX_OFFSET), memory_order_acquire);
  return GPU_RING_CAPACITY_BYTES - (write - read);
}

void gpu_ring_reset(void) {
  const Memory_Layout *layout = layout_get();
  g_reserved_bytes = 0;
  g_consumer_stopped = false;
  if (!layout) return;
  atomic_store_explicit(word_at(layout, GPU_RING_READ_INDEX_OFFSET), 0u, memory_order_relaxed);
  atomic_store_explicit(word_at(layout, GPU_RING_VERSION_OFFSET), GPU_COMMAND_STREAM_VERSION,
                        memory_order_relaxed);
  atomic_store_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET), 0u, memory_order_release);
}

void *gpu_ring_reserve(Gpu_Command_Type type, uint32_t bytes) {
  const Memory_Layout *layout = layout_get();
  g_reserved_bytes = 0;
  if (!layout || bytes < sizeof(Gpu_Command_Header) || bytes > GPU_COMMAND_MAX_BYTES) return NULL;
  const uint32_t size = align_record(bytes);
  const uint32_t write =
      atomic_load_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET), memory_order_relaxed);
  const uint32_t padding = padding_before(write, size);
  if (padding + size > free_bytes(layout, write)) return NULL;
  if (padding > 0) {
    *record_at(layout, write) = (Gpu_Command_Header){.type = GPU_COMMAND_PAD, .size = padding};
  }
  Gpu_Command_Header *record = record_at(layout, write + padding);
  memset(record, 0, size);
  *record = (Gpu_Command_Header){.type = (uint32_t)type, .size = size};
  g_reserved_bytes = padding + size;
  return record;
}

bool gpu_ring_has_room(uint32_t count, uint32_t bytes) {
  const Memory_Layout *layout = layout_get();
  if (!layout || bytes < sizeof(Gpu_Command_Header) || bytes > GPU_COMMAND_MAX_BYTES) return false;
  const uint32_t size = align_record(bytes);
  uint32_t write =
      atomic_load_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET), memory_order_relaxed);
  uint32_t left = free_bytes(layout, write);
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t needed = padding_before(write, size) + size;
    if (needed > left) return false;
    left -= needed;
    write += needed;
  }
  return true;
}

bool gpu_ring_is_empty(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return true;
  const uint32_t write =
      atomic_load_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET), memory_order_relaxed);
  return free_bytes(layout, write) == GPU_RING_CAPACITY_BYTES;
}

void gpu_ring_commit(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout || g_reserved_bytes == 0) return;
  Counter *index = word_at(layout, GPU_RING_WRITE_INDEX_OFFSET);
  const uint32_t write = atomic_load_explicit(index, memory_order_relaxed);
  atomic_store_explicit(index, write + g_reserved_bytes, memory_order_release);
  g_reserved_bytes = 0;
#ifdef __EMSCRIPTEN__
  __builtin_wasm_memory_atomic_notify((int *)(void *)index, 1);
#endif
}

static bool header_is_possible(const Gpu_Command_Header *header, uint32_t read,
                               uint32_t available) {
  return header->size >= sizeof(Gpu_Command_Header) &&
         header->size % GPU_COMMAND_ALIGNMENT == 0 && header->size <= GPU_COMMAND_MAX_BYTES &&
         header->size <= available &&
         header->size <= GPU_RING_CAPACITY_BYTES - ring_offset(read);
}

const Gpu_Command_Header *gpu_ring_peek(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout || g_consumer_stopped) return NULL;
  for (;;) {
    const uint32_t read =
        atomic_load_explicit(word_at(layout, GPU_RING_READ_INDEX_OFFSET), memory_order_relaxed);
    const uint32_t write =
        atomic_load_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET), memory_order_acquire);
    if (read == write) return NULL;
    const uint32_t version =
        atomic_load_explicit(word_at(layout, GPU_RING_VERSION_OFFSET), memory_order_relaxed);
    const Gpu_Command_Header *header = record_at(layout, read);
    if (version != GPU_COMMAND_STREAM_VERSION || !header_is_possible(header, read, write - read)) {
      log_error("[gpu ring] stopped: version %u, record type %u of %u bytes at %u", version,
                header->type, header->size, read);
      g_consumer_stopped = true;
      return NULL;
    }
    if (header->type != GPU_COMMAND_PAD) return header;
    gpu_ring_consume();
  }
}

void gpu_ring_consume(void) {
  const Memory_Layout *layout = layout_get();
  if (!layout) return;
  Counter *index = word_at(layout, GPU_RING_READ_INDEX_OFFSET);
  const uint32_t read = atomic_load_explicit(index, memory_order_relaxed);
  if (read == atomic_load_explicit(word_at(layout, GPU_RING_WRITE_INDEX_OFFSET),
                                   memory_order_relaxed)) {
    return;
  }
  atomic_store_explicit(index, read + record_at(layout, read)->size, memory_order_release);
}
