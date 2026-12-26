#include <string.h>

#include "common/log.h"
#include "gpu/decoder.h"
#include "hle/kernel/svc_sync.h"
#include "hle/services/nvdrv/nvdrv.h"

/* A syncpoint compares as a signed difference: one step stays below this. */
#define MAX_INCREMENTS ((uint64_t)INT32_MAX)
/* What a submission can queue besides its segments: a wait and a finish. */
#define SUBMIT_EXTRA_ITEMS 2u
#define SUBMIT_CHUNK_ENTRIES 64u

static const uint32_t k_classes[] = {0x902D, 0xB197, 0xB1C0, 0xB06F, 0xA140, 0xB0B5};

static Nvhost_Channel *channel_at(Nvdrv_Context *nvdrv, uint32_t instance) {
  return &nvdrv->channels.channels[instance];
}

static Nv_Error gpu_open(Nvdrv_Context *nvdrv, uint32_t *out_instance) {
  for (uint32_t i = 0; i < NVHOST_GPU_CHANNEL_CAPACITY; i++) {
    Nvhost_Channel *channel = channel_at(nvdrv, i);
    if (channel->in_use) continue;
    *channel = (Nvhost_Channel){.in_use = true,
                                .address_space = NVHOST_AS_NONE,
                                .syncpoint_id = SYNCPOINT_NONE,
                                .error_event = EVENT_NO_SLOT};
    *out_instance = i;
    return NV_ERROR_SUCCESS;
  }
  return NV_ERROR_INSUFFICIENT_MEMORY;
}

static void gpu_close(Nvdrv_Context *nvdrv, uint32_t instance) {
  Nvhost_Channel *channel = channel_at(nvdrv, instance);
  if (channel->address_space != NVHOST_AS_NONE) {
    gpu_channel_close(&nvdrv->gpu, instance);
    nvhost_as_release(nvdrv, channel->address_space);
  }
  if (channel->syncpoint_id != SYNCPOINT_NONE) {
    syncpoint_release(&nvdrv->syncpoints, channel->syncpoint_id);
  }
  if (channel->error_event != EVENT_NO_SLOT) {
    (void)event_pool_release_half(&nvdrv->hle->events, channel->error_event, false);
    svc_sync_sweep_events(nvdrv->hle);
  }
  memset(channel, 0, sizeof(*channel));
}

static Nv_Error gpu_query_event(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t event_id,
                                uint32_t *out_event_slot) {
  Nvhost_Channel *channel = channel_at(nvdrv, instance);
  if (event_id != NVHOST_GPU_EVENT_ERROR_NOTIFIER) {
    log_warn("[nvhost-gpu] event %u is not provided", event_id);
    return NV_ERROR_BAD_PARAMETER;
  }
  if (channel->error_event == EVENT_NO_SLOT) {
    svc_sync_sweep_events(nvdrv->hle);
    channel->error_event = event_pool_create(&nvdrv->hle->events);
    if (channel->error_event == EVENT_NO_SLOT) return NV_ERROR_INSUFFICIENT_MEMORY;
    (void)event_pool_release_half(&nvdrv->hle->events, channel->error_event, true);
  }
  *out_event_slot = channel->error_event;
  return NV_ERROR_SUCCESS;
}

Nv_Error nvhost_gpu_bind_address_space(Nvdrv_Context *nvdrv, uint32_t channel_index,
                                       uint32_t address_space) {
  Nvhost_Channel *channel = channel_at(nvdrv, channel_index);
  if (channel->address_space != NVHOST_AS_NONE) return NV_ERROR_INVALID_STATE;
  nvhost_as_retain(nvdrv, address_space);
  channel->address_space = address_space;
  gpu_channel_open(&nvdrv->gpu, channel_index, address_space);
  return NV_ERROR_SUCCESS;
}

/* Where a submission's entries are: behind the argument, or in the guest's
 * second buffer (`buffer` not NULL). */
typedef struct Entry_Source {
  const uint8_t *data;
  const IPC_Buffer *buffer;
  uint64_t bytes;
} Entry_Source;

static bool append_segments(Nvdrv_Context *nvdrv, uint32_t instance, const Nv_Ioctl *ioctl,
                            const Entry_Source *source, uint32_t count) {
  Nvhost_Gpu_Gpfifo_Entry entries[SUBMIT_CHUNK_ENTRIES];
  for (uint32_t done = 0; done < count;) {
    const uint32_t left = count - done;
    const uint32_t chunk = left < SUBMIT_CHUNK_ENTRIES ? left : SUBMIT_CHUNK_ENTRIES;
    const uint64_t offset = (uint64_t)done * sizeof entries[0];
    const uint64_t bytes = (uint64_t)chunk * sizeof entries[0];
    if (!source->buffer) {
      memcpy(entries, source->data + offset, bytes);
    } else if (ipc_buffer_read(ioctl->ipc, source->buffer, offset, entries, bytes) !=
               HLE_RESULT_SUCCESS) {
      return false;
    }
    for (uint32_t i = 0; i < chunk; i++) {
      gpu_channel_append(&nvdrv->gpu, instance,
                         (Gpu_Work){.kind = GPU_WORK_SEGMENT, .value = entries[i]});
    }
    done += chunk;
  }
  return true;
}

static Nv_Error submit(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl,
                       const Entry_Source *source) {
  const Nvhost_Channel *channel = channel_at(nvdrv, instance);
  Nvhost_Gpu_Submit_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (channel->syncpoint_id == SYNCPOINT_NONE) return NV_ERROR_INVALID_STATE;
  if (args.entry_count > channel->gpfifo_entry_count ||
      args.entry_count > source->bytes / sizeof(Nvhost_Gpu_Gpfifo_Entry) ||
      args.entry_count > GPU_CHANNEL_QUEUE_CAPACITY - SUBMIT_EXTRA_ITEMS) {
    return NV_ERROR_INVALID_SIZE;
  }
  const bool counts = (args.flags & NVHOST_GPU_SUBMIT_INCREMENT) != 0;
  const bool waits = (args.flags & NVHOST_GPU_SUBMIT_FENCE_WAIT) != 0;
  if (waits && (counts || !syncpoint_id_valid(args.fence.syncpoint_id))) {
    return NV_ERROR_BAD_PARAMETER;
  }
  const uint32_t by_driver = (args.flags & NVHOST_GPU_SUBMIT_FENCE_GET) ? 1u : 0u;
  const uint64_t increments = (counts ? (uint64_t)args.fence.value : 0u) + by_driver;
  if (increments > MAX_INCREMENTS) return NV_ERROR_BAD_PARAMETER;
  if (args.entry_count + SUBMIT_EXTRA_ITEMS > gpu_channel_room(&nvdrv->gpu, instance)) {
    return NV_ERROR_BUSY;
  }

  if (waits) {
    gpu_channel_append(&nvdrv->gpu, instance,
                       (Gpu_Work){.kind = GPU_WORK_WAIT,
                                  .syncpoint_id = args.fence.syncpoint_id,
                                  .value = args.fence.value});
  }
  if (!append_segments(nvdrv, instance, ioctl, source, args.entry_count)) {
    gpu_channel_discard(&nvdrv->gpu, instance);
    return NV_ERROR_INVALID_ADDRESS;
  }
  const uint32_t id = channel->syncpoint_id;
  const uint32_t threshold = syncpoint_reserve(&nvdrv->syncpoints, id, (uint32_t)increments);
  if (increments > 0) {
    gpu_channel_append(&nvdrv->gpu, instance,
                       (Gpu_Work){.kind = GPU_WORK_FINISH,
                                  .syncpoint_id = id,
                                  .value = (uint64_t)by_driver << 32 | threshold});
  }
  gpu_channel_commit(&nvdrv->gpu, instance);
  args.flags = 0;
  args.fence = (Nv_Fence){.syncpoint_id = id, .value = threshold};
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_submit_gpfifo(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  const Entry_Source source = {.data = ioctl->argument + sizeof(Nvhost_Gpu_Submit_Args),
                               .bytes = ioctl->argument_size - sizeof(Nvhost_Gpu_Submit_Args)};
  return submit(nvdrv, instance, ioctl, &source);
}

static Nv_Error ioctl_kickoff_pb(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  const Entry_Source source = {.buffer = &ioctl->inline_in, .bytes = ioctl->inline_in.size};
  return submit(nvdrv, instance, ioctl, &source);
}

static Nv_Error ioctl_alloc_gpfifo(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_Channel *channel = channel_at(nvdrv, instance);
  Nvhost_Gpu_Alloc_Gpfifo_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (channel->address_space == NVHOST_AS_NONE) return NV_ERROR_INVALID_STATE;
  if (channel->syncpoint_id != SYNCPOINT_NONE) return NV_ERROR_ALREADY_ALLOCATED;
  if (args.entry_count == 0) return NV_ERROR_BAD_PARAMETER;
  const uint32_t id = syncpoint_allocate(&nvdrv->syncpoints);
  if (id == SYNCPOINT_NONE) return NV_ERROR_INSUFFICIENT_MEMORY;
  channel->syncpoint_id = id;
  channel->gpfifo_entry_count = args.entry_count;
  args.fence = (Nv_Fence){.syncpoint_id = id, .value = nvdrv->syncpoints.points[id].max};
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_alloc_obj_ctx(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  Nvhost_Channel *channel = channel_at(nvdrv, instance);
  Nvhost_Gpu_Alloc_Obj_Ctx_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (channel->address_space == NVHOST_AS_NONE) return NV_ERROR_INVALID_STATE;
  for (uint32_t i = 0; i < sizeof(k_classes) / sizeof(k_classes[0]); i++) {
    if (k_classes[i] != args.class_number) continue;
    channel->object_class = args.class_number;
    args.object_id = 0;
    memcpy(ioctl->argument, &args, sizeof args);
    return NV_ERROR_SUCCESS;
  }
  return NV_ERROR_BAD_PARAMETER;
}

static Nv_Error ioctl_set_nvmap_fd(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  uint32_t file = 0;
  uint32_t unused = 0;
  memcpy(&file, ioctl->argument, sizeof file);
  if (!nvdrv_file_instance(nvdrv, file, &nvmap_device, &unused)) return NV_ERROR_BAD_PARAMETER;
  channel_at(nvdrv, instance)->nvmap_file = file;
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_timeout(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  memcpy(&channel_at(nvdrv, instance)->timeout, ioctl->argument, sizeof(uint32_t));
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_priority(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  memcpy(&channel_at(nvdrv, instance)->priority, ioctl->argument, sizeof(uint32_t));
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_timeslice(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  memcpy(&channel_at(nvdrv, instance)->timeslice, ioctl->argument, sizeof(uint32_t));
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_user_data(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  memcpy(&channel_at(nvdrv, instance)->user_data, ioctl->argument, sizeof(uint64_t));
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_user_data(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  memcpy(ioctl->argument, &channel_at(nvdrv, instance)->user_data, sizeof(uint64_t));
  return NV_ERROR_SUCCESS;
}

/* Accepted and dropped: nothing is drawn, so there is no depth to cull. */
static Nv_Error ioctl_zcull_bind_stub(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  (void)ioctl;
  log_info("[nvhost-gpu] ZCULL_BIND stubbed");
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_set_error_notifier(Nvdrv_Context *nvdrv, uint32_t instance,
                                         Nv_Ioctl *ioctl) {
  Nvhost_Gpu_Error_Notifier_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  channel_at(nvdrv, instance)->error_notifier_enabled = args.enable != 0;
  return NV_ERROR_SUCCESS;
}

/* GET_ERROR_INFO and GET_ERROR_NOTIFICATION: all zero, no error. */
static Nv_Error ioctl_no_error(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  memset(ioctl->argument, 0, ioctl->argument_size);
  return NV_ERROR_SUCCESS;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVHOST_GPU_IOCTL_SET_USER_DATA, sizeof(uint64_t), ioctl_set_user_data, "SET_USER_DATA"},
    {NVHOST_GPU_IOCTL_GET_USER_DATA, sizeof(uint64_t), ioctl_get_user_data, "GET_USER_DATA"},
    {NVHOST_GPU_IOCTL_SET_NVMAP_FD, sizeof(uint32_t), ioctl_set_nvmap_fd, "SET_NVMAP_FD"},
    {NVHOST_GPU_IOCTL_SET_TIMEOUT, sizeof(uint32_t), ioctl_set_timeout, "SET_TIMEOUT"},
    {NVHOST_GPU_IOCTL_SUBMIT_GPFIFO, sizeof(Nvhost_Gpu_Submit_Args), ioctl_submit_gpfifo,
     "SUBMIT_GPFIFO"},
    {NVHOST_GPU_IOCTL_ALLOC_OBJ_CTX, sizeof(Nvhost_Gpu_Alloc_Obj_Ctx_Args), ioctl_alloc_obj_ctx,
     "ALLOC_OBJ_CTX"},
    {NVHOST_GPU_IOCTL_ZCULL_BIND, sizeof(Nvhost_Gpu_Zcull_Bind_Args), ioctl_zcull_bind_stub,
     "ZCULL_BIND"},
    {NVHOST_GPU_IOCTL_SET_ERROR_NOTIFIER, sizeof(Nvhost_Gpu_Error_Notifier_Args),
     ioctl_set_error_notifier, "SET_ERROR_NOTIFIER"},
    {NVHOST_GPU_IOCTL_SET_PRIORITY, sizeof(uint32_t), ioctl_set_priority, "SET_PRIORITY"},
    {NVHOST_GPU_IOCTL_GET_ERROR_INFO, NVHOST_GPU_ERROR_INFO_WORDS * sizeof(uint32_t),
     ioctl_no_error, "GET_ERROR_INFO"},
    {NVHOST_GPU_IOCTL_GET_ERROR_NOTIFICATION, sizeof(Nvhost_Gpu_Error_Notification),
     ioctl_no_error, "GET_ERROR_NOTIFICATION"},
    {NVHOST_GPU_IOCTL_ALLOC_GPFIFO_EX, sizeof(Nvhost_Gpu_Alloc_Gpfifo_Args), ioctl_alloc_gpfifo,
     "ALLOC_GPFIFO_EX"},
    {NVHOST_GPU_IOCTL_ALLOC_GPFIFO_EX2, sizeof(Nvhost_Gpu_Alloc_Gpfifo_Args), ioctl_alloc_gpfifo,
     "ALLOC_GPFIFO_EX2"},
    {NVHOST_GPU_IOCTL_KICKOFF_PB, sizeof(Nvhost_Gpu_Submit_Args), ioctl_kickoff_pb, "KICKOFF_PB"},
    {NVHOST_GPU_IOCTL_SET_TIMESLICE, sizeof(uint32_t), ioctl_set_timeslice, "SET_TIMESLICE"},
};

const Nv_Device nvhost_gpu_device = {
    .path = NVHOST_GPU_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
    .open = gpu_open,
    .close = gpu_close,
    .query_event = gpu_query_event,
};
