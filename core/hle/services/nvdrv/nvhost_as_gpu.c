#include <string.h>

#include "common/log.h"
#include "hle/services/nvdrv/nvdrv.h"

static bool is_power_of_two(uint64_t value) { return value != 0 && (value & (value - 1u)) == 0; }
static bool is_aligned(uint64_t value, uint64_t alignment) { return (value & (alignment - 1u)) == 0; }
static uint64_t align_up(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1u) & ~(alignment - 1u);
}

static bool big_page_size_supported(uint32_t bytes) {
  return bytes == NVHOST_AS_BIG_PAGE_BYTES_64K || bytes == NVHOST_AS_BIG_PAGE_BYTES_128K;
}

static bool page_size_valid(const Nvhost_Address_Space *space, uint32_t bytes) {
  return bytes == NVHOST_AS_SMALL_PAGE_BYTES || bytes == space->big_page_size;
}

/* [offset, offset + size) lies inside the address space. No overflow. */
static bool in_space(const Nvhost_Address_Space *space, uint64_t offset, uint64_t size) {
  return offset != 0 && offset >= space->start && offset < space->end &&
         size <= space->end - offset;
}

static bool overlaps(const Nvhost_As_Range *range, uint64_t offset, uint64_t size) {
  return offset < range->offset + range->size && range->offset < offset + size;
}

static bool contains(const Nvhost_As_Range *range, uint64_t offset, uint64_t size) {
  return offset >= range->offset && offset - range->offset < range->size &&
         size <= range->size - (offset - range->offset);
}

/* The first range of `kind` (FREE: of either kind) touching the bytes. */
static Nvhost_As_Range *find_overlap(Nvhost_As_Table *table, uint32_t address_space,
                                     Nvhost_As_Range_Kind kind, uint64_t offset, uint64_t size) {
  for (uint32_t i = 0; i < NVHOST_AS_RANGE_CAPACITY; i++) {
    Nvhost_As_Range *range = &table->ranges[i];
    if (range->kind == NVHOST_AS_RANGE_FREE || range->address_space != address_space) continue;
    if (kind != NVHOST_AS_RANGE_FREE && range->kind != kind) continue;
    if (overlaps(range, offset, size)) return range;
  }
  return NULL;
}

static Nvhost_As_Range *free_range(Nvhost_As_Table *table) {
  for (uint32_t i = 0; i < NVHOST_AS_RANGE_CAPACITY; i++) {
    if (table->ranges[i].kind == NVHOST_AS_RANGE_FREE) return &table->ranges[i];
  }
  log_warn("[nvhost-as-gpu] no free range record");
  return NULL;
}

/* The lowest free address in the page size's region; 0 if nothing fits. */
static uint64_t find_free(Nvhost_As_Table *table, uint32_t address_space, uint32_t page_size,
                          uint64_t size, uint64_t alignment) {
  const Nvhost_Address_Space *space = &table->spaces[address_space];
  const bool small = page_size == NVHOST_AS_SMALL_PAGE_BYTES;
  const uint64_t end = small ? space->split : space->end;
  uint64_t offset = align_up(small ? space->start : space->split, alignment);
  if (offset == 0) offset = alignment;
  while (offset < end && size <= end - offset) {
    const Nvhost_As_Range *taken =
        find_overlap(table, address_space, NVHOST_AS_RANGE_FREE, offset, size);
    if (!taken) return offset;
    offset = align_up(taken->offset + taken->size, alignment);
  }
  return 0;
}

static void drop_range(Nvdrv_Context *nvdrv, Nvhost_As_Range *range) {
  if (range->kind == NVHOST_AS_RANGE_MAPPING) {
    (void)gmmu_unmap(&nvdrv->gpu.gmmu, range->address_space, range->offset);
    nvmap_release(&nvdrv->nvmap, range->nvmap_handle);
  }
  memset(range, 0, sizeof(*range));
}

void nvhost_as_retain(Nvdrv_Context *nvdrv, uint32_t address_space) {
  nvdrv->address_spaces.spaces[address_space].references++;
}

void nvhost_as_release(Nvdrv_Context *nvdrv, uint32_t address_space) {
  Nvhost_As_Table *table = &nvdrv->address_spaces;
  Nvhost_Address_Space *space = &table->spaces[address_space];
  if (--space->references > 0) return;
  gmmu_unmap_space(&nvdrv->gpu.gmmu, address_space); /* at once, not one by one */
  for (uint32_t i = 0; i < NVHOST_AS_RANGE_CAPACITY; i++) {
    Nvhost_As_Range *range = &table->ranges[i];
    if (range->kind != NVHOST_AS_RANGE_FREE && range->address_space == address_space) {
      drop_range(nvdrv, range);
    }
  }
  memset(space, 0, sizeof(*space));
}

const Nvhost_As_Range *nvhost_as_find_mapping(const Nvhost_As_Table *table, uint32_t address_space,
                                              uint64_t gpu_va) {
  for (uint32_t i = 0; i < NVHOST_AS_RANGE_CAPACITY; i++) {
    const Nvhost_As_Range *range = &table->ranges[i];
    if (range->kind == NVHOST_AS_RANGE_MAPPING && range->address_space == address_space &&
        contains(range, gpu_va, 1)) {
      return range;
    }
  }
  return NULL;
}

static Nv_Error as_open(Nvdrv_Context *nvdrv, uint32_t *out_instance) {
  for (uint32_t i = 0; i < NVHOST_AS_CAPACITY; i++) {
    Nvhost_Address_Space *space = &nvdrv->address_spaces.spaces[i];
    if (space->references > 0) continue;
    memset(space, 0, sizeof(*space));
    space->references = 1;
    *out_instance = i;
    return NV_ERROR_SUCCESS;
  }
  return NV_ERROR_INSUFFICIENT_MEMORY;
}

static Nvhost_Address_Space *ready_space(Nvdrv_Context *nvdrv, uint32_t instance) {
  Nvhost_Address_Space *space = &nvdrv->address_spaces.spaces[instance];
  return space->initialized ? space : NULL;
}

static Nv_Error ioctl_bind_channel(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint32_t file = 0;
  uint32_t channel = 0;
  memcpy(&file, ioctl->argument, sizeof file);
  if (!ready_space(nvdrv, instance)) return NV_ERROR_INVALID_STATE;
  if (!nvdrv_file_instance(nvdrv, file, &nvhost_gpu_device, &channel)) {
    return NV_ERROR_BAD_PARAMETER;
  }
  return nvhost_gpu_bind_address_space(nvdrv, channel, instance);
}

static Nv_Error ioctl_alloc_space(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Alloc_Space_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nvhost_Address_Space *space = ready_space(nvdrv, instance);
  if (!space) return NV_ERROR_INVALID_STATE;
  if (args.pages == 0 || !page_size_valid(space, args.page_size)) return NV_ERROR_BAD_PARAMETER;
  Nvhost_As_Table *table = &nvdrv->address_spaces;
  const uint64_t size = (uint64_t)args.pages * args.page_size;
  uint64_t offset = args.offset;
  if (args.flags & NVHOST_AS_SPACE_FIXED) {
    if (!is_aligned(offset, args.page_size) || !in_space(space, offset, size)) {
      return NV_ERROR_BAD_PARAMETER;
    }
    if (find_overlap(table, instance, NVHOST_AS_RANGE_FREE, offset, size)) {
      return NV_ERROR_INSUFFICIENT_MEMORY;
    }
  } else {
    if (offset != 0 && (!is_power_of_two(offset) || offset > NVHOST_AS_VA_LIMIT)) {
      return NV_ERROR_BAD_PARAMETER;
    }
    const uint64_t alignment = offset > args.page_size ? offset : args.page_size;
    offset = find_free(table, instance, args.page_size, size, alignment);
    if (offset == 0) return NV_ERROR_INSUFFICIENT_MEMORY;
  }
  Nvhost_As_Range *range = free_range(table);
  if (!range) return NV_ERROR_INSUFFICIENT_MEMORY;
  *range = (Nvhost_As_Range){.kind = NVHOST_AS_RANGE_RESERVATION,
                             .address_space = instance,
                             .offset = offset,
                             .size = size,
                             .page_size = args.page_size,
                             .flags = args.flags};
  args.offset = offset;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_free_space(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Free_Space_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (!ready_space(nvdrv, instance)) return NV_ERROR_INVALID_STATE;
  Nvhost_As_Table *table = &nvdrv->address_spaces;
  const uint64_t size = (uint64_t)args.pages * args.page_size;
  Nvhost_As_Range *reservation =
      size ? find_overlap(table, instance, NVHOST_AS_RANGE_RESERVATION, args.offset, 1) : NULL;
  if (!reservation || reservation->offset != args.offset || reservation->size != size ||
      reservation->page_size != args.page_size) {
    return NV_ERROR_BAD_PARAMETER;
  }
  /* A mapping overlaps a reservation only by lying inside it. */
  for (uint32_t i = 0; i < NVHOST_AS_RANGE_CAPACITY; i++) {
    Nvhost_As_Range *range = &table->ranges[i];
    if (range->kind == NVHOST_AS_RANGE_MAPPING && range->address_space == instance &&
        overlaps(range, args.offset, size)) {
      drop_range(nvdrv, range);
    }
  }
  drop_range(nvdrv, reservation);
  return NV_ERROR_SUCCESS;
}

/* MAP_BUFFER_EX with MODIFY: offset names the mapping, buffer_offset and
 * mapping_size the part of it whose kind changes. */
static Nv_Error modify_mapping(Nvdrv_Context *nvdrv, uint32_t instance,
                               const Nvhost_As_Map_Buffer_Ex_Args *args) {
  Nvhost_As_Range *mapping = find_overlap(&nvdrv->address_spaces, instance,
                                          NVHOST_AS_RANGE_MAPPING, args->offset, 1);
  if (!mapping || args->buffer_offset >= mapping->size) return NV_ERROR_BAD_PARAMETER;
  const uint64_t start = args->offset + args->buffer_offset;
  if (!contains(mapping, start, args->mapping_size)) return NV_ERROR_BAD_PARAMETER;
  const uint64_t rest = mapping->offset + mapping->size - start;
  if (start != mapping->offset || (args->mapping_size != 0 && args->mapping_size != rest)) {
    log_warn("[nvhost-as-gpu] changing the kind of part of a mapping is not implemented");
    return NV_ERROR_NOT_SUPPORTED;
  }
  if (args->kind != NVHOST_AS_KIND_DEFAULT) {
    mapping->memory_kind = args->kind;
    (void)gmmu_set_kind(&nvdrv->gpu.gmmu, instance, mapping->offset, args->kind);
  }
  return NV_ERROR_SUCCESS;
}

/* Fills in the page size and address it chose. */
static Nv_Error map_buffer(Nvdrv_Context *nvdrv, uint32_t instance,
                           Nvhost_As_Map_Buffer_Ex_Args *args) {
  const Nvhost_Address_Space *space = ready_space(nvdrv, instance);
  if (!space) return NV_ERROR_INVALID_STATE;
  if (args->flags & NVHOST_AS_MAP_MODIFY) return modify_mapping(nvdrv, instance, args);

  const Nvmap_Object *object = nvmap_find(&nvdrv->nvmap, args->nvmap_handle);
  if (!object || object->address == 0) return NV_ERROR_BAD_PARAMETER;
  const uint64_t object_size = align_up(object->size, NVMAP_PAGE_BYTES);
  if (!is_aligned(args->buffer_offset, NVMAP_PAGE_BYTES) || args->buffer_offset >= object_size ||
      args->mapping_size > object_size - args->buffer_offset) {
    return NV_ERROR_BAD_PARAMETER;
  }
  const uint64_t size = args->mapping_size ? align_up(args->mapping_size, NVMAP_PAGE_BYTES)
                                           : object_size - args->buffer_offset;

  Nvhost_As_Table *table = &nvdrv->address_spaces;
  const bool fixed = (args->flags & NVHOST_AS_MAP_FIXED) != 0;
  const Nvhost_As_Range *reservation =
      fixed ? find_overlap(table, instance, NVHOST_AS_RANGE_RESERVATION, args->offset, 1) : NULL;
  uint32_t page_size = args->page_size;
  if (page_size == 0) {
    if (reservation) {
      page_size = reservation->page_size;
    } else {
      page_size = object->align >= space->big_page_size ? space->big_page_size
                                                        : NVHOST_AS_SMALL_PAGE_BYTES;
    }
  }
  if (!page_size_valid(space, page_size)) return NV_ERROR_BAD_PARAMETER;

  uint64_t offset = args->offset;
  if (fixed) {
    if (!reservation || !is_aligned(offset, page_size) || !contains(reservation, offset, size) ||
        find_overlap(table, instance, NVHOST_AS_RANGE_MAPPING, offset, size)) {
      return NV_ERROR_BAD_PARAMETER;
    }
  } else {
    /* The field doubles as an alignment (switchbrew); libnx leaves it 0. */
    const bool stricter =
        is_power_of_two(offset) && offset > page_size && offset <= NVHOST_AS_VA_LIMIT;
    offset = find_free(table, instance, page_size, size, stricter ? offset : page_size);
    if (offset == 0) return NV_ERROR_INSUFFICIENT_MEMORY;
  }
  Nvhost_As_Range *range = free_range(table);
  if (!range) return NV_ERROR_INSUFFICIENT_MEMORY;
  const uint32_t kind = args->kind == NVHOST_AS_KIND_DEFAULT ? object->kind : args->kind;
  if (gmmu_map(&nvdrv->gpu.gmmu, instance, offset, size, object->address + args->buffer_offset,
               kind)
          .code != RESULT_OK) {
    return NV_ERROR_INSUFFICIENT_MEMORY;
  }
  *range = (Nvhost_As_Range){
      .kind = NVHOST_AS_RANGE_MAPPING,
      .address_space = instance,
      .offset = offset,
      .size = size,
      .page_size = page_size,
      .flags = args->flags,
      .nvmap_handle = args->nvmap_handle,
      .memory_kind = kind,
      .buffer_offset = args->buffer_offset,
  };
  (void)nvmap_retain(&nvdrv->nvmap, args->nvmap_handle);
  args->page_size = page_size;
  args->offset = offset;
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_map_buffer(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Map_Buffer_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  Nvhost_As_Map_Buffer_Ex_Args full = {.flags = args.flags & ~NVHOST_AS_MAP_MODIFY,
                                       .kind = NVHOST_AS_KIND_DEFAULT,
                                       .nvmap_handle = args.nvmap_handle,
                                       .offset = args.offset};
  const Nv_Error error = map_buffer(nvdrv, instance, &full);
  if (error != NV_ERROR_SUCCESS) return error;
  args.offset = full.offset;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_map_buffer_ex(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Map_Buffer_Ex_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nv_Error error = map_buffer(nvdrv, instance, &args);
  if (error != NV_ERROR_SUCCESS) return error;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_unmap_buffer(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint64_t offset = 0;
  memcpy(&offset, ioctl->argument, sizeof offset);
  if (!ready_space(nvdrv, instance)) return NV_ERROR_INVALID_STATE;
  Nvhost_As_Range *mapping =
      find_overlap(&nvdrv->address_spaces, instance, NVHOST_AS_RANGE_MAPPING, offset, 1);
  if (!mapping || mapping->offset != offset) return NV_ERROR_BAD_PARAMETER;
  drop_range(nvdrv, mapping);
  return NV_ERROR_SUCCESS;
}

static Nv_Error initialize(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t big_page_size,
                           uint64_t start, uint64_t split, uint64_t end) {
  Nvhost_Address_Space *space = &nvdrv->address_spaces.spaces[instance];
  if (space->initialized) return NV_ERROR_INVALID_STATE;
  space->big_page_size = big_page_size;
  space->start = start;
  space->split = split;
  space->end = end;
  space->initialized = true;
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_alloc_as(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Alloc_As_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (args.big_page_size == 0) args.big_page_size = NVHOST_AS_BIG_PAGE_BYTES_128K;
  if (!big_page_size_supported(args.big_page_size)) return NV_ERROR_BAD_PARAMETER;
  return initialize(nvdrv, instance, args.big_page_size, NVHOST_AS_DEFAULT_START,
                    NVHOST_AS_DEFAULT_SPLIT, NVHOST_AS_DEFAULT_END);
}

static Nv_Error ioctl_alloc_as_ex(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Alloc_As_Ex_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  uint32_t big_page_size = NVHOST_AS_BIG_PAGE_BYTES_128K;
  if (big_page_size_supported(args.big_page_size_or_flags)) {
    big_page_size = args.big_page_size_or_flags;
  } else if (big_page_size_supported(args.flags_or_big_page_size)) {
    big_page_size = args.flags_or_big_page_size;
  }
  if (args.va_range_start == 0 && args.va_range_end == 0 && args.va_range_split == 0) {
    args.va_range_start = NVHOST_AS_DEFAULT_START;
    args.va_range_split = NVHOST_AS_DEFAULT_SPLIT;
    args.va_range_end = NVHOST_AS_DEFAULT_END;
  }
  const uint64_t bounds = args.va_range_start | args.va_range_split | args.va_range_end;
  if (args.va_range_start >= args.va_range_split || args.va_range_split >= args.va_range_end ||
      args.va_range_end > NVHOST_AS_VA_LIMIT || !is_aligned(bounds, NVHOST_AS_SMALL_PAGE_BYTES)) {
    return NV_ERROR_BAD_PARAMETER;
  }
  return initialize(nvdrv, instance, big_page_size, args.va_range_start, args.va_range_split,
                    args.va_range_end);
}

static Nv_Error ioctl_get_va_regions(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_As_Get_Va_Regions_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nvhost_Address_Space *space = ready_space(nvdrv, instance);
  if (!space) return NV_ERROR_INVALID_STATE;
  args.buffer_size = sizeof args.regions;
  args.regions[0] =
      (Nvhost_As_Va_Region){.offset = space->start,
                            .page_size = NVHOST_AS_SMALL_PAGE_BYTES,
                            .pages = (space->split - space->start) / NVHOST_AS_SMALL_PAGE_BYTES};
  args.regions[1] = (Nvhost_As_Va_Region){.offset = space->split,
                                          .page_size = space->big_page_size,
                                          .pages = (space->end - space->split) / space->big_page_size};
  memcpy(ioctl->argument, &args, sizeof args);
  const uint64_t bytes = ioctl->inline_out.size < sizeof args.regions ? ioctl->inline_out.size
                                                                      : sizeof args.regions;
  if (bytes > 0 && ipc_buffer_write(ioctl->ipc, &ioctl->inline_out, 0, args.regions, bytes) !=
                       HLE_RESULT_SUCCESS) {
    return NV_ERROR_INVALID_ADDRESS;
  }
  return NV_ERROR_SUCCESS;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVHOST_AS_IOCTL_BIND_CHANNEL, sizeof(uint32_t), ioctl_bind_channel, "BIND_CHANNEL"},
    {NVHOST_AS_IOCTL_ALLOC_SPACE, sizeof(Nvhost_As_Alloc_Space_Args), ioctl_alloc_space,
     "ALLOC_SPACE"},
    {NVHOST_AS_IOCTL_FREE_SPACE, sizeof(Nvhost_As_Free_Space_Args), ioctl_free_space,
     "FREE_SPACE"},
    {NVHOST_AS_IOCTL_MAP_BUFFER, sizeof(Nvhost_As_Map_Buffer_Args), ioctl_map_buffer,
     "MAP_BUFFER"},
    {NVHOST_AS_IOCTL_UNMAP_BUFFER, sizeof(uint64_t), ioctl_unmap_buffer, "UNMAP_BUFFER"},
    {NVHOST_AS_IOCTL_MAP_BUFFER_EX, sizeof(Nvhost_As_Map_Buffer_Ex_Args), ioctl_map_buffer_ex,
     "MAP_BUFFER_EX"},
    {NVHOST_AS_IOCTL_ALLOC_AS, sizeof(Nvhost_As_Alloc_As_Args), ioctl_alloc_as, "ALLOC_AS"},
    {NVHOST_AS_IOCTL_GET_VA_REGIONS, sizeof(Nvhost_As_Get_Va_Regions_Args), ioctl_get_va_regions,
     "GET_VA_REGIONS"},
    {NVHOST_AS_IOCTL_ALLOC_AS_EX, sizeof(Nvhost_As_Alloc_As_Ex_Args), ioctl_alloc_as_ex,
     "ALLOC_AS_EX"},
};

const Nv_Device nvhost_as_gpu_device = {
    .path = NVHOST_AS_GPU_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
    .open = as_open,
    .close = nvhost_as_release,
};
