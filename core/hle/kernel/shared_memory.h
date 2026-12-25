/**
 * Shared memory objects (DESIGN.md §12, §4): the kernel object behind
 * MapSharedMemory and UnmapSharedMemory (svc_memory.h). A service owns the
 * pages and writes them; the guest maps them, usually read-only, and reads
 * them without a call. hid's and time's state reach a program this way.
 *
 * Only services create them (service_handles.h). CreateSharedMemory (0x50)
 * is for system programs and stays NOT_IMPLEMENTED.
 *
 * Pages come from the shared part of the HLE carve-out (page_allocator.h),
 * zeroed, physically contiguous, and never from the title's memory.
 *
 * Lifetime. An object lives until the program is unloaded, whatever handles
 * are open: its service keeps writing to it. So closing a handle leaves
 * the object and its mappings alone, as on Horizon, where the service and
 * each mapping hold references too.
 *
 * This file is bookkeeping only. It never touches the vmm: svc_memory.c
 * maps and unmaps, and writers use vmm_physical_to_host.
 */
#ifndef SWITCH_HLE_KERNEL_SHARED_MEMORY_H
#define SWITCH_HLE_KERNEL_SHARED_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

/* hid, time, and room for pl:u, applet and irsensor. */
#define SHARED_MEMORY_POOL_CAPACITY 8u
/* A program maps each object once; twice as many leaves room for remaps. */
#define SHARED_MEMORY_MAX_MAPPINGS 16u
#define SHARED_MEMORY_NO_SLOT ((uint32_t)0xFFFFFFFF)

typedef struct Shared_Memory {
  uint64_t pa;         /* first page, guest physical */
  uint64_t size;       /* bytes, page multiple; 0 marks a FREE slot */
  uint32_t guest_perm; /* VMM_PERM_*: the only access the guest may map with */
} Shared_Memory;

typedef struct Shared_Memory_Mapping {
  uint32_t slot; /* SHARED_MEMORY_NO_SLOT: unused */
  uint64_t gva;  /* the whole object is mapped here */
} Shared_Memory_Mapping;

typedef struct Shared_Memory_Pool {
  Shared_Memory slots[SHARED_MEMORY_POOL_CAPACITY];
  Shared_Memory_Mapping mappings[SHARED_MEMORY_MAX_MAPPINGS];
} Shared_Memory_Pool;

/* Every slot FREE, no mappings. Unmaps nothing. */
void shared_memory_pool_init(Shared_Memory_Pool *pool);

/* The lowest FREE slot, now recording the pages. SHARED_MEMORY_NO_SLOT if
 * none is FREE, size is 0 or pool is NULL. */
uint32_t shared_memory_pool_create(Shared_Memory_Pool *pool, uint64_t pa, uint64_t size,
                                   uint32_t guest_perm);

/* The object in `slot`; NULL if the slot is FREE or out of range. */
const Shared_Memory *shared_memory_pool_get(const Shared_Memory_Pool *pool, uint32_t slot);

/* Records that `slot` is mapped at `gva`. False if SHARED_MEMORY_MAX_MAPPINGS
 * are recorded or the slot is FREE. */
bool shared_memory_pool_add_mapping(Shared_Memory_Pool *pool, uint32_t slot, uint64_t gva);
/* Forgets that mapping. False if `slot` is not mapped at exactly `gva`. */
bool shared_memory_pool_remove_mapping(Shared_Memory_Pool *pool, uint32_t slot, uint64_t gva);
/* The mapping that contains `gva`; NULL if none. For QueryMemory. */
const Shared_Memory_Mapping *shared_memory_pool_find_mapping(const Shared_Memory_Pool *pool,
                                                             uint64_t gva);

#endif /* SWITCH_HLE_KERNEL_SHARED_MEMORY_H */
