/**
 * Transfer memory objects (DESIGN.md §12): the kernel object behind
 * CreateTransferMemory (svc_memory.h). One object records one source
 * range of the process, locked while the object lives: the guest gives up
 * some or all access to it so that a service can use it.
 *
 * Storage: a fixed pool per process (HLE_Context::transfer_memory), named
 * from the handle table by slot (KERNEL_OBJECT_TRANSFER_MEMORY). Nothing
 * waits on transfer memory, so a slot is FREE again as soon as it is
 * released; there is no CLOSED state as in event.h.
 *
 * This file is bookkeeping only. It never touches the vmm: svc_memory.c
 * validates a range, changes its permission and puts it back.
 *
 * One handle per object. Horizon counts references, because a service that
 * received the handle over IPC holds its own. No Voland service keeps one,
 * and no implemented SVC duplicates a handle, so the object goes with the
 * guest's handle. See svc_memory.h for what the guest can observe of that.
 */
#ifndef SWITCH_HLE_KERNEL_TRANSFER_MEMORY_H
#define SWITCH_HLE_KERNEL_TRANSFER_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

/* Horizon's limit for an application (resource limit
 * TransferMemoryCountMax), so a full pool is the guest-visible
 * HLE_RESULT_LIMIT_REACHED and not a Voland shortage. */
#define TRANSFER_MEMORY_POOL_CAPACITY 32u
#define TRANSFER_MEMORY_NO_SLOT ((uint32_t)0xFFFFFFFF)

typedef struct Transfer_Memory {
  uint64_t base; /* source range, guest virtual; page-aligned */
  uint64_t size; /* bytes, page multiple; 0 marks a FREE slot */
} Transfer_Memory;

typedef struct Transfer_Memory_Pool {
  Transfer_Memory slots[TRANSFER_MEMORY_POOL_CAPACITY];
} Transfer_Memory_Pool;

/* Every slot FREE. Restores no permission: for storage that is new, or
 * whose objects have all been released. */
void transfer_memory_pool_init(Transfer_Memory_Pool *pool);

/* The lowest FREE slot, now recording [base, base + size). The caller has
 * validated the range (svc_memory.h). TRANSFER_MEMORY_NO_SLOT if none is
 * FREE, size is 0 or pool is NULL. */
uint32_t transfer_memory_pool_create(Transfer_Memory_Pool *pool, uint64_t base, uint64_t size);

/* The object in `slot`; NULL if the slot is FREE or out of range. */
const Transfer_Memory *transfer_memory_pool_get(const Transfer_Memory_Pool *pool, uint32_t slot);

/* Any object whose source overlaps [base, base + size); NULL if none. Live
 * sources never overlap one another, so a one-byte range has at most one
 * answer. */
const Transfer_Memory *transfer_memory_pool_find(const Transfer_Memory_Pool *pool, uint64_t base,
                                                 uint64_t size);

/* The slot becomes FREE. False if it already was, or is out of range. */
bool transfer_memory_pool_free(Transfer_Memory_Pool *pool, uint32_t slot);

#endif /* SWITCH_HLE_KERNEL_TRANSFER_MEMORY_H */
