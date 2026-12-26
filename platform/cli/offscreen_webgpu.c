/* offscreen.h over the standard webgpu.h. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* clock_gettime, nanosleep */
#endif
#include "offscreen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <webgpu/webgpu.h>

#include "common/layout.h"
#include "gpu/framebuffer.h"
#include "gpu/renderer/renderer.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#define MESSAGE_BYTES 256u
#define POLL_NS 200000 /* 0.2 ms between looks at the GPU */
#define NS_PER_MS 1000000
#define MS_PER_SECOND 1000
#define BYTES_PER_PIXEL ((uint32_t)LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL)
#define ROW_ALIGNMENT 256u /* WebGPU: bytesPerRow of a texture-to-buffer copy */
#define FORMAT WGPUTextureFormat_RGBA8Unorm

struct Offscreen {
  WGPUInstance instance;
  WGPUAdapter adapter;
  WGPUDevice device;
  WGPUQueue queue;
  Renderer *renderer; /* from the first render on: it needs a live layout */
  /* Written by callbacks. They live here, not on a caller's stack, because
   * an operation that timed out may still call back later. */
  bool done;
  bool succeeded;
  bool lost;
  bool broken; /* a render failed: only destroy is left */
  uint8_t *pixels;
  size_t pixel_bytes;
  char adapter_name[OFFSCREEN_ADAPTER_NAME_BYTES];
};

/* Error messages outlive the context, which is gone after a failed create. */
static char g_message[MESSAGE_BYTES];

static void set_message(WGPUStringView text) {
  if (!text.data) text = (WGPUStringView){.data = "no details", .length = WGPU_STRLEN};
  const size_t length = text.length == WGPU_STRLEN ? strlen(text.data) : text.length;
  (void)snprintf(g_message, sizeof g_message, "%.*s",
                 (int)(length < MESSAGE_BYTES ? length : MESSAGE_BYTES - 1u), text.data);
}

static WGPUStringView view_of(const char *text) {
  return (WGPUStringView){.data = text, .length = WGPU_STRLEN};
}

static uint64_t now_ms(void) {
#if defined(_WIN32)
  return GetTickCount64();
#else
  struct timespec now;
  (void)clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * MS_PER_SECOND + (uint64_t)now.tv_nsec / NS_PER_MS;
#endif
}

static void pause_briefly(void) {
#if defined(_WIN32)
  Sleep(1);
#else
  const struct timespec delay = {.tv_sec = 0, .tv_nsec = POLL_NS};
  (void)nanosleep(&delay, NULL);
#endif
}

static void begin_wait(Offscreen *o) {
  o->done = false;
  o->succeeded = false;
}

/* Runs callbacks until the operation started after begin_wait() is over. */
static bool wait_done(Offscreen *o) {
  const uint64_t deadline = now_ms() + OFFSCREEN_TIMEOUT_MS;
  for (;;) {
    wgpuInstanceProcessEvents(o->instance);
    if (o->done) return o->succeeded;
    if (o->lost) return false; /* its message is set */
    if (now_ms() >= deadline) {
      set_message(view_of("the GPU did not answer in time"));
      return false;
    }
    pause_briefly();
  }
}

static void finish_wait(Offscreen *o, bool succeeded, WGPUStringView message) {
  o->done = true;
  o->succeeded = succeeded;
  if (!succeeded) set_message(message);
}

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message,
                       void *userdata, void *unused) {
  (void)unused;
  Offscreen *o = userdata;
  o->adapter = adapter;
  finish_wait(o, status == WGPURequestAdapterStatus_Success && adapter, message);
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message,
                      void *userdata, void *unused) {
  (void)unused;
  Offscreen *o = userdata;
  o->device = device;
  finish_wait(o, status == WGPURequestDeviceStatus_Success && device, message);
}

static void on_device_lost(WGPUDevice const *device, WGPUDeviceLostReason reason,
                           WGPUStringView message, void *userdata, void *unused) {
  (void)device;
  (void)unused;
  if (reason == WGPUDeviceLostReason_Destroyed || reason == WGPUDeviceLostReason_CallbackCancelled) {
    return;
  }
  Offscreen *o = userdata;
  o->lost = true;
  set_message(message);
}

static void on_error_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                           WGPUStringView message, void *userdata, void *unused) {
  (void)unused;
  finish_wait(userdata, status == WGPUPopErrorScopeStatus_Success && type == WGPUErrorType_NoError,
              message);
}

static void on_map(WGPUMapAsyncStatus status, WGPUStringView message, void *userdata, void *unused) {
  (void)unused;
  finish_wait(userdata, status == WGPUMapAsyncStatus_Success, message);
}

/* Ends the validation error scope: false, with the message set, if any call
 * since wgpuDevicePushErrorScope was invalid. */
static bool scope_was_clean(Offscreen *o) {
  begin_wait(o);
  WGPUPopErrorScopeCallbackInfo callback = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                            .callback = on_error_scope,
                                            .userdata1 = o};
  (void)wgpuDevicePopErrorScope(o->device, callback);
  return wait_done(o);
}

static bool request_adapter(Offscreen *o, const Offscreen_Config *config) {
  WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
  options.forceFallbackAdapter = config->software_adapter ? 1 : 0;
  const WGPURequestAdapterCallbackInfo callback = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                                   .callback = on_adapter,
                                                   .userdata1 = o};
  begin_wait(o);
  (void)wgpuInstanceRequestAdapter(o->instance, &options, callback);
  return wait_done(o);
}

static void read_adapter_name(Offscreen *o) {
  WGPUAdapterInfo info;
  memset(&info, 0, sizeof info);
  if (wgpuAdapterGetInfo(o->adapter, &info) != WGPUStatus_Success) return;
  if (info.device.data) {
    const size_t length = info.device.length == WGPU_STRLEN ? strlen(info.device.data) : info.device.length;
    (void)snprintf(o->adapter_name, sizeof o->adapter_name, "%.*s",
                   (int)(length < sizeof o->adapter_name ? length : sizeof o->adapter_name - 1u),
                   info.device.data);
  }
  wgpuAdapterInfoFreeMembers(info);
}

static bool request_device(Offscreen *o) {
  WGPUDeviceDescriptor descriptor = WGPU_DEVICE_DESCRIPTOR_INIT;
  descriptor.deviceLostCallbackInfo = (WGPUDeviceLostCallbackInfo){
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_device_lost, .userdata1 = o};
  const WGPURequestDeviceCallbackInfo callback = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                                  .callback = on_device,
                                                  .userdata1 = o};
  const WGPUFeatureName bc = WGPUFeatureName_TextureCompressionBC;
  if (wgpuAdapterHasFeature(o->adapter, bc)) { /* for the guest's textures */
    descriptor.requiredFeatureCount = 1;
    descriptor.requiredFeatures = &bc;
  }
  begin_wait(o);
  (void)wgpuAdapterRequestDevice(o->adapter, &descriptor, callback);
  if (!wait_done(o)) return false;
  o->queue = wgpuDeviceGetQueue(o->device);
  return true;
}

bool offscreen_available(void) { return true; }

Error offscreen_create(const Offscreen_Config *config, Offscreen **out) {
  if (!out) return ERR(RESULT_INVALID_ARGUMENT, "offscreen_create: NULL argument");
  *out = NULL;
  if (!config) return ERR(RESULT_INVALID_ARGUMENT, "offscreen_create: NULL argument");
  Offscreen *o = calloc(1, sizeof *o);
  if (!o) return ERR(RESULT_OUT_OF_MEMORY, "offscreen_create: out of memory");
  (void)snprintf(o->adapter_name, sizeof o->adapter_name, "unnamed adapter");
  Error error = OK;
  o->instance = wgpuCreateInstance(NULL);
  if (!o->instance) {
    error = ERR(RESULT_IO_ERROR, "offscreen_create: no WebGPU instance");
  } else if (!request_adapter(o, config)) {
    error = ERR(RESULT_NOT_FOUND, g_message);
  } else if (!request_device(o)) {
    error = ERR(RESULT_IO_ERROR, g_message);
  }
  if (!error_is_ok(error)) {
    offscreen_destroy(o);
    return error;
  }
  read_adapter_name(o);
  *out = o;
  return OK;
}

void offscreen_destroy(Offscreen *o) {
  if (!o) return;
  renderer_destroy(o->renderer);
  if (o->queue) wgpuQueueRelease(o->queue);
  if (o->device) wgpuDeviceRelease(o->device);
  if (o->adapter) wgpuAdapterRelease(o->adapter);
  if (o->instance) wgpuInstanceRelease(o->instance); /* cancels callbacks still due */
  free(o->pixels);
  free(o);
}

const char *offscreen_adapter_name(const Offscreen *o) { return o ? o->adapter_name : "none"; }

typedef struct Targets {
  WGPUTexture target;
  WGPUBuffer readback;
  uint32_t row_bytes; /* in `readback` */
} Targets;

static WGPUTexture create_texture(const Offscreen *o, uint32_t width, uint32_t height,
                                  WGPUTextureUsage usage) {
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage = usage;
  descriptor.size = (WGPUExtent3D){.width = width, .height = height, .depthOrArrayLayers = 1};
  descriptor.format = FORMAT;
  return wgpuDeviceCreateTexture(o->device, &descriptor);
}

static void create_targets(const Offscreen *o, uint32_t width, uint32_t height, Targets *out) {
  out->target = create_texture(o, width, height, WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc);
  out->row_bytes = (width * BYTES_PER_PIXEL + ROW_ALIGNMENT - 1u) / ROW_ALIGNMENT * ROW_ALIGNMENT;
  WGPUBufferDescriptor buffer = WGPU_BUFFER_DESCRIPTOR_INIT;
  buffer.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
  buffer.size = (uint64_t)out->row_bytes * height;
  out->readback = wgpuDeviceCreateBuffer(o->device, &buffer);
}

static void release_targets(Targets *targets) {
  if (targets->readback) wgpuBufferRelease(targets->readback);
  if (targets->target) wgpuTextureRelease(targets->target);
}

/* Publishes the pixels as the newest frame. A frame nobody took is dropped
 * first, so there is a free slot; it is never the one `pixels` may be in. */
static Error publish(uint32_t width, uint32_t height, const uint8_t *pixels) {
  Framebuffer_Info info;
  const uint8_t *stale = NULL;
  uint32_t ticket = 0;
  if (framebuffer_acquire(&info, &stale, &ticket)) framebuffer_consume(ticket);
  uint8_t *slot = framebuffer_begin();
  if (!slot) return ERR(RESULT_INVALID_ARGUMENT, "offscreen_render: no live layout");
  memcpy(slot, pixels, (size_t)width * height * BYTES_PER_PIXEL);
  info = (Framebuffer_Info){.width = width, .height = height, .format = FRAMEBUFFER_FORMAT_RGBA8};
  return framebuffer_publish(&info);
}

static Error open_renderer(Offscreen *o) {
  if (o->renderer) return OK;
  const Renderer_Config config = {.device = o->device,
                                  .target_format = FORMAT,
                                  .drains_ring = true,
                                  .callback_mode = WGPUCallbackMode_AllowProcessEvents};
  return renderer_create(&config, &o->renderer);
}

/* The renderer's part: the published frame, drawn into the target. */
static Error draw(Offscreen *o, const Targets *targets) {
  const Error opened = open_renderer(o);
  if (!error_is_ok(opened)) return opened;
  Renderer_Frame frame;
  if (!renderer_next_frame(o->renderer, &frame)) {
    return ERR(RESULT_IO_ERROR, "offscreen_render: the renderer found no frame");
  }
  WGPUTextureView view = wgpuTextureCreateView(targets->target, NULL);
  const Error error = renderer_draw_frame(o->renderer, &frame, view);
  wgpuTextureViewRelease(view);
  return error;
}

static void copy_out(const Offscreen *o, const Targets *targets, uint32_t width, uint32_t height) {
  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(o->device, NULL);
  const WGPUTexelCopyTextureInfo source = {.texture = targets->target, .aspect = WGPUTextureAspect_All};
  const WGPUTexelCopyBufferInfo destination = {
      .layout = {.bytesPerRow = targets->row_bytes, .rowsPerImage = height},
      .buffer = targets->readback};
  const WGPUExtent3D size = {.width = width, .height = height, .depthOrArrayLayers = 1};
  wgpuCommandEncoderCopyTextureToBuffer(encoder, &source, &destination, &size);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
  wgpuQueueSubmit(o->queue, 1, &commands);

  wgpuCommandBufferRelease(commands);
  wgpuCommandEncoderRelease(encoder);
}

/* Maps the copied rows and packs them into o->pixels. */
static bool read_back(Offscreen *o, const Targets *targets, uint32_t width, uint32_t height) {
  const size_t mapped_bytes = (size_t)targets->row_bytes * height;
  const WGPUBufferMapCallbackInfo callback = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                              .callback = on_map,
                                              .userdata1 = o};
  begin_wait(o);
  (void)wgpuBufferMapAsync(targets->readback, WGPUMapMode_Read, 0, mapped_bytes, callback);
  if (!wait_done(o)) return false;
  const uint8_t *mapped = wgpuBufferGetConstMappedRange(targets->readback, 0, mapped_bytes);
  if (!mapped) {
    set_message(view_of("the drawn frame could not be mapped"));
    return false;
  }
  const size_t packed_row = (size_t)width * BYTES_PER_PIXEL;
  for (uint32_t y = 0; y < height; y++) {
    memcpy(o->pixels + y * packed_row, mapped + (size_t)y * targets->row_bytes, packed_row);
  }
  wgpuBufferUnmap(targets->readback);
  return true;
}

static bool reserve_pixels(Offscreen *o, size_t bytes) {
  if (bytes <= o->pixel_bytes) return true;
  uint8_t *grown = realloc(o->pixels, bytes);
  if (!grown) return false;
  o->pixels = grown;
  o->pixel_bytes = bytes;
  return true;
}

Error offscreen_render(Offscreen *o, uint32_t width, uint32_t height, const uint8_t *pixels,
                       const uint8_t **out_pixels) {
  if (!o || !pixels || !out_pixels) {
    return ERR(RESULT_INVALID_ARGUMENT, "offscreen_render: NULL argument");
  }
  if (width == 0 || width > LAYOUT_FRAMEBUFFER_MAX_WIDTH || height == 0 ||
      height > LAYOUT_FRAMEBUFFER_MAX_HEIGHT) {
    return ERR(RESULT_INVALID_ARGUMENT, "offscreen_render: size out of range");
  }
  if (o->broken) return ERR(RESULT_IO_ERROR, "offscreen_render: an earlier render failed");
  if (!reserve_pixels(o, (size_t)width * height * BYTES_PER_PIXEL)) {
    return ERR(RESULT_OUT_OF_MEMORY, "offscreen_render: out of memory");
  }
  const Error published = publish(width, height, pixels);
  if (!error_is_ok(published)) return published;
  Targets targets = {0};
  wgpuDevicePushErrorScope(o->device, WGPUErrorFilter_Validation);
  create_targets(o, width, height, &targets);
  Error error = draw(o, &targets);
  copy_out(o, &targets, width, height);
  if (!scope_was_clean(o) || (error_is_ok(error) && !read_back(o, &targets, width, height))) {
    error = ERR(RESULT_IO_ERROR, g_message);
  }
  release_targets(&targets);
  if (!error_is_ok(error)) {
    o->broken = true;
    return error;
  }
  *out_pixels = o->pixels;
  return OK;
}

Error offscreen_run_gpu(Offscreen *o, uint32_t *out_records) {
  if (!o || !out_records) return ERR(RESULT_INVALID_ARGUMENT, "offscreen_run_gpu: NULL argument");
  *out_records = 0;
  if (o->broken) return ERR(RESULT_IO_ERROR, "offscreen_run_gpu: an earlier operation failed");
  const Error opened = open_renderer(o);
  if (!error_is_ok(opened)) return opened;
  const uint64_t before = renderer_drained_records(o->renderer);
  uint64_t deadline = now_ms() + OFFSCREEN_TIMEOUT_MS;
  for (;;) {
    const uint64_t done = renderer_drained_records(o->renderer);
    const Renderer_Drain state = renderer_drain(o->renderer);
    const bool moved = renderer_drained_records(o->renderer) != done;
    *out_records = (uint32_t)(renderer_drained_records(o->renderer) - before);
    /* MORE without progress: the completion ring is full, and the core has
     * to run to empty it. */
    if (state == RENDERER_DRAIN_EMPTY || (state == RENDERER_DRAIN_MORE && !moved)) break;
    if (moved) deadline = now_ms() + OFFSCREEN_TIMEOUT_MS;
    wgpuInstanceProcessEvents(o->instance);
    if (state != RENDERER_DRAIN_WAITS_FOR_GPU) continue;
    if (now_ms() >= deadline) {
      o->broken = true;
      return ERR(RESULT_IO_ERROR, "the GPU did not answer in time");
    }
    pause_briefly();
  }
  if (!o->lost) return OK;
  o->broken = true;
  return ERR(RESULT_IO_ERROR, g_message);
}
