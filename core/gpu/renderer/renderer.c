/* renderer.h over the standard webgpu.h. */
#include "gpu/renderer/renderer.h"

#include <string.h>

#include "common/arena.h"
#include "common/layout.h"
#include "common/log.h"
#include "gpu/command_stream.h"
#include "gpu/executor.h"
#include "gpu/framebuffer.h"

#define BYTES_PER_PIXEL ((uint32_t)LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL)
#define FRAME_FORMAT WGPUTextureFormat_RGBA8Unorm
#define BLIT_VERTEX_COUNT 3u

/* One triangle that covers the clip volume. Colors pass through as they are:
 * the guest's pixels and the target are both sRGB-encoded. */
static const char k_blit_shader[] =
    "@group(0) @binding(0) var frame: texture_2d<f32>;\n"
    "@vertex fn vertex(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n"
    "  let corner = vec2f(f32((index << 1u) & 2u), f32(index & 2u));\n"
    "  return vec4f(corner * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n"
    "@fragment fn fragment(@builtin(position) position: vec4f) -> @location(0) vec4f {\n"
    "  return vec4f(textureLoad(frame, vec2u(position.xy), 0).rgb, 1.0);\n"
    "}\n";

struct Renderer {
  Arena arena; /* holds this struct */
  bool drains_ring;
  WGPUDevice device;
  WGPUQueue queue;
  WGPURenderPipeline blit;
  WGPUBindGroupLayout blit_layout;
  /* The uploaded frame; kept while the size stays the same. */
  WGPUTexture frame_texture;
  WGPUBindGroup frame_group;
  uint32_t texture_width, texture_height;
  /* What renderer_next_frame gave last and nobody has drawn. */
  bool has_frame;
  Renderer_Frame frame;
  const uint8_t *frame_pixels;
};

static WGPUStringView view_of(const char *text) {
  return (WGPUStringView){.data = text, .length = WGPU_STRLEN};
}

static bool create_blit(Renderer *r, WGPUTextureFormat target_format) {
  WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
  source.code = view_of(k_blit_shader);
  WGPUShaderModuleDescriptor module_descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  module_descriptor.nextInChain = &source.chain;
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(r->device, &module_descriptor);
  if (!module) return false;

  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = target_format;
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
  r->blit = wgpuDeviceCreateRenderPipeline(r->device, &descriptor);
  wgpuShaderModuleRelease(module);
  if (!r->blit) return false;
  r->blit_layout = wgpuRenderPipelineGetBindGroupLayout(r->blit, 0);
  return r->blit_layout != NULL;
}

Error renderer_create(const Renderer_Config *config, Renderer **out) {
  if (!out) return ERR(RESULT_INVALID_ARGUMENT, "renderer_create: NULL argument");
  *out = NULL;
  if (!config || !config->device) {
    return ERR(RESULT_INVALID_ARGUMENT, "renderer_create: NULL argument");
  }
  if (!layout_get()) return ERR(RESULT_INVALID_ARGUMENT, "renderer_create: no live layout");

  Arena arena;
  if (!arena_create(&arena, sizeof(Renderer))) {
    return ERR(RESULT_OUT_OF_MEMORY, "renderer_create: out of memory");
  }
  Renderer *r = ARENA_ALLOC(&arena, Renderer);
  if (!r) {
    arena_destroy(&arena);
    return ERR(RESULT_OUT_OF_MEMORY, "renderer_create: out of memory");
  }
  memset(r, 0, sizeof *r);
  r->arena = arena;
  r->drains_ring = config->drains_ring;
  r->device = config->device;
  wgpuDeviceAddRef(r->device);
  r->queue = wgpuDeviceGetQueue(r->device);
  if (!r->queue || !create_blit(r, config->target_format)) {
    renderer_destroy(r);
    return ERR(RESULT_OUT_OF_MEMORY, "renderer_create: WebGPU gave no pipeline");
  }
  *out = r;
  return OK;
}

static void release_frame_texture(Renderer *r) {
  if (r->frame_group) wgpuBindGroupRelease(r->frame_group);
  if (r->frame_texture) {
    /* Not left to the last reference: in a browser that is the garbage
     * collector's business, and a frame is 8 MiB. */
    wgpuTextureDestroy(r->frame_texture);
    wgpuTextureRelease(r->frame_texture);
  }
  r->frame_group = NULL;
  r->frame_texture = NULL;
}

void renderer_destroy(Renderer *r) {
  if (!r) return;
  release_frame_texture(r);
  if (r->blit_layout) wgpuBindGroupLayoutRelease(r->blit_layout);
  if (r->blit) wgpuRenderPipelineRelease(r->blit);
  if (r->queue) wgpuQueueRelease(r->queue);
  wgpuDeviceRelease(r->device);
  Arena arena = r->arena; /* it holds *r */
  arena_destroy(&arena);
}

bool renderer_drain(Renderer *r) {
  if (!r || !r->drains_ring) return false;
  (void)gpu_executor_run(RENDERER_DRAIN_RECORDS);
  return gpu_ring_peek() != NULL;
}

static bool info_is_valid(const Framebuffer_Info *info) {
  return info->format == FRAMEBUFFER_FORMAT_RGBA8 && info->width > 0 &&
         info->width <= LAYOUT_FRAMEBUFFER_MAX_WIDTH && info->height > 0 &&
         info->height <= LAYOUT_FRAMEBUFFER_MAX_HEIGHT;
}

bool renderer_next_frame(Renderer *r, Renderer_Frame *out) {
  if (!r || !out) return false;
  r->has_frame = false;
  Framebuffer_Info info;
  uint32_t ticket = 0;
  if (!framebuffer_acquire(&info, &r->frame_pixels, &ticket)) return false;
  if (!info_is_valid(&info)) {
    log_error("[renderer] frame %u has a size or format nobody can have published; skipped", ticket);
    framebuffer_consume(ticket);
    return false;
  }
  r->frame = (Renderer_Frame){.width = info.width, .height = info.height, .ticket = ticket};
  r->has_frame = true;
  *out = r->frame;
  return true;
}

static bool reserve_frame_texture(Renderer *r, uint32_t width, uint32_t height) {
  if (r->frame_group && r->texture_width == width && r->texture_height == height) return true;
  release_frame_texture(r);
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  descriptor.size = (WGPUExtent3D){.width = width, .height = height, .depthOrArrayLayers = 1};
  descriptor.format = FRAME_FORMAT;
  r->frame_texture = wgpuDeviceCreateTexture(r->device, &descriptor);
  if (!r->frame_texture) return false;
  WGPUTextureView view = wgpuTextureCreateView(r->frame_texture, NULL);
  if (!view) return false;
  WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
  entry.textureView = view;
  WGPUBindGroupDescriptor group = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  group.layout = r->blit_layout;
  group.entryCount = 1;
  group.entries = &entry;
  r->frame_group = wgpuDeviceCreateBindGroup(r->device, &group);
  wgpuTextureViewRelease(view);
  r->texture_width = width;
  r->texture_height = height;
  return r->frame_group != NULL;
}

static void upload_frame(const Renderer *r) {
  const uint32_t width = r->frame.width;
  const uint32_t height = r->frame.height;
  const WGPUTexelCopyTextureInfo destination = {.texture = r->frame_texture,
                                                .aspect = WGPUTextureAspect_All};
  const WGPUTexelCopyBufferLayout layout = {.bytesPerRow = width * BYTES_PER_PIXEL,
                                            .rowsPerImage = height};
  const WGPUExtent3D size = {.width = width, .height = height, .depthOrArrayLayers = 1};
  wgpuQueueWriteTexture(r->queue, &destination, r->frame_pixels,
                        (size_t)width * height * BYTES_PER_PIXEL, &layout, &size);
}

static void draw_blit(const Renderer *r, WGPUTextureView target) {
  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(r->device, NULL);
  WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  attachment.view = target;
  attachment.loadOp = WGPULoadOp_Clear;
  attachment.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDescriptor descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  descriptor.colorAttachmentCount = 1;
  descriptor.colorAttachments = &attachment;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &descriptor);
  wgpuRenderPassEncoderSetPipeline(pass, r->blit);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, r->frame_group, 0, NULL);
  wgpuRenderPassEncoderDraw(pass, BLIT_VERTEX_COUNT, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
  wgpuQueueSubmit(r->queue, 1, &commands);
  wgpuCommandBufferRelease(commands);
  wgpuRenderPassEncoderRelease(pass);
  wgpuCommandEncoderRelease(encoder);
}

Error renderer_draw_frame(Renderer *r, const Renderer_Frame *frame, WGPUTextureView target) {
  if (!r || !frame || !target) {
    return ERR(RESULT_INVALID_ARGUMENT, "renderer_draw_frame: NULL argument");
  }
  if (!r->has_frame || frame->ticket != r->frame.ticket || frame->width != r->frame.width ||
      frame->height != r->frame.height) {
    return ERR(RESULT_INVALID_ARGUMENT, "renderer_draw_frame: not the frame given last");
  }
  r->has_frame = false;
  const bool reserved = reserve_frame_texture(r, frame->width, frame->height);
  if (reserved) upload_frame(r); /* has copied the pixels when it returns */
  framebuffer_consume(frame->ticket);
  if (!reserved) {
    release_frame_texture(r);
    return ERR(RESULT_OUT_OF_MEMORY, "renderer_draw_frame: WebGPU gave no texture");
  }
  draw_blit(r, target);
  return OK;
}
