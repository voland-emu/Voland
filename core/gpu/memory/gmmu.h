/**
 * GPU virtual memory: what a GPU address means. See docs/DESIGN.md sections
 * 5 and 13.
 *
 * A GPU address space maps ranges of 40-bit GPU addresses onto nvmap
 * objects, which are guest VIRTUAL memory. Two steps get from a GPU address
 * to bytes: this table (GPU address -> guest address), then the softmmu
 * (guest address -> guest physical). gmmu_translate does both, because a
 * command record carries guest physical ranges.
 *
 * nvhost_as_gpu.c keeps the table in step with its own ranges, which stay
 * the bookkeeping of what the guest reserved and mapped. A table entry is
 * one mapping, not one page: all address spaces share one array sorted by
 * (space, GPU address), searched by bisection. Page tables would cost memory
 * per 4 KiB page to save a dozen comparisons on a lookup that happens per
 * segment or surface, never per access.
 *
 * The consumer of command records needs some of this too, for textures. The
 * table notes which parts of the address spaces have changed; the decoder
 * publishes those as MAP records before the next draw, so they take effect
 * behind the work that still meant the old mapping.
 *
 * Guest pages are translated when a command is decoded, as if the GPU had
 * the page tables loaded then. A guest that unmaps memory under running GPU
 * work gets the old pages written, as on hardware; they are always guest
 * RAM, so nothing of the host's is at risk.
 */
#ifndef SWITCH_GPU_MEMORY_GMMU_H
#define SWITCH_GPU_MEMORY_GMMU_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "common/vmm.h"

#define GMMU_ADDRESS_BITS 40u
#define GMMU_SPACE_COUNT 8u /* as NVHOST_AS_CAPACITY */
/* Over all address spaces; as NVHOST_AS_RANGE_CAPACITY, so a mapping
 * nvhost-as-gpu has room for always fits here. */
#define GMMU_MAPPING_CAPACITY 8192u

typedef struct Gmmu_Mapping {
  uint64_t gpu_va;
  uint64_t size;
  uint64_t gva; /* where gpu_va's byte is in guest virtual memory */
  uint32_t space;
} Gmmu_Mapping;

/* A part of an address space that is mapped or unmapped since it was last
 * published. */
typedef struct Gmmu_Change {
  uint64_t gpu_va;
  uint64_t size;
  uint32_t space;
} Gmmu_Change;

/* More changes than this, and whole address spaces are published anew. */
#define GMMU_CHANGE_CAPACITY 256u

/* All zero is empty. */
typedef struct Gmmu {
  Gmmu_Mapping mappings[GMMU_MAPPING_CAPACITY];
  uint32_t count;
  Gmmu_Change changes[GMMU_CHANGE_CAPACITY]; /* a ring; the oldest at first_change */
  uint32_t first_change, change_count;
} Gmmu;

/* Physically contiguous guest memory. */
typedef struct Gpu_Range {
  uint64_t guest_pa;
  uint64_t size;
} Gpu_Range;

/* RESULT_INVALID_ARGUMENT for size 0, a range that leaves the 40-bit space
 * or overlaps a mapping, or a bad space; RESULT_OUT_OF_MEMORY if full. */
Error gmmu_map(Gmmu *gmmu, uint32_t space, uint64_t gpu_va, uint64_t size, uint64_t gva);
/* The mapping that starts at gpu_va; false if there is none. */
bool gmmu_unmap(Gmmu *gmmu, uint32_t space, uint64_t gpu_va);
void gmmu_unmap_space(Gmmu *gmmu, uint32_t space);

/* The mapping gpu_va falls in; NULL if none. Good until the next call that
 * changes the table. */
const Gmmu_Mapping *gmmu_find(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va);
/* The same, or the next mapping after gpu_va in that space. */
const Gmmu_Mapping *gmmu_find_next(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va);

/* The oldest change not yet published, whole or what is left of it; false if
 * there is none. What is mapped there is to be looked up when it is published,
 * not remembered from when it changed. */
bool gmmu_next_change(const Gmmu *gmmu, Gmmu_Change *out);
/* The first `size` bytes of that change have been published. */
void gmmu_change_published(Gmmu *gmmu, uint64_t size);

/* [gpu_va, gpu_va + size) as guest physical ranges, in address order, with
 * neighbors merged. It may cross from one mapping into the next. Every guest
 * page must allow `perms`. All or nothing:
 *   RESULT_MEMORY_FAULT      part of it is not mapped, in either table, or
 *                            does not allow `perms`
 *   RESULT_NOT_CONTIGUOUS    it takes more than `capacity` ranges
 *   RESULT_INVALID_ARGUMENT  size 0 */
Error gmmu_translate(const Gmmu *gmmu, VMM_Context *vmm, uint32_t space, uint64_t gpu_va,
                     uint64_t size, uint32_t perms, Gpu_Range *out, uint32_t capacity,
                     uint32_t *out_count);

/* For the decoder: pushbuffer words and semaphores. RESULT_MEMORY_FAULT,
 * with `out` untouched, as above. */
Error gmmu_read(const Gmmu *gmmu, VMM_Context *vmm, uint32_t space, uint64_t gpu_va, void *out,
                uint64_t size);

#endif /* SWITCH_GPU_MEMORY_GMMU_H */
