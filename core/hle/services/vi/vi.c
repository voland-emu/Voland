#include "hle/services/vi/vi.h"

#include <string.h>

#include "common/assert.h"
#include "common/log.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_sync.h"
#include "hle/services/vi/parcel.h"
#include "hle/services/vi/present.h"

/* The parcel OpenLayer and CreateStrayLayer answer with: a flattened binder
 * object, whose only field a client reads is the id. */
typedef struct Native_Window {
  uint32_t kind; /* 2 */
  uint32_t process;
  int32_t binder_id;
  uint32_t reserved0[3];
  char driver[8];
  uint32_t reserved1[2];
} Native_Window;

_Static_assert(sizeof(Native_Window) == 40, "the native window is wire format");
#define NATIVE_WINDOW_KIND 2u
#define NATIVE_WINDOW_DRIVER "dispdrv"

/* ------------------------------------------------------------------ */
/* Kernel events.                                                      */
/* ------------------------------------------------------------------ */

/* An event whose writable half vi holds; EVENT_NO_SLOT if none is left. */
static uint32_t event_create(HLE_Context *hle) {
  svc_sync_sweep_events(hle);
  const uint32_t slot = event_pool_create(&hle->events);
  if (slot != EVENT_NO_SLOT) (void)event_pool_release_half(&hle->events, slot, true);
  return slot;
}

static void event_destroy(HLE_Context *hle, uint32_t slot) {
  (void)event_pool_release_half(&hle->events, slot, false);
  svc_sync_sweep_events(hle);
}

/* Adds a new readable handle on the event to the response. */
static HLE_Service_Result respond_event(HLE_Context *hle, uint32_t slot, IPC_Response *res) {
  uint32_t handle = HANDLE_INVALID;
  if (!error_is_ok(handle_table_add(&hle->handles, KERNEL_OBJECT_READABLE_EVENT, slot, &handle))) {
    return HLE_RESULT_OUT_OF_HANDLES;
  }
  const bool opened =
      event_pool_add_readable(&hle->events, slot) && ipc_response_add_copy_handle(res, handle);
  SWITCH_ASSERT_ALWAYS(opened, "vi: an event it does not hold");
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Layers.                                                             */
/* ------------------------------------------------------------------ */

static VI_Layer *layer_by_id(VI_Context *vi, uint64_t id) {
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    if (vi->layers[i].kind != VI_LAYER_NONE && vi->layers[i].id == id) return &vi->layers[i];
  }
  return NULL;
}

static VI_Layer *open_layer_by_binder(VI_Context *vi, int32_t binder_id) {
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    if (vi->layers[i].open && vi->layers[i].binder_id == binder_id) return &vi->layers[i];
  }
  return NULL;
}

static VI_Layer *layer_create(VI_Context *vi, VI_Layer_Kind kind) {
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    VI_Layer *layer = &vi->layers[i];
    if (layer->kind != VI_LAYER_NONE) continue;
    const uint32_t event = event_create(vi->hle);
    if (event == EVENT_NO_SLOT) return NULL;
    memset(layer, 0, sizeof(*layer));
    layer->kind = kind;
    layer->open = kind == VI_LAYER_STRAY;
    layer->id = vi->next_layer_id++;
    layer->binder_id = vi->next_binder_id++;
    layer->event = event;
    buffer_queue_init(&layer->queue, VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT);
    return layer;
  }
  log_warn("[vi] all %u layers exist", VI_MAX_LAYERS);
  return NULL;
}

/* The event shows whether a dequeue would succeed. Call after any change to
 * the queue. */
static void update_event(VI_Context *vi, VI_Layer *layer) {
  if (buffer_queue_can_dequeue(&layer->queue)) {
    (void)hle_event_signal(vi->hle, layer->event);
  } else {
    (void)hle_event_clear(vi->hle, layer->event);
  }
}

static void clear_slot(VI_Context *vi, VI_Layer *layer, uint32_t slot) {
  uint32_t nvmap_id = 0;
  if (buffer_queue_clear_slot(&layer->queue, slot, &nvmap_id)) {
    nvmap_release(&vi->nvdrv->nvmap, nvmap_id);
  }
}

/* Drops every buffer and disconnects: as a new layer, but the same ids. */
static void layer_empty(VI_Context *vi, VI_Layer *layer) {
  for (uint32_t slot = 0; slot < BUFFER_QUEUE_SLOTS; slot++) clear_slot(vi, layer, slot);
  buffer_queue_init(&layer->queue, VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT);
  layer->frames_queued = 0;
  layer->next_frame_vsync = 0;
  update_event(vi, layer);
}

static void layer_destroy(VI_Context *vi, VI_Layer *layer) {
  layer_empty(vi, layer);
  event_destroy(vi->hle, layer->event);
  memset(layer, 0, sizeof(*layer));
}

void vi_init(VI_Context *vi, HLE_Context *hle, Nvdrv_Context *nvdrv) {
  memset(vi, 0, sizeof(*vi));
  vi->hle = hle;
  vi->nvdrv = nvdrv;
  vi->next_layer_id = 1;
  vi->next_binder_id = 1;
  vi->vsync_event = EVENT_NO_SLOT;
}

/* The nvmap objects and events it holds go with nvdrv_reset and
 * hle_reset_process_state. */
void vi_reset(VI_Context *vi) { vi_init(vi, vi->hle, vi->nvdrv); }

Error vi_register(VI_Context *vi, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "vi:u";
  return sm_register_service(sm, k_name, &vi_root_interface, vi);
}

bool vi_create_managed_layer(VI_Context *vi, uint64_t *out_layer_id) {
  const VI_Layer *layer = layer_create(vi, VI_LAYER_MANAGED);
  if (!layer) return false;
  *out_layer_id = layer->id;
  return true;
}

bool vi_destroy_managed_layer(VI_Context *vi, uint64_t layer_id) {
  VI_Layer *layer = layer_by_id(vi, layer_id);
  if (!layer || layer->kind != VI_LAYER_MANAGED) return false;
  layer_destroy(vi, layer);
  return true;
}

/* ------------------------------------------------------------------ */
/* Vsync.                                                              */
/* ------------------------------------------------------------------ */

static bool fence_reached(const VI_Context *vi, const Buffer_Queue_Fence *fence) {
  for (uint32_t i = 0; i < fence->count; i++) {
    const uint32_t id = fence->points[i].syncpoint_id;
    /* BUFFER_QUEUE_NO_FENCE, or garbage that would never be reached. */
    if (!syncpoint_id_valid(id)) continue;
    if (!syncpoint_reached(&vi->nvdrv->syncpoints, id, fence->points[i].threshold)) return false;
  }
  return true;
}

static const VI_Layer *visible_layer(const VI_Context *vi) {
  const VI_Layer *newest = NULL;
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    const VI_Layer *layer = &vi->layers[i];
    if (layer->frames_queued == 0) continue; /* free layers too */
    if (!newest || layer->id > newest->id) newest = layer;
  }
  return newest;
}

/* A frame with swap interval 0 replaces the unseen one in front of it. */
static void drop_replaced_frames(const VI_Context *vi, Buffer_Queue *queue) {
  while (queue->fifo_count > 1) {
    const Buffer_Queue_Input *next = &queue->slots[queue->fifo[1]].input;
    if (next->swap_interval != 0 || !fence_reached(vi, &next->fence)) return;
    buffer_queue_pop(queue);
  }
}

static void layer_vsync(VI_Context *vi, VI_Layer *layer, bool visible) {
  const Buffer_Slot *front = buffer_queue_front(&layer->queue);
  if (!front || vi->vsync_count < layer->next_frame_vsync ||
      !fence_reached(vi, &front->input.fence)) {
    return;
  }
  drop_replaced_frames(vi, &layer->queue);
  front = buffer_queue_front(&layer->queue);
  if (visible) {
    const Nvmap_Object *object = nvmap_find(&vi->nvdrv->nvmap, front->native.nvmap_id);
    SWITCH_ASSERT_ALWAYS(object != NULL, "vi: a buffer's nvmap reference was lost");
    /* The frame stays, but the slots of those it replaced are free. */
    if (present_buffer(vi->hle->vmm, front, object) == PRESENT_BUSY) {
      update_event(vi, layer);
      return;
    }
  }
  layer->next_frame_vsync = vi->vsync_count + front->input.swap_interval;
  buffer_queue_pop(&layer->queue);
  update_event(vi, layer);
}

void vi_update(VI_Context *vi, uint64_t now) {
  const uint64_t count = now / VI_VSYNC_CYCLES;
  if (count <= vi->vsync_count) return;
  vi->vsync_count = count;
  if (vi->vsync_event != EVENT_NO_SLOT) (void)hle_event_signal(vi->hle, vi->vsync_event);
  const VI_Layer *visible = visible_layer(vi);
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    layer_vsync(vi, &vi->layers[i], &vi->layers[i] == visible);
  }
}

uint64_t vi_next_deadline(const VI_Context *vi, uint64_t now) {
  bool needed = false;
  if (vi->vsync_event != EVENT_NO_SLOT) {
    const Kernel_Event *event = event_pool_get(&vi->hle->events, vi->vsync_event);
    needed = event && event->readable_open;
  }
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) needed |= vi->layers[i].queue.fifo_count > 0;
  return needed ? (now / VI_VSYNC_CYCLES + 1u) * VI_VSYNC_CYCLES : SCHEDULER_NO_DEADLINE;
}

/* ------------------------------------------------------------------ */
/* Commands: vi:u and IApplicationDisplayService.                      */
/* ------------------------------------------------------------------ */

static void respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "vi: a response payload did not fit");
}

static HLE_Service_Result respond_object(IPC_Response *res, const Service_Interface *interface,
                                         void *instance) {
  const bool added = ipc_response_add_object(res, (Service_Object){interface, instance});
  SWITCH_ASSERT_ALWAYS(added, "vi: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

/* The request's payload, which may be longer. */
static bool read_arguments(const IPC_Request *req, void *out, uint32_t size) {
  if (req->data_size < size) return false;
  memcpy(out, req->data, size);
  return true;
}

static HLE_Service_Result cmd_get_display_service(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  uint32_t policy = 0;
  if (!read_arguments(req, &policy, sizeof policy)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (policy != 0) return VI_RESULT_NOT_AVAILABLE;
  return respond_object(res, &vi_display_interface, self->instance);
}

static HLE_Service_Result cmd_get_relay_service(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)req;
  return respond_object(res, &vi_binder_interface, self->instance);
}

static HLE_Service_Result cmd_not_available(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  (void)res;
  log_warn("[vi] command %u is not available to vi:u", req->command_id);
  return VI_RESULT_NOT_AVAILABLE;
}

static bool is_default_display(const char name[VI_DISPLAY_NAME_BYTES]) {
  return strncmp(name, VI_DISPLAY_NAME, VI_DISPLAY_NAME_BYTES) == 0;
}

static HLE_Service_Result respond_display_id(IPC_Response *res) {
  const uint64_t id = VI_DISPLAY_ID;
  respond(res, &id, sizeof id);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_open_display(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res) {
  (void)self;
  char name[VI_DISPLAY_NAME_BYTES];
  if (!read_arguments(req, name, sizeof name)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (!is_default_display(name)) {
    log_warn("[vi] no display '%.*s'", (int)sizeof name, name);
    return VI_RESULT_OPERATION_FAILED;
  }
  return respond_display_id(res);
}

static HLE_Service_Result cmd_open_default_display(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_display_id(res);
}

/* A payload that is a display id and nothing else. */
static HLE_Service_Result check_display(const IPC_Request *req) {
  uint64_t id = 0;
  if (!read_arguments(req, &id, sizeof id)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  return id == VI_DISPLAY_ID ? HLE_RESULT_SUCCESS : VI_RESULT_OPERATION_FAILED;
}

static HLE_Service_Result cmd_close_display(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  (void)res;
  return check_display(req);
}

static HLE_Service_Result cmd_get_display_resolution(Service_Object *self, const IPC_Request *req,
                                                     IPC_Response *res) {
  (void)self;
  const HLE_Service_Result result = check_display(req);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint64_t size[2] = {VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT};
  respond(res, size, sizeof size);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_vsync_event(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  VI_Context *vi = self->instance;
  const HLE_Service_Result result = check_display(req);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (vi->vsync_event == EVENT_NO_SLOT) vi->vsync_event = event_create(vi->hle);
  if (vi->vsync_event == EVENT_NO_SLOT) return VI_RESULT_OPERATION_FAILED;
  return respond_event(vi->hle, vi->vsync_event, res);
}

/* Writes the layer's native window to the request's buffer. */
static HLE_Service_Result write_native_window(const IPC_Request *req, const VI_Layer *layer,
                                              uint64_t *out_size) {
  IPC_Buffer buffer;
  if (!ipc_request_out_buffer(req, 0, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  const Native_Window window = {.kind = NATIVE_WINDOW_KIND,
                                .binder_id = layer->binder_id,
                                .driver = NATIVE_WINDOW_DRIVER};
  const uint32_t objects = 0;
  Parcel_Writer writer;
  parcel_writer_init(&writer);
  parcel_write_bytes(&writer, &window, sizeof window);
  *out_size = parcel_writer_finish(&writer, &objects, sizeof objects);
  return ipc_buffer_write(req, &buffer, 0, writer.data, *out_size);
}

static HLE_Service_Result cmd_open_layer(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  struct {
    char display[VI_DISPLAY_NAME_BYTES];
    uint64_t layer_id;
    uint64_t applet_resource_user_id;
  } in;
  if (!read_arguments(req, &in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  VI_Layer *layer = layer_by_id(self->instance, in.layer_id);
  if (!is_default_display(in.display) || !layer || layer->kind != VI_LAYER_MANAGED ||
      layer->open) {
    return VI_RESULT_OPERATION_FAILED;
  }
  uint64_t size = 0;
  const HLE_Service_Result result = write_native_window(req, layer, &size);
  if (result != HLE_RESULT_SUCCESS) return result;
  layer->open = true;
  respond(res, &size, sizeof size);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_close_layer(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  uint64_t id = 0;
  if (!read_arguments(req, &id, sizeof id)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  VI_Layer *layer = layer_by_id(self->instance, id);
  if (!layer || layer->kind != VI_LAYER_MANAGED || !layer->open) return VI_RESULT_OPERATION_FAILED;
  layer_empty(self->instance, layer);
  layer->open = false;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_create_stray_layer(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  VI_Context *vi = self->instance;
  struct {
    uint32_t flags; /* visible to screenshots and recordings: Voland has neither */
    uint32_t padding;
    uint64_t display_id;
  } in;
  if (!read_arguments(req, &in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (in.display_id != VI_DISPLAY_ID) return VI_RESULT_OPERATION_FAILED;
  VI_Layer *layer = layer_create(vi, VI_LAYER_STRAY);
  if (!layer) return VI_RESULT_OPERATION_FAILED;
  uint64_t out[2] = {layer->id, 0}; /* id, native window size */
  const HLE_Service_Result result = write_native_window(req, layer, &out[1]);
  if (result != HLE_RESULT_SUCCESS) {
    layer_destroy(vi, layer);
    return result;
  }
  respond(res, out, sizeof out);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_destroy_stray_layer(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  (void)res;
  uint64_t id = 0;
  if (!read_arguments(req, &id, sizeof id)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  VI_Layer *layer = layer_by_id(self->instance, id);
  if (!layer || layer->kind != VI_LAYER_STRAY) return VI_RESULT_OPERATION_FAILED;
  layer_destroy(self->instance, layer);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_set_layer_scaling_mode_stub(Service_Object *self,
                                                          const IPC_Request *req,
                                                          IPC_Response *res) {
  (void)res;
  struct {
    uint32_t mode;
    uint32_t padding;
    uint64_t layer_id;
  } in;
  if (!read_arguments(req, &in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (!layer_by_id(self->instance, in.layer_id)) return VI_RESULT_OPERATION_FAILED;
  log_info("[vi] SetLayerScalingMode %u stubbed", in.mode);
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Commands: IHOSBinderDriver.                                         */
/* ------------------------------------------------------------------ */

static void reply_output(Parcel_Writer *reply, const Buffer_Queue_Output *output,
                         Binder_Status status) {
  parcel_write_bytes(reply, output, sizeof(*output));
  parcel_write_u32(reply, (uint32_t)status);
}

static void transact_request_buffer(VI_Layer *layer, Parcel_Reader *in, Parcel_Writer *reply) {
  const uint32_t slot = parcel_read_u32(in);
  const Binder_Status status =
      in->failed ? BINDER_BAD_VALUE : buffer_queue_request(&layer->queue, slot);
  parcel_write_u32(reply, status == BINDER_OK);
  if (status == BINDER_OK) {
    const Buffer_Slot *entry = &layer->queue.slots[slot];
    parcel_write_object(reply, entry->object, entry->object_size);
  }
  parcel_write_u32(reply, (uint32_t)status);
}

static void transact_dequeue_buffer(VI_Layer *layer, Parcel_Reader *in, Parcel_Writer *reply) {
  /* Whether it may fail rather than wait; then width, height, format and
   * usage, which are ignored (vi.h). */
  const bool can_fail = parcel_read_u32(in) != 0;
  for (uint32_t i = 0; i < 4; i++) (void)parcel_read_u32(in);
  uint32_t slot = 0;
  const Binder_Status status =
      in->failed ? BINDER_BAD_VALUE : buffer_queue_dequeue(&layer->queue, &slot);
  if (status == BINDER_WOULD_BLOCK && !can_fail && !layer->warned_blocking) {
    log_warn("[vi] a DequeueBuffer that should wait was told there is no free buffer");
    layer->warned_blocking = true;
  }
  /* A free buffer has been copied: there is nothing left to wait for. */
  const Buffer_Queue_Fence no_fence = {0};
  parcel_write_u32(reply, slot);
  parcel_write_u32(reply, 1);
  parcel_write_object(reply, &no_fence, sizeof no_fence);
  parcel_write_u32(reply, (uint32_t)status);
}

static void transact_queue_buffer(VI_Layer *layer, Parcel_Reader *in, Parcel_Writer *reply) {
  const uint32_t slot = parcel_read_u32(in);
  uint32_t size = 0;
  const uint8_t *object = parcel_read_object(in, &size);
  Buffer_Queue_Output output = {.width = layer->queue.default_width,
                                .height = layer->queue.default_height};
  Binder_Status status = BINDER_BAD_VALUE;
  if (object && size == sizeof(Buffer_Queue_Input)) {
    Buffer_Queue_Input input;
    memcpy(&input, object, sizeof input);
    status = buffer_queue_queue(&layer->queue, slot, &input, &output);
  }
  if (status == BINDER_OK) layer->frames_queued++;
  reply_output(reply, &output, status);
}

/* Its reply is empty, so an error can only be logged. */
static void transact_set_buffer(VI_Context *vi, VI_Layer *layer, Parcel_Reader *in) {
  const uint32_t slot = parcel_read_u32(in);
  const bool has_buffer = parcel_read_u32(in) != 0;
  if (!in->failed && !has_buffer) {
    clear_slot(vi, layer, slot);
    return;
  }
  uint32_t size = 0;
  const uint8_t *object = parcel_read_object(in, &size);
  Nvmap_Table *nvmap = &vi->nvdrv->nvmap;
  uint32_t old_id = 0; /* names nothing */
  if (slot < BUFFER_QUEUE_SLOTS) old_id = layer->queue.slots[slot].native.nvmap_id;
  if (!object || buffer_queue_set_buffer(&layer->queue, slot, object, size) != BINDER_OK) {
    log_warn("[vi] SetPreallocatedBuffer: not a buffer, or slot %u is in use", slot);
    return;
  }
  Buffer_Slot *entry = &layer->queue.slots[slot];
  const bool named = nvmap_retain(nvmap, entry->native.nvmap_id);
  if (!named) {
    log_warn("[vi] SetPreallocatedBuffer: no nvmap object %u", entry->native.nvmap_id);
    (void)buffer_queue_clear_slot(&layer->queue, slot, &(uint32_t){0});
  }
  nvmap_release(nvmap, old_id);
}

static void transact_disconnect(VI_Context *vi, VI_Layer *layer, Parcel_Reader *in,
                                Parcel_Writer *reply) {
  const int32_t api = (int32_t)parcel_read_u32(in);
  const Binder_Status status =
      in->failed ? BINDER_BAD_VALUE : buffer_queue_disconnect(&layer->queue, api);
  if (status == BINDER_OK) {
    for (uint32_t slot = 0; slot < BUFFER_QUEUE_SLOTS; slot++) clear_slot(vi, layer, slot);
  }
  parcel_write_u32(reply, (uint32_t)status);
}

static void transact(VI_Context *vi, VI_Layer *layer, uint32_t code, Parcel_Reader *in,
                     Parcel_Writer *reply) {
  if (!parcel_read_interface_token(in, BUFFER_QUEUE_INTERFACE)) {
    parcel_write_u32(reply, (uint32_t)BINDER_PERMISSION_DENIED);
    return;
  }
  switch (code) {
    case BUFFER_QUEUE_REQUEST_BUFFER: transact_request_buffer(layer, in, reply); break;
    case BUFFER_QUEUE_DEQUEUE_BUFFER: transact_dequeue_buffer(layer, in, reply); break;
    case BUFFER_QUEUE_QUEUE_BUFFER: transact_queue_buffer(layer, in, reply); break;
    case BUFFER_QUEUE_CANCEL_BUFFER: {
      const uint32_t slot = parcel_read_u32(in); /* the fence behind it: nothing to wait for */
      if (!in->failed) buffer_queue_cancel(&layer->queue, slot);
      break;
    }
    case BUFFER_QUEUE_QUERY: {
      const uint32_t what = parcel_read_u32(in);
      uint32_t value = 0;
      const Binder_Status status =
          in->failed ? BINDER_BAD_VALUE : buffer_queue_query(&layer->queue, what, &value);
      parcel_write_u32(reply, value);
      parcel_write_u32(reply, (uint32_t)status);
      break;
    }
    case BUFFER_QUEUE_CONNECT: {
      (void)parcel_read_u32(in); /* a listener: libnx and Voland know none */
      const int32_t api = (int32_t)parcel_read_u32(in);
      (void)parcel_read_u32(in); /* producer controlled by the application */
      Buffer_Queue_Output output = {.width = layer->queue.default_width,
                                    .height = layer->queue.default_height};
      const Binder_Status status =
          in->failed ? BINDER_BAD_VALUE : buffer_queue_connect(&layer->queue, api, &output);
      reply_output(reply, &output, status);
      break;
    }
    case BUFFER_QUEUE_DISCONNECT: transact_disconnect(vi, layer, in, reply); break;
    case BUFFER_QUEUE_SET_PREALLOCATED_BUFFER: transact_set_buffer(vi, layer, in); break;
    default:
      log_warn("[vi] transaction %u not implemented", code);
      parcel_write_u32(reply, (uint32_t)BINDER_UNKNOWN_TRANSACTION);
      break;
  }
  update_event(vi, layer);
}

static HLE_Service_Result transact_command(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res, bool automatic) {
  struct {
    int32_t binder_id;
    uint32_t code;
    uint32_t flags;
  } in;
  IPC_Buffer data;
  IPC_Buffer reply_buffer;
  const bool buffers = automatic ? ipc_request_in_auto(req, 0, 0, &data) &&
                                       ipc_request_out_auto(req, 0, 0, &reply_buffer)
                                 : ipc_request_in_buffer(req, 0, &data) &&
                                       ipc_request_out_buffer(req, 0, &reply_buffer);
  if (!read_arguments(req, &in, sizeof in) || !buffers) return IPC_RESULT_INVALID_CMIF_REQUEST;
  VI_Context *vi = self->instance;
  VI_Layer *layer = open_layer_by_binder(vi, in.binder_id);
  if (!layer) return VI_RESULT_OPERATION_FAILED;

  /* Clients send their whole buffer, mostly unused. */
  uint8_t bytes[PARCEL_MAX_BYTES];
  const uint32_t size = data.size < sizeof bytes ? (uint32_t)data.size : (uint32_t)sizeof bytes;
  const HLE_Service_Result result = ipc_buffer_read(req, &data, 0, bytes, size);
  if (result != HLE_RESULT_SUCCESS) return result;
  Parcel_Reader reader = parcel_reader_open(bytes, size);
  Parcel_Writer reply;
  parcel_writer_init(&reply);
  transact(vi, layer, in.code, &reader, &reply);
  const uint32_t reply_size = parcel_writer_finish(&reply, NULL, 0);
  SWITCH_ASSERT_ALWAYS(reply_size != 0, "vi: a reply parcel did not fit");
  return automatic ? ipc_response_write_auto(req, res, 0, 0, reply.data, reply_size)
                   : ipc_buffer_write(req, &reply_buffer, 0, reply.data, reply_size);
}

static HLE_Service_Result cmd_transact_parcel(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  return transact_command(self, req, res, false);
}

static HLE_Service_Result cmd_transact_parcel_auto(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  return transact_command(self, req, res, true);
}

/* A layer lives until it is closed, whatever its count. */
static HLE_Service_Result cmd_adjust_refcount_stub(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)res;
  int32_t in[3]; /* binder id, amount, strong or weak */
  if (!read_arguments(req, in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  return open_layer_by_binder(self->instance, in[0]) ? HLE_RESULT_SUCCESS
                                                     : VI_RESULT_OPERATION_FAILED;
}

static HLE_Service_Result cmd_get_native_handle(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  VI_Context *vi = self->instance;
  int32_t in[2]; /* binder id, an unknown constant */
  if (!read_arguments(req, in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  const VI_Layer *layer = open_layer_by_binder(vi, in[0]);
  return layer ? respond_event(vi->hle, layer->event, res) : VI_RESULT_OPERATION_FAILED;
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_root_commands[] = {
    {VI_CMD_GET_DISPLAY_SERVICE, cmd_get_display_service, "GetDisplayService"},
};

static const Service_Command k_display_commands[] = {
    {VI_CMD_GET_RELAY_SERVICE, cmd_get_relay_service, "GetRelayService"},
    {VI_CMD_GET_SYSTEM_DISPLAY_SERVICE, cmd_not_available, "GetSystemDisplayService"},
    {VI_CMD_GET_MANAGER_DISPLAY_SERVICE, cmd_not_available, "GetManagerDisplayService"},
    {VI_CMD_GET_INDIRECT_DISPLAY_SERVICE, cmd_not_available, "GetIndirectDisplayTransactionService"},
    {VI_CMD_OPEN_DISPLAY, cmd_open_display, "OpenDisplay"},
    {VI_CMD_OPEN_DEFAULT_DISPLAY, cmd_open_default_display, "OpenDefaultDisplay"},
    {VI_CMD_CLOSE_DISPLAY, cmd_close_display, "CloseDisplay"},
    {VI_CMD_GET_DISPLAY_RESOLUTION, cmd_get_display_resolution, "GetDisplayResolution"},
    {VI_CMD_OPEN_LAYER, cmd_open_layer, "OpenLayer"},
    {VI_CMD_CLOSE_LAYER, cmd_close_layer, "CloseLayer"},
    {VI_CMD_CREATE_STRAY_LAYER, cmd_create_stray_layer, "CreateStrayLayer"},
    {VI_CMD_DESTROY_STRAY_LAYER, cmd_destroy_stray_layer, "DestroyStrayLayer"},
    {VI_CMD_SET_LAYER_SCALING_MODE, cmd_set_layer_scaling_mode_stub, "SetLayerScalingMode"},
    {VI_CMD_GET_DISPLAY_VSYNC_EVENT, cmd_get_vsync_event, "GetDisplayVsyncEvent"},
};

static const Service_Command k_binder_commands[] = {
    {VI_CMD_TRANSACT_PARCEL, cmd_transact_parcel, "TransactParcel"},
    {VI_CMD_ADJUST_REFCOUNT, cmd_adjust_refcount_stub, "AdjustRefcount"},
    {VI_CMD_GET_NATIVE_HANDLE, cmd_get_native_handle, "GetNativeHandle"},
    {VI_CMD_TRANSACT_PARCEL_AUTO, cmd_transact_parcel_auto, "TransactParcelAuto"},
};

const Service_Interface vi_root_interface = {
    .name = "vi:u",
    .commands = k_root_commands,
    .command_count = sizeof(k_root_commands) / sizeof(k_root_commands[0]),
    .pointer_buffer_size = VI_POINTER_BUFFER_BYTES,
};

const Service_Interface vi_display_interface = {
    .name = "IApplicationDisplayService",
    .commands = k_display_commands,
    .command_count = sizeof(k_display_commands) / sizeof(k_display_commands[0]),
    .pointer_buffer_size = VI_POINTER_BUFFER_BYTES,
};

const Service_Interface vi_binder_interface = {
    .name = "IHOSBinderDriver",
    .commands = k_binder_commands,
    .command_count = sizeof(k_binder_commands) / sizeof(k_binder_commands[0]),
    .pointer_buffer_size = VI_POINTER_BUFFER_BYTES,
};
