/**
 * The WGSL that core/gpu/shader writes, on a real WebGPU adapter: it is
 * accepted, also for random programs, and computes what the instructions
 * mean. Every case draws one pixel of four floats with a vertex and a
 * fragment program that both come from microcode. Only built with
 * GPU_BACKEND=webgpu; exits with SKIP_EXIT_CODE without an adapter.
 */
#define CHECK_NAME "shader_wgsl_test"
#include "check.h"

#include <math.h>
#include <string.h>

#include <webgpu/webgpu.h>

#include "gpu/shader/backends/wgsl.h"
#include "gpu/shader/decompiler.h"
#include "shader_assembler.h"
#include "shader_flow.h"

#define SKIP_EXIT_CODE 77
#define RANDOM_PROGRAMS 400u
#define FLOW_PROGRAMS 150u
#define FLOW_LIMIT 300u /* steps, so that none takes long */
#define CONSTANT_BYTES 256u
#define READBACK_BYTES 256u
#define FORMAT WGPUTextureFormat_RGBA32Float

typedef struct Gpu {
  WGPUInstance instance;
  WGPUAdapter adapter;
  WGPUDevice device;
  WGPUQueue queue;
  WGPUBindGroupLayout groups[4];
  WGPUBindGroup textures;
  WGPUPipelineLayout layout;
  bool done;
  uint32_t errors;
} Gpu;

static Shader_Program g_program;
static char g_text[WGSL_MAX_BYTES];

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message,
                       void *userdata, void *unused) {
  (void)status, (void)message, (void)unused;
  ((Gpu *)userdata)->adapter = adapter;
  ((Gpu *)userdata)->done = true;
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message,
                      void *userdata, void *unused) {
  (void)status, (void)message, (void)unused;
  ((Gpu *)userdata)->device = device;
  ((Gpu *)userdata)->done = true;
}

static void on_error(WGPUDevice const *device, WGPUErrorType type, WGPUStringView message,
                     void *userdata, void *unused) {
  (void)device, (void)type, (void)unused;
  fprintf(stderr, "[" CHECK_NAME "] WebGPU: %.*s\n", (int)message.length, message.data);
  ((Gpu *)userdata)->errors++;
}

static void on_mapped(WGPUMapAsyncStatus status, WGPUStringView message, void *userdata, void *unused) {
  (void)message, (void)unused;
  CHECK(status == WGPUMapAsyncStatus_Success);
  ((Gpu *)userdata)->done = true;
}

static void wait_done(Gpu *gpu) {
  while (!gpu->done) wgpuInstanceProcessEvents(gpu->instance);
  gpu->done = false;
}

/* Group 3: a texture and a sampler for each stage. The texture has 2x2 pixels
 * and, one level down, one. Both samplers take the nearest. */
static const uint8_t TEXELS[5][4] = {
    {51, 102, 153, 204}, {0, 255, 0, 51}, {255, 0, 0, 102}, {102, 0, 255, 153}, {204, 153, 102, 51}};

static void create_textures(Gpu *gpu) {
  const WGPUBindGroupLayoutEntry layout_entry_init = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  const WGPUBindGroupEntry entry_init = WGPU_BIND_GROUP_ENTRY_INIT;
  WGPUTextureDescriptor texture_descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  texture_descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  texture_descriptor.size = (WGPUExtent3D){2, 2, 1};
  texture_descriptor.format = WGPUTextureFormat_RGBA8Unorm;
  texture_descriptor.mipLevelCount = 2;
  WGPUTexture texture = wgpuDeviceCreateTexture(gpu->device, &texture_descriptor);
  for (uint32_t level = 0; level < 2; level++) {
    const uint32_t size = 2u >> level;
    WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    to.texture = texture;
    to.mipLevel = level;
    WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    layout.bytesPerRow = size * 4;
    const WGPUExtent3D extent = {size, size, 1};
    wgpuQueueWriteTexture(gpu->queue, &to, TEXELS[level * 4], (size_t)size * size * 4, &layout, &extent);
  }
  WGPUTextureView view = wgpuTextureCreateView(texture, NULL);
  WGPUSampler sampler = wgpuDeviceCreateSampler(gpu->device, NULL);
  WGPUBindGroupLayoutEntry layout_entries[4];
  WGPUBindGroupEntry entries[4];
  for (uint32_t i = 0; i < 4; i++) {
    const uint32_t stage = i / 2;
    layout_entries[i] = layout_entry_init;
    entries[i] = entry_init;
    layout_entries[i].visibility = stage == 0 ? WGPUShaderStage_Vertex : WGPUShaderStage_Fragment;
    if (i % 2 == 0) {
      layout_entries[i].binding = WGSL_TEXTURE_BINDING(stage, 0);
      layout_entries[i].texture.sampleType = WGPUTextureSampleType_Float;
      layout_entries[i].texture.viewDimension = WGPUTextureViewDimension_2D;
      entries[i].textureView = view;
    } else {
      layout_entries[i].binding = WGSL_SAMPLER_BINDING(stage, 0);
      layout_entries[i].sampler.type = WGPUSamplerBindingType_Filtering;
      entries[i].sampler = sampler;
    }
    entries[i].binding = layout_entries[i].binding;
  }
  WGPUBindGroupLayoutDescriptor layout_descriptor = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  layout_descriptor.entryCount = 4;
  layout_descriptor.entries = layout_entries;
  gpu->groups[3] = wgpuDeviceCreateBindGroupLayout(gpu->device, &layout_descriptor);
  WGPUBindGroupDescriptor descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  descriptor.layout = gpu->groups[3];
  descriptor.entryCount = 4;
  descriptor.entries = entries;
  gpu->textures = wgpuDeviceCreateBindGroup(gpu->device, &descriptor);
  wgpuSamplerRelease(sampler);
  wgpuTextureViewRelease(view);
  wgpuTextureRelease(texture);
}

/* Group 0: the environment. 1 and 2: c1 of the vertex and fragment stage. */
static void create_layout(Gpu *gpu) {
  for (uint32_t i = 0; i < 3; i++) {
    WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    entry.binding = i == 0 ? 0 : 1;
    entry.visibility = i == 2 ? WGPUShaderStage_Fragment : WGPUShaderStage_Vertex;
    entry.buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor descriptor = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    descriptor.entryCount = 1;
    descriptor.entries = &entry;
    gpu->groups[i] = wgpuDeviceCreateBindGroupLayout(gpu->device, &descriptor);
  }
  WGPUPipelineLayoutDescriptor layout = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  layout.bindGroupLayoutCount = 4;
  layout.bindGroupLayouts = gpu->groups;
  gpu->layout = wgpuDeviceCreatePipelineLayout(gpu->device, &layout);
}

static bool open_gpu(Gpu *gpu) {
  memset(gpu, 0, sizeof *gpu);
  gpu->instance = wgpuCreateInstance(NULL);
  CHECK(gpu->instance != NULL);
  const WGPURequestAdapterCallbackInfo adapter = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_adapter, .userdata1 = gpu};
  (void)wgpuInstanceRequestAdapter(gpu->instance, NULL, adapter);
  wait_done(gpu);
  if (!gpu->adapter) return false;
  WGPUDeviceDescriptor descriptor = WGPU_DEVICE_DESCRIPTOR_INIT;
  descriptor.uncapturedErrorCallbackInfo.callback = on_error;
  descriptor.uncapturedErrorCallbackInfo.userdata1 = gpu;
  const WGPURequestDeviceCallbackInfo device = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_device, .userdata1 = gpu};
  (void)wgpuAdapterRequestDevice(gpu->adapter, &descriptor, device);
  wait_done(gpu);
  CHECK(gpu->device != NULL);
  gpu->queue = wgpuDeviceGetQueue(gpu->device);
  create_textures(gpu);
  create_layout(gpu);
  return true;
}

static WGPUShaderModule compile_text(const Gpu *gpu, uint32_t bytes) {
  WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
  source.code = (WGPUStringView){.data = g_text, .length = bytes};
  WGPUShaderModuleDescriptor descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  descriptor.nextInChain = &source.chain;
  return wgpuDeviceCreateShaderModule(gpu->device, &descriptor);
}

static WGPUShaderModule translate(const Gpu *gpu, Shader_Stage stage, const Assembled *program,
                                  const Wgsl_Interface *shape) {
  uint32_t bytes = 0;
  const Error error = shader_decompile(stage, program->bytes, program->size, &g_program);
  if (!error_is_ok(error)) {
    fprintf(stderr, "%s, at 0x%x: 0x%016llx\n", error.message, g_program.failed_offset,
            (unsigned long long)g_program.failed_word);
  }
  CHECK_OK(error);
  CHECK_OK(wgsl_write(&g_program, shape, g_text, sizeof g_text, &bytes));
  WGPUShaderModule module = compile_text(gpu, bytes);
  wgpuInstanceProcessEvents(gpu->instance);
  if (gpu->errors != 0) fprintf(stderr, "%s\n", g_text);
  CHECK(gpu->errors == 0);
  return module;
}

static WGPUBuffer create_buffer(const Gpu *gpu, WGPUBufferUsage usage, const void *data, size_t bytes) {
  WGPUBufferDescriptor descriptor = WGPU_BUFFER_DESCRIPTOR_INIT;
  descriptor.usage = usage | WGPUBufferUsage_CopyDst;
  descriptor.size = bytes;
  WGPUBuffer buffer = wgpuDeviceCreateBuffer(gpu->device, &descriptor);
  if (data != NULL) wgpuQueueWriteBuffer(gpu->queue, buffer, 0, data, bytes);
  return buffer;
}

/* How both stages see their texture; zeros: all red. */
static Wgsl_Interface g_sampling = {.textures = {{.swizzle = {0, 1, 2, 3}}}};

/* What the two programs draw at the only pixel of a 1 x 1 target. */
static void draw_pixel(Gpu *gpu, const Assembled *vertex, const Assembled *fragment,
                       const uint8_t *varyings, const float *vertex_constants,
                       const uint32_t *fragment_constants, float out[4]) {
  Wgsl_Interface shape = {.constant_bytes = {[1] = CONSTANT_BYTES}};
  memcpy(shape.textures, g_sampling.textures, sizeof shape.textures);
  memcpy(shape.varyings, varyings, sizeof shape.varyings);
  WGPUShaderModule vertex_module = translate(gpu, SHADER_STAGE_VERTEX, vertex, &shape);
  WGPUShaderModule fragment_module = translate(gpu, SHADER_STAGE_FRAGMENT, fragment, &shape);

  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = FORMAT;
  WGPUFragmentState fragment_state = WGPU_FRAGMENT_STATE_INIT;
  fragment_state.module = fragment_module;
  fragment_state.entryPoint = (WGPUStringView){"fragment", WGPU_STRLEN};
  fragment_state.targetCount = 1;
  fragment_state.targets = &target;
  WGPURenderPipelineDescriptor pipeline_descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  pipeline_descriptor.layout = gpu->layout;
  pipeline_descriptor.vertex.module = vertex_module;
  pipeline_descriptor.vertex.entryPoint = (WGPUStringView){"vertex", WGPU_STRLEN};
  pipeline_descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
  pipeline_descriptor.fragment = &fragment_state;
  WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(gpu->device, &pipeline_descriptor);

  const Shader_Environment environment = {.scale = {1, 1, 1, 1}};
  WGPUBuffer buffers[3] = {
      create_buffer(gpu, WGPUBufferUsage_Uniform, &environment, sizeof environment),
      create_buffer(gpu, WGPUBufferUsage_Uniform, vertex_constants, CONSTANT_BYTES),
      create_buffer(gpu, WGPUBufferUsage_Uniform, fragment_constants, CONSTANT_BYTES)};
  WGPUBuffer readback = create_buffer(gpu, WGPUBufferUsage_MapRead, NULL, READBACK_BYTES);
  WGPUTextureDescriptor texture_descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  texture_descriptor.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
  texture_descriptor.size = (WGPUExtent3D){1, 1, 1};
  texture_descriptor.format = FORMAT;
  WGPUTexture texture = wgpuDeviceCreateTexture(gpu->device, &texture_descriptor);
  WGPUTextureView view = wgpuTextureCreateView(texture, NULL);

  WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(gpu->device, NULL);
  WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  attachment.view = view;
  attachment.loadOp = WGPULoadOp_Clear;
  attachment.storeOp = WGPUStoreOp_Store;
  attachment.clearValue = (WGPUColor){-99, -99, -99, -99};
  WGPURenderPassDescriptor pass_descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  pass_descriptor.colorAttachmentCount = 1;
  pass_descriptor.colorAttachments = &attachment;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &pass_descriptor);
  wgpuRenderPassEncoderSetPipeline(pass, pipeline);
  WGPUBindGroup groups[3];
  for (uint32_t i = 0; i < 3; i++) {
    WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
    entry.binding = i == 0 ? 0 : 1;
    entry.buffer = buffers[i];
    WGPUBindGroupDescriptor descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    descriptor.layout = gpu->groups[i];
    descriptor.entryCount = 1;
    descriptor.entries = &entry;
    groups[i] = wgpuDeviceCreateBindGroup(gpu->device, &descriptor);
    wgpuRenderPassEncoderSetBindGroup(pass, i, groups[i], 0, NULL);
  }
  wgpuRenderPassEncoderSetBindGroup(pass, 3, gpu->textures, 0, NULL);
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);
  WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  from.texture = texture;
  WGPUTexelCopyBufferInfo to = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
  to.buffer = readback;
  to.layout.bytesPerRow = READBACK_BYTES;
  const WGPUExtent3D one = {1, 1, 1};
  wgpuCommandEncoderCopyTextureToBuffer(encoder, &from, &to, &one);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
  wgpuQueueSubmit(gpu->queue, 1, &commands);
  const WGPUBufferMapCallbackInfo callback = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_mapped, .userdata1 = gpu};
  (void)wgpuBufferMapAsync(readback, WGPUMapMode_Read, 0, READBACK_BYTES, callback);
  wait_done(gpu);
  CHECK(gpu->errors == 0);
  memcpy(out, wgpuBufferGetConstMappedRange(readback, 0, 4 * sizeof(float)), 4 * sizeof(float));

  wgpuCommandBufferRelease(commands);
  wgpuRenderPassEncoderRelease(pass);
  wgpuCommandEncoderRelease(encoder);
  wgpuTextureViewRelease(view);
  wgpuTextureRelease(texture);
  for (uint32_t i = 0; i < 3; i++) {
    wgpuBindGroupRelease(groups[i]);
    wgpuBufferRelease(buffers[i]);
  }
  wgpuBufferRelease(readback);
  wgpuRenderPipelineRelease(pipeline);
  wgpuShaderModuleRelease(vertex_module);
  wgpuShaderModuleRelease(fragment_module);
}

/* A triangle around the pixel, whose weights there are 1/2, 1/4 and 1/4,
 * with w of 1, 2 and 4; and what the color table says. */
static const float VERTEX_CONSTANTS[CONSTANT_BYTES / sizeof(float)] = {
    -1, -1, 0, 1, 6, -2, 0, 2, -4, 12, 0, 4, /* positions: (-1,-1), (3,-1), (-1,3), times w */
    8, 0, 1, 1, 16, 0, 1, 1, 32, 0, 1, 1,
};

#define C(word) SA_C(1, 4 * (word))
#define TWO 0x40000000u
/* c1 of the fragment stage. */
static const uint32_t INPUTS[CONSTANT_BYTES / sizeof(uint32_t)] = {
    0x3FC00000, /* 0: 1.5 */
    0xC0200000, /* 1: -2.5 */
    0x40800000, /* 2: 4.0 */
    0x00000003, /* 3: 3 */
    0x01FC0000, /* 4: 0x3F800000 >> 5 */
    0xC1200000, /* 5: -10.0 */
    0x00000025, /* 6: 37 */
    0x00000018, /* 7: 24 */
    0x00000040, /* 8: 64 */
};

typedef struct Case {
  const char *name;
  uint64_t code[9];
  float expected[4];
} Case;

/* Registers 10 to 18 start as words 0 to 8 of c1. */
static const Case CASES[] = {
    {"add", {SA_FADD(0, 10, 11), SA_FADD(1, 10, 11) | SA_NEGATE_B, SA_FADD_C(2, 11, C(2)) | SA_ABSOLUTE_A,
             SA_FADD(3, 10, 11) | SA_NEGATE_A | SA_ABSOLUTE_B},
     {-1.0f, 4.0f, 6.5f, 1.0f}},
    {"add immediate", {SA_FADD_I(0, 10, 0xBF800000), SA_FADD32I(1, 10, 0x3DCCCCCD), SA_FADD(2, 10, 12) | SA_SATURATE,
                       SA_FADD(3, SA_RZ, 11) | SA_SATURATE},
     {0.5f, 1.6f, 1.0f, 0.0f}},
    {"multiply", {SA_FMUL(0, 10, 11), SA_FMUL_C(1, 10, C(2)) | SA_AT(1, 48), SA_FMUL_I(2, 11, TWO), SA_FMUL32I(3, 12, 0x3E99999A)},
     {-3.75f, -6.0f, -5.0f, 1.2f}},
    {"multiply and scale", {SA_FMUL(0, 10, 11) | SA_FMUL_SCALE(6), SA_FMUL_C(1, 10, C(2)) | SA_FMUL_SCALE(2),
                            SA_FMUL_I(2, 11, TWO) | SA_FMUL_SCALE(4), SA_FMUL(3, 10, 12) | SA_FMUL_SCALE(3) | SA_SATURATE},
     {-7.5f, 1.5f, -40.0f, 0.75f}}, /* saturated first it would be 0.125 */
    /* r13 is 3, so p0 is false. */
    {"multiply and scale, guarded", {SA_ISETP_I(0, 7, 13, SA_LT, 3), SA_MOV(0, 10), SA_MOV(1, 10),
                                     SA_IF(0, SA_FMUL(0, 10, 11) | SA_FMUL_SCALE(5)),
                                     SA_IF(SA_NOT(0), SA_FMUL(1, 1, 1) | SA_FMUL_SCALE(5)),
                                     SA_FMUL(2, 10, 11) | SA_FMUL_SCALE(1), SA_MOV(3, SA_RZ)},
     {1.5f, 9.0f, -1.875f, 0.0f}},
    {"fused", {SA_FFMA(0, 10, 11, 12), SA_FFMA_RC(1, 10, 11, C(2)) | SA_AT(1, 49), SA_FFMA_CR(2, 10, C(1), 12) | SA_AT(1, 48),
               SA_FFMA_I(3, 10, TWO, 11)},
     {0.25f, -7.75f, 7.75f, 0.5f}},
    {"fused into itself", {SA_MOV(0, 12), SA_FFMA32I(0, 10, TWO), SA_MOV(1, 12), SA_FFMA32I(1, 10, TWO) | SA_AT(1, 57)},
     {7.0f, -1.0f, 0.0f, 0.0f}},
    {"functions", {SA_RCP(0, 11), SA_RSQ(1, 12), SA_RCP(2, 11) | SA_ABSOLUTE_A, SA_RCP(3, 12) | SA_NEGATE_A},
     {-0.4f, 0.5f, 0.4f, -0.25f}},
    /* 1.0f is 127 << 23, 2.0f 128 << 23, -2.0f 0xC0000000. */
    {"shifts", {SA_SHL_I(0, 14, 5), SA_SHL(1, 14, 16) | SA_SHIFT_WRAP, SA_SHL(2, 14, 16), SA_SHR_I(3, 15, 1)},
     {1.0f, 1.0f, 0.0f, 8.30103483e19f}}, /* 1.125 * 2^66 */
    {"signed shifts", {SA_SHR_I(4, 11, 40) | SA_SHR_SIGNED, SA_SHL_I(0, 4, 30), SA_SHR(4, 11, 16) | SA_SHR_SIGNED,
                       SA_SHL_I(1, 4, 30), SA_SHR(2, 11, 16) | SA_SHR_SIGNED | SA_SHIFT_WRAP, SA_SHR(3, 11, 16)},
     {-2.0f, -2.0f, -4.28676039e37f, 0.0f}}, /* -1.0078125 * 2^125 */
    {"integers", {SA_IADD_I(4, 13, 124), SA_SHL_I(0, 4, 23), SA_IADD(4, 17, 13) | SA_AT(1, 49), SA_IADD32I(4, 4, 0x94),
                  SA_SHL_I(1, 4, 23), SA_ISCADD_I(4, 13, 32, 5), SA_SHL_I(2, 4, 23), SA_ISCADD(3, 13, SA_RZ, 30) | SA_AT(1, 49)},
     {1.0f, 1.0f, 2.0f, 2.0f}},
    {"constants", {SA_LDC64(0, 1, SA_RZ, 0), SA_LDC(2, 1, 18, -56), SA_LDC(3, 1, SA_RZ, 0x1000)},
     {1.5f, -2.5f, 4.0f, 0.0f}},
    {"constants past the end", {SA_MOV32I(4, 252), SA_LDC64(0, 1, 4, 0), SA_LDC(2, 1, 4, -512), SA_MOV_C(3, SA_C(1, 0x100))},
     {0.0f, 0.0f, 0.0f, 0.0f}},
    {"the address register is overwritten", {SA_MOV32I(0, 4), SA_LDC64(0, 1, 0, 0)}, {-2.5f, 4.0f, 0.0f, 0.0f}},
    /* Literal infinities: WebGPU must take them; what comes of them is open. */
    {"infinities", {SA_MOV32I(4, 0x7F800000), SA_FADD_I(5, 10, 0x7F800000), SA_FMUL_I(6, 10, 0xFF800000) | SA_SATURATE,
                    SA_RCP(7, 5), SA_FADD32I(2, SA_RZ, 0x40000000), SA_FMUL32I(3, SA_RZ, 0x40000000)},
     {0.0f, 0.0f, 2.0f, 0.0f}},
};

static bool is_close(float value, float expected) {
  const float tolerance = 1e-5f * (fabsf(expected) > 1.0f ? fabsf(expected) : 1.0f);
  return value == expected || fabsf(value - expected) <= (fabsf(expected) < 1e-6f ? fabsf(expected) * 1e-5f : tolerance);
}

static void expect_pixel(const char *name, const float pixel[4], const float expected[4]) {
  for (uint32_t i = 0; i < 4; i++) {
    if (!is_close(pixel[i], expected[i])) {
      fprintf(stderr, "\"%s\", component %u: %.9g, not %.9g\n%s\n", name, i, (double)pixel[i],
              (double)expected[i], g_text);
      CHECK(false);
    }
  }
}

static void test_arithmetic(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++) {
    sa_begin_fragment(&fragment);
    for (uint32_t k = 0; k <= 8; k++) sa_op(&fragment, SA_MOV_C(10 + k, C(k)));
    for (uint32_t k = 0; k < 9 && CASES[i].code[k] != 0; k++) sa_op(&fragment, CASES[i].code[k]);
    sa_op(&fragment, SA_EXIT);
    float pixel[4];
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel(CASES[i].name, pixel, CASES[i].expected);
  }
}

static void test_interpolation(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {
      SHADER_INTERPOLATION_PERSPECTIVE, [3] = SHADER_INTERPOLATION_LINEAR,
      [31] = SHADER_INTERPOLATION_FLAT};
  Assembled vertex, fragment;
  sa_begin_vertex(&vertex);
  sa_op(&vertex, SA_ALD(0, SA_VERTEX_INDEX, 1));
  sa_op(&vertex, SA_SHL_I(8, 0, 4));
  sa_op(&vertex, SA_LDC64(0, 1, 8, 0x00));
  sa_op(&vertex, SA_LDC64(2, 1, 8, 0x08));
  sa_op(&vertex, SA_LDC(4, 1, 8, 0x30));
  sa_op(&vertex, SA_AST(SA_POSITION, 0, 4));
  sa_op(&vertex, SA_AST(SA_GENERIC(0) + 4, 4, 1));
  sa_op(&vertex, SA_AST(SA_GENERIC(3) + 8, 4, 1));
  sa_op(&vertex, SA_AST(SA_GENERIC(31), 4, 1));
  sa_op(&vertex, SA_AST(SA_GENERIC(9), 4, 1)); /* no one reads it */
  sa_op(&vertex, SA_EXIT);

  float pixel[4];
  sa_begin_fragment(&fragment);
  sa_interpolate(&fragment, 0, 2);
  sa_interpolate(&fragment, 3, 3);
  sa_interpolate(&fragment, 31, 1);
  sa_op(&fragment, SA_IPA_PASS(4, SA_POSITION + 12));
  sa_op(&fragment, SA_RCP(4, 4));
  sa_op(&fragment, SA_IPA_MULTIPLY(0, SA_GENERIC(0) + 4, 4));
  sa_op(&fragment, SA_IPA_PASS(1, SA_GENERIC(3) + 8));
  sa_op(&fragment, SA_IPA_CONSTANT(2, SA_GENERIC(31)));
  sa_op(&fragment, SA_IPA_PASS(3, SA_GENERIC(0) + 4)); /* v / w */
  sa_op(&fragment, SA_EXIT);
  draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
  expect_pixel("interpolation", pixel, (const float[4]){8.0f / 0.6875f, 16.0f, 8.0f, 8.0f});

  sa_begin_fragment(&fragment);
  sa_interpolate(&fragment, 0, 2);
  sa_op(&fragment, SA_IPA_PASS(0, SA_POSITION));
  sa_op(&fragment, SA_IPA_PASS(1, SA_POSITION + 12));
  sa_op(&fragment, SA_IPA_PASS(4, SA_GENERIC(0) + 12)); /* unwritten: 1 */
  sa_op(&fragment, SA_FMUL32I(2, 4, TWO));
  sa_op(&fragment, SA_IPA_PASS(3, SA_GENERIC(0) + 4) | SA_AT(1, 51));
  sa_op(&fragment, SA_EXIT);
  draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
  expect_pixel("position", pixel, (const float[4]){0.5f, 0.6875f, 1.375f, 1.0f});
}

/* Comparisons: less, equal, greater, and where floats are odd. */
typedef struct Pair {
  uint32_t a, b;
  uint32_t outcome; /* Shader_Compare: which one is true */
} Pair;

/* Draws, for each of four pairs, 1 if the comparison and 2 if not. The pairs
 * come from c1, so that no compiler knows them. */
static void compare_pairs(Gpu *gpu, const char *name, const Pair pairs[4], uint32_t compare,
                          bool floats, uint64_t modifiers) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  uint32_t constants[CONSTANT_BYTES / sizeof(uint32_t)] = {0};
  float pixel[4], expected[4];
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  sa_begin_fragment(&fragment);
  sa_op(&fragment, SA_MOV32I(20, 0x3F800000));
  for (uint32_t i = 0; i < 4; i++) {
    constants[i] = pairs[i].a;
    constants[4 + i] = pairs[i].b;
    expected[i] = (pairs[i].outcome & compare) != 0 ? 1.0f : 2.0f;
    sa_op(&fragment, SA_MOV_C(10, C(i)));
    sa_op(&fragment, (floats ? SA_FSETP_C(1, 2, 10, compare, C(4 + i))
                             : SA_ISETP_C(1, 2, 10, compare, C(4 + i))) | modifiers);
    sa_op(&fragment, SA_SEL_I(i, 20, 0x40000, 1));
    sa_op(&fragment, SA_IF(2, SA_MOV32I(i, TWO)));
  }
  sa_op(&fragment, SA_EXIT);
  draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, constants, pixel);
  expect_pixel(name, pixel, expected);
}

static void test_comparisons(Gpu *gpu) {
  enum { LESS = 1, EQUAL = 2, GREATER = 4, UNORDERED = 8 };
  static const Pair ORDERED[4] = {{0xBF800000, 0x3F800000, LESS}, {0x3FC00000, 0x3FC00000, EQUAL},
                                  {0x3F800000, 0xC0000000, GREATER}, {0x80000000, 0, EQUAL}};
  static const Pair ODD[4] = {{0x7FC00000, 0x3F800000, UNORDERED}, {0x3F800000, 0xFFC00001, UNORDERED},
                              {0x7F800000, 0x7F7FFFFF, GREATER}, {0xFF800000, 0x7F800000, LESS}};
  static const Pair MODIFIED[4] = {{0x40000000, 0xBF800000, LESS}, /* -a, |b| */
                                   {0xBF800000, 0x3F800000, EQUAL}, {0xC0400000, 0x40000000, GREATER},
                                   {0x7FC00000, 0x7FC00000, UNORDERED}};
  static const Pair UNSIGNED[4] = {{3, 5, LESS}, {0x80000000, 0x80000000, EQUAL},
                                   {0xFFFFFFFF, 1, GREATER}, {0, 0xFFFFFFFF, LESS}};
  static const Pair SIGNED[4] = {{0xFFFFFFFF, 1, LESS}, {0x80000000, 0x80000000, EQUAL},
                                 {1, 0x80000000, GREATER}, {0x80000000, 0x7FFFFFFF, LESS}};
  for (uint32_t compare = 0; compare < 16; compare++) {
    compare_pairs(gpu, "fsetp", ORDERED, compare, true, 0);
    compare_pairs(gpu, "fsetp, odd", ODD, compare, true, 0);
    compare_pairs(gpu, "fsetp -a |b|", MODIFIED, compare, true, SA_AT(3, 43));
  }
  for (uint32_t compare = 0; compare < 8; compare++) {
    compare_pairs(gpu, "isetp u32", UNSIGNED, compare, false, 0);
    compare_pairs(gpu, "isetp s32", SIGNED, compare, false, SA_ISETP_SIGNED);
  }
}

/* One calculation: registers 10 to 12 to register 13, as bits. */
typedef struct Word_Case {
  uint32_t a, b, c, expected;
} Word_Case;
#define WORD_CASES 16u /* in one pixel: what fills c1 */

/* Draws a pixel that has a bit for every wrong result. */
static void check_words(Gpu *gpu, const char *name, const uint64_t *code, uint32_t code_count,
                        const Word_Case *cases, uint32_t count) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  Assembled vertex, fragment;
  float pixel[4];
  sa_table_vertex_program(&vertex);
  for (uint32_t done = 0; done < count; done += WORD_CASES) {
    const uint32_t now = count - done < WORD_CASES ? count - done : WORD_CASES;
    uint32_t constants[CONSTANT_BYTES / sizeof(uint32_t)] = {0}, wrong;
    memcpy(constants, cases + done, now * sizeof *cases);
    sa_begin_fragment(&fragment);
    sa_op(&fragment, SA_MOV32I(0, 0x3F800000));
    for (uint32_t i = 0; i < now; i++) {
      for (uint32_t k = 0; k < 3; k++) sa_op(&fragment, SA_MOV_C(10 + k, C(4 * i + k)));
      for (uint32_t k = 0; k < code_count; k++) sa_op(&fragment, code[k]);
      sa_op(&fragment, SA_ISETP_C(6, 7, 13, SA_NE, C(4 * i + 3)));
      sa_op(&fragment, SA_IF(6, SA_IADD_I(0, 0, 1u << i)));
    }
    sa_op(&fragment, SA_EXIT);
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, constants, pixel);
    memcpy(&wrong, pixel, sizeof wrong);
    for (uint32_t i = 0; wrong != 0x3F800000 && i < now; i++) {
      if ((wrong >> i & 1u) == 0) continue;
      const Word_Case *at = &cases[done + i];
      fprintf(stderr, "%s of %08x, %08x, %08x is not %08x\n", name, at->a, at->b, at->c, at->expected);
    }
    if (wrong != 0x3F800000) fprintf(stderr, "%s\n", g_text);
    CHECK(wrong == 0x3F800000);
  }
}

static float as_float(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof value);
  return value;
}

static uint32_t as_bits(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof bits);
  return bits;
}

static double round_by(uint32_t rounding, double value) {
  if (rounding == 1) return floor(value);
  if (rounding == 2) return ceil(value);
  if (rounding == 3) return trunc(value);
  const double down = floor(value), rest = value - down; /* halves to even */
  if (rest != 0.5) return rest < 0.5 ? down : down + 1;
  return fmod(down, 2) == 0 ? down : down + 1;
}

static const uint32_t FLOATS[] = {
    0x00000000, 0x80000000, 0x3E800000, 0xBE800000, 0x3F000000, 0xBF000000, 0x3F7FFFFF, 0xBF7FFFFF,
    0x3FC00000, 0xBFC00000, 0x40200000, 0xC0200000, 0x40600000, 0x42F6E979, 0x4B000001, 0xCB000001,
    0x4EFFFFFF, 0x4F000000, 0x4F000001, 0xCEFFFFFF, 0xCF000000, 0xCF000001, 0x4F7FFFFF, 0x4F800000,
    0x4F800001, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001, 0x3F800000};
#define FLOAT_COUNT (sizeof FLOATS / sizeof FLOATS[0])

static void test_conversions(Gpu *gpu) {
  Word_Case cases[FLOAT_COUNT];
  for (uint32_t k = 0; k < 16; k++) {
    const uint32_t rounding = k % 4;
    const bool is_signed = (k & 4u) != 0, modified = (k & 8u) != 0; /* -|x| */
    for (uint32_t i = 0; i < FLOAT_COUNT; i++) {
      const uint32_t bits = modified ? FLOATS[i] | 0x80000000u : FLOATS[i];
      const double low = is_signed ? -2147483648.0 : 0, high = is_signed ? 2147483647.0 : 4294967295.0;
      double value = 0;
      if (!isnan(as_float(bits))) value = isinf(as_float(bits)) ? (double)as_float(bits) : round_by(rounding, (double)as_float(bits));
      value = value < low ? low : value > high ? high : value;
      cases[i] = (Word_Case){.a = FLOATS[i], .expected = is_signed ? (uint32_t)(int32_t)value : (uint32_t)value};
    }
    const uint64_t code = SA_F2I(13, 10) | SA_AT(rounding, 39) | (is_signed ? SA_F2I_SIGNED : 0) |
                          (modified ? SA_NEGATE_B | SA_ABSOLUTE_B : 0);
    check_words(gpu, is_signed ? "f2i s32" : "f2i u32", &code, 1, cases, FLOAT_COUNT);
  }

  for (uint32_t k = 0; k < 8; k++) { /* f2f; which zero a negative number gives is open */
    const uint32_t rounding = k % 4;
    const bool saturate = k >= 4;
    uint32_t count = 0;
    for (uint32_t i = 0; i < FLOAT_COUNT; i++) {
      const double value = (double)as_float(FLOATS[i]);
      if (isnan(value)) continue;
      double whole = isinf(value) ? value : round_by(rounding, value);
      if (whole == 0 && (FLOATS[i] >> 31) != 0) continue;
      if (saturate) whole = whole < 0 ? 0 : whole > 1 ? 1 : whole;
      cases[count++] = (Word_Case){.a = FLOATS[i], .expected = as_bits((float)whole)};
    }
    const uint64_t code = SA_F2F(13, 10) | SA_F2F_WHOLE | SA_AT(rounding, 39) | (saturate ? SA_SATURATE : 0);
    check_words(gpu, "f2f", &code, 1, cases, count);
  }

  static const uint32_t INTEGERS[16] = {0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0x80000001, 0x00FFFFFF, 0x01000000,
                                        0x01000001, 0x01000002, 0x01000003, 0xFEFFFFFF, 0xFEFFFFFD, 0xFFFFFF7F, 0xFFFFFF80, 12345};
  for (uint32_t k = 0; k < 4; k++) {
    const bool is_signed = (k & 1u) != 0, negate = (k & 2u) != 0;
    for (uint32_t i = 0; i < 16; i++) {
      const uint32_t value = negate ? 0u - INTEGERS[i] : INTEGERS[i];
      cases[i] = (Word_Case){.a = INTEGERS[i], .expected = as_bits(is_signed ? (float)(int32_t)value : (float)value)};
    }
    const uint64_t code = SA_I2F(13, 10) | (is_signed ? SA_I2F_SIGNED : 0) | (negate ? SA_NEGATE_B : 0);
    check_words(gpu, is_signed ? "i2f s32" : "i2f u32", &code, 1, cases, 16);
  }
}

static void test_min_max(Gpu *gpu) {
  static const uint32_t VALUES[8] = {0x3F800000, 0xBF800000, 0x40490FDB, 0, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFF7FFFFF};
  static const uint32_t WHOLE[8] = {0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0x80000001, 5, 0xFFFFFFFB};
  Word_Case cases[64];
  for (uint32_t k = 0; k < 6; k++) { /* p1 is whether register 12 is not 0 */
    const uint32_t kind = k % 3;
    const bool is_min = k >= 3;
    for (uint32_t i = 0; i < 64; i++) {
      const uint32_t a = (kind == 0 ? VALUES : WHOLE)[i % 8], b = (kind == 0 ? VALUES : WHOLE)[i / 8];
      bool takes_a;
      if (kind == 0) {
        const float x = as_float(a), y = as_float(b);
        takes_a = isnan(y) || (!isnan(x) && (is_min ? x < y : x > y));
      } else if (kind == 1) {
        takes_a = is_min ? a < b : a > b;
      } else {
        takes_a = is_min ? (int32_t)a < (int32_t)b : (int32_t)a > (int32_t)b;
      }
      cases[i] = (Word_Case){.a = a, .b = b, .c = is_min, .expected = takes_a ? a : b};
    }
    const uint64_t code[2] = {SA_ISETP_I(1, 7, 12, SA_NE, 0),
                              kind == 0 ? SA_FMNMX(13, 10, 11, 1) : SA_IMNMX(13, 10, 11, 1) | (kind == 2 ? SA_SIGNED : 0)};
    check_words(gpu, kind == 0 ? "fmnmx" : "imnmx", code, 2, cases, 64);
  }
}

static uint32_t logic_of(uint32_t how, uint32_t a, uint32_t b) {
  return how == SA_AND ? a & b : how == SA_OR ? a | b : how == SA_XOR ? a ^ b : b;
}

static void test_bit_logic(Gpu *gpu) {
  uint64_t random = 0xD1B54A32D192ED03ull;
  Word_Case cases[16];
  for (uint32_t k = 0; k < 64; k++) { /* 4 logics, 4 inversions, 4 predicates */
    const uint32_t how = k % 4, test = k / 16;
    for (uint32_t i = 0; i < 16; i++) {
      const uint32_t a = (uint32_t)sa_random(&random), b = i % 4 == 0 ? a : i % 4 == 1 ? ~a : (uint32_t)sa_random(&random);
      const uint32_t result = logic_of(how, k & 4u ? ~a : a, k & 8u ? ~b : b);
      const bool is_set = test == 1 || (test == 2 && result == 0) || (test == 3 && result != 0);
      cases[i] = (Word_Case){.a = a, .b = b, .expected = result + (is_set ? 1 : 0)};
    }
    const uint64_t word = SA_LOP(13, 10, how, 11) | (k & 4u ? SA_LOP_INVERT_A : 0) | (k & 8u ? SA_LOP_INVERT_B : 0);
    const uint64_t code[2] = {word ^ SA_LOP_TEST(1, test), SA_IF(1, SA_IADD_I(13, 13, 1))};
    check_words(gpu, "lop", code, 2, cases, 16);
  }
}

/* fset, iset, fcmp, icmp: every comparison code, both kinds of true. */
static void test_comparison_results(Gpu *gpu) {
  enum { LESS = 1, EQUAL = 2, GREATER = 4, UNORDERED = 8 };
  static const uint32_t VALUES[4] = {0xBF800000, 0, 0x40000000, 0x7FC00000};
  Word_Case cases[16];
  for (uint32_t k = 0; k < 96; k++) {
    const bool chooses = k >= 48;
    const uint32_t compare = k % 16, kind = k / 16 % 3; /* floats, unsigned, signed */
    const bool is_one = compare % 3 == 1;
    for (uint32_t i = 0; i < 16; i++) {
      const uint32_t a = VALUES[i % 4], b = VALUES[i / 4], left = chooses ? 0x80000000u ^ a : a, right = chooses ? 0 : b;
      uint32_t outcome;
      if (kind == 0) {
        const float x = as_float(left), y = as_float(right);
        outcome = isnan(x) || isnan(y) ? UNORDERED : x < y ? LESS : x > y ? GREATER : EQUAL;
      } else if (kind == 1) {
        outcome = left < right ? LESS : left > right ? GREATER : EQUAL;
      } else {
        outcome = (int32_t)left < (int32_t)right ? LESS : left == right ? EQUAL : GREATER;
      }
      const bool holds = (outcome & (kind == 0 ? compare : compare % 8)) != 0;
      cases[i] = (Word_Case){.a = a, .b = b, .c = left,
                             .expected = chooses ? (holds ? a : b) : !holds ? 0 : is_one ? 0x3F800000u : UINT32_MAX};
    }
    const uint64_t is_signed = kind == 2 ? SA_SIGNED : 0;
    const uint64_t code =
        chooses ? (kind == 0 ? SA_FCMP(13, 10, 11, compare, 12) : SA_ICMP(13, 10, 11, compare % 8, 12) | is_signed)
        : kind == 0 ? SA_FSET(13, 10, compare, 11) | (is_one ? SA_FSET_ONE : 0)
                    : SA_ISET(13, 10, compare % 8, 11) | is_signed | (is_one ? SA_ISET_ONE : 0);
    check_words(gpu, chooses ? "fcmp, icmp" : "fset, iset", &code, 1, cases, 16);
  }
}

static uint32_t half_word(uint32_t word, bool is_high, bool is_signed) {
  const uint32_t half = is_high ? word >> 16 : word & 0xFFFFu;
  return is_signed && (half & 0x8000u) != 0 ? half | 0xFFFF0000u : half;
}

static void test_half_multiply_add(Gpu *gpu) {
  static const uint32_t WORDS[4] = {0, 0xFFFFFFFF, 0x80007FFF, 0x7FFF8000};
  static const uint32_t MODES[4] = {0, 1, 2, 4};
  uint64_t random = 0x9E3779B97F4A7C15ull;
  Word_Case cases[16];
  for (uint32_t k = 0; k < 256; k++) {
    const bool a_high = k & 1u, b_high = k >> 1 & 1u, a_signed = k >> 2 & 1u, b_signed = k >> 3 & 1u;
    const bool shifts = k >> 4 & 1u, inserts = k >> 5 & 1u;
    const uint32_t mode = MODES[k >> 6];
    for (uint32_t i = 0; i < 16; i++) {
      const uint32_t a = i < 8 ? WORDS[i % 4] : (uint32_t)sa_random(&random);
      const uint32_t b = i < 4 ? WORDS[i] : (uint32_t)sa_random(&random), c = (uint32_t)sa_random(&random);
      uint32_t d = half_word(a, a_high, a_signed) * half_word(b, b_high, b_signed);
      if (shifts) d <<= 16;
      d += mode == 1 ? c & 0xFFFFu : mode == 2 ? c >> 16 : c;
      if (inserts) d = (d & 0xFFFFu) | b << 16;
      else if (mode == 4) d += b << 16;
      cases[i] = (Word_Case){.a = a, .b = b, .c = c, .expected = d};
    }
    const uint64_t code = SA_XMAD(13, 10, 11, 12) | SA_XMAD_C(mode) | (a_high ? SA_XMAD_A_HIGH : 0) |
                          (b_high ? SA_XMAD_B_HIGH : 0) | (a_signed ? SA_XMAD_A_SIGNED : 0) |
                          (b_signed ? SA_XMAD_B_SIGNED : 0) | (shifts ? SA_XMAD_SHIFT : 0) |
                          (inserts ? SA_XMAD_MERGE : 0);
    check_words(gpu, "xmad", &code, 1, cases, 16);
  }

  /* What Mesa's compiler makes of a * b + c, and of a * 0xFEDC + c. */
  static const uint64_t WHOLE[3] = {
      SA_XMAD(14, 10, 11, 12), SA_XMAD(15, 10, 11, SA_RZ) | SA_XMAD_B_HIGH | SA_XMAD_MERGE,
      SA_XMAD(13, 10, 15, 14) | SA_XMAD_A_HIGH | SA_XMAD_B_HIGH | SA_XMAD_SHIFT | SA_XMAD_C(4)};
  static const uint64_t SMALL[2] = {SA_XMAD_I(14, 10, 0xFEDC, 12),
                                    SA_XMAD_I(13, 10, 0xFEDC, 14) | SA_XMAD_A_HIGH | SA_XMAD_SHIFT};
  for (uint32_t k = 0; k < 2; k++) {
    Word_Case many[64];
    for (uint32_t i = 0; i < 64; i++) {
      const uint32_t a = i < 16 ? WORDS[i % 4] : (uint32_t)sa_random(&random);
      const uint32_t b = i < 16 ? WORDS[i / 4] : (uint32_t)sa_random(&random), c = (uint32_t)sa_random(&random);
      many[i] = (Word_Case){.a = a, .b = b, .c = c, .expected = a * (k == 0 ? b : 0xFEDCu) + c};
    }
    check_words(gpu, "a 32-bit product", k == 0 ? WHOLE : SMALL, k == 0 ? 3 : 2, many, 64);
  }
}

static void test_functions(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  static const float ANGLES[16] = {0, 0.5f, -0.5f, 1.5707964f, 3.1415927f, -3.1415927f, 4, 6.2831855f,
                                   -7.5f, 10, 31.4f, -47.1f, 100, 314.25f, -500, 1000};
  static const float EXPONENTS[16] = {0, 1, -1, 0.5f, -0.5f, 0.001f, 3.3f, -3.3f, 10, 23.7f, -23.7f, 64.25f, -64.25f, 127, 127.9f, -125};
  static const float POSITIVE[16] = {1, 2, 0.5f, 1.0001f, 0.9999f, 3, 10, 1e-3f, 1e3f, 1e-10f, 1e10f, 1e-30f, 1e30f, 1.2e-38f, 3.4e38f, 4};
  static const struct {
    const char *name;
    uint32_t function;
    const float *values;
    double absolute, relative; /* how wrong it may be: a little over what WGSL allows */
  } FUNCTIONS[5] = {{"cos", SA_COSINE, ANGLES, 1e-3, 0}, {"sin", SA_SINE, ANGLES, 1e-3, 0},
                    {"ex2", SA_EXPONENT, EXPONENTS, 0, 5e-5}, {"lg2", SA_LOGARITHM, POSITIVE, 1e-6, 1e-6},
                    {"sqrt", SA_ROOT, POSITIVE, 0, 1e-6}};
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  for (uint32_t k = 0; k < 20; k++) {
    const uint32_t which = k / 4, function = FUNCTIONS[which].function;
    const float *values = FUNCTIONS[which].values + 4 * (k % 4);
    uint32_t constants[CONSTANT_BYTES / sizeof(uint32_t)] = {0};
    float pixel[4];
    memcpy(constants, values, 4 * sizeof *values);
    sa_begin_fragment(&fragment);
    for (uint32_t i = 0; i < 4; i++) {
      if (function <= SA_EXPONENT) {
        sa_op(&fragment, SA_RRO_C(i, C(i)) | (function == SA_EXPONENT ? SA_RRO_EXPONENT : 0));
      } else {
        sa_op(&fragment, SA_MOV_C(i, C(i)));
      }
      sa_op(&fragment, SA_MUFU(i, function, i));
    }
    sa_op(&fragment, SA_EXIT);
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, constants, pixel);
    for (uint32_t i = 0; i < 4; i++) {
      const double x = (double)values[i];
      const double expected = function == SA_COSINE ? cos(x) : function == SA_SINE ? sin(x) : function == SA_EXPONENT ? exp2(x)
                              : function == SA_LOGARITHM ? log2(x) : sqrt(x);
      const double error = fabs((double)pixel[i] - expected);
      if (!(error <= FUNCTIONS[which].absolute + FUNCTIONS[which].relative * fabs(expected))) {
        fprintf(stderr, "%s of %.9g is %.9g, not %.9g\n", FUNCTIONS[which].name, x, (double)pixel[i], expected);
        CHECK(false);
      }
    }
  }

  /* Where there is only one answer. Any NaN counts as this one. */
  enum { NAN_BITS = 0x7FC00000, INFINITE = 0x7F800000, MINUS_ONE = (int)0xBF800000u, MINUS_INFINITE = (int)0xFF800000u };
  static const struct {
    const char *name;
    uint32_t function;
    Word_Case cases[6];
  } SPECIAL[6] = {
      {"sqrt", SA_ROOT, {{.a = 0}, {.a = INFINITE, .expected = INFINITE}, {.a = (uint32_t)MINUS_ONE, .expected = NAN_BITS},
                         {.a = (uint32_t)MINUS_INFINITE, .expected = NAN_BITS}, {.a = NAN_BITS, .expected = NAN_BITS}, {.a = 0xFFC00001, .expected = NAN_BITS}}},
      {"rsq", SA_INVERSE_ROOT, {{.a = 0, .expected = INFINITE}, {.a = INFINITE}, {.a = (uint32_t)MINUS_ONE, .expected = NAN_BITS},
                         {.a = (uint32_t)MINUS_INFINITE, .expected = NAN_BITS}, {.a = NAN_BITS, .expected = NAN_BITS}, {.a = 0xFFC00001, .expected = NAN_BITS}}},
      {"lg2", SA_LOGARITHM, {{.a = 0, .expected = (uint32_t)MINUS_INFINITE}, {.a = INFINITE, .expected = INFINITE}, {.a = (uint32_t)MINUS_ONE, .expected = NAN_BITS},
                         {.a = (uint32_t)MINUS_INFINITE, .expected = NAN_BITS}, {.a = NAN_BITS, .expected = NAN_BITS}, {.a = 0xFFC00001, .expected = NAN_BITS}}},
      {"ex2", SA_EXPONENT, {{.a = 0, .expected = 0x3F800000}, {.a = INFINITE, .expected = INFINITE}, {.a = (uint32_t)MINUS_INFINITE},
                         {.a = 0x43480000, .expected = INFINITE}, {.a = 0xC3480000}, {.a = NAN_BITS, .expected = NAN_BITS}}},
      {"sin", SA_SINE, {{.a = 0}, {.a = NAN_BITS, .expected = NAN_BITS}, {.a = 0xFFC00001, .expected = NAN_BITS}}},
      {"cos", SA_COSINE, {{.a = 0, .expected = 0x3F800000}, {.a = NAN_BITS, .expected = NAN_BITS}, {.a = 0xFFC00001, .expected = NAN_BITS}}},
  };
  for (uint32_t k = 0; k < 6; k++) {
    const uint64_t code[4] = {SA_RRO(13, 10), SA_MUFU(13, SPECIAL[k].function, 13), SA_MOV32I(14, NAN_BITS),
                              SA_FCMP(13, 14, 13, 8, 13)};
    check_words(gpu, SPECIAL[k].name, code, 4, SPECIAL[k].cases, k < 4 ? 6 : 3);
  }
}

static bool combine(uint32_t logic, bool a, bool b) {
  return logic == 0 ? a && b : logic == 1 ? a || b : a != b;
}

/* Every way to combine three predicates, for all their values: two bits for
 * each of the eight in one register, added up under those predicates. */
static void test_predicate_logic(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  uint32_t constants[CONSTANT_BYTES / sizeof(uint32_t)] = {[1] = 1};
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  for (uint32_t logic = 0; logic < 9; logic++) {
    uint32_t expected = 0x3F800000;
    sa_begin_fragment(&fragment);
    sa_op(&fragment, SA_MOV32I(0, 0x3F800000));
    for (uint32_t values = 0; values < 8; values++) {
      for (uint32_t i = 0; i < 3; i++) { /* p0 to p2: is c1[bit] not 0 */
        sa_op(&fragment, SA_ISETP_C(i, 7, SA_RZ, SA_NE, C(values >> i & 1u)));
      }
      /* c is p2 negated, and p2 is written as well. */
      sa_op(&fragment, (SA_PSETP(2, 3, 0, 1) ^ SA_WITH(SA_NOT(2))) | SA_AT(logic % 3, 24) | SA_AT(logic / 3, 45));
      sa_op(&fragment, SA_IF(2, SA_IADD_I(0, 0, 1u << values)));
      sa_op(&fragment, SA_IF(3, SA_IADD_I(0, 0, 0x100u << values)));
      const bool first = combine(logic % 3, values & 1u, values >> 1 & 1u), c = (values >> 2 & 1u) == 0;
      if (combine(logic / 3, first, c)) expected += 1u << values;
      if (combine(logic / 3, !first, c)) expected += 0x100u << values;
    }
    sa_op(&fragment, SA_EXIT);
    float pixel[4];
    uint32_t bits;
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, constants, pixel);
    memcpy(&bits, pixel, sizeof bits);
    if (bits != expected) fprintf(stderr, "logic %u: %08x, not %08x\n%s\n", logic, bits, expected, g_text);
    CHECK(bits == expected);
  }
}

static void test_discard(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  for (uint32_t compare = SA_LT; compare <= SA_GT; compare += SA_GT - SA_LT) {
    sa_begin_fragment(&fragment);
    sa_may_discard(&fragment);
    sa_op(&fragment, SA_FSETP_C(0, 7, SA_RZ, compare, C(0))); /* 0 against 1.5 */
    sa_op(&fragment, SA_IF(0, SA_KIL));
    for (uint32_t i = 0; i < 4; i++) sa_op(&fragment, SA_MOV_C(i, C(i % 3)));
    sa_op(&fragment, SA_EXIT);
    float pixel[4];
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel("discard", pixel, compare == SA_LT ? (const float[4]){-99, -99, -99, -99}
                                                    : (const float[4]){1.5f, -2.5f, 4.0f, 1.5f});
  }
}

typedef struct Sampling {
  const char *name;
  uint64_t word;
  float u, v, amount; /* registers 4, 5 and 6 */
  uint32_t swizzle[4];
  int32_t lod_bias;
  float expected[4]; /* registers 0 to 3, which start as -1 */
} Sampling;
#define ALL {0, 1, 2, 3}

static const Sampling SAMPLINGS[] = {
    {"tex", SA_TEX(0, 4, 6, 0, 15), 0.25f, 0.25f, 0, ALL, 0, {0.2f, 0.4f, 0.6f, 0.8f}},
    {"tex right", SA_TEX(0, 4, 6, 0, 15), 0.75f, 0.25f, 0, ALL, 0, {0, 1, 0, 0.2f}},
    {"tex below", SA_TEX(0, 4, 6, 0, 15), 0.25f, 0.75f, 0, ALL, 0, {1, 0, 0, 0.4f}},
    {"tex y and w", SA_TEX(1, 4, 6, 0, 10), 0.75f, 0.75f, 0, ALL, 0, {-1, 0, 0.6f, -1}},
    {"tex into its coordinates", SA_TEX(4, 4, 6, 0, 3), 0.25f, 0.75f, 0, ALL, 0, {-1, -1, -1, -1}},
    {"tex level 1", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LL, 0.25f, 0.25f, 1, ALL, 0, {0.8f, 0.6f, 0.4f, 0.2f}},
    {"tex level 0", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LL, 0.25f, 0.25f, 0, ALL, 0, {0.2f, 0.4f, 0.6f, 0.8f}},
    {"tex level 0 biased", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LL, 0.25f, 0.25f, 0, ALL, 256, {0.8f, 0.6f, 0.4f, 0.2f}},
    {"tex zero biased", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LZ, 0.25f, 0.25f, 0, ALL, 256, {0.8f, 0.6f, 0.4f, 0.2f}},
    {"tex zero", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LZ, 0.25f, 0.25f, 7, ALL, 0, {0.2f, 0.4f, 0.6f, 0.8f}},
    {"tex bias", SA_TEX(0, 4, 6, 0, 15) | SA_TEX_LB, 0.25f, 0.25f, -99, ALL, 0, {0.2f, 0.4f, 0.6f, 0.8f}},
    {"tex biased", SA_TEX(0, 4, 6, 0, 15), 0.25f, 0.25f, 0, ALL, -8192, {0.2f, 0.4f, 0.6f, 0.8f}},
    {"tex swizzled", SA_TEX(0, 4, 6, 0, 15), 0.25f, 0.25f, 0, {3, 4, 5, 0}, 0, {0.8f, 0, 1, 0.2f}},
    {"texs", SA_TEXS(2, 0, 4, 5, 0, 1, 4), 0.25f, 0.25f, 0, ALL, 0, {0.6f, 0.8f, 0.2f, 0.4f}},
    {"texs lz, high", SA_TEXS(255, 0, 4, 5, 0, 2, 1), 0.25f, 0.25f, 0, ALL, 0, {0.8f, -1, -1, -1}},
    {"texs ll", SA_TEXS(1, 255, 4, 6, 0, 3, 7), 0.25f, 0.25f, 1, ALL, 0, {-1, 0.4f, 0.2f, -1}},
};

/* In a fragment program, and in a vertex program that hands the colors on. */
static void test_sampling(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {SHADER_INTERPOLATION_LINEAR};
  Assembled vertex, fragment, sampling_vertex, passing_fragment;
  sa_table_vertex_program(&vertex);
  sa_begin_fragment(&passing_fragment);
  sa_interpolate(&passing_fragment, 0, 3);
  for (uint32_t i = 0; i < 4; i++) sa_op(&passing_fragment, SA_IPA_PASS(i, SA_GENERIC(0) + 4 * i));
  sa_op(&passing_fragment, SA_EXIT);
  for (size_t i = 0; i < sizeof SAMPLINGS / sizeof SAMPLINGS[0]; i++) {
    const Sampling *sampling = &SAMPLINGS[i];
    for (uint32_t k = 0; k < 4; k++) g_sampling.textures[0].swizzle[k] = (uint8_t)sampling->swizzle[k];
    g_sampling.textures[0].lod_bias = sampling->lod_bias;
    uint32_t bits[3];
    memcpy(bits, &sampling->u, sizeof bits);
    sa_begin_fragment(&fragment);
    sa_begin_vertex(&sampling_vertex);
    sa_op(&sampling_vertex, SA_ALD(9, SA_VERTEX_INDEX, 1));
    sa_op(&sampling_vertex, SA_SHL_I(9, 9, 4));
    sa_op(&sampling_vertex, SA_LDC64(10, 1, 9, 0x00));
    sa_op(&sampling_vertex, SA_LDC64(12, 1, 9, 0x08));
    sa_op(&sampling_vertex, SA_AST(SA_POSITION, 10, 4));
    Assembled *const programs[] = {&fragment, &sampling_vertex};
    for (uint32_t p = 0; p < 2; p++) {
      for (uint32_t k = 0; k < 4; k++) sa_op(programs[p], SA_MOV32I(k, 0xBF800000));
      for (uint32_t k = 0; k < 3; k++) sa_op(programs[p], SA_MOV32I(4 + k, bits[k]));
      sa_op(programs[p], sampling->word);
    }
    sa_op(&sampling_vertex, SA_AST(SA_GENERIC(0), 0, 4));
    sa_op(&fragment, SA_EXIT);
    sa_op(&sampling_vertex, SA_EXIT);
    float pixel[4];
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel(sampling->name, pixel, sampling->expected);
    draw_pixel(gpu, &sampling_vertex, &passing_fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel(sampling->name, pixel, sampling->expected);
  }
}

/* Under a predicate that holds, and one that does not. */
static void test_conditional_sample(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  Assembled vertex, fragment;
  sa_table_vertex_program(&vertex);
  for (uint32_t k = 0; k < 4; k++) g_sampling.textures[0].swizzle[k] = (uint8_t)k;
  g_sampling.textures[0].lod_bias = 0;
  for (uint32_t taken = 0; taken < 2; taken++) {
    sa_begin_fragment(&fragment);
    sa_op(&fragment, SA_FSETP_C(0, 1, SA_RZ, SA_LT, C(0)));
    sa_op(&fragment, SA_MOV32I(4, 0x3E800000));
    sa_op(&fragment, SA_MOV32I(5, 0x3E800000));
    sa_op(&fragment, SA_IF(taken ? 0 : 1, SA_TEX(0, 4, 6, 0, 15)));
    sa_op(&fragment, SA_EXIT);
    float pixel[4];
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel("conditional sample", pixel, taken ? (const float[4]){0.2f, 0.4f, 0.6f, 0.8f}
                                                    : (const float[4]){0, 0, 0, 0});
  }
}

/* Loops, early exits and samples by hand. */
static void test_flow(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  Assembled vertex, fragment;
  float pixel[4];
  sa_table_vertex_program(&vertex);
  for (uint32_t i = 0; i < 2; i++) { /* r0 + 1.5 three times, or with an exit after two */
    sa_begin_fragment(&fragment);
    sa_op(&fragment, SA_PBK | sa_to(&fragment, 8));
    sa_op(&fragment, SA_FADD_C(0, 0, C(0)));
    sa_op(&fragment, SA_IADD_I(4, 4, 1));
    sa_op(&fragment, SA_ISETP_I(1, 7, 4, SA_GE, 2)); /* only looked at if i is 1 */
    sa_op(&fragment, i ? SA_IF(1, SA_EXIT) : SA_NOP);
    sa_op(&fragment, SA_ISETP_C(0, 7, 4, SA_GE, C(3)));
    sa_op(&fragment, SA_IF(0, SA_BRK));
    sa_op(&fragment, SA_BRA | sa_to(&fragment, 1));
    sa_op(&fragment, SA_MOV_C(1, C(2)));
    sa_op(&fragment, SA_EXIT);
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel("loop", pixel, i ? (const float[4]){3, 0, 0, 0} : (const float[4]){4.5f, 4, 0, 0});
  }
  for (uint32_t i = 0; i < 2; i++) { /* in a branch, a loop, and where all have met */
    const uint32_t skips = i ? 0 : 1;
    sa_begin_fragment(&fragment);
    sa_op(&fragment, SA_MOV32I(4, 0x3E800000));
    sa_op(&fragment, SA_MOV32I(5, 0x3E800000));
    sa_op(&fragment, SA_FSETP_C(0, 1, SA_RZ, SA_LT, C(0))); /* true */
    sa_op(&fragment, SA_IF(skips, SA_BRA | sa_to(&fragment, 5)));
    sa_op(&fragment, SA_TEX(0, 4, 6, 0, 1));
    sa_op(&fragment, SA_TEX(1, 4, 6, 0, 2));
    sa_op(&fragment, SA_TEX(2, 4, 6, 0, 4));
    sa_op(&fragment, SA_IADD_I(7, 7, 1));
    sa_op(&fragment, SA_ISETP_I(2, 7, 7, SA_LT, 3));
    sa_op(&fragment, SA_IF(2, SA_BRA | sa_to(&fragment, 6)));
    sa_op(&fragment, SA_TEX(3, 4, 6, 0, 8));
    sa_op(&fragment, SA_EXIT);
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, INPUTS, pixel);
    expect_pixel("samples", pixel, (const float[4]){i ? 0.0f : 0.2f, 0.4f, 0.6f, 0.8f});
  }
}

/* Random jumps give what flow_run says. Every program ends by turning 15 bits
 * of its registers into floats, so none may leave early. */
static void test_random_flow(Gpu *gpu) {
  static const uint8_t VARYINGS[SHADER_GENERIC_COUNT] = {0};
  static Flow_Program program;
  Assembled vertex, fragment;
  uint64_t random = 0xA0761D6478BD642Full;
  uint32_t drawn = 0, loops = 0;
  sa_table_vertex_program(&vertex);
  for (uint32_t i = 0; drawn < FLOW_PROGRAMS; i++) {
    if (i % 2 == 0) {
      flow_make_structured(&program, &random);
    } else {
      flow_make_tangle(&program, &random);
    }
    for (uint32_t k = 0; k < program.count; k++) {
      Flow_Instruction *at = &program.code[k];
      if (at->op != FLOW_EXIT) continue;
      /* A jump out of a branch would take its address on the stack along. */
      const bool stays = i % 2 == 0 && k + 1 < program.count;
      *at = (Flow_Instruction){.op = stays ? FLOW_ADD : FLOW_BRA, .only_if = at->only_if, .to = program.count};
    }
    program.code[program.count] = (Flow_Instruction){.op = FLOW_EXIT, .only_if = FLOW_ALWAYS};
    uint32_t constants[CONSTANT_BYTES / sizeof(uint32_t)] = {0};
    Flow_State state = {{0}, {0}};
    for (uint32_t k = 0; k < 3; k++) state.r[k] = (int32_t)(constants[k] = flow_pick(&random, 40));
    uint64_t hash;
    if (flow_run(&program, &state, FLOW_LIMIT, &hash) >= FLOW_LIMIT) continue;
    sa_begin_fragment(&fragment);
    for (uint32_t k = 0; k < 3; k++) sa_op(&fragment, SA_MOV_C(k, C(k)));
    flow_assemble(&program, &fragment);
    for (uint32_t k = 0; k < 4; k++) {
      sa_op(&fragment, SA_SHL_I(k, k, 17));
      sa_op(&fragment, SA_SHR_I(k, k, 9));
      sa_op(&fragment, SA_IADD32I(k, k, 0x3F800000));
    }
    sa_op(&fragment, SA_EXIT);
    const Error error = shader_decompile(SHADER_STAGE_FRAGMENT, fragment.bytes, fragment.size, &g_program);
    if (i % 2 != 0 && error.code == RESULT_NOT_IMPLEMENTED) continue; /* a loop without an end, not taken */
    float pixel[4];
    draw_pixel(gpu, &vertex, &fragment, VARYINGS, VERTEX_CONSTANTS, constants, pixel);
    for (uint32_t k = 0; k < 4; k++) {
      uint32_t bits;
      memcpy(&bits, &pixel[k], sizeof bits);
      const uint32_t expected = ((uint32_t)state.r[k] << 17 >> 9) + 0x3F800000u;
      if (bits != expected) fprintf(stderr, "flow %u, r%u: %08x, not %08x\n%s\n", i, k, bits, expected, g_text);
      CHECK(bits == expected);
    }
    loops += strstr(g_text, "loop {") != NULL;
    drawn++;
  }
  printf("[" CHECK_NAME "] %u random programs with jumps drawn, %u with loops\n", drawn, loops);
}

static void test_random(Gpu *gpu) {
  Assembled program;
  uint64_t state = 0xD1B54A32D192ED03ull;
  uint32_t compiled = 0;
  while (compiled < RANDOM_PROGRAMS) {
    const bool is_vertex = sa_random(&state) % 2 != 0;
    if (is_vertex) {
      sa_begin_vertex(&program);
      sa_op(&program, SA_ALD((uint32_t)(sa_random(&state) % 200), SA_GENERIC(2), 4));
    } else {
      sa_begin_fragment(&program);
      sa_interpolate(&program, 1, 1 + (uint32_t)(sa_random(&state) % 3));
    }
    for (uint32_t accepted = 0; accepted < 12;) { /* one by one, or few would pass */
      Assembled longer = program, one;
      sa_begin_vertex(&one);
      const uint64_t word = sa_random_instruction(&state);
      sa_op(&one, word);
      sa_op(&one, SA_EXIT);
      if (!error_is_ok(shader_decompile(SHADER_STAGE_VERTEX, one.bytes, one.size, &g_program))) continue;
      sa_op(&longer, word);
      program = longer;
      accepted++;
    }
    if (is_vertex) sa_op(&program, SA_AST(SA_GENERIC(0), (uint32_t)(sa_random(&state) % 200), 4));
    sa_op(&program, SA_EXIT);
    Wgsl_Interface shape = {.inputs = 1u << 2, .varyings = {SHADER_INTERPOLATION_LINEAR}};
    shape.input_types[2] = (uint8_t)(sa_random(&state) % 3);
    for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
      shape.constant_bytes[i] = 16 * (uint32_t)(sa_random(&state) % 4);
    }
    for (uint32_t i = 0; i < SHADER_TEXTURE_COUNT; i++) {
      for (uint32_t k = 0; k < 4; k++) shape.textures[i].swizzle[k] = (uint8_t)(sa_random(&state) % 6);
      shape.textures[i].lod_bias = (int32_t)(sa_random(&state) % 16385) - 8192;
    }
    wgpuShaderModuleRelease(translate(gpu, is_vertex ? SHADER_STAGE_VERTEX : SHADER_STAGE_FRAGMENT, &program, &shape));
    compiled++;
  }
}

int main(void) {
  Gpu gpu;
  if (!open_gpu(&gpu)) {
    printf("[" CHECK_NAME "] skipped, no adapter\n");
    return SKIP_EXIT_CODE;
  }
  test_arithmetic(&gpu);
  test_interpolation(&gpu);
  test_comparisons(&gpu);
  test_predicate_logic(&gpu);
  test_conversions(&gpu);
  test_min_max(&gpu);
  test_bit_logic(&gpu);
  test_comparison_results(&gpu);
  test_half_multiply_add(&gpu);
  test_functions(&gpu);
  test_discard(&gpu);
  test_sampling(&gpu);
  test_conditional_sample(&gpu);
  test_flow(&gpu);
  test_random_flow(&gpu);
  test_random(&gpu);
  wgpuPipelineLayoutRelease(gpu.layout);
  for (uint32_t i = 0; i < 4; i++) wgpuBindGroupLayoutRelease(gpu.groups[i]);
  wgpuBindGroupRelease(gpu.textures);
  wgpuQueueRelease(gpu.queue);
  wgpuDeviceRelease(gpu.device);
  wgpuAdapterRelease(gpu.adapter);
  wgpuInstanceRelease(gpu.instance);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
