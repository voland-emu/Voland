/**
 * Transfer memory storage. See transfer_memory.h.
 */
#include "hle/kernel/transfer_memory.h"

#include <stddef.h>
#include <string.h>

void transfer_memory_pool_init(Transfer_Memory_Pool *pool) {
  if (pool) memset(pool, 0, sizeof(*pool));
}

uint32_t transfer_memory_pool_create(Transfer_Memory_Pool *pool, uint64_t base, uint64_t size) {
  if (!pool || size == 0) return TRANSFER_MEMORY_NO_SLOT;
  for (uint32_t slot = 0; slot < TRANSFER_MEMORY_POOL_CAPACITY; slot++) {
    if (pool->slots[slot].size != 0) continue;
    pool->slots[slot] = (Transfer_Memory){.base = base, .size = size};
    return slot;
  }
  return TRANSFER_MEMORY_NO_SLOT;
}

const Transfer_Memory *transfer_memory_pool_get(const Transfer_Memory_Pool *pool, uint32_t slot) {
  if (!pool || slot >= TRANSFER_MEMORY_POOL_CAPACITY) return NULL;
  const Transfer_Memory *memory = &pool->slots[slot];
  return memory->size != 0 ? memory : NULL;
}

const Transfer_Memory *transfer_memory_pool_find(const Transfer_Memory_Pool *pool, uint64_t base,
                                                 uint64_t size) {
  for (uint32_t slot = 0; slot < TRANSFER_MEMORY_POOL_CAPACITY; slot++) {
    const Transfer_Memory *memory = transfer_memory_pool_get(pool, slot);
    if (memory && base < memory->base + memory->size && memory->base < base + size) return memory;
  }
  return NULL;
}

bool transfer_memory_pool_free(Transfer_Memory_Pool *pool, uint32_t slot) {
  if (!transfer_memory_pool_get(pool, slot)) return false;
  pool->slots[slot] = (Transfer_Memory){0};
  return true;
}
