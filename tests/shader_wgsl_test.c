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
