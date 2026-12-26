#include "hle/services/nvdrv/nvdrv.h"

#include <stdlib.h>
#include <string.h>

#include "common/assert.h"
#include "common/log.h"
#include "gpu/completion.h"
#include "gpu/executor.h"
#include "hle/kernel/scheduler.h"

static const Nv_Device *const k_devices[] = {
    &nvmap_device,         &nvhost_ctrl_device, &nvhost_ctrl_gpu_device,
    &nvhost_as_gpu_device, &nvhost_gpu_device,  &nvhost_nvdec_device,
    &nvhost_vic_device,
};

static const char k_service_names[][SM_SERVICE_NAME_BYTES] = {"nvdrv", "nvdrv:a", "nvdrv:s",
                                                              "nvdrv:t"};

static void init_state(Nvdrv_Context *nvdrv, HLE_Context *hle) {
  memset(nvdrv, 0, sizeof(*nvdrv));
  nvdrv->hle = hle;
  syncpoint_table_init(&nvdrv->syncpoints);
  nvmap_table_init(&nvdrv->nvmap);
  gpu_decoder_init(&nvdrv->gpu, hle->vmm, &nvdrv->syncpoints);
}

void nvdrv_init(Nvdrv_Context *nvdrv, HLE_Context *hle) {
  init_state(nvdrv, hle);
  gpu_ring_reset();
}

void nvdrv_reset(Nvdrv_Context *nvdrv) {
  const bool external = nvdrv->ring_consumer_is_external;
  init_state(nvdrv, nvdrv->hle);
  nvdrv->ring_consumer_is_external = external;
  if (!external) gpu_ring_reset();
  Completion_Record stale;
  while (completion_pop(&stale)) {
  }
}

Error nvdrv_register(Nvdrv_Context *nvdrv, SM_Context *sm) {
  for (uint32_t i = 0; i < sizeof(k_service_names) / sizeof(k_service_names[0]); i++) {
    const Error err = sm_register_service(sm, (const uint8_t *)k_service_names[i],
                                          &nvdrv_interface, nvdrv);
    if (!error_is_ok(err)) return err;
  }
  return OK;
}

/* True if there was any. */
static bool drain_completions(Nvdrv_Context *nvdrv) {
  bool any = false;
  Completion_Record record;
  while (completion_pop(&record)) {
    any = true;
    if (!syncpoint_id_valid(record.syncpoint_id)) {
      log_warn("[nvdrv] completion for syncpoint %u dropped", record.syncpoint_id);
      continue;
    }
    if (syncpoint_advance(&nvdrv->syncpoints, record.syncpoint_id, record.value)) {
      nvhost_ctrl_syncpoint_advanced(nvdrv, record.syncpoint_id);
    }
  }
  return any;
}

void nvdrv_update(Nvdrv_Context *nvdrv, uint64_t now) {
  const uint64_t gpu_time = now * NVHOST_GPU_TIME_NUMERATOR / NVHOST_GPU_TIME_DENOMINATOR;
  uint32_t steps = GPU_DECODER_STEPS_PER_UPDATE;
  bool moved = true;
  /* Each can be what another waits for: a channel for a semaphore or a
   * syncpoint, the decoder and the executor for room in a ring. */
  while (moved) {
    moved = gpu_decoder_update(&nvdrv->gpu, gpu_time, &steps);
    if (!nvdrv->ring_consumer_is_external) moved |= gpu_executor_run(UINT32_MAX) > 0;
    moved |= drain_completions(nvdrv);
  }
}

void nvdrv_set_external_ring_consumer(Nvdrv_Context *nvdrv, bool external) {
  nvdrv->ring_consumer_is_external = external;
}

bool nvdrv_is_gpu_idle(Nvdrv_Context *nvdrv) {
  if (!nvdrv->ring_consumer_is_external) return true;
  const bool idle = gpu_decoder_settle(&nvdrv->gpu) && gpu_ring_is_empty();
  (void)drain_completions(nvdrv);
  return idle;
}

uint64_t nvdrv_next_deadline(const Nvdrv_Context *nvdrv, uint64_t now) {
  const bool decoding = gpu_decoder_has_work(&nvdrv->gpu);
  /* With a host clock, waiting for the GPU takes the time it takes. */
  const bool drawing = nvdrv->ring_consumer_is_external &&
                       nvdrv->hle->scheduler->config.deterministic && !gpu_ring_is_empty();
  return decoding || drawing ? now + VT_QUANTUM_CYCLES : UINT64_MAX;
}

static Nvdrv_File *file_at(Nvdrv_Context *nvdrv, uint32_t file) {
  if (file == 0 || file > NVDRV_MAX_FILES) return NULL;
  Nvdrv_File *entry = &nvdrv->files[file - 1u];
  return entry->device ? entry : NULL;
}

bool nvdrv_file_instance(const Nvdrv_Context *nvdrv, uint32_t file, const Nv_Device *device,
                         uint32_t *out_instance) {
  if (file == 0 || file > NVDRV_MAX_FILES || nvdrv->files[file - 1u].device != device) return false;
  *out_instance = nvdrv->files[file - 1u].instance;
  return true;
}

static void respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "nvdrv: a response payload did not fit");
}

static HLE_Service_Result respond_error(IPC_Response *res, Nv_Error error) {
  const uint32_t payload = (uint32_t)error;
  respond(res, &payload, sizeof payload);
  return HLE_RESULT_SUCCESS;
}

static Nv_Error open_file(Nvdrv_Context *nvdrv, const char *path, uint32_t *out_file) {
  const Nv_Device *device = NULL;
  for (uint32_t i = 0; i < sizeof(k_devices) / sizeof(k_devices[0]); i++) {
    if (strcmp(k_devices[i]->path, path) == 0) device = k_devices[i];
  }
  if (!device) {
    log_warn("[nvdrv] Open: no device '%s'", path);
    return NV_ERROR_DEVICE_NOT_FOUND;
  }
  for (uint32_t i = 0; i < NVDRV_MAX_FILES; i++) {
    if (nvdrv->files[i].device) continue;
    uint32_t instance = 0;
    const Nv_Error error = device->open ? device->open(nvdrv, &instance) : NV_ERROR_SUCCESS;
    if (error != NV_ERROR_SUCCESS) return error;
    nvdrv->files[i] = (Nvdrv_File){.device = device, .instance = instance};
    *out_file = i + 1u;
    return NV_ERROR_SUCCESS;
  }
  return NV_ERROR_INSUFFICIENT_MEMORY;
}

static HLE_Service_Result cmd_open(Service_Object *self, const IPC_Request *req,
                                   IPC_Response *res) {
  Nvdrv_Context *nvdrv = self->instance;
  IPC_Buffer buffer;
  if (!ipc_request_in_buffer(req, 0, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  uint32_t out[2] = {0, NV_ERROR_DEVICE_NOT_FOUND}; /* file, error */
  if (!nvdrv->initialized) {
    out[1] = NV_ERROR_NOT_INITIALIZED;
  } else if (buffer.size <= NVDRV_MAX_PATH_BYTES) {
    /* The guest sends no terminator. */
    char path[NVDRV_MAX_PATH_BYTES + 1u] = {0};
    const HLE_Service_Result result = ipc_buffer_read(req, &buffer, 0, path, buffer.size);
    if (result != HLE_RESULT_SUCCESS) return result;
    out[1] = open_file(nvdrv, path, &out[0]);
  }
  respond(res, out, sizeof out);
  return HLE_RESULT_SUCCESS;
}

static int compare_handler(const void *key, const void *element) {
  const uint32_t id = *(const uint32_t *)key;
  const uint32_t other = ((const Nv_Ioctl_Handler *)element)->id;
  return (id > other) - (id < other);
}

/* Ioctl, Ioctl2 (`inline_in`) and Ioctl3 (`inline_out`). */
static HLE_Service_Result ioctl_command(Service_Object *self, const IPC_Request *req,
                                        IPC_Response *res, bool inline_in, bool inline_out) {
  Nvdrv_Context *nvdrv = self->instance;
  uint32_t in[2]; /* file, request */
  if (req->data_size < sizeof in) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(in, req->data, sizeof in);
  const uint32_t request = in[1];
  if (!nvdrv->initialized) return respond_error(res, NV_ERROR_NOT_INITIALIZED);
  const Nvdrv_File *file = file_at(nvdrv, in[0]);
  if (!file) return respond_error(res, NV_ERROR_BAD_PARAMETER);

  const uint32_t id = request & NV_IOCTL_ID_MASK;
  const Nv_Ioctl_Handler *handler = bsearch(&id, file->device->handlers, file->device->handler_count,
                                            sizeof(Nv_Ioctl_Handler), compare_handler);
  if (!handler) {
    log_warn("[nvdrv] %s: ioctl 0x%08X not implemented", file->device->path, request);
    return respond_error(res, NV_ERROR_NOT_IMPLEMENTED);
  }
  const uint32_t size = (request >> NV_IOCTL_SIZE_SHIFT) & NV_IOCTL_SIZE_MASK;
  if (size < handler->argument_size) {
    log_warn("[nvdrv] %s: %s with %u bytes", file->device->path, handler->name, size);
    return respond_error(res, NV_ERROR_INVALID_SIZE);
  }

  Nv_Ioctl ioctl = {.request = request,
                    .argument = (uint8_t *)nvdrv->argument,
                    .argument_size = size,
                    .ipc = req};
  if ((inline_in && !ipc_request_in_auto(req, 1, 1, &ioctl.inline_in)) ||
      (inline_out && !ipc_request_out_auto(req, 1, 1, &ioctl.inline_out))) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  if (size > 0 && (request & NV_IOCTL_DIRECTION_IN_BIT)) {
    IPC_Buffer buffer;
    if (!ipc_request_in_auto(req, 0, 0, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
    const HLE_Service_Result result = ipc_buffer_read(req, &buffer, 0, ioctl.argument, size);
    if (result != HLE_RESULT_SUCCESS) return result;
  } else {
    memset(ioctl.argument, 0, size);
  }
  const Nv_Error error = handler->handle(nvdrv, file->instance, &ioctl);
  if (size > 0 && (request & NV_IOCTL_DIRECTION_OUT_BIT)) {
    const HLE_Service_Result result =
        ipc_response_write_auto(req, res, 0, 0, ioctl.argument, size);
    if (result != HLE_RESULT_SUCCESS) return result;
  }
  return respond_error(res, error);
}

static HLE_Service_Result cmd_ioctl(Service_Object *self, const IPC_Request *req,
                                    IPC_Response *res) {
  return ioctl_command(self, req, res, false, false);
}

static HLE_Service_Result cmd_ioctl2(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res) {
  return ioctl_command(self, req, res, true, false);
}

static HLE_Service_Result cmd_ioctl3(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res) {
  return ioctl_command(self, req, res, false, true);
}

static HLE_Service_Result cmd_close(Service_Object *self, const IPC_Request *req,
                                    IPC_Response *res) {
  Nvdrv_Context *nvdrv = self->instance;
  uint32_t fd = 0;
  if (req->data_size < sizeof fd) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&fd, req->data, sizeof fd);
  if (!nvdrv->initialized) return respond_error(res, NV_ERROR_NOT_INITIALIZED);
  Nvdrv_File *file = file_at(nvdrv, fd);
  if (!file) return respond_error(res, NV_ERROR_BAD_PARAMETER);
  if (file->device->close) file->device->close(nvdrv, file->instance);
  memset(file, 0, sizeof(*file));
  return respond_error(res, NV_ERROR_SUCCESS);
}

static HLE_Service_Result cmd_initialize(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  Nvdrv_Context *nvdrv = self->instance;
  /* The process, then the transfer memory. */
  if (req->copy_handle_count < 2) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (!handle_table_get(&nvdrv->hle->handles, req->copy_handles[1], KERNEL_OBJECT_NONE, NULL,
                        NULL)) {
    return respond_error(res, NV_ERROR_BAD_PARAMETER);
  }
  nvdrv->initialized = true;
  return respond_error(res, NV_ERROR_SUCCESS);
}

static HLE_Service_Result cmd_query_event(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  Nvdrv_Context *nvdrv = self->instance;
  uint32_t in[2]; /* file, event id */
  if (req->data_size < sizeof in) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(in, req->data, sizeof in);
  if (!nvdrv->initialized) return respond_error(res, NV_ERROR_NOT_INITIALIZED);
  const Nvdrv_File *file = file_at(nvdrv, in[0]);
  if (!file || !file->device->query_event) return respond_error(res, NV_ERROR_BAD_PARAMETER);
  uint32_t slot = EVENT_NO_SLOT;
  const Nv_Error error = file->device->query_event(nvdrv, file->instance, in[1], &slot);
  if (error != NV_ERROR_SUCCESS) return respond_error(res, error);

  uint32_t handle = HANDLE_INVALID;
  if (!error_is_ok(handle_table_add(&nvdrv->hle->handles, KERNEL_OBJECT_READABLE_EVENT, slot,
                                    &handle))) {
    return HLE_RESULT_OUT_OF_HANDLES;
  }
  const bool opened = event_pool_add_readable(&nvdrv->hle->events, slot) &&
                      ipc_response_add_copy_handle(res, handle);
  SWITCH_ASSERT_ALWAYS(opened, "nvdrv: a device named an event it does not hold");
  return respond_error(res, NV_ERROR_SUCCESS);
}

/* Voland has no applet resource users. */
static HLE_Service_Result cmd_set_aruid_stub(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)self;
  (void)req;
  log_info("[nvdrv] SetAruid stubbed");
  return respond_error(res, NV_ERROR_SUCCESS);
}

static HLE_Service_Result cmd_set_firmware_memory_margin_stub(Service_Object *self,
                                                              const IPC_Request *req,
                                                              IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  log_info("[nvdrv] SetGraphicsFirmwareMemoryMarginEnabled stubbed");
  return HLE_RESULT_SUCCESS;
}

static const Service_Command k_commands[] = {
    {NVDRV_CMD_OPEN, cmd_open, "Open"},
    {NVDRV_CMD_IOCTL, cmd_ioctl, "Ioctl"},
    {NVDRV_CMD_CLOSE, cmd_close, "Close"},
    {NVDRV_CMD_INITIALIZE, cmd_initialize, "Initialize"},
    {NVDRV_CMD_QUERY_EVENT, cmd_query_event, "QueryEvent"},
    {NVDRV_CMD_SET_ARUID_WITHOUT_CHECK, cmd_set_aruid_stub, "SetAruidWithoutCheck"},
    {NVDRV_CMD_SET_ARUID, cmd_set_aruid_stub, "SetAruid"},
    {NVDRV_CMD_IOCTL2, cmd_ioctl2, "Ioctl2"},
    {NVDRV_CMD_IOCTL3, cmd_ioctl3, "Ioctl3"},
    {NVDRV_CMD_SET_FIRMWARE_MEMORY_MARGIN, cmd_set_firmware_memory_margin_stub,
     "SetGraphicsFirmwareMemoryMarginEnabled"},
};

const Service_Interface nvdrv_interface = {
    .name = "nvdrv",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
    .pointer_buffer_size = NVDRV_POINTER_BUFFER_BYTES,
};
