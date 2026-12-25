#include "gpu/memory/gmmu.h"

#include <string.h>

#define ADDRESS_LIMIT ((uint64_t)1 << GMMU_ADDRESS_BITS)

/* The first mapping at or after (space, gpu_va) in table order. */
static uint32_t lower_bound(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va) {
  uint32_t first = 0;
  uint32_t count = gmmu->count;
  while (count > 0) {
    const uint32_t half = count / 2u;
    const Gmmu_Mapping *middle = &gmmu->mappings[first + half];
    if (middle->space < space || (middle->space == space && middle->gpu_va < gpu_va)) {
      first += half + 1u;
      count -= half + 1u;
    } else {
      count = half;
    }
  }
  return first;
}

/* The index of the mapping that starts at gpu_va, or gmmu->count. */
static uint32_t find_start(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va) {
  const uint32_t at = lower_bound(gmmu, space, gpu_va);
  if (at < gmmu->count && gmmu->mappings[at].space == space &&
      gmmu->mappings[at].gpu_va == gpu_va) {
    return at;
  }
  return gmmu->count;
}

static void remove_mappings(Gmmu *gmmu, uint32_t at, uint32_t count) {
  memmove(&gmmu->mappings[at], &gmmu->mappings[at + count],
          (size_t)(gmmu->count - at - count) * sizeof gmmu->mappings[0]);
  gmmu->count -= count;
}

Error gmmu_map(Gmmu *gmmu, uint32_t space, uint64_t gpu_va, uint64_t size, uint64_t gva,
               uint32_t kind) {
  if (space >= GMMU_SPACE_COUNT || size == 0 || gpu_va >= ADDRESS_LIMIT ||
      size > ADDRESS_LIMIT - gpu_va) {
    return ERR(RESULT_INVALID_ARGUMENT, "gmmu_map: bad space or range");
  }
  const uint32_t at = lower_bound(gmmu, space, gpu_va);
  if (at < gmmu->count) {
    const Gmmu_Mapping *next = &gmmu->mappings[at];
    if (next->space == space && next->gpu_va - gpu_va < size) {
      return ERR(RESULT_INVALID_ARGUMENT, "gmmu_map: overlaps a mapping");
    }
  }
  if (at > 0) {
    const Gmmu_Mapping *previous = &gmmu->mappings[at - 1u];
    if (previous->space == space && gpu_va - previous->gpu_va < previous->size) {
      return ERR(RESULT_INVALID_ARGUMENT, "gmmu_map: overlaps a mapping");
    }
  }
  if (gmmu->count == GMMU_MAPPING_CAPACITY) {
    return ERR(RESULT_OUT_OF_MEMORY, "gmmu_map: table full");
  }
  memmove(&gmmu->mappings[at + 1u], &gmmu->mappings[at],
          (size_t)(gmmu->count - at) * sizeof gmmu->mappings[0]);
  gmmu->mappings[at] =
      (Gmmu_Mapping){.gpu_va = gpu_va, .size = size, .gva = gva, .space = space, .kind = kind};
  gmmu->count++;
  return OK;
}

bool gmmu_unmap(Gmmu *gmmu, uint32_t space, uint64_t gpu_va) {
  const uint32_t at = find_start(gmmu, space, gpu_va);
  if (at == gmmu->count) return false;
  remove_mappings(gmmu, at, 1);
  return true;
}

void gmmu_unmap_space(Gmmu *gmmu, uint32_t space) {
  const uint32_t first = lower_bound(gmmu, space, 0);
  remove_mappings(gmmu, first, lower_bound(gmmu, space + 1u, 0) - first);
}

bool gmmu_set_kind(Gmmu *gmmu, uint32_t space, uint64_t gpu_va, uint32_t kind) {
  const uint32_t at = find_start(gmmu, space, gpu_va);
  if (at == gmmu->count) return false;
  gmmu->mappings[at].kind = kind;
  return true;
}

const Gmmu_Mapping *gmmu_find(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va) {
  uint32_t at = lower_bound(gmmu, space, gpu_va);
  if (at < gmmu->count && gmmu->mappings[at].space == space &&
      gmmu->mappings[at].gpu_va == gpu_va) {
    return &gmmu->mappings[at];
  }
  if (at == 0) return NULL;
  const Gmmu_Mapping *previous = &gmmu->mappings[at - 1u];
  return previous->space == space && gpu_va - previous->gpu_va < previous->size ? previous : NULL;
}

/* The guest memory at gpu_va: up to `size` bytes, no further than the end of
 * the mapping. */
static Error guest_span(const Gmmu *gmmu, uint32_t space, uint64_t gpu_va, uint64_t size,
                        uint64_t *out_gva, uint64_t *out_size) {
  const Gmmu_Mapping *mapping = gmmu_find(gmmu, space, gpu_va);
  if (!mapping) return ERR(RESULT_MEMORY_FAULT, "gmmu: GPU address not mapped");
  const uint64_t offset = gpu_va - mapping->gpu_va;
  const uint64_t left = mapping->size - offset;
  *out_gva = mapping->gva + offset;
  *out_size = size < left ? size : left;
  return OK;
}

Error gmmu_translate(const Gmmu *gmmu, VMM_Context *vmm, uint32_t space, uint64_t gpu_va,
                     uint64_t size, uint32_t perms, Gpu_Range *out, uint32_t capacity,
                     uint32_t *out_count) {
  if (size == 0) return ERR(RESULT_INVALID_ARGUMENT, "gmmu_translate: size is 0");
  uint32_t count = 0;
  uint64_t end = 0;
  while (size > 0) {
    uint64_t gva = 0;
    uint64_t span = 0;
    Error err = guest_span(gmmu, space, gpu_va, size, &gva, &span);
    if (err.code != RESULT_OK) return err;
    gpu_va += span;
    size -= span;
    while (span > 0) {
      Gpu_Range range;
      err = vmm_guest_to_physical(vmm, gva, span, perms, &range.guest_pa, &range.size);
      if (err.code != RESULT_OK) return err;
      if (count > 0 && range.guest_pa == end) {
        out[count - 1u].size += range.size;
      } else if (count < capacity) {
        out[count++] = range;
      } else {
        return ERR(RESULT_NOT_CONTIGUOUS, "gmmu_translate: too many ranges");
      }
      end = range.guest_pa + range.size;
      gva += range.size;
      span -= range.size;
    }
  }
  *out_count = count;
  return OK;
}

Error gmmu_read(const Gmmu *gmmu, VMM_Context *vmm, uint32_t space, uint64_t gpu_va, void *out,
                uint64_t size) {
  /* Checked in full first, so that a failure leaves `out` alone. */
  for (uint64_t done = 0; done < size;) {
    uint64_t gva = 0, span = 0, guest_pa = 0, contiguous = 0;
    Error err = guest_span(gmmu, space, gpu_va + done, size - done, &gva, &span);
    if (err.code != RESULT_OK) return err;
    err = vmm_guest_to_physical(vmm, gva, span, VMM_PERM_R, &guest_pa, &contiguous);
    if (err.code != RESULT_OK) return err;
    done += contiguous;
  }
  for (uint64_t done = 0; done < size;) {
    uint64_t gva = 0, span = 0;
    Error err = guest_span(gmmu, space, gpu_va + done, size - done, &gva, &span);
    if (err.code != RESULT_OK) return err;
    err = vmm_read_block(vmm, gva, (uint8_t *)out + done, span);
    if (err.code != RESULT_OK) return err;
    done += span;
  }
  return OK;
}
