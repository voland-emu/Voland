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
#define VERTEX_COUNT 3u
#define FORMAT WGPUTextureFormat_RGBA8Unorm

/* blit-renderer.ts's shader. */
static const char k_shader[] =
    "@group(0) @binding(0) var frame: texture_2d<f32>;\n"
    "@vertex fn vertex(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n"
    "  let corner = vec2f(f32((index << 1u) & 2u), f32(index & 2u));\n"
    "  return vec4f(corner * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n"
    "@fragment fn fragment(@builtin(position) position: vec4f) -> @location(0) vec4f {\n"
    "  return vec4f(textureLoad(frame, vec2u(position.xy), 0).rgb, 1.0);\n"
    "}\n";

struct Offscreen {
  WGPUInstance instance;
  WGPUAdapter adapter;
  WGPUDevice device;
  WGPUQueue queue;
  WGPURenderPipeline pipeline;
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
  begin_wait(o);
  (void)wgpuAdapterRequestDevice(o->adapter, &descriptor, callback);
  if (!wait_done(o)) return false;
  o->queue = wgpuDeviceGetQueue(o->device);
  return true;
}

static bool create_pipeline(Offscreen *o) {
  wgpuDevicePushErrorScope(o->device, WGPUErrorFilter_Validation);
  WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
  source.code = view_of(k_shader);
  WGPUShaderModuleDescriptor module_descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  module_descriptor.nextInChain = &source.chain;
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(o->device, &module_descriptor);

  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = FORMAT;
  WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
  fragment.module = module;
  fragment.entryPoint = view_of("fragment");
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPURenderPipelineDescriptor descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  descriptor.vertex.module = module;
  descriptor.vertex.entryPoint = view_of("vertex");
  descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  descriptor.fragment = &fragment;
  o->pipeline = wgpuDeviceCreateRenderPipeline(o->device, &descriptor);
  wgpuShaderModuleRelease(module);
  return scope_was_clean(o);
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
  } else if (!request_device(o) || !create_pipeline(o)) {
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
  if (o->pipeline) wgpuRenderPipelineRelease(o->pipeline);
  if (o->queue) wgpuQueueRelease(o->queue);
  if (o->device) wgpuDeviceRelease(o->device);
  if (o->adapter) wgpuAdapterRelease(o->adapter);
  if (o->instance) wgpuInstanceRelease(o->instance); /* cancels callbacks still due */
  free(o->pixels);
  free(o);
}

const char *offscreen_adapter_name(const Offscreen *o) { return o ? o->adapter_name : "none"; }

typedef struct Targets {
  WGPUTexture frame;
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
  out->frame = create_texture(o, width, height, WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst);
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
  if (targets->frame) wgpuTextureRelease(targets->frame);
}

static void upload(const Offscreen *o, const Targets *targets, uint32_t width, uint32_t height,
                   const uint8_t *pixels) {
  const WGPUTexelCopyTextureInfo destination = {.texture = targets->frame,
                                                .aspect = WGPUTextureAspect_All};
  const WGPUTexelCopyBufferLayout layout = {.bytesPerRow = width * BYTES_PER_PIXEL,
                                            .rowsPerImage = height};
  const WGPUExtent3D size = {.width = width, .height = height, .depthOrArrayLayers = 1};
  wgpuQueueWriteTexture(o->queue, &destination, pixels, (size_t)width * height * BYTES_PER_PIXEL,
                        &layout, &size);
}

static void draw_and_copy(const Offscreen *o, const Targets *targets, uint32_t width, uint32_t height) {
  WGPUTextureView frame_view = wgpuTextureCreateView(targets->frame, NULL);
  WGPUTextureView target_view = wgpuTextureCreateView(targets->target, NULL);
  WGPUBindGroupLayout group_layout = wgpuRenderPipelineGetBindGroupLayout(o->pipeline, 0);
  WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
  entry.textureView = frame_view;
  WGPUBindGroupDescriptor group_descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  group_descriptor.layout = group_layout;
  group_descriptor.entryCount = 1;
  group_descriptor.entries = &entry;
  WGPUBindGroup group = wgpuDeviceCreateBindGroup(o->device, &group_descriptor);

  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(o->device, NULL);
  WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  attachment.view = target_view;
  attachment.loadOp = WGPULoadOp_Clear;
  attachment.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDescriptor pass_descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  pass_descriptor.colorAttachmentCount = 1;
  pass_descriptor.colorAttachments = &attachment;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_descriptor);
  wgpuRenderPassEncoderSetPipeline(pass, o->pipeline);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, NULL);
  wgpuRenderPassEncoderDraw(pass, VERTEX_COUNT, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);

  const WGPUTexelCopyTextureInfo source = {.texture = targets->target, .aspect = WGPUTextureAspect_All};
  const WGPUTexelCopyBufferInfo destination = {
      .layout = {.bytesPerRow = targets->row_bytes, .rowsPerImage = height},
      .buffer = targets->readback};
  const WGPUExtent3D size = {.width = width, .height = height, .depthOrArrayLayers = 1};
  wgpuCommandEncoderCopyTextureToBuffer(encoder, &source, &destination, &size);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
  wgpuQueueSubmit(o->queue, 1, &commands);

  wgpuCommandBufferRelease(commands);
  wgpuRenderPassEncoderRelease(pass);
  wgpuCommandEncoderRelease(encoder);
  wgpuBindGroupRelease(group);
  wgpuBindGroupLayoutRelease(group_layout);
  wgpuTextureViewRelease(target_view);
  wgpuTextureViewRelease(frame_view);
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
  Targets targets = {0};
  wgpuDevicePushErrorScope(o->device, WGPUErrorFilter_Validation);
  create_targets(o, width, height, &targets);
  upload(o, &targets, width, height, pixels);
  draw_and_copy(o, &targets, width, height);
  const bool drawn = scope_was_clean(o) && read_back(o, &targets, width, height);
  release_targets(&targets);
  if (!drawn) {
    o->broken = true;
    return ERR(RESULT_IO_ERROR, g_message);
  }
  *out_pixels = o->pixels;
  return OK;
}
