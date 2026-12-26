#include "gpu/memory/address_map.h"

#include <string.h>

#include "common/vmm.h"

#define ADDRESS_LIMIT ((uint64_t)1 << GMMU_ADDRESS_BITS)

void address_map_init(Address_Map *map, Address_Map_Entry *entries, uint32_t capacity) {
  *map = (Address_Map){.entries = entries, .capacity = capacity};
}

/* The first entry at or after (space, gpu_va). */
static uint32_t lower_bound(const Address_Map *map, uint32_t space, uint64_t gpu_va) {
  uint32_t first = 0;
  uint32_t count = map->count;
  while (count > 0) {
    const uint32_t half = count / 2u;
    const Address_Map_Entry *middle = &map->entries[first + half];
    if (middle->space < space || (middle->space == space && middle->gpu_va < gpu_va)) {
      first += half + 1u;
      count -= half + 1u;
    } else {
      count = half;
    }
  }
  return first;
}

static bool record_is_valid(const Gpu_Command_Map *record) {
  if (record->header.size < sizeof *record || record->space >= GMMU_SPACE_COUNT ||
      record->size == 0 || record->gpu_va >= ADDRESS_LIMIT ||
      record->size > ADDRESS_LIMIT - record->gpu_va ||
      record->range_count > GPU_COMMAND_MAX_RANGES ||
      record->range_count > (record->header.size - sizeof *record) / sizeof(Gpu_Range)) {
    return false;
  }
  const Gpu_Range *ranges = (const void *)(record + 1);
  uint64_t left = record->size;
  for (uint32_t i = 0; i < record->range_count; i++) {
    uint8_t *host = NULL;
    if (ranges[i].size == 0 || ranges[i].size > left ||
        vmm_layout_physical_to_host(ranges[i].guest_pa, ranges[i].size, &host).code != RESULT_OK) {
      return false;
    }
    left -= ranges[i].size;
  }
  return record->range_count == 0 || left == 0;
}

Error address_map_apply(Address_Map *map, const Gpu_Command_Map *record) {
  if (!record_is_valid(record)) {
    return ERR(RESULT_INVALID_ARGUMENT, "address_map_apply: bad record");
  }
  const uint64_t start = record->gpu_va, end = start + record->size;
  /* Entries [first, last) lie in the part, some only with one end. */
  uint32_t first = lower_bound(map, record->space, start);
  const uint32_t last = lower_bound(map, record->space, end);
  Address_Map_Entry left = {0}, right = {0};
  if (first > 0) {
    const Address_Map_Entry *previous = &map->entries[first - 1u];
    if (previous->space == record->space && start - previous->gpu_va < previous->size) {
      left = *previous;
      left.size = start - previous->gpu_va;
      first--;
    }
  }
  if (last > first) {
    const Address_Map_Entry *reaching = &map->entries[last - 1u];
    const uint64_t kept = end - reaching->gpu_va;
    if (kept < reaching->size) {
      right = (Address_Map_Entry){end, reaching->size - kept, reaching->guest_pa + kept,
                                  record->space, 0};
    }
  }

  uint32_t added = record->range_count;
  uint32_t ends = (left.size > 0) + (right.size > 0);
  const uint32_t others = map->count - (last - first);
  const bool fits = added <= map->capacity && others + ends + added <= map->capacity;
  if (!fits) added = 0;
  if (others + ends > map->capacity) { /* a hole in the only entry too many */
    right.size = 0;
    ends--;
  }
  Address_Map_Entry *at = &map->entries[first];
  memmove(at + ends + added, &map->entries[last], (map->count - last) * sizeof *at);
  map->count = others + ends + added;
  if (left.size > 0) *at++ = left;
  const Gpu_Range *ranges = (const void *)(record + 1);
  uint64_t gpu_va = start;
  for (uint32_t i = 0; i < added; i++) {
    *at++ = (Address_Map_Entry){gpu_va, ranges[i].size, ranges[i].guest_pa, record->space, 0};
    gpu_va += ranges[i].size;
  }
  if (right.size > 0) *at = right;
  return fits ? OK : ERR(RESULT_OUT_OF_MEMORY, "address_map_apply: table full");
}

Error address_map_translate(const Address_Map *map, uint32_t space, uint64_t gpu_va, uint64_t size,
                            Gpu_Range *out, uint32_t capacity, uint32_t *out_count) {
  if (size == 0) return ERR(RESULT_INVALID_ARGUMENT, "address_map_translate: size is 0");
  uint32_t at = lower_bound(map, space, gpu_va);
  if (at == map->count || map->entries[at].space != space || map->entries[at].gpu_va != gpu_va) {
    if (at == 0) return ERR(RESULT_MEMORY_FAULT, "address_map_translate: not mapped");
    at--;
  }
  uint32_t count = 0;
  for (; size > 0; at++) {
    const Address_Map_Entry *entry = &map->entries[at];
    if (at == map->count || entry->space != space || entry->gpu_va > gpu_va ||
        gpu_va - entry->gpu_va >= entry->size) {
      return ERR(RESULT_MEMORY_FAULT, "address_map_translate: not mapped");
    }
    const uint64_t into = gpu_va - entry->gpu_va;
    const uint64_t left = entry->size - into;
    const Gpu_Range range = {entry->guest_pa + into, size < left ? size : left};
    if (count > 0 && out[count - 1u].guest_pa + out[count - 1u].size == range.guest_pa) {
      out[count - 1u].size += range.size;
    } else if (count < capacity) {
      out[count++] = range;
    } else {
      return ERR(RESULT_NOT_CONTIGUOUS, "address_map_translate: too many ranges");
    }
    gpu_va += range.size;
    size -= range.size;
  }
  *out_count = count;
  return OK;
}
