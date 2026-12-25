#include "hle/services/nvdrv/nvhost_host1x.h"

#include <string.h>

#include "common/log.h"
#include "gpu/command_stream.h"
#include "hle/services/nvdrv/nvdrv.h"

/* A syncpoint compares as a signed difference: one step stays below this. */
#define MAX_INCREMENTS ((uint64_t)INT32_MAX)

static Nvhost_Host1x_Engine *engine_at(Nvdrv_Context *nvdrv, uint32_t instance) {
  return &nvdrv->host1x.engines[instance];
}

/* ------------------------------------------------------------------ */
/* Device addresses.                                                    */
/* ------------------------------------------------------------------ */

static uint64_t align_up(uint64_t value, uint64_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

static bool mapped_anywhere(const Nvhost_Host1x_Mapping *mapping) {
  for (uint32_t i = 0; i < NVHOST_HOST1X_ENGINE_COUNT; i++) {
    if (mapping->maps[i] > 0) return true;
  }
  return false;
}

/* The lowest address with `size` free bytes, or 0. Every pass that finds an
 * overlap moves past that mapping, so there is at most one per mapping. */
static uint32_t find_address(const Nvhost_Host1x *host1x, uint64_t size, uint64_t align) {
  uint64_t address = align_up(NVHOST_HOST1X_ADDRESS_START, align);
  bool moved = true;
  while (moved) {
    if (address + size > NVHOST_HOST1X_ADDRESS_LIMIT) return 0;
    moved = false;
    for (uint32_t i = 0; i < NVMAP_CAPACITY; i++) {
      const Nvhost_Host1x_Mapping *other = &host1x->mappings[i];
      const uint64_t end = (uint64_t)other->address + other->size;
      if (other->address == 0 || address >= end || other->address >= address + size) continue;
      address = align_up(end, align);
      moved = true;
    }
  }
  return (uint32_t)address;
}

static Nv_Error map_buffer(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t handle,
                           uint32_t *out_address) {
  const Nvmap_Object *object = nvmap_find(&nvdrv->nvmap, handle);
  if (!object) return NV_ERROR_BAD_PARAMETER;
  if (object->address == 0) return NV_ERROR_INVALID_STATE;
  Nvhost_Host1x_Mapping *mapping = &nvdrv->host1x.mappings[handle - 1u];
  if (mapping->address == 0) {
    const uint64_t size = align_up(object->size, NVMAP_PAGE_BYTES);
    const uint64_t align = object->align > NVHOST_HOST1X_ADDRESS_ALIGN
                               ? object->align
                               : NVHOST_HOST1X_ADDRESS_ALIGN;
    const uint32_t address = find_address(&nvdrv->host1x, size, align);
    if (address == 0) return NV_ERROR_INSUFFICIENT_MEMORY;
    (void)nvmap_retain(&nvdrv->nvmap, handle);
    mapping->address = address;
    mapping->size = (uint32_t)size;
  }
  mapping->maps[instance]++;
  *out_address = mapping->address;
  return NV_ERROR_SUCCESS;
}

static void drop_if_unmapped(Nvdrv_Context *nvdrv, uint32_t handle) {
  Nvhost_Host1x_Mapping *mapping = &nvdrv->host1x.mappings[handle - 1u];
  if (mapping->address == 0 || mapped_anywhere(mapping)) return;
  memset(mapping, 0, sizeof(*mapping));
  nvmap_release(&nvdrv->nvmap, handle);
}

static bool unmap_buffer(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t handle) {
  if (handle == 0 || handle > NVMAP_CAPACITY) return false;
  Nvhost_Host1x_Mapping *mapping = &nvdrv->host1x.mappings[handle - 1u];
  if (mapping->maps[instance] == 0) return false;
  mapping->maps[instance]--;
  drop_if_unmapped(nvdrv, handle);
  return true;
}

/* ------------------------------------------------------------------ */
/* Open and close.                                                      */
/* ------------------------------------------------------------------ */

static Nv_Error open_engine(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t *out_instance) {
  Nvhost_Host1x_Engine *engine = engine_at(nvdrv, instance);
  if (engine->syncpoint_id == SYNCPOINT_NONE) {
    engine->syncpoint_id = syncpoint_allocate(&nvdrv->syncpoints);
    if (engine->syncpoint_id == SYNCPOINT_NONE) return NV_ERROR_INSUFFICIENT_MEMORY;
    log_info("[nvhost-host1x] engine %u is a stub: video completes but is not decoded", instance);
  }
  engine->open_files++;
  *out_instance = instance;
  return NV_ERROR_SUCCESS;
}

static Nv_Error open_nvdec(Nvdrv_Context *nvdrv, uint32_t *out_instance) {
  return open_engine(nvdrv, NVHOST_HOST1X_NVDEC, out_instance);
}

static Nv_Error open_vic(Nvdrv_Context *nvdrv, uint32_t *out_instance) {
  return open_engine(nvdrv, NVHOST_HOST1X_VIC, out_instance);
}

static void close_engine(Nvdrv_Context *nvdrv, uint32_t instance) {
  if (--engine_at(nvdrv, instance)->open_files > 0) return;
  for (uint32_t i = 0; i < NVMAP_CAPACITY; i++) {
    nvdrv->host1x.mappings[i].maps[instance] = 0;
    drop_if_unmapped(nvdrv, i + 1u);
  }
}

/* ------------------------------------------------------------------ */
/* Ioctls.                                                              */
/* ------------------------------------------------------------------ */

static Nv_Error ioctl_submit_stub(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Host1x_Submit_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const uint64_t increments_at =
      sizeof args + (uint64_t)args.command_buffer_count * sizeof(Nvhost_Host1x_Command_Buffer) +
      (uint64_t)args.relocation_count * (sizeof(Nvhost_Host1x_Relocation) + sizeof(uint32_t));
  const uint64_t thresholds_at =
      increments_at + (uint64_t)args.increment_count * sizeof(Nvhost_Host1x_Increment);
  if (thresholds_at + (uint64_t)args.fence_count * sizeof(uint32_t) > ioctl->argument_size) {
    return NV_ERROR_INVALID_SIZE;
  }
  if (args.fence_count > args.increment_count) return NV_ERROR_BAD_PARAMETER;

  const uint8_t *command_buffers = ioctl->argument + sizeof args;
  for (uint32_t i = 0; i < args.command_buffer_count; i++) {
    Nvhost_Host1x_Command_Buffer buffer;
    memcpy(&buffer, command_buffers + i * sizeof buffer, sizeof buffer);
    if (!nvmap_find(&nvdrv->nvmap, buffer.nvmap_handle)) return NV_ERROR_BAD_PARAMETER;
  }
  const uint8_t *increments = ioctl->argument + increments_at;
  uint64_t total = 0;
  for (uint32_t i = 0; i < args.increment_count; i++) {
    Nvhost_Host1x_Increment increment;
    memcpy(&increment, increments + i * sizeof increment, sizeof increment);
    if (!syncpoint_id_valid(increment.syncpoint_id) ||
        !nvdrv->syncpoints.points[increment.syncpoint_id].allocated) {
      return NV_ERROR_BAD_PARAMETER;
    }
    total += increment.count;
  }
  if (total > MAX_INCREMENTS) return NV_ERROR_BAD_PARAMETER;
  if (!gpu_ring_has_room(args.increment_count, sizeof(Gpu_Command_Syncpoint))) {
    return NV_ERROR_BUSY;
  }

  for (uint32_t i = 0; i < args.increment_count; i++) {
    Nvhost_Host1x_Increment increment;
    memcpy(&increment, increments + i * sizeof increment, sizeof increment);
    const uint32_t threshold =
        syncpoint_reserve(&nvdrv->syncpoints, increment.syncpoint_id, increment.count);
    /* The stub engine: done as soon as it is submitted. */
    (void)gpu_decoder_signal(&nvdrv->gpu, increment.syncpoint_id, threshold);
    if (i < args.fence_count) {
      memcpy(ioctl->argument + thresholds_at + i * sizeof threshold, &threshold, sizeof threshold);
    }
  }
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_syncpoint(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_Host1x_Get_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (args.index != 0) return NV_ERROR_BAD_PARAMETER;
  args.value = engine_at(nvdrv, instance)->syncpoint_id;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_waitbase(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  Nvhost_Host1x_Get_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  args.value = 0;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_submit_timeout(Nvdrv_Context *nvdrv, uint32_t instance,
                                         Nv_Ioctl *ioctl) {
  memcpy(&engine_at(nvdrv, instance)->submit_timeout, ioctl->argument, sizeof(uint32_t));
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_clk_rate(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_Host1x_Clock_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  engine_at(nvdrv, instance)->clock_khz = args.rate_khz;
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_clk_rate(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_Host1x_Clock_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const uint32_t set = engine_at(nvdrv, instance)->clock_khz;
  args.rate_khz = set != 0 ? set : NVHOST_HOST1X_DEFAULT_CLOCK_KHZ;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

/* The list behind a MAP or UNMAP header; false if it does not fit. */
static bool buffer_list(const Nv_Ioctl *ioctl, uint32_t *out_count, uint8_t **out_list) {
  Nvhost_Host1x_Map_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (args.count > (ioctl->argument_size - sizeof args) / sizeof(Nvhost_Host1x_Buffer)) {
    return false;
  }
  *out_count = args.count;
  *out_list = ioctl->argument + sizeof args;
  return true;
}

static uint32_t handle_in(const uint8_t *list, uint32_t index) {
  Nvhost_Host1x_Buffer buffer;
  memcpy(&buffer, list + index * sizeof buffer, sizeof buffer);
  return buffer.nvmap_handle;
}

static Nv_Error ioctl_map_cmd_buffer(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint32_t count = 0;
  uint8_t *list = NULL;
  if (!buffer_list(ioctl, &count, &list)) return NV_ERROR_INVALID_SIZE;
  for (uint32_t i = 0; i < count; i++) {
    Nvhost_Host1x_Buffer buffer = {.nvmap_handle = handle_in(list, i)};
    const Nv_Error error = map_buffer(nvdrv, instance, buffer.nvmap_handle, &buffer.address);
    if (error != NV_ERROR_SUCCESS) {
      log_warn("[nvhost-host1x] cannot map nvmap object %u", buffer.nvmap_handle);
      while (i-- > 0) (void)unmap_buffer(nvdrv, instance, handle_in(list, i));
      return error;
    }
    memcpy(list + i * sizeof buffer, &buffer, sizeof buffer);
  }
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_unmap_cmd_buffer(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint32_t count = 0;
  uint8_t *list = NULL;
  if (!buffer_list(ioctl, &count, &list)) return NV_ERROR_INVALID_SIZE;
  Nv_Error error = NV_ERROR_SUCCESS;
  for (uint32_t i = 0; i < count; i++) {
    if (!unmap_buffer(nvdrv, instance, handle_in(list, i))) error = NV_ERROR_BAD_PARAMETER;
  }
  return error;
}

static Nv_Error ioctl_set_nvmap_fd(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint32_t file = 0;
  uint32_t unused = 0;
  memcpy(&file, ioctl->argument, sizeof file);
  if (!nvdrv_file_instance(nvdrv, file, &nvmap_device, &unused)) return NV_ERROR_BAD_PARAMETER;
  engine_at(nvdrv, instance)->nvmap_file = file;
  return NV_ERROR_SUCCESS;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVHOST_HOST1X_IOCTL_SUBMIT, sizeof(Nvhost_Host1x_Submit_Args), ioctl_submit_stub, "SUBMIT"},
    {NVHOST_HOST1X_IOCTL_GET_SYNCPOINT, sizeof(Nvhost_Host1x_Get_Args), ioctl_get_syncpoint,
     "GET_SYNCPOINT"},
    {NVHOST_HOST1X_IOCTL_GET_WAITBASE, sizeof(Nvhost_Host1x_Get_Args), ioctl_get_waitbase,
     "GET_WAITBASE"},
    {NVHOST_HOST1X_IOCTL_SET_SUBMIT_TIMEOUT, sizeof(uint32_t), ioctl_set_submit_timeout,
     "SET_SUBMIT_TIMEOUT"},
    {NVHOST_HOST1X_IOCTL_SET_CLK_RATE, sizeof(Nvhost_Host1x_Clock_Args), ioctl_set_clk_rate,
     "SET_CLK_RATE"},
    {NVHOST_HOST1X_IOCTL_MAP_CMD_BUFFER, sizeof(Nvhost_Host1x_Map_Args), ioctl_map_cmd_buffer,
     "MAP_CMD_BUFFER"},
    {NVHOST_HOST1X_IOCTL_UNMAP_CMD_BUFFER, sizeof(Nvhost_Host1x_Map_Args), ioctl_unmap_cmd_buffer,
     "UNMAP_CMD_BUFFER"},
    {NVHOST_HOST1X_IOCTL_GET_CLK_RATE_OLD, sizeof(Nvhost_Host1x_Clock_Args), ioctl_get_clk_rate,
     "GET_CLK_RATE"},
    {NVHOST_HOST1X_IOCTL_GET_CLK_RATE, sizeof(Nvhost_Host1x_Clock_Args), ioctl_get_clk_rate,
     "GET_CLK_RATE"},
    {NVHOST_HOST1X_IOCTL_SUBMIT_EX, sizeof(Nvhost_Host1x_Submit_Args), ioctl_submit_stub,
     "SUBMIT_EX"},
    {NVHOST_HOST1X_IOCTL_MAP_CMD_BUFFER_EX, sizeof(Nvhost_Host1x_Map_Args), ioctl_map_cmd_buffer,
     "MAP_CMD_BUFFER_EX"},
    {NVHOST_HOST1X_IOCTL_UNMAP_CMD_BUFFER_EX, sizeof(Nvhost_Host1x_Map_Args),
     ioctl_unmap_cmd_buffer, "UNMAP_CMD_BUFFER_EX"},
    {NVHOST_HOST1X_IOCTL_SET_NVMAP_FD, sizeof(uint32_t), ioctl_set_nvmap_fd, "SET_NVMAP_FD"},
};

const Nv_Device nvhost_nvdec_device = {
    .path = NVHOST_NVDEC_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
    .open = open_nvdec,
    .close = close_engine,
};

const Nv_Device nvhost_vic_device = {
    .path = NVHOST_VIC_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
    .open = open_vic,
    .close = close_engine,
};
