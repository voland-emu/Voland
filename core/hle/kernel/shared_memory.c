/**
 * Shared memory bookkeeping. See shared_memory.h.
 */
#include "hle/kernel/shared_memory.h"

#include <stddef.h>
#include <string.h>

void shared_memory_pool_init(Shared_Memory_Pool *pool) {
  if (!pool) return;
  memset(pool, 0, sizeof(*pool));
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    pool->mappings[i].slot = SHARED_MEMORY_NO_SLOT;
  }
}

uint32_t shared_memory_pool_create(Shared_Memory_Pool *pool, uint64_t pa, uint64_t size,
                                   uint32_t guest_perm) {
  if (!pool || size == 0) return SHARED_MEMORY_NO_SLOT;
  for (uint32_t slot = 0; slot < SHARED_MEMORY_POOL_CAPACITY; slot++) {
    if (pool->slots[slot].size != 0) continue;
    pool->slots[slot] = (Shared_Memory){.pa = pa, .size = size, .guest_perm = guest_perm};
    return slot;
  }
  return SHARED_MEMORY_NO_SLOT;
}

const Shared_Memory *shared_memory_pool_get(const Shared_Memory_Pool *pool, uint32_t slot) {
  if (!pool || slot >= SHARED_MEMORY_POOL_CAPACITY) return NULL;
  const Shared_Memory *memory = &pool->slots[slot];
  return memory->size != 0 ? memory : NULL;
}

bool shared_memory_pool_add_mapping(Shared_Memory_Pool *pool, uint32_t slot, uint64_t gva) {
  if (!shared_memory_pool_get(pool, slot)) return false;
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    if (pool->mappings[i].slot != SHARED_MEMORY_NO_SLOT) continue;
    pool->mappings[i] = (Shared_Memory_Mapping){.slot = slot, .gva = gva};
    return true;
  }
  return false;
}

bool shared_memory_pool_remove_mapping(Shared_Memory_Pool *pool, uint32_t slot, uint64_t gva) {
  if (!shared_memory_pool_get(pool, slot)) return false;
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    Shared_Memory_Mapping *mapping = &pool->mappings[i];
    if (mapping->slot != slot || mapping->gva != gva) continue;
    *mapping = (Shared_Memory_Mapping){.slot = SHARED_MEMORY_NO_SLOT};
    return true;
  }
  return false;
}

const Shared_Memory_Mapping *shared_memory_pool_find_mapping(const Shared_Memory_Pool *pool,
                                                             uint64_t gva) {
  if (!pool) return NULL;
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    const Shared_Memory_Mapping *mapping = &pool->mappings[i];
    const Shared_Memory *memory = shared_memory_pool_get(pool, mapping->slot);
    if (memory && gva >= mapping->gva && gva - mapping->gva < memory->size) return mapping;
  }
  return NULL;
}
