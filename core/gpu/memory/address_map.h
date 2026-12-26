/**
 * GPU addresses for whoever consumes command records. See docs/DESIGN.md
 * section 13 ("Textures").
 *
 * Most records name guest memory by physical range. Textures cannot: which
 * ones a draw reads is written in guest memory (handles in a constant buffer,
 * then headers in a pool), often by a command that is still in the ring when
 * the draw is decoded. So the consumer looks them up when it carries the draw
 * out, and finds GPU addresses there. MAP records keep this table, its copy of
 * what the CPU side's gmmu.h knows, in step.
 *
 * Unlike gmmu.h it holds physical ranges, as they were when the mapping was
 * published, and never looks at the softmmu's tables, which another thread
 * changes. Pure bookkeeping: it does not touch guest memory. A range outside
 * guest RAM is refused, so what it answers is always safe to read.
 */
#ifndef SWITCH_GPU_MEMORY_ADDRESS_MAP_H
#define SWITCH_GPU_MEMORY_ADDRESS_MAP_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/command_stream.h"

typedef struct Address_Map_Entry {
  uint64_t gpu_va;
  uint64_t size;
  uint64_t guest_pa;
  uint32_t space;
  uint32_t reserved;
} Address_Map_Entry;

/* Sorted by (space, gpu_va), without overlaps. */
typedef struct Address_Map {
  Address_Map_Entry *entries;
  uint32_t capacity, count;
} Address_Map;

/* `entries` has room for `capacity` and must outlive the map. */
void address_map_init(Address_Map *map, Address_Map_Entry *entries, uint32_t capacity);

/* What the record says: its part of the address space is these ranges from now
 * on, and nothing else. Entries that reach over an end are cut.
 *   RESULT_INVALID_ARGUMENT  the ranges do not add up to the record's size, or
 *                            leave guest RAM or the address space; nothing
 *                            changes
 *   RESULT_OUT_OF_MEMORY     no room: that part is unmapped now */
Error address_map_apply(Address_Map *map, const Gpu_Command_Map *record);

/* [gpu_va, gpu_va + size) as physical ranges, in order, neighbors merged. All
 * or nothing:
 *   RESULT_MEMORY_FAULT      part of it is not mapped
 *   RESULT_NOT_CONTIGUOUS    it takes more than `capacity` ranges
 *   RESULT_INVALID_ARGUMENT  size 0 */
Error address_map_translate(const Address_Map *map, uint32_t space, uint64_t gpu_va, uint64_t size,
                            Gpu_Range *out, uint32_t capacity, uint32_t *out_count);

#endif /* SWITCH_GPU_MEMORY_ADDRESS_MAP_H */
