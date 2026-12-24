#include <string.h>

#include "common/log.h"
#include "hle/kernel/svc_sync.h"
#include "hle/services/nvdrv/nvdrv.h"

#define NO_SLOT NVHOST_CTRL_EVENT_COUNT

static uint32_t read_u32(const Nv_Ioctl *ioctl) {
  uint32_t value = 0;
  memcpy(&value, ioctl->argument, sizeof value);
  return value;
}

/* FREE -> IDLE, with a kernel event whose writable half nvdrv holds. */
static Nv_Error open_slot(Nvdrv_Context *nvdrv, uint32_t slot) {
  svc_sync_sweep_events(nvdrv->hle);
  const uint32_t kernel_event = event_pool_create(&nvdrv->hle->events);
  if (kernel_event == EVENT_NO_SLOT) return NV_ERROR_INSUFFICIENT_MEMORY;
  (void)event_pool_release_half(&nvdrv->hle->events, kernel_event, true);
  nvdrv->ctrl.events[slot] =
      (Nvhost_Ctrl_Event){.state = NVHOST_CTRL_EVENT_IDLE, .kernel_event = kernel_event};
  return NV_ERROR_SUCCESS;
}

static void close_slot(Nvdrv_Context *nvdrv, uint32_t slot) {
  Nvhost_Ctrl_Event *event = &nvdrv->ctrl.events[slot];
  if (event->state == NVHOST_CTRL_EVENT_FREE) return;
  (void)event_pool_release_half(&nvdrv->hle->events, event->kernel_event, false);
  svc_sync_sweep_events(nvdrv->hle);
  memset(event, 0, sizeof(*event));
}

static void arm(Nvdrv_Context *nvdrv, uint32_t slot, uint32_t syncpoint_id, uint32_t threshold) {
  Nvhost_Ctrl_Event *event = &nvdrv->ctrl.events[slot];
  (void)hle_event_clear(nvdrv->hle, event->kernel_event);
  event->state = NVHOST_CTRL_EVENT_ARMED;
  event->syncpoint_id = syncpoint_id;
  event->threshold = threshold;
}

void nvhost_ctrl_syncpoint_advanced(Nvdrv_Context *nvdrv, uint32_t syncpoint_id) {
  for (uint32_t slot = 0; slot < NVHOST_CTRL_EVENT_COUNT; slot++) {
    Nvhost_Ctrl_Event *event = &nvdrv->ctrl.events[slot];
    if (event->state != NVHOST_CTRL_EVENT_ARMED || event->syncpoint_id != syncpoint_id) continue;
    if (!syncpoint_reached(&nvdrv->syncpoints, syncpoint_id, event->threshold)) continue;
    event->state = NVHOST_CTRL_EVENT_IDLE;
    (void)hle_event_signal(nvdrv->hle, event->kernel_event);
  }
}

static Nv_Error ctrl_open(Nvdrv_Context *nvdrv, uint32_t *out_instance) {
  nvdrv->ctrl.open_files++;
  *out_instance = 0;
  return NV_ERROR_SUCCESS;
}

static void ctrl_close(Nvdrv_Context *nvdrv, uint32_t instance) {
  (void)instance;
  if (--nvdrv->ctrl.open_files > 0) return;
  for (uint32_t slot = 0; slot < NVHOST_CTRL_EVENT_COUNT; slot++) close_slot(nvdrv, slot);
}

static Nv_Error ctrl_query_event(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t event_id,
                                 uint32_t *out_event_slot) {
  (void)instance;
  const uint32_t slot = (event_id & NVHOST_CTRL_EVENT_ID_NEW_BIT)
                            ? event_id & NVHOST_CTRL_EVENT_ID_SLOT_MASK
                            : event_id & NVHOST_CTRL_OLD_EVENT_ID_SLOT_MASK;
  if (slot >= NVHOST_CTRL_EVENT_COUNT) return NV_ERROR_BAD_PARAMETER;
  const Nvhost_Ctrl_Event *event = &nvdrv->ctrl.events[slot];
  if (event->state == NVHOST_CTRL_EVENT_FREE) return NV_ERROR_BAD_PARAMETER;
  *out_event_slot = event->kernel_event;
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_syncpt_read(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Read_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (!syncpoint_id_valid(args.syncpoint_id)) return NV_ERROR_BAD_PARAMETER;
  args.value = nvdrv->syncpoints.points[args.syncpoint_id].value;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_syncpt_read_max(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Read_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (!syncpoint_id_valid(args.syncpoint_id)) return NV_ERROR_BAD_PARAMETER;
  args.value = nvdrv->syncpoints.points[args.syncpoint_id].max;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_syncpt_incr(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  const uint32_t id = read_u32(ioctl);
  if (!syncpoint_id_valid(id)) return NV_ERROR_BAD_PARAMETER;
  syncpoint_increment(&nvdrv->syncpoints, id);
  nvhost_ctrl_syncpoint_advanced(nvdrv, id);
  return NV_ERROR_SUCCESS;
}

/* SYNCPT_WAIT and SYNCPT_WAITEX: a poll (see the header's deviation). */
static Nv_Error poll_syncpoint(Nvdrv_Context *nvdrv, const Nvhost_Ctrl_Wait_Args *args) {
  if (!syncpoint_id_valid(args->syncpoint_id)) return NV_ERROR_BAD_PARAMETER;
  if (syncpoint_reached(&nvdrv->syncpoints, args->syncpoint_id, args->threshold)) {
    return NV_ERROR_SUCCESS;
  }
  if (args->timeout_us != 0) {
    log_warn("[nvhost-ctrl] blocking wait on syncpoint %u for %u answered with a timeout",
             args->syncpoint_id, args->threshold);
  }
  return NV_ERROR_TIMEOUT;
}

static Nv_Error ioctl_syncpt_wait(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Wait_Args args = {0};
  memcpy(&args, ioctl->argument, NVHOST_CTRL_WAIT_ARGS_BYTES);
  return poll_syncpoint(nvdrv, &args);
}

static Nv_Error ioctl_syncpt_waitex(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Wait_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nv_Error error = poll_syncpoint(nvdrv, &args);
  if (error == NV_ERROR_BAD_PARAMETER) return error;
  args.value = nvdrv->syncpoints.points[args.syncpoint_id].value;
  memcpy(ioctl->argument, &args, sizeof args);
  return error;
}

/* True if the wait is over without an event: the fence is reached, or the
 * guest only polls. args->value and *out_error are then the answer. */
static bool wait_ends_now(const Nvdrv_Context *nvdrv, Nvhost_Ctrl_Wait_Args *args,
                          Nv_Error *out_error) {
  const bool reached =
      syncpoint_reached(&nvdrv->syncpoints, args->syncpoint_id, args->threshold);
  if (!reached && args->timeout_us != 0) return false;
  args->value = nvdrv->syncpoints.points[args->syncpoint_id].value;
  *out_error = reached ? NV_ERROR_SUCCESS : NV_ERROR_TIMEOUT;
  return true;
}

static uint32_t first_slot(const Nvhost_Ctrl *ctrl, Nvhost_Ctrl_Event_State state) {
  for (uint32_t slot = 0; slot < NVHOST_CTRL_EVENT_COUNT; slot++) {
    if (ctrl->events[slot].state == state) return slot;
  }
  return NO_SLOT;
}

static Nv_Error ioctl_wait_event(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Wait_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (!syncpoint_id_valid(args.syncpoint_id)) return NV_ERROR_BAD_PARAMETER;
  Nv_Error error = NV_ERROR_TIMEOUT;
  if (!wait_ends_now(nvdrv, &args, &error)) {
    uint32_t slot = first_slot(&nvdrv->ctrl, NVHOST_CTRL_EVENT_IDLE);
    if (slot == NO_SLOT) {
      slot = first_slot(&nvdrv->ctrl, NVHOST_CTRL_EVENT_FREE);
      if (slot == NO_SLOT) return NV_ERROR_INSUFFICIENT_MEMORY;
      const Nv_Error opened = open_slot(nvdrv, slot);
      if (opened != NV_ERROR_SUCCESS) return opened;
    }
    arm(nvdrv, slot, args.syncpoint_id, args.threshold);
    args.value = slot |
                 (args.syncpoint_id & NVHOST_CTRL_EVENT_ID_SYNCPOINT_MASK)
                     << NVHOST_CTRL_EVENT_ID_SYNCPOINT_SHIFT |
                 NVHOST_CTRL_EVENT_ID_NEW_BIT;
  }
  memcpy(ioctl->argument, &args, sizeof args);
  return error;
}

static Nv_Error ioctl_wait_event_ex(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvhost_Ctrl_Wait_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const uint32_t slot = args.value;
  if (!syncpoint_id_valid(args.syncpoint_id) || slot >= NVHOST_CTRL_EVENT_COUNT) {
    return NV_ERROR_BAD_PARAMETER;
  }
  const Nvhost_Ctrl_Event_State state = nvdrv->ctrl.events[slot].state;
  if (state == NVHOST_CTRL_EVENT_FREE) return NV_ERROR_BAD_PARAMETER;
  if (state == NVHOST_CTRL_EVENT_ARMED) return NV_ERROR_BUSY;
  Nv_Error error = NV_ERROR_TIMEOUT;
  if (!wait_ends_now(nvdrv, &args, &error)) {
    arm(nvdrv, slot, args.syncpoint_id, args.threshold);
    args.value = slot | args.syncpoint_id << NVHOST_CTRL_OLD_EVENT_ID_SYNCPOINT_SHIFT;
  }
  memcpy(ioctl->argument, &args, sizeof args);
  return error;
}

static Nv_Error ioctl_clear_event_wait(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  const uint32_t slot = read_u32(ioctl) & NVHOST_CTRL_EVENT_ID_SLOT_MASK;
  if (slot >= NVHOST_CTRL_EVENT_COUNT) return NV_ERROR_BAD_PARAMETER;
  Nvhost_Ctrl_Event *event = &nvdrv->ctrl.events[slot];
  if (event->state == NVHOST_CTRL_EVENT_FREE) return NV_ERROR_BAD_PARAMETER;
  event->state = NVHOST_CTRL_EVENT_IDLE;
  (void)hle_event_clear(nvdrv->hle, event->kernel_event);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_alloc_event(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  const uint32_t slot = read_u32(ioctl);
  if (slot >= NVHOST_CTRL_EVENT_COUNT) return NV_ERROR_BAD_PARAMETER;
  if (nvdrv->ctrl.events[slot].state != NVHOST_CTRL_EVENT_FREE) return NV_ERROR_BUSY;
  return open_slot(nvdrv, slot);
}

static Nv_Error free_event(Nvdrv_Context *nvdrv, uint32_t slot) {
  if (slot >= NVHOST_CTRL_EVENT_COUNT) return NV_ERROR_BAD_PARAMETER;
  switch (nvdrv->ctrl.events[slot].state) {
  case NVHOST_CTRL_EVENT_IDLE: close_slot(nvdrv, slot); return NV_ERROR_SUCCESS;
  case NVHOST_CTRL_EVENT_ARMED: return NV_ERROR_BUSY;
  case NVHOST_CTRL_EVENT_FREE:
  default: return NV_ERROR_BAD_PARAMETER;
  }
}

static Nv_Error ioctl_free_event(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  return free_event(nvdrv, read_u32(ioctl));
}

static Nv_Error ioctl_free_event_batch(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  uint64_t mask = 0;
  memcpy(&mask, ioctl->argument, sizeof mask);
  Nv_Error first = NV_ERROR_SUCCESS;
  for (uint32_t slot = 0; slot < NVHOST_CTRL_EVENT_COUNT; slot++) {
    if (((mask >> slot) & 1u) == 0) continue;
    const Nv_Error error = free_event(nvdrv, slot);
    if (first == NV_ERROR_SUCCESS) first = error;
  }
  return first;
}

static Nv_Error ioctl_get_config(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  (void)ioctl;
  return NV_ERROR_NOT_SUPPORTED;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVHOST_CTRL_IOCTL_SYNCPT_READ, sizeof(Nvhost_Ctrl_Read_Args), ioctl_syncpt_read,
     "SYNCPT_READ"},
    {NVHOST_CTRL_IOCTL_SYNCPT_INCR, sizeof(uint32_t), ioctl_syncpt_incr, "SYNCPT_INCR"},
    {NVHOST_CTRL_IOCTL_SYNCPT_WAIT, NVHOST_CTRL_WAIT_ARGS_BYTES, ioctl_syncpt_wait, "SYNCPT_WAIT"},
    {NVHOST_CTRL_IOCTL_SYNCPT_WAITEX, sizeof(Nvhost_Ctrl_Wait_Args), ioctl_syncpt_waitex,
     "SYNCPT_WAITEX"},
    {NVHOST_CTRL_IOCTL_SYNCPT_READ_MAX, sizeof(Nvhost_Ctrl_Read_Args), ioctl_syncpt_read_max,
     "SYNCPT_READ_MAX"},
    {NVHOST_CTRL_IOCTL_GET_CONFIG, 0, ioctl_get_config, "GET_CONFIG"},
    {NVHOST_CTRL_IOCTL_CLEAR_EVENT_WAIT, sizeof(uint32_t), ioctl_clear_event_wait,
     "CLEAR_EVENT_WAIT"},
    {NVHOST_CTRL_IOCTL_WAIT_EVENT, sizeof(Nvhost_Ctrl_Wait_Args), ioctl_wait_event, "WAIT_EVENT"},
    {NVHOST_CTRL_IOCTL_WAIT_EVENT_EX, sizeof(Nvhost_Ctrl_Wait_Args), ioctl_wait_event_ex,
     "WAIT_EVENT_EX"},
    {NVHOST_CTRL_IOCTL_ALLOC_EVENT, sizeof(uint32_t), ioctl_alloc_event, "ALLOC_EVENT"},
    {NVHOST_CTRL_IOCTL_FREE_EVENT, sizeof(uint32_t), ioctl_free_event, "FREE_EVENT"},
    {NVHOST_CTRL_IOCTL_FREE_EVENT_BATCH, sizeof(uint64_t), ioctl_free_event_batch,
     "FREE_EVENT_BATCH"},
};

const Nv_Device nvhost_ctrl_device = {
    .path = NVHOST_CTRL_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
    .open = ctrl_open,
    .close = ctrl_close,
    .query_event = ctrl_query_event,
};
