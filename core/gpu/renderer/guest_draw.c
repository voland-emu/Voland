/* guest_draw.h over the standard webgpu.h. */
#include "gpu/renderer/guest_draw.h"

#include <string.h>

#include "common/log.h"
#include "gpu/maxwell.h"
#include "gpu/memory/address_map.h"
#include "gpu/shader/backends/wgsl.h"
#include "gpu/shader/decompiler.h"
#include "gpu/surface.h"
#include "gpu/texture/decode.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten/em_js.h>
#endif

#define PIXEL_BYTES 4u /* of colors and depths */
#define ROW_ALIGNMENT 256u     /* WebGPU: bytesPerRow of a texture-to-buffer copy */
#define UNIFORM_ALIGNMENT 256u /* what every device takes as a dynamic offset */
#define UNIFORM_VECTOR 16u
#define WORD 4u /* the alignment of everything else */
/* The limits every WebGPU device has. */
#define MAX_TARGET_SIZE 8192u
#define MAX_VERTEX_BUFFERS 8u
#define MAX_STRIDE 2048u
#define MAX_UNIFORM_BUFFERS 8u /* with dynamic offsets, in one pipeline */

#define STAGES ((uint32_t)GPU_DRAW_STAGE_COUNT)
#define GROUPS (1u + STAGES) /* the environment, then each stage's constants */
#define MAX_GROUPS (GROUPS + 1u) /* and textures, if there are any */
#define NOTHING UINT32_MAX
#define DEPTH_FORMAT WGPUTextureFormat_Depth32Float

/* What is written to the stream buffer goes through a window in our own
 * memory, so that many small pieces make one upload. */
#define WINDOW_BYTES (1024u * 1024u)
#define PROGRAM_POOL_BYTES (512u * 1024u)
#define PIPELINE_SLOTS (2u * GUEST_DRAW_PIPELINE_CAPACITY) /* open addressing */
#define INDEX_CHUNK 256u
#define TRIANGLE_VERTICES 3u
#define TEXTURE_BUCKETS GUEST_DRAW_TEXTURE_CAPACITY
#define TEXTURE_GROUP_SLOTS 256u
#define LOD_UNITS 256.0f /* in one level */
/* A texture's part of a pipeline key: components, 3 bits each, then the bias. */
#define KEY_SWIZZLE_BITS 3u
#define KEY_SWIZZLE_MASK 7u
#define KEY_BIAS_SHIFT 12u
#define LOG_TEXT_BYTES 200
/* What a program's float arithmetic for a depth range can be off by. */
#define DEPTH_ROUNDING (1.0f / (float)(1u << 20))

_Static_assert(WINDOW_BYTES >= MAX_TARGET_SIZE * PIXEL_BYTES && WINDOW_BYTES % WORD == 0,
               "the window must hold a row of the largest target");
_Static_assert((int)GPU_DRAW_STAGE_VERTEX == (int)SHADER_STAGE_VERTEX &&
                   (int)GPU_DRAW_STAGE_FRAGMENT == (int)SHADER_STAGE_FRAGMENT,
               "records and the translator number stages alike");

/* Why a draw was skipped: a bit in Guest_Draw.logged. */
typedef enum Reason {
  REASON_RECORD = 0,
  REASON_TARGET,
  REASON_SHADER,
  REASON_SHADER_TEXT,
  REASON_FLAT,
  REASON_VERTEX_NUMBER,
  REASON_DEPTH,
  REASON_TOPOLOGY,
  REASON_ATTRIBUTE,
  REASON_STRIDE,
  REASON_VERTEX_BUFFERS,
  REASON_CONSTANTS,
  REASON_INDEX,
  REASON_SIZE,
  REASON_DEVICE,
  REASON_DEPTH_TARGET,
  REASON_DEPTH_TEST,
  REASON_BLEND,
  REASON_TEXTURE,
  REASON_SAMPLER,
  REASON_HANDLE,
  REASON_TEXTURE_MEMORY,
  REASON_TEXTURE_DEVICE,
  REASON_ADDRESS_MAP,
  REASON_COUNT,
} Reason;
_Static_assert(REASON_COUNT <= 32, "a bit each");

/* A program in guest memory, known by its bytes in the pool. */
typedef struct Program {
  uint32_t stage;
  uint32_t pool_offset, bytes;
  bool whole_window; /* `bytes` is all there was: no end was found */
  bool usable; /* false: it could not be translated, and was logged */
  bool reads_vertex_index, reads_depth, has_color;
  uint32_t inputs; /* bit per attribute */
  uint32_t constant_buffers;
  uint32_t constant_bytes[SHADER_CONSTANT_BUFFER_COUNT];
  uint8_t interpolation[SHADER_GENERIC_COUNT];
  uint32_t texture_count;
  uint32_t textures[SHADER_TEXTURE_COUNT]; /* where their handles are */
  /* Compiled for one interface; another one replaces it. */
  WGPUShaderModule module;
  Wgsl_Interface shape;
} Program;

typedef struct Key_Attribute {
  uint8_t format; /* WGPUVertexFormat */
  uint8_t buffer;
  uint16_t offset;
} Key_Attribute;

typedef struct Key_Blend {
  uint8_t operation;           /* Gpu_Draw_Blend_Operation */
  uint8_t source, destination; /* WGPUBlendFactor */
  uint8_t unused;
} Key_Blend;

/* All that a pipeline depends on. Compared as bytes: zero what is unused. */
typedef struct Pipeline_Key {
  uint16_t programs[GPU_DRAW_STAGE_COUNT]; /* indices of the cache */
  uint8_t target_format, color_mask, topology, strip_index_bytes;
  uint8_t cull, front_is_clockwise, buffer_count, attribute_count;
  uint8_t has_depth, depth_compare, depth_write, unused; /* has_depth: the pass, not the draw */
  Key_Blend blend_color, blend_alpha;
  uint32_t inputs;
  uint32_t constant_bytes[GPU_DRAW_STAGE_COUNT][SHADER_CONSTANT_BUFFER_COUNT];
  Key_Attribute attributes[WGSL_MAX_LOCATIONS]; /* by location */
  uint8_t input_types[WGSL_MAX_LOCATIONS];      /* Wgsl_Input_Type */
  uint16_t strides[MAX_VERTEX_BUFFERS];
  uint32_t textures[GPU_DRAW_STAGE_COUNT][SHADER_TEXTURE_COUNT]; /* what the text does to them */
} Pipeline_Key;

typedef struct Pipeline {
  bool used;
  Pipeline_Key key;
  WGPURenderPipeline pipeline; /* NULL: it cannot be made */
  WGPUBindGroup constants[GPU_DRAW_STAGE_COUNT];
  WGPUBindGroupLayout textures; /* NULL: no program has any */
} Pipeline;

/* A texture in guest memory and its copy in WebGPU. */
typedef struct Texture {
  /* Which one it is. Without components and bias, which are the shader's. */
  Texture_Info info;
  uint32_t space;
  uint32_t next;   /* in its bucket */
  uint32_t serial; /* never given to another one; 0: free */
  WGPUTexture texture;
  WGPUTextureView view;
  uint64_t gpu_bytes;
  uint64_t hash;       /* of its memory, as it was uploaded */
  uint64_t first, end; /* no byte of it is outside, in guest physical memory */
  uint64_t checked;    /* Guest_Draw.epoch then; another one: it may have changed */
  uint64_t used;       /* Guest_Draw.adding, the last time */
  uint64_t pass;       /* Guest_Draw.pass_number of the last pass that uses it */
} Texture;

typedef struct Sampler {
  Texture_Sampler info; /* without what is the shader's */
  uint32_t serial;
  WGPUSampler sampler;
} Sampler;

/* What a draw's textures and samplers are, by serial. */
typedef struct Texture_Group_Key {
  uint32_t counts[GPU_DRAW_STAGE_COUNT];
  uint32_t serials[GPU_DRAW_STAGE_COUNT][SHADER_TEXTURE_COUNT][2];
} Texture_Group_Key;

typedef struct Texture_Group {
  Texture_Group_Key key;
  uint32_t serial; /* 0: free */
  WGPUBindGroup group;
} Texture_Group;

/* Bytes in the stream buffer. */
typedef struct Slice {
  uint32_t at, bytes;
} Slice;

/* What the open pass has been told, so that it is not told again. */
typedef struct Pass_State {
  const Pipeline *pipeline;
  uint32_t offsets[GROUPS][MAX_UNIFORM_BUFFERS];
  uint32_t texture_group; /* serial */
  Slice vertices[MAX_VERTEX_BUFFERS];
  Slice indices;
  uint32_t index_bytes;
  uint32_t scissor[4];
  bool knows_depth_range;
  float depth_range[2];
  bool knows_blend_constant;
  float blend_constant[4];
} Pass_State;

/* The color or the depth target of a pass, in guest memory and in WebGPU. */
typedef struct Target {
  Gpu_Surface surface; /* first_range is 0 */
  uint32_t maxwell_format;
  Gpu_Range *ranges;
  uint64_t first, end; /* no range lies outside */
  Gpu_Surface_View view;
  /* These stay for the next target of the same shape. */
  WGPUTexture texture;
  WGPUTextureView texture_view;
  WGPUBuffer readback;
  WGPUTextureFormat format;
  uint32_t width, height;
} Target;

typedef enum Store_State {
  STORE_NONE = 0,
  STORE_WAITS, /* for the answers of the error scope and of each buffer */
} Store_State;

struct Guest_Draw {
  Guest_Draw *next; /* g_live */
  uint32_t id;
  WGPUDevice device;
  WGPUQueue queue;
  WGPUCallbackMode callback_mode;
  Guest_Draw_Counters counters;
  uint32_t logged; /* bit per Reason */

  /* The stream buffer, [0, cursor) taken; [window_start, cursor) is still in
   * the window. */
  WGPUBuffer stream;
  uint8_t *window;
  uint32_t window_start, cursor;
  /* What was written last for each use: the same again needs no room. */
  Slice last_environment, last_indices;
  Slice last_constants[GPU_DRAW_STAGE_COUNT][SHADER_CONSTANT_BUFFER_COUNT];
  Slice last_vertices[MAX_VERTEX_BUFFERS];

  WGPUBindGroupLayout environment_layout;
  WGPUBindGroup environment;

  uint8_t *program_window; /* a program as it is in guest memory now */
  uint8_t *program_pool;
  uint32_t pool_used;
  Program *programs;
  uint32_t program_count;
  uint32_t last_program[GPU_DRAW_STAGE_COUNT];
  Pipeline *pipelines; /* PIPELINE_SLOTS */
  uint32_t pipeline_count;
  Shader_Program *translated;
  char *text;

  Address_Map addresses;
  Gpu_Range *texture_ranges; /* GPU_COMMAND_MAX_RANGES: of the texture at hand */
  bool has_bc;
  Texture *textures; /* GUEST_DRAW_TEXTURE_CAPACITY */
  uint32_t texture_count;
  uint32_t *texture_buckets; /* the first of each, or NOTHING */
  Sampler *samplers;
  uint32_t sampler_count;
  Texture_Group *texture_groups; /* by hash; a new one replaces the old */
  uint32_t last_serial;
  uint64_t epoch;  /* counts the moments when any guest memory may have changed */
  uint64_t adding; /* counts draws, also those that come again */
  uint64_t pass_number;

  bool open; /* a pass is under way */
  bool has_depth, depth_written; /* that pass */
  Target color, depth;
  /* Depths on their way into the depth texture, which cannot be copied to. */
  WGPUTexture depth_upload;
  WGPUBindGroup depth_upload_group;
  WGPUBindGroupLayout depth_upload_layout;
  WGPURenderPipeline depth_loader; /* made when first needed */
  WGPUCommandEncoder encoder;
  WGPURenderPassEncoder pass;
  Pass_State state;
  uint32_t left, top, right, bottom; /* what draws can have touched */

  Store_State store;
  uint32_t answers_missing;
  bool store_failed;
};

/* ------------------------------------------------------------------ */
/* Callbacks.                                                           */
/* ------------------------------------------------------------------ */

/* An answer can come after guest_draw_destroy, so callbacks carry a number,
 * and look for who has it. All of it is the device's thread. */
static Guest_Draw *g_live;
static uint32_t g_last_id;

static void answer(uint32_t id, bool succeeded, const char *what, WGPUStringView message) {
  Guest_Draw *g = g_live;
  while (g && g->id != id) g = g->next;
  if (!g || g->answers_missing == 0) return;
  g->answers_missing--;
  if (succeeded || g->store_failed) return;
  g->store_failed = true;
  const size_t length = !message.data                  ? 0
                        : message.length == WGPU_STRLEN ? strlen(message.data)
                                                        : message.length;
  if (!(g->logged & 1u << REASON_DEVICE)) {
    log_error("[renderer] drawn pixels lost, %s: %.*s; logged once", what,
              (int)(length < LOG_TEXT_BYTES ? length : LOG_TEXT_BYTES),
              message.data ? message.data : "");
  }
  g->logged |= 1u << REASON_DEVICE;
}

static void on_error_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                           WGPUStringView message, void *id, void *unused) {
  (void)unused;
  answer((uint32_t)(uintptr_t)id,
         status == WGPUPopErrorScopeStatus_Success && type == WGPUErrorType_NoError, "commands",
         message);
}

static void on_mapped(WGPUMapAsyncStatus status, WGPUStringView message, void *id, void *unused) {
  (void)unused;
  answer((uint32_t)(uintptr_t)id, status == WGPUMapAsyncStatus_Success, "readback", message);
}

/* ------------------------------------------------------------------ */
/* Bind groups with dynamic offsets.                                    */
/* ------------------------------------------------------------------ */

#if defined(__EMSCRIPTEN__)
/* emdawnwebgpu passes the whole heap and an index, which Firefox refuses for
 * a heap above 2 GiB (section 13, spike result). This passes the numbers. */
/* clang-format off */
EM_JS(void, set_bind_group_js, (WGPURenderPassEncoder pass, uint32_t index, WGPUBindGroup group,
                                uint32_t count, const uint32_t *offsets), {
  const at = offsets >>> 2;
  WebGPU.getJsObject(pass).setBindGroup(index, WebGPU.getJsObject(group),
                                        Array.from(HEAPU32.subarray(at, at + count)));
})
/* clang-format on */
#define set_bind_group set_bind_group_js
#else
static void set_bind_group(WGPURenderPassEncoder pass, uint32_t index, WGPUBindGroup group,
                           uint32_t count, const uint32_t *offsets) {
  wgpuRenderPassEncoderSetBindGroup(pass, index, group, count, offsets);
}
#endif

/* ------------------------------------------------------------------ */
/* Making and releasing.                                                */
/* ------------------------------------------------------------------ */

static WGPUStringView view_of(const char *text) {
  return (WGPUStringView){.data = text, .length = WGPU_STRLEN};
}

static WGPUBuffer create_buffer(const Guest_Draw *g, WGPUBufferUsage usage, uint64_t bytes) {
  WGPUBufferDescriptor descriptor = WGPU_BUFFER_DESCRIPTOR_INIT;
  descriptor.usage = usage;
  descriptor.size = bytes;
  return wgpuDeviceCreateBuffer(g->device, &descriptor);
}

/* A layout, and a group over the stream buffer, of the uniform buffers that
 * have a size. Offsets come with each draw. */
static WGPUBindGroupLayout create_group(const Guest_Draw *g, WGPUShaderStage stage,
                                        const uint32_t *bytes, uint32_t count, WGPUBindGroup *out) {
  const WGPUBindGroupLayoutEntry layout_entry_init = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  const WGPUBindGroupEntry entry_init = WGPU_BIND_GROUP_ENTRY_INIT;
  WGPUBindGroupLayoutEntry layout_entries[SHADER_CONSTANT_BUFFER_COUNT];
  WGPUBindGroupEntry entries[SHADER_CONSTANT_BUFFER_COUNT];
  uint32_t used = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (bytes[i] == 0) continue;
    WGPUBindGroupLayoutEntry *layout_entry = &layout_entries[used];
    *layout_entry = layout_entry_init;
    layout_entry->binding = i;
    layout_entry->visibility = stage;
    layout_entry->buffer.type = WGPUBufferBindingType_Uniform;
    layout_entry->buffer.hasDynamicOffset = 1;
    WGPUBindGroupEntry *entry = &entries[used++];
    *entry = entry_init;
    entry->binding = i;
    entry->buffer = g->stream;
    entry->size = bytes[i];
  }
  WGPUBindGroupLayoutDescriptor layout_descriptor = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  layout_descriptor.entryCount = used;
  layout_descriptor.entries = layout_entries;
  WGPUBindGroupLayout layout = wgpuDeviceCreateBindGroupLayout(g->device, &layout_descriptor);
  WGPUBindGroupDescriptor descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  descriptor.layout = layout;
  descriptor.entryCount = used;
  descriptor.entries = entries;
  *out = wgpuDeviceCreateBindGroup(g->device, &descriptor);
  return layout;
}

static bool create_texture_cache(Guest_Draw *g, Arena *arena) {
  Address_Map_Entry *entries =
      ARENA_ALLOC_ARRAY(arena, Address_Map_Entry, GUEST_DRAW_ADDRESS_CAPACITY);
  g->texture_ranges = ARENA_ALLOC_ARRAY(arena, Gpu_Range, GPU_COMMAND_MAX_RANGES);
  g->textures = ARENA_ALLOC_ARRAY(arena, Texture, GUEST_DRAW_TEXTURE_CAPACITY);
  g->texture_buckets = ARENA_ALLOC_ARRAY(arena, uint32_t, TEXTURE_BUCKETS);
  g->samplers = ARENA_ALLOC_ARRAY(arena, Sampler, GUEST_DRAW_SAMPLER_CAPACITY);
  g->texture_groups = ARENA_ALLOC_ARRAY(arena, Texture_Group, TEXTURE_GROUP_SLOTS);
  if (!entries || !g->texture_ranges || !g->textures || !g->texture_buckets || !g->samplers ||
      !g->texture_groups) {
    return false;
  }
  address_map_init(&g->addresses, entries, GUEST_DRAW_ADDRESS_CAPACITY);
  memset(g->textures, 0, GUEST_DRAW_TEXTURE_CAPACITY * sizeof *g->textures);
  memset(g->texture_groups, 0, TEXTURE_GROUP_SLOTS * sizeof *g->texture_groups);
  for (uint32_t i = 0; i < TEXTURE_BUCKETS; i++) g->texture_buckets[i] = NOTHING;
  g->epoch = 1; /* `checked` of a new texture is 0 */
  return true;
}

Error guest_draw_create(WGPUDevice device, WGPUQueue queue, WGPUCallbackMode callback_mode,
                        Arena *arena, Guest_Draw **out) {
  if (!out) return ERR(RESULT_INVALID_ARGUMENT, "guest_draw_create: NULL argument");
  *out = NULL;
  if (!device || !queue || !arena) {
    return ERR(RESULT_INVALID_ARGUMENT, "guest_draw_create: NULL argument");
  }
  Guest_Draw *g = ARENA_ALLOC(arena, Guest_Draw);
  if (!g) return ERR(RESULT_OUT_OF_MEMORY, "guest_draw_create: arena too small");
  memset(g, 0, sizeof *g);
  g->window = ARENA_ALLOC_ARRAY(arena, uint8_t, WINDOW_BYTES);
  g->program_window = ARENA_ALLOC_ARRAY(arena, uint8_t, SHADER_MAX_BYTES);
  g->program_pool = ARENA_ALLOC_ARRAY(arena, uint8_t, PROGRAM_POOL_BYTES);
  g->programs = ARENA_ALLOC_ARRAY(arena, Program, GUEST_DRAW_SHADER_CAPACITY);
  g->pipelines = ARENA_ALLOC_ARRAY(arena, Pipeline, PIPELINE_SLOTS);
  g->translated = ARENA_ALLOC(arena, Shader_Program);
  g->text = ARENA_ALLOC_ARRAY(arena, char, WGSL_MAX_BYTES);
  g->color.ranges = ARENA_ALLOC_ARRAY(arena, Gpu_Range, GPU_COMMAND_MAX_RANGES);
  g->depth.ranges = ARENA_ALLOC_ARRAY(arena, Gpu_Range, GPU_COMMAND_MAX_RANGES);
  if (!g->window || !g->program_window || !g->program_pool || !g->programs || !g->pipelines ||
      !g->translated || !g->text || !g->color.ranges || !g->depth.ranges) {
    return ERR(RESULT_OUT_OF_MEMORY, "guest_draw_create: arena too small");
  }
  if (!create_texture_cache(g, arena)) {
    return ERR(RESULT_OUT_OF_MEMORY, "guest_draw_create: arena too small");
  }
  memset(g->pipelines, 0, PIPELINE_SLOTS * sizeof *g->pipelines);
  g->has_bc = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionBC) != 0;
  g->last_program[GPU_DRAW_STAGE_VERTEX] = g->last_program[GPU_DRAW_STAGE_FRAGMENT] = NOTHING;
  g->device = device;
  g->queue = queue;
  wgpuDeviceAddRef(device);
  wgpuQueueAddRef(queue);
  g->callback_mode = callback_mode;
  g->stream = create_buffer(g,
                            WGPUBufferUsage_Vertex | WGPUBufferUsage_Index |
                                WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst,
                            GUEST_DRAW_STREAM_BYTES);
  const uint32_t environment_bytes = sizeof(Shader_Environment);
  if (g->stream) {
    g->environment_layout =
        create_group(g, WGPUShaderStage_Vertex, &environment_bytes, 1, &g->environment);
  }
  g->id = ++g_last_id;
  g->next = g_live;
  g_live = g;
  if (!g->environment_layout || !g->environment) {
    guest_draw_destroy(g);
    return ERR(RESULT_OUT_OF_MEMORY, "guest_draw_create: WebGPU gave no buffer");
  }
  *out = g;
  return OK;
}

static void forget_pipelines(Guest_Draw *g) {
  for (uint32_t i = 0; i < PIPELINE_SLOTS; i++) {
    const Pipeline *pipeline = &g->pipelines[i];
    if (pipeline->pipeline) wgpuRenderPipelineRelease(pipeline->pipeline);
    for (uint32_t stage = 0; stage < STAGES; stage++) {
      if (pipeline->constants[stage]) wgpuBindGroupRelease(pipeline->constants[stage]);
    }
    if (pipeline->textures) wgpuBindGroupLayoutRelease(pipeline->textures);
  }
  memset(g->pipelines, 0, PIPELINE_SLOTS * sizeof *g->pipelines);
  g->pipeline_count = 0;
  /* The pass keeps what it was given; it has to be told anew. */
  memset(&g->state, 0, sizeof g->state);
}

static void forget_programs(Guest_Draw *g) {
  forget_pipelines(g); /* they know programs by index */
  for (uint32_t i = 0; i < g->program_count; i++) {
    if (g->programs[i].module) wgpuShaderModuleRelease(g->programs[i].module);
  }
  g->program_count = 0;
  g->pool_used = 0;
  for (uint32_t stage = 0; stage < STAGES; stage++) g->last_program[stage] = NOTHING;
}

static void release_texture(WGPUTexture *texture) {
  if (!*texture) return;
  wgpuTextureDestroy(*texture); /* not left to the garbage collector */
  wgpuTextureRelease(*texture);
  *texture = NULL;
}

static void forget_texture_groups(Guest_Draw *g) {
  for (uint32_t i = 0; i < TEXTURE_GROUP_SLOTS; i++) {
    if (g->texture_groups[i].group) wgpuBindGroupRelease(g->texture_groups[i].group);
  }
  memset(g->texture_groups, 0, TEXTURE_GROUP_SLOTS * sizeof *g->texture_groups);
}

static void forget_samplers(Guest_Draw *g) {
  for (uint32_t i = 0; i < g->sampler_count; i++) wgpuSamplerRelease(g->samplers[i].sampler);
  g->sampler_count = 0;
}

static uint32_t *bucket_of(const Guest_Draw *g, const Texture_Info *info) {
  return &g->texture_buckets[texture_hash(0, (const uint8_t *)info, sizeof *info) %
                             TEXTURE_BUCKETS];
}

static void forget_texture(Guest_Draw *g, Texture *texture) {
  const uint32_t slot = (uint32_t)(texture - g->textures);
  uint32_t *link = bucket_of(g, &texture->info);
  while (*link != slot) link = &g->textures[*link].next;
  *link = texture->next;
  if (texture->view) wgpuTextureViewRelease(texture->view);
  release_texture(&texture->texture);
  g->counters.texture_bytes -= texture->gpu_bytes;
  g->texture_count--;
  memset(texture, 0, sizeof *texture);
}

static void release_target(Target *target) {
  if (target->texture_view) wgpuTextureViewRelease(target->texture_view);
  target->texture_view = NULL;
  release_texture(&target->texture);
  if (target->readback) {
    wgpuBufferDestroy(target->readback);
    wgpuBufferRelease(target->readback);
  }
  target->readback = NULL;
}

static void release_targets(Guest_Draw *g) {
  release_target(&g->color);
  release_target(&g->depth);
  if (g->depth_upload_group) wgpuBindGroupRelease(g->depth_upload_group);
  g->depth_upload_group = NULL;
  release_texture(&g->depth_upload);
}

static void release_pass(Guest_Draw *g) {
  if (g->pass) wgpuRenderPassEncoderRelease(g->pass);
  if (g->encoder) wgpuCommandEncoderRelease(g->encoder);
  g->pass = NULL;
  g->encoder = NULL;
  g->open = false;
}

void guest_draw_destroy(Guest_Draw *g) {
  if (!g) return;
  Guest_Draw **link = &g_live;
  while (*link && *link != g) link = &(*link)->next;
  if (*link) *link = g->next;
  release_pass(g);
  release_targets(g);
  forget_programs(g);
  forget_texture_groups(g);
  forget_samplers(g);
  for (uint32_t i = 0; i < GUEST_DRAW_TEXTURE_CAPACITY; i++) {
    if (g->textures[i].serial != 0) forget_texture(g, &g->textures[i]);
  }
  if (g->depth_loader) wgpuRenderPipelineRelease(g->depth_loader);
  if (g->depth_upload_layout) wgpuBindGroupLayoutRelease(g->depth_upload_layout);
  if (g->environment) wgpuBindGroupRelease(g->environment);
  if (g->environment_layout) wgpuBindGroupLayoutRelease(g->environment_layout);
  if (g->stream) {
    wgpuBufferDestroy(g->stream);
    wgpuBufferRelease(g->stream);
  }
  wgpuQueueRelease(g->queue);
  wgpuDeviceRelease(g->device);
}

/* ------------------------------------------------------------------ */
/* The stream buffer.                                                   */
/* ------------------------------------------------------------------ */

static uint32_t align_up(uint32_t value, uint32_t alignment) {
  return (value + alignment - 1u) & ~(alignment - 1u);
}

static void upload_window(Guest_Draw *g) {
  g->cursor = align_up(g->cursor, WORD); /* inside the window: its size is aligned */
  if (g->cursor > g->window_start) {
    wgpuQueueWriteBuffer(g->queue, g->stream, g->window_start, g->window,
                         g->cursor - g->window_start);
  }
  g->window_start = g->cursor;
}

/* The caller has made sure that the stream has room. */
static uint32_t stream_begin(Guest_Draw *g, uint32_t bytes, uint32_t alignment) {
  const uint32_t start = align_up(g->cursor, alignment);
  if ((uint64_t)start + bytes > (uint64_t)g->window_start + WINDOW_BYTES) {
    /* From here on it lies in one window, if it fits one. */
    upload_window(g);
    g->window_start = start;
  }
  g->cursor = start;
  return start;
}

/* Where to write the next `*bytes`; fewer if the window ends before. */
static uint8_t *stream_room(Guest_Draw *g, uint32_t *bytes) {
  if (g->cursor == g->window_start + WINDOW_BYTES) upload_window(g);
  const uint32_t room = g->window_start + WINDOW_BYTES - g->cursor;
  if (*bytes > room) *bytes = room;
  uint8_t *at = g->window + (g->cursor - g->window_start);
  g->cursor += *bytes;
  return at;
}

/* Takes the new bytes back if `last`, still in the window, holds the same. */
static Slice stream_end(Guest_Draw *g, uint32_t start, Slice *last) {
  const Slice slice = {start, g->cursor - start};
  if (last->bytes == slice.bytes && last->at >= g->window_start && start >= g->window_start &&
      last->at < start &&
      memcmp(g->window + (last->at - g->window_start), g->window + (start - g->window_start),
             slice.bytes) == 0) {
    g->cursor = start;
    return *last;
  }
  *last = slice;
  return slice;
}

static Slice stream_bytes(Guest_Draw *g, const void *data, uint32_t bytes, uint32_t alignment,
                          Slice *last) {
  const uint32_t start = stream_begin(g, bytes, alignment);
  memcpy(stream_room(g, &bytes), data, bytes); /* smaller than the window */
  return stream_end(g, start, last);
}

/* `bytes` of guest memory from `offset` on; zeros past its end. */
static Slice stream_guest(Guest_Draw *g, const Gpu_Range *ranges, const Gpu_Memory *memory,
                          uint64_t offset, uint32_t bytes, uint32_t alignment, Slice *last) {
  const uint32_t start = stream_begin(g, bytes, alignment);
  for (uint32_t done = 0; done < bytes;) {
    uint32_t size = bytes - done;
    uint8_t *to = stream_room(g, &size);
    (void)gpu_ranges_read(ranges + memory->first_range, memory->range_count, offset + done, to,
                          size);
    done += size;
  }
  return stream_end(g, start, last);
}

/* ------------------------------------------------------------------ */
/* A draw, taken apart.                                                 */
/* ------------------------------------------------------------------ */

typedef struct Parts {
  const Gpu_Command_Draw *record;
  const Gpu_Range *ranges;
  const Gpu_Draw_Constant *constants;
  const Gpu_Draw_Stream *streams;
  const Gpu_Draw_Attribute *attributes;
} Parts;

/* What of the guest's memory one draw needs, and how it is drawn. */
typedef struct Plan {
  Pipeline_Key key;
  Program *programs[GPU_DRAW_STAGE_COUNT];
  WGPUTextureFormat format;
  /* Of the guest's constant buffers and streams that are used. */
  const Gpu_Memory *constants[GPU_DRAW_STAGE_COUNT][SHADER_CONSTANT_BUFFER_COUNT];
  const Gpu_Draw_Stream *streams[MAX_VERTEX_BUFFERS];
  uint32_t reach[MAX_VERTEX_BUFFERS]; /* bytes into one vertex */
  uint32_t index_bytes;               /* as they are drawn; 0: no indices */
  uint64_t count;                     /* of vertices or indices, as they are drawn */
  int64_t index_offset;               /* from an index to a vertex in what is bound */
  uint64_t first_vertex, last_vertex; /* in the streams */
  uint64_t base_vertex;               /* the one at the start of the uploaded part */
  bool uses_blend_constant;
  float blend_constant[4];
  float depth_range[2];               /* WebGPU's viewport: in order, in [0, 1] */
  Shader_Environment environment;
  Texture *textures[GPU_DRAW_STAGE_COUNT][SHADER_TEXTURE_COUNT];
  const Sampler *samplers[GPU_DRAW_STAGE_COUNT][SHADER_TEXTURE_COUNT];
} Plan;

static bool memory_is_valid(const Gpu_Command_Draw *record, const Gpu_Memory *memory) {
  return (uint64_t)memory->first_range + memory->range_count <= record->range_count;
}

static bool targets_are_valid(const Gpu_Command_Draw *record) {
  const Gpu_Surface *color = &record->target;
  const Gpu_Surface *depth = &record->depth.surface;
  const bool color_is_valid =
      color->range_count <= GPU_COMMAND_MAX_RANGES &&
      (uint64_t)color->first_range + color->range_count <= record->range_count;
  if (record->depth.format == 0) return color_is_valid && record->depth.compare == 0;
  return color_is_valid && depth->range_count <= GPU_COMMAND_MAX_RANGES &&
         (uint64_t)depth->first_range + depth->range_count <= record->range_count &&
         record->depth.compare <= GPU_DRAW_COMPARE_ALWAYS;
}

static bool function_is_valid(const Gpu_Draw_Blend_Function *function) {
  return function->operation >= GPU_DRAW_BLEND_ADD &&
         function->operation <= GPU_DRAW_BLEND_MAXIMUM &&
         function->source >= GPU_DRAW_FACTOR_ZERO &&
         function->source <= GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA &&
         function->destination >= GPU_DRAW_FACTOR_ZERO &&
         function->destination <= GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA;
}

static bool blend_is_valid(const Gpu_Draw_Blend *blend) {
  if (blend->color.operation == GPU_DRAW_BLEND_NONE) {
    return blend->alpha.operation == GPU_DRAW_BLEND_NONE;
  }
  return function_is_valid(&blend->color) && function_is_valid(&blend->alpha);
}

static bool take_apart(const Gpu_Command_Draw *record, Parts *out) {
  if (record->header.size < sizeof *record) return false;
  const uint64_t ranges = (uint64_t)record->range_count * sizeof(Gpu_Range);
  const uint64_t constants = (uint64_t)record->constant_count * sizeof(Gpu_Draw_Constant);
  const uint64_t streams = (uint64_t)record->stream_count * sizeof(Gpu_Draw_Stream);
  const uint64_t attributes = (uint64_t)record->attribute_count * sizeof(Gpu_Draw_Attribute);
  if (ranges + constants + streams + attributes > record->header.size - sizeof *record) {
    return false;
  }
  out->record = record;
  out->ranges = (const Gpu_Range *)(record + 1);
  out->constants = (const Gpu_Draw_Constant *)(out->ranges + record->range_count);
  out->streams = (const Gpu_Draw_Stream *)(out->constants + record->constant_count);
  out->attributes = (const Gpu_Draw_Attribute *)(out->streams + record->stream_count);
  bool valid = targets_are_valid(record) && blend_is_valid(&record->blend);
  valid &= memory_is_valid(record, &record->indices);
  for (uint32_t i = 0; i < STAGES; i++) valid &= memory_is_valid(record, &record->programs[i]);
  for (uint32_t i = 0; i < record->constant_count; i++) {
    valid &= memory_is_valid(record, &out->constants[i].memory);
  }
  for (uint32_t i = 0; i < record->stream_count; i++) {
    valid &= memory_is_valid(record, &out->streams[i].memory);
  }
  return valid && record->count > 0 && record->scissor_width > 0 && record->scissor_height > 0 &&
         (uint64_t)record->scissor_x + record->scissor_width <= record->width &&
         (uint64_t)record->scissor_y + record->scissor_height <= record->height;
}

static bool refuse(Guest_Draw *g, Reason reason, const char *what, uint32_t detail) {
  if (!(g->logged & 1u << reason)) {
    log_warn("[renderer] draw skipped: %s (0x%x); logged once", what, detail);
  }
  g->logged |= 1u << reason;
  return false;
}

/* ------------------------------------------------------------------ */
/* Programs.                                                            */
/* ------------------------------------------------------------------ */

static void describe_program(Program *program, const Shader_Program *translated) {
  program->reads_vertex_index = translated->reads_vertex_index;
  program->has_color = translated->color_outputs != 0;
  program->texture_count = translated->texture_count;
  memcpy(program->textures, translated->textures, sizeof program->textures);
  program->constant_buffers = translated->constant_buffers;
  memcpy(program->constant_bytes, translated->constant_bytes, sizeof program->constant_bytes);
  memcpy(program->interpolation, translated->interpolation, sizeof program->interpolation);
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (translated->generic_inputs[i] != 0) program->inputs |= 1u << i;
  }
  const uint32_t depth = SHADER_ATTRIBUTE_POSITION + 2u * WORD;
  for (uint32_t i = 0; i < translated->operation_count; i++) {
    const Shader_Operation *operation = &translated->operations[i];
    program->reads_depth |= operation->op == SHADER_OP_INTERPOLATE && operation->offset == depth;
  }
}

/* Translates what is in the program window. There is room for it. */
static uint32_t add_program(Guest_Draw *g, uint32_t stage, uint32_t size) {
  Program *program = &g->programs[g->program_count];
  memset(program, 0, sizeof *program);
  program->stage = stage;
  const Error error = shader_decompile((Shader_Stage)stage, g->program_window, size, g->translated);
  program->usable = error_is_ok(error);
  if (program->usable) {
    describe_program(program, g->translated);
    program->bytes = g->translated->bytes;
  } else {
    /* What was looked at until it failed tells it from others. */
    program->whole_window = error.code != RESULT_NOT_IMPLEMENTED;
    program->bytes = program->whole_window ? size : g->translated->bytes;
    log_warn("[renderer] %s program not translated: %s (at 0x%x: 0x%016llx)",
             stage == SHADER_STAGE_VERTEX ? "vertex" : "fragment", error.message,
             g->translated->failed_offset,
             (unsigned long long)g->translated->failed_word);
  }
  program->pool_offset = g->pool_used;
  memcpy(g->program_pool + g->pool_used, g->program_window, program->bytes);
  g->pool_used += program->bytes;
  g->last_program[stage] = g->program_count;
  return g->program_count++;
}

/* The program window's first bytes, read as far as somebody asked. */
typedef struct Program_Reader {
  const Gpu_Range *ranges;
  uint32_t range_count, size, done;
} Program_Reader;

static bool window_holds(Guest_Draw *g, Program_Reader *reader, const Program *program) {
  if (program->bytes > reader->size) return false;
  if (program->whole_window && program->bytes != reader->size) return false;
  if (program->bytes > reader->done) {
    (void)gpu_ranges_read(reader->ranges, reader->range_count, reader->done,
                          g->program_window + reader->done, program->bytes - reader->done);
    reader->done = program->bytes;
  }
  return memcmp(g->program_window, g->program_pool + program->pool_offset, program->bytes) == 0;
}

/* Reads no more of guest memory than a program takes: a draw must not cost
 * the whole window. There is room for one more. */
static uint32_t find_program(Guest_Draw *g, const Parts *parts, uint32_t stage) {
  const Gpu_Memory *memory = &parts->record->programs[stage];
  Program_Reader reader = {.ranges = parts->ranges + memory->first_range,
                           .range_count = memory->range_count};
  reader.size = (memory->size < SHADER_MAX_BYTES ? memory->size : SHADER_MAX_BYTES) &
                ~(uint32_t)(sizeof(uint64_t) - 1u);
  const uint32_t last = g->last_program[stage];
  if (last != NOTHING && window_holds(g, &reader, &g->programs[last])) return last;
  for (uint32_t i = 0; i < g->program_count; i++) {
    if (g->programs[i].stage != stage || !window_holds(g, &reader, &g->programs[i])) continue;
    g->last_program[stage] = i;
    return i;
  }
  (void)gpu_ranges_read(reader.ranges, reader.range_count, 0, g->program_window, reader.size);
  return add_program(g, stage, reader.size);
}

static bool find_programs(Guest_Draw *g, const Parts *parts, Plan *plan) {
  if (g->program_count + STAGES > GUEST_DRAW_SHADER_CAPACITY ||
      g->pool_used + STAGES * SHADER_MAX_BYTES > PROGRAM_POOL_BYTES) {
    forget_programs(g);
  }
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    const uint32_t index = find_program(g, parts, stage);
    plan->key.programs[stage] = (uint16_t)index;
    plan->programs[stage] = &g->programs[index];
    if (!g->programs[index].usable) return false; /* logged when it was new */
  }
  return true;
}

/* ------------------------------------------------------------------ */
/* Plans.                                                               */
/* ------------------------------------------------------------------ */

static float clamp_to_unit(float value) { /* NaN: 0 */
  return value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f;
}

typedef struct Target_Format {
  uint32_t maxwell;
  WGPUTextureFormat format;
  uint32_t channels; /* that can be written */
} Target_Format;

#define COLOR_ONLY (GPU_CLEAR_RED | GPU_CLEAR_GREEN | GPU_CLEAR_BLUE)
#define ALL_CHANNELS (COLOR_ONLY | GPU_CLEAR_ALPHA)

static const Target_Format k_target_formats[] = {
    {MAXWELL_COLOR_A8R8G8B8, WGPUTextureFormat_BGRA8Unorm, ALL_CHANNELS},
    {MAXWELL_COLOR_A8RL8GL8BL8, WGPUTextureFormat_BGRA8UnormSrgb, ALL_CHANNELS},
    {MAXWELL_COLOR_A8B8G8R8, WGPUTextureFormat_RGBA8Unorm, ALL_CHANNELS},
    {MAXWELL_COLOR_A8BL8GL8RL8, WGPUTextureFormat_RGBA8UnormSrgb, ALL_CHANNELS},
    {MAXWELL_COLOR_X8R8G8B8, WGPUTextureFormat_BGRA8Unorm, COLOR_ONLY},
    {MAXWELL_COLOR_X8RL8GL8BL8, WGPUTextureFormat_BGRA8UnormSrgb, COLOR_ONLY},
    {MAXWELL_COLOR_X8B8G8R8, WGPUTextureFormat_RGBA8Unorm, COLOR_ONLY},
    {MAXWELL_COLOR_X8BL8GL8RL8, WGPUTextureFormat_RGBA8UnormSrgb, COLOR_ONLY},
};

static Key_Blend blend_key(const Gpu_Draw_Blend_Function *function, bool is_color,
                           bool target_has_alpha) {
  static const uint8_t k_factors[] = {
      [GPU_DRAW_FACTOR_ZERO] = WGPUBlendFactor_Zero,
      [GPU_DRAW_FACTOR_ONE] = WGPUBlendFactor_One,
      [GPU_DRAW_FACTOR_SOURCE_COLOR] = WGPUBlendFactor_Src,
      [GPU_DRAW_FACTOR_INVERSE_SOURCE_COLOR] = WGPUBlendFactor_OneMinusSrc,
      [GPU_DRAW_FACTOR_SOURCE_ALPHA] = WGPUBlendFactor_SrcAlpha,
      [GPU_DRAW_FACTOR_INVERSE_SOURCE_ALPHA] = WGPUBlendFactor_OneMinusSrcAlpha,
      [GPU_DRAW_FACTOR_DESTINATION_ALPHA] = WGPUBlendFactor_DstAlpha,
      [GPU_DRAW_FACTOR_INVERSE_DESTINATION_ALPHA] = WGPUBlendFactor_OneMinusDstAlpha,
      [GPU_DRAW_FACTOR_DESTINATION_COLOR] = WGPUBlendFactor_Dst,
      [GPU_DRAW_FACTOR_INVERSE_DESTINATION_COLOR] = WGPUBlendFactor_OneMinusDst,
      [GPU_DRAW_FACTOR_SOURCE_ALPHA_SATURATED] = WGPUBlendFactor_SrcAlphaSaturated,
      [GPU_DRAW_FACTOR_CONSTANT_COLOR] = WGPUBlendFactor_Constant,
      [GPU_DRAW_FACTOR_INVERSE_CONSTANT_COLOR] = WGPUBlendFactor_OneMinusConstant,
      [GPU_DRAW_FACTOR_CONSTANT_ALPHA] = WGPUBlendFactor_Constant,
      [GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA] = WGPUBlendFactor_OneMinusConstant,
  };
  Key_Blend key = {.operation = (uint8_t)function->operation};
  if (function->operation == GPU_DRAW_BLEND_MINIMUM ||
      function->operation == GPU_DRAW_BLEND_MAXIMUM) {
    key.source = key.destination = WGPUBlendFactor_One; /* WebGPU takes no others */
    return key;
  }
  const uint32_t factors[2] = {function->source, function->destination};
  uint8_t *const out[2] = {&key.source, &key.destination};
  for (uint32_t i = 0; i < 2; i++) {
    *out[i] = k_factors[factors[i]];
    if (target_has_alpha) continue;
    /* The texture has whatever memory does there; it counts as 1. */
    if (factors[i] == GPU_DRAW_FACTOR_DESTINATION_ALPHA) *out[i] = WGPUBlendFactor_One;
    if (factors[i] == GPU_DRAW_FACTOR_INVERSE_DESTINATION_ALPHA ||
        (is_color && factors[i] == GPU_DRAW_FACTOR_SOURCE_ALPHA_SATURATED)) {
      *out[i] = WGPUBlendFactor_Zero; /* saturated: min(alpha, 1 - 1) */
    }
  }
  return key;
}

static bool takes(const Gpu_Draw_Blend_Function *function, Gpu_Draw_Blend_Factor factor,
                  Gpu_Draw_Blend_Factor inverse) {
  if (function->operation == GPU_DRAW_BLEND_MINIMUM ||
      function->operation == GPU_DRAW_BLEND_MAXIMUM) {
    return false;
  }
  return function->source == factor || function->source == inverse ||
         function->destination == factor || function->destination == inverse;
}

static bool plan_blend(Guest_Draw *g, const Gpu_Command_Draw *record, bool target_has_alpha,
                       Plan *plan) {
  const Gpu_Draw_Blend *blend = &record->blend;
  if (blend->color.operation == GPU_DRAW_BLEND_NONE) return true;
#define TAKES(which, name) \
  takes(&blend->which, GPU_DRAW_FACTOR_CONSTANT_##name, GPU_DRAW_FACTOR_INVERSE_CONSTANT_##name)
  const bool color = TAKES(color, COLOR), alpha = TAKES(color, ALPHA);
  if (color && alpha) {
    return refuse(g, REASON_BLEND, "a blend constant's color and alpha at once",
                  blend->color.source << 8 | blend->color.destination);
  }
  plan->uses_blend_constant = color || alpha || TAKES(alpha, COLOR) || TAKES(alpha, ALPHA);
#undef TAKES
  if (plan->uses_blend_constant) {
    /* As for a target of [0, 1]; the page's WebGPU takes no NaN either. */
    for (uint32_t i = 0; i < 4; i++) {
      plan->blend_constant[i] = clamp_to_unit(blend->constant[alpha ? 3 : i]);
    }
  }
  plan->key.blend_color = blend_key(&blend->color, true, target_has_alpha);
  plan->key.blend_alpha = blend_key(&blend->alpha, false, target_has_alpha);
  return true;
}

static bool plan_target(Guest_Draw *g, const Gpu_Command_Draw *record, Plan *plan) {
  if (record->width > MAX_TARGET_SIZE || record->height > MAX_TARGET_SIZE) {
    return refuse(g, REASON_TARGET, "target larger than WebGPU promises",
                  record->width > record->height ? record->width : record->height);
  }
  for (uint32_t i = 0; i < sizeof k_target_formats / sizeof k_target_formats[0]; i++) {
    if (k_target_formats[i].maxwell != record->format) continue;
    plan->format = k_target_formats[i].format;
    plan->key.target_format = (uint8_t)plan->format;
    plan->key.color_mask = (uint8_t)(record->color_mask & k_target_formats[i].channels);
    return plan_blend(g, record, (k_target_formats[i].channels & GPU_CLEAR_ALPHA) != 0, plan);
  }
  return refuse(g, REASON_TARGET, "target format", record->format);
}

static bool is_fan(const Gpu_Command_Draw *record) {
  return record->topology == MAXWELL_TOPOLOGY_TRIANGLE_FAN;
}

static bool plan_topology(Guest_Draw *g, const Gpu_Command_Draw *record, Plan *plan) {
  switch (record->topology) {
    case MAXWELL_TOPOLOGY_POINTS: plan->key.topology = WGPUPrimitiveTopology_PointList; break;
    case MAXWELL_TOPOLOGY_LINES: plan->key.topology = WGPUPrimitiveTopology_LineList; break;
    case MAXWELL_TOPOLOGY_LINE_STRIP: plan->key.topology = WGPUPrimitiveTopology_LineStrip; break;
    case MAXWELL_TOPOLOGY_TRIANGLES:
    case MAXWELL_TOPOLOGY_TRIANGLE_FAN: /* WebGPU has none: bind_indices makes a list of it */
      plan->key.topology = WGPUPrimitiveTopology_TriangleList;
      break;
    case MAXWELL_TOPOLOGY_TRIANGLE_STRIP:
      plan->key.topology = WGPUPrimitiveTopology_TriangleStrip;
      break;
    default: return refuse(g, REASON_TOPOLOGY, "topology", record->topology);
  }
  plan->key.cull = (uint8_t)record->cull;
  plan->key.front_is_clockwise = record->cull != GPU_DRAW_CULL_NONE && record->front_is_clockwise;
  return true;
}

static bool tests_depth(const Gpu_Command_Draw *record) {
  return record->depth.compare != GPU_DRAW_COMPARE_NONE;
}
static bool writes_depth(const Gpu_Command_Draw *record) {
  return tests_depth(record) && record->depth.write != 0;
}

/* From clip space to depths, as z' of [0, w] and a range that is in order.
 * WebGPU always clips to that z', so what the guest does not clip is moved to
 * its middle. False: these are not the depths the guest would have. */
static bool plan_depth_range(const Gpu_Command_Draw *record, Plan *plan) {
  const float scale = record->viewport_scale[2], offset = record->viewport_offset[2];
  Shader_Environment *out = &plan->environment;
  plan->depth_range[1] = 1.0f;
  float first = offset;
  switch (record->depth_clip) {
    case GPU_DRAW_CLIP_ZERO_TO_ONE: out->scale[2] = 1.0f; break;
    case GPU_DRAW_CLIP_MINUS_ONE_TO_ONE:
      out->scale[2] = out->offset[2] = 0.5f;
      first = offset - scale;
      break;
    default: out->offset[2] = 0.5f; return false;
  }
  const float last = offset + scale;
  const float lowest = first < last ? first : last, highest = first < last ? last : first;
  if (!(lowest >= -DEPTH_ROUNDING && highest <= 1.0f + DEPTH_ROUNDING)) return false;
  plan->depth_range[0] = clamp_to_unit(lowest);
  plan->depth_range[1] = clamp_to_unit(highest);
  if (first > last) { /* WebGPU has no reversed range: z' = w - z' */
    out->scale[2] = -out->scale[2];
    out->offset[2] = 1.0f - out->offset[2];
  }
  return true;
}

/* The viewport, for a WebGPU viewport that is the whole target: from clip
 * space to pixels as the registers have it, and from there back. */
static bool plan_viewport(Guest_Draw *g, const Gpu_Command_Draw *record, Plan *plan) {
  const float *scale = record->viewport_scale;
  const float *offset = record->viewport_offset;
  const float width = (float)record->width;
  const float height = (float)record->height;
  Shader_Environment *out = &plan->environment;
  out->scale[0] = 2.0f * scale[0] / width;
  out->offset[0] = 2.0f * offset[0] / width - 1.0f;
  out->scale[1] = -2.0f * scale[1] / height; /* WebGPU's y goes up, rows go down */
  out->offset[1] = 1.0f - 2.0f * offset[1] / height;
  out->scale[3] = 1.0f;
  if (record->depth_clip > GPU_DRAW_CLIP_MINUS_ONE_TO_ONE) {
    return refuse(g, REASON_RECORD, "clip mode", record->depth_clip);
  }
  if (plan_depth_range(record, plan)) return true;
  if (tests_depth(record)) {
    return refuse(g, REASON_DEPTH_TEST, "a depth test with a range that WebGPU does not take",
                  record->depth_clip);
  }
  if (plan->programs[GPU_DRAW_STAGE_FRAGMENT]->reads_depth) {
    return refuse(g, REASON_DEPTH, "the fragment program reads a depth that is not WebGPU's",
                  record->depth_clip);
  }
  return true;
}

static bool plan_programs(Guest_Draw *g, const Gpu_Command_Draw *record, const Plan *plan) {
  const Program *fragment = plan->programs[GPU_DRAW_STAGE_FRAGMENT];
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (fragment->interpolation[i] == SHADER_INTERPOLATION_FLAT && record->flat_takes_last &&
        record->topology != MAXWELL_TOPOLOGY_POINTS) {
      return refuse(g, REASON_FLAT, "a flat input that is the last vertex's", i);
    }
  }
  if (plan->programs[GPU_DRAW_STAGE_VERTEX]->reads_vertex_index &&
      record->vertex_number_offset != 0) {
    return refuse(g, REASON_VERTEX_NUMBER, "vertex numbers with an offset",
                  (uint32_t)record->vertex_number_offset);
  }
  return true;
}

/* How much of a buffer is bound: what the program can read, so that the
 * shader does not depend on more than that. If a register picks the offset,
 * that is all there is, rounded so that sizes repeat. */
static uint32_t bound_bytes(uint32_t needed, uint32_t size) {
  if (needed < SHADER_CONSTANT_BUFFER_MAX_BYTES) return align_up(needed, UNIFORM_VECTOR);
  uint32_t bytes = UNIFORM_ALIGNMENT;
  while (bytes < size && bytes < SHADER_CONSTANT_BUFFER_MAX_BYTES) bytes *= 2u;
  return bytes;
}

static bool plan_constants(Guest_Draw *g, const Parts *parts, Plan *plan) {
  uint32_t used = 1; /* the environment */
  for (uint32_t i = 0; i < parts->record->constant_count; i++) {
    const Gpu_Draw_Constant *constant = &parts->constants[i];
    if (constant->stage >= STAGES || constant->slot >= SHADER_CONSTANT_BUFFER_COUNT) {
      return refuse(g, REASON_RECORD, "constant buffer slot", constant->slot);
    }
    const Program *program = plan->programs[constant->stage];
    /* Without memory: not bound, which reads as 0. */
    if (!(program->constant_buffers >> constant->slot & 1u) || constant->memory.range_count == 0) {
      continue;
    }
    uint32_t *bytes = &plan->key.constant_bytes[constant->stage][constant->slot];
    if (*bytes == 0) used++;
    *bytes = bound_bytes(program->constant_bytes[constant->slot], constant->memory.size);
    plan->constants[constant->stage][constant->slot] = &constant->memory;
  }
  if (used <= MAX_UNIFORM_BUFFERS) return true;
  return refuse(g, REASON_CONSTANTS, "more constant buffers than WebGPU promises", used);
}

typedef struct Vertex_Format {
  uint32_t size, type; /* the register's */
  WGPUVertexFormat format;
  uint8_t bytes, alignment;
} Vertex_Format;

#define FORMATS(size, bytes, alignment, name)                                                     \
  {size, MAXWELL_ATTRIBUTE_TYPE_SNORM, WGPUVertexFormat_Snorm##name, bytes, alignment},           \
      {size, MAXWELL_ATTRIBUTE_TYPE_UNORM, WGPUVertexFormat_Unorm##name, bytes, alignment},       \
      {size, MAXWELL_ATTRIBUTE_TYPE_SINT, WGPUVertexFormat_Sint##name, bytes, alignment},         \
      {size, MAXWELL_ATTRIBUTE_TYPE_UINT, WGPUVertexFormat_Uint##name, bytes, alignment}
#define FORMATS_32(size, bytes, name)                                                             \
  {size, MAXWELL_ATTRIBUTE_TYPE_SINT, WGPUVertexFormat_Sint##name, bytes, 4},                     \
      {size, MAXWELL_ATTRIBUTE_TYPE_UINT, WGPUVertexFormat_Uint##name, bytes, 4},                 \
      {size, MAXWELL_ATTRIBUTE_TYPE_FLOAT, WGPUVertexFormat_Float##name, bytes, 4}

static const Vertex_Format k_vertex_formats[] = {
    FORMATS_32(MAXWELL_ATTRIBUTE_SIZE_32_32_32_32, 16, 32x4),
    FORMATS_32(MAXWELL_ATTRIBUTE_SIZE_32_32_32, 12, 32x3),
    FORMATS_32(MAXWELL_ATTRIBUTE_SIZE_32_32, 8, 32x2),
    FORMATS_32(MAXWELL_ATTRIBUTE_SIZE_32, 4, 32),
    FORMATS(MAXWELL_ATTRIBUTE_SIZE_16_16_16_16, 8, 4, 16x4),
    FORMATS(MAXWELL_ATTRIBUTE_SIZE_16_16, 4, 4, 16x2),
    FORMATS(MAXWELL_ATTRIBUTE_SIZE_8_8_8_8, 4, 4, 8x4),
    {MAXWELL_ATTRIBUTE_SIZE_16_16_16_16, MAXWELL_ATTRIBUTE_TYPE_FLOAT, WGPUVertexFormat_Float16x4,
     8, 4},
    {MAXWELL_ATTRIBUTE_SIZE_16_16, MAXWELL_ATTRIBUTE_TYPE_FLOAT, WGPUVertexFormat_Float16x2, 4, 4},
};

static const Vertex_Format *vertex_format(uint32_t value) {
  static const Vertex_Format k_swapped = {MAXWELL_ATTRIBUTE_SIZE_8_8_8_8,
                                          MAXWELL_ATTRIBUTE_TYPE_UNORM,
                                          WGPUVertexFormat_Unorm8x4BGRA, 4, 4};
  const uint32_t size = value >> MAXWELL_ATTRIBUTE_SIZE_SHIFT & MAXWELL_ATTRIBUTE_SIZE_MASK;
  const uint32_t type = value >> MAXWELL_ATTRIBUTE_TYPE_SHIFT & MAXWELL_ATTRIBUTE_TYPE_MASK;
  if (value & MAXWELL_ATTRIBUTE_SWAP_RED_BLUE) {
    return size == k_swapped.size && type == k_swapped.type ? &k_swapped : NULL;
  }
  for (uint32_t i = 0; i < sizeof k_vertex_formats / sizeof k_vertex_formats[0]; i++) {
    if (k_vertex_formats[i].size == size && k_vertex_formats[i].type == type) {
      return &k_vertex_formats[i];
    }
  }
  return NULL;
}

/* The vertex buffer that a stream becomes; NOTHING if there are too many. */
static uint32_t buffer_of_stream(const Parts *parts, uint32_t index, Plan *plan) {
  for (uint32_t i = 0; i < plan->key.buffer_count; i++) {
    if (plan->streams[i]->index == index) return i;
  }
  if (plan->key.buffer_count == MAX_VERTEX_BUFFERS) return NOTHING;
  for (uint32_t i = 0; i < parts->record->stream_count; i++) {
    if (parts->streams[i].index != index) continue;
    plan->streams[plan->key.buffer_count] = &parts->streams[i];
    return plan->key.buffer_count++;
  }
  return NOTHING;
}

static uint8_t input_type(uint32_t value) {
  switch (value >> MAXWELL_ATTRIBUTE_TYPE_SHIFT & MAXWELL_ATTRIBUTE_TYPE_MASK) {
    case MAXWELL_ATTRIBUTE_TYPE_SINT: return WGSL_INPUT_SIGNED;
    case MAXWELL_ATTRIBUTE_TYPE_UINT: return WGSL_INPUT_UNSIGNED;
    default: return WGSL_INPUT_FLOAT;
  }
}

/* The attributes that the program reads. Those the record lacks read as
 * (0, 0, 0, 1), which is the shader's business. */
static bool plan_attributes(Guest_Draw *g, const Parts *parts, Plan *plan) {
  const uint32_t wanted = plan->programs[GPU_DRAW_STAGE_VERTEX]->inputs;
  uint32_t values[SHADER_GENERIC_COUNT];
  for (uint32_t i = 0; i < parts->record->attribute_count; i++) {
    const Gpu_Draw_Attribute *attribute = &parts->attributes[i];
    if (attribute->index >= SHADER_GENERIC_COUNT) {
      return refuse(g, REASON_RECORD, "attribute number", attribute->index);
    }
    if (!(wanted >> attribute->index & 1u)) continue;
    plan->key.inputs |= 1u << attribute->index;
    values[attribute->index] = attribute->value;
  }
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (!(plan->key.inputs >> i & 1u)) continue;
    const uint32_t value = values[i];
    const Vertex_Format *format = vertex_format(value);
    if (!format) return refuse(g, REASON_ATTRIBUTE, "vertex attribute format", value);
    if (plan->key.attribute_count == WGSL_MAX_LOCATIONS) {
      return refuse(g, REASON_VERTEX_BUFFERS, "more attributes than WebGPU promises", i);
    }
    const uint32_t buffer = buffer_of_stream(parts, value & MAXWELL_ATTRIBUTE_STREAM_MASK, plan);
    if (buffer == NOTHING) {
      return refuse(g, REASON_VERTEX_BUFFERS, "more vertex streams than WebGPU promises", value);
    }
    const uint32_t offset =
        value >> MAXWELL_ATTRIBUTE_OFFSET_SHIFT & MAXWELL_ATTRIBUTE_OFFSET_MASK;
    const uint32_t end = offset + format->bytes;
    const uint32_t stride = plan->streams[buffer]->stride;
    if (offset % format->alignment != 0 || stride % WORD != 0 || stride > MAX_STRIDE ||
        end > (stride == 0 ? MAX_STRIDE : stride)) {
      return refuse(g, REASON_STRIDE, "vertex layout that WebGPU does not take", value);
    }
    plan->key.strides[buffer] = (uint16_t)stride;
    if (plan->reach[buffer] < end) plan->reach[buffer] = end;
    const uint32_t location = plan->key.attribute_count++;
    plan->key.input_types[location] = input_type(value);
    plan->key.attributes[location] = (Key_Attribute){
        .format = (uint8_t)format->format, .buffer = (uint8_t)buffer, .offset = (uint16_t)offset};
  }
  return true;
}

static uint32_t index_at(const uint8_t *bytes, uint32_t size) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < size; i++) value |= (uint32_t)bytes[i] << 8 * i;
  return value;
}

/* Reads up to INDEX_CHUNK indices; returns how many. Without an index buffer
 * they are the vertices' numbers in what is bound. */
static uint32_t read_indices(const Parts *parts, const Plan *plan, uint32_t first,
                             uint32_t out[INDEX_CHUNK]) {
  const Gpu_Command_Draw *record = parts->record;
  const uint32_t left = record->count - first;
  const uint32_t count = left < INDEX_CHUNK ? left : INDEX_CHUNK;
  if (record->index_bytes == 0) {
    const uint32_t start = (uint32_t)(plan->first_vertex - plan->base_vertex) + first;
    for (uint32_t i = 0; i < count; i++) out[i] = start + i;
    return count;
  }
  uint8_t bytes[INDEX_CHUNK * sizeof(uint32_t)];
  (void)gpu_ranges_read(parts->ranges + record->indices.first_range, record->indices.range_count,
                        (uint64_t)first * record->index_bytes, bytes,
                        (uint64_t)count * record->index_bytes);
  for (uint32_t i = 0; i < count; i++) {
    out[i] = index_at(bytes + (size_t)i * record->index_bytes, record->index_bytes);
  }
  return count;
}

/* Which vertices are drawn, and how wide the indices have to be. */
static bool plan_vertices(Guest_Draw *g, const Parts *parts, Plan *plan) {
  const Gpu_Command_Draw *record = parts->record;
  const uint32_t size = record->index_bytes;
  plan->count = is_fan(record) ? (uint64_t)(record->count - (TRIANGLE_VERTICES - 1)) * TRIANGLE_VERTICES
                               : record->count;
  if ((size != 0 || is_fan(record)) && plan->count * WORD > GUEST_DRAW_STREAM_BYTES) {
    return refuse(g, REASON_SIZE, "too many indices", record->count);
  }
  if (size == 0) {
    plan->first_vertex = record->first;
    plan->last_vertex = (uint64_t)record->first + record->count - 1u;
  } else {
    if (size != 1 && size != 2 && size != 4) {
      return refuse(g, REASON_RECORD, "index size", size);
    }
    uint32_t lowest = UINT32_MAX, highest = 0, indices[INDEX_CHUNK];
    for (uint32_t done = 0; done < record->count;) {
      const uint32_t count = read_indices(parts, plan, done, indices);
      for (uint32_t i = 0; i < count; i++) {
        if (indices[i] < lowest) lowest = indices[i];
        if (indices[i] > highest) highest = indices[i];
      }
      done += count;
    }
    /* WebGPU has no 8-bit indices, and in strips the highest number always
     * starts a new one; here it is a vertex like any other. */
    const bool strip = record->topology == MAXWELL_TOPOLOGY_LINE_STRIP ||
                       record->topology == MAXWELL_TOPOLOGY_TRIANGLE_STRIP;
    plan->index_bytes = size == 4 || (strip && highest == UINT16_MAX) ? 4 : 2;
    if (strip) plan->key.strip_index_bytes = (uint8_t)plan->index_bytes;
    const int64_t first = (int64_t)lowest + record->vertex_offset;
    if (first < 0 || (strip && highest == UINT32_MAX)) {
      return refuse(g, REASON_INDEX, "index outside the vertices", strip ? highest : lowest);
    }
    plan->first_vertex = (uint64_t)first;
    plan->last_vertex = (uint64_t)((int64_t)highest + record->vertex_offset);
  }
  /* WebGPU counts from the start of the buffer. A shader that asks for the
   * number has to get the guest's, so then everything before is uploaded. */
  const bool counts = plan->programs[GPU_DRAW_STAGE_VERTEX]->reads_vertex_index;
  plan->base_vertex = counts ? 0 : plan->first_vertex;
  if (plan->last_vertex > UINT32_MAX ||
      (int64_t)record->vertex_offset - (int64_t)plan->base_vertex < INT32_MIN) {
    return refuse(g, REASON_INDEX, "vertex number", (uint32_t)plan->last_vertex);
  }
  if (size != 0) {
    plan->index_offset = (int64_t)record->vertex_offset - (int64_t)plan->base_vertex;
  } else if (is_fan(record)) {
    plan->index_bytes = plan->last_vertex - plan->base_vertex > UINT16_MAX ? 4 : 2;
  }
  return true;
}

static uint64_t vertex_bytes(const Plan *plan, uint32_t buffer) {
  return (plan->last_vertex - plan->base_vertex) * plan->key.strides[buffer] + plan->reach[buffer];
}

/* An upper bound of what the draw takes of the stream buffer. */
static uint64_t stream_needed(const Plan *plan) {
  uint64_t bytes = 2u * UNIFORM_ALIGNMENT; /* the environment, and once more to align it */
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
      const uint32_t size = plan->key.constant_bytes[stage][i];
      if (size > 0) bytes += size + UNIFORM_ALIGNMENT;
    }
  }
  for (uint32_t i = 0; i < plan->key.buffer_count; i++) bytes += vertex_bytes(plan, i) + 2u * WORD;
  return bytes + plan->count * plan->index_bytes + 2u * WORD;
}

static bool make_plan(Guest_Draw *g, const Parts *parts, Plan *plan) {
  const Gpu_Command_Draw *record = parts->record;
  memset(plan, 0, sizeof *plan);
  if (!plan_target(g, record, plan) || !plan_topology(g, record, plan) ||
      !find_programs(g, parts, plan) || !plan_programs(g, record, plan) ||
      !plan_viewport(g, record, plan) || !plan_constants(g, parts, plan) ||
      !plan_attributes(g, parts, plan) || !plan_vertices(g, parts, plan)) {
    return false;
  }
  if (stream_needed(plan) <= GUEST_DRAW_STREAM_BYTES) return true;
  return refuse(g, REASON_SIZE, "more data than the stream buffer holds", record->count);
}

/* ------------------------------------------------------------------ */
/* Pipelines.                                                           */
/* ------------------------------------------------------------------ */

static void shape_of(const Plan *plan, uint32_t stage, Wgsl_Interface *out) {
  memset(out, 0, sizeof *out);
  memcpy(out->varyings, plan->programs[GPU_DRAW_STAGE_FRAGMENT]->interpolation,
         sizeof out->varyings);
  memcpy(out->constant_bytes, plan->key.constant_bytes[stage], sizeof out->constant_bytes);
  for (uint32_t i = 0; i < SHADER_TEXTURE_COUNT; i++) {
    const uint32_t key = plan->key.textures[stage][i];
    for (uint32_t k = 0; k < 4; k++) {
      out->textures[i].swizzle[k] = key >> k * KEY_SWIZZLE_BITS & KEY_SWIZZLE_MASK;
    }
    out->textures[i].lod_bias = (int32_t)key >> KEY_BIAS_SHIFT;
  }
  if (stage != GPU_DRAW_STAGE_VERTEX) return;
  out->inputs = plan->key.inputs;
  uint32_t location = 0;
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (out->inputs >> i & 1u) out->input_types[i] = plan->key.input_types[location++];
  }
}

static bool compile_program(Guest_Draw *g, const Plan *plan, uint32_t stage) {
  Program *program = plan->programs[stage];
  Wgsl_Interface shape;
  shape_of(plan, stage, &shape);
  if (program->module && memcmp(&shape, &program->shape, sizeof shape) == 0) return true;
  if (program->module) wgpuShaderModuleRelease(program->module);
  program->module = NULL;
  uint32_t bytes = 0;
  Error error = shader_decompile((Shader_Stage)stage, g->program_pool + program->pool_offset,
                                 program->bytes, g->translated);
  if (error_is_ok(error)) {
    error = wgsl_write(g->translated, &shape, g->text, WGSL_MAX_BYTES, &bytes);
  }
  if (!error_is_ok(error)) return refuse(g, REASON_SHADER_TEXT, error.message, stage);
  WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
  source.code = (WGPUStringView){.data = g->text, .length = bytes};
  WGPUShaderModuleDescriptor descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  descriptor.nextInChain = &source.chain;
  program->module = wgpuDeviceCreateShaderModule(g->device, &descriptor);
  program->shape = shape;
  g->counters.shaders++;
  return program->module != NULL;
}

static WGPUColorWriteMask write_mask(uint32_t channels) {
  return (channels & GPU_CLEAR_RED ? WGPUColorWriteMask_Red : WGPUColorWriteMask_None) |
         (channels & GPU_CLEAR_GREEN ? WGPUColorWriteMask_Green : WGPUColorWriteMask_None) |
         (channels & GPU_CLEAR_BLUE ? WGPUColorWriteMask_Blue : WGPUColorWriteMask_None) |
         (channels & GPU_CLEAR_ALPHA ? WGPUColorWriteMask_Alpha : WGPUColorWriteMask_None);
}

static WGPUBlendComponent blend_component(Key_Blend key) {
  static const WGPUBlendOperation k_operations[] = {
      [GPU_DRAW_BLEND_ADD] = WGPUBlendOperation_Add,
      [GPU_DRAW_BLEND_SUBTRACT] = WGPUBlendOperation_Subtract,
      [GPU_DRAW_BLEND_REVERSE_SUBTRACT] = WGPUBlendOperation_ReverseSubtract,
      [GPU_DRAW_BLEND_MINIMUM] = WGPUBlendOperation_Min,
      [GPU_DRAW_BLEND_MAXIMUM] = WGPUBlendOperation_Max,
  };
  return (WGPUBlendComponent){.operation = k_operations[key.operation],
                              .srcFactor = (WGPUBlendFactor)key.source,
                              .dstFactor = (WGPUBlendFactor)key.destination};
}

static WGPUDepthStencilState depth_state(uint32_t compare, bool write) {
  static const WGPUCompareFunction k_functions[] = {
      [GPU_DRAW_COMPARE_NONE] = WGPUCompareFunction_Always,
      [GPU_DRAW_COMPARE_NEVER] = WGPUCompareFunction_Never,
      [GPU_DRAW_COMPARE_LESS] = WGPUCompareFunction_Less,
      [GPU_DRAW_COMPARE_EQUAL] = WGPUCompareFunction_Equal,
      [GPU_DRAW_COMPARE_LESS_EQUAL] = WGPUCompareFunction_LessEqual,
      [GPU_DRAW_COMPARE_GREATER] = WGPUCompareFunction_Greater,
      [GPU_DRAW_COMPARE_NOT_EQUAL] = WGPUCompareFunction_NotEqual,
      [GPU_DRAW_COMPARE_GREATER_EQUAL] = WGPUCompareFunction_GreaterEqual,
      [GPU_DRAW_COMPARE_ALWAYS] = WGPUCompareFunction_Always,
  };
  WGPUDepthStencilState state = WGPU_DEPTH_STENCIL_STATE_INIT;
  state.format = DEPTH_FORMAT;
  state.depthCompare = k_functions[compare];
  state.depthWriteEnabled = write ? WGPUOptionalBool_True : WGPUOptionalBool_False;
  return state;
}

static WGPURenderPipeline create_pipeline(const Guest_Draw *g, const Plan *plan,
                                          WGPUPipelineLayout layout) {
  const WGPUVertexBufferLayout buffer_init = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
  const WGPUVertexAttribute attribute_init = WGPU_VERTEX_ATTRIBUTE_INIT;
  const Pipeline_Key *key = &plan->key;
  WGPUVertexBufferLayout buffers[MAX_VERTEX_BUFFERS];
  WGPUVertexAttribute attributes[WGSL_MAX_LOCATIONS];
  uint32_t used = 0;
  for (uint32_t i = 0; i < key->buffer_count; i++) {
    buffers[i] = buffer_init;
    buffers[i].stepMode = WGPUVertexStepMode_Vertex;
    buffers[i].arrayStride = key->strides[i];
    buffers[i].attributes = &attributes[used];
    const uint32_t before = used;
    for (uint32_t location = 0; location < key->attribute_count; location++) {
      const Key_Attribute *attribute = &key->attributes[location];
      if (attribute->buffer != i) continue;
      attributes[used] = attribute_init;
      attributes[used].format = (WGPUVertexFormat)attribute->format;
      attributes[used].offset = attribute->offset;
      attributes[used++].shaderLocation = location;
    }
    buffers[i].attributeCount = used - before;
  }
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = plan->format;
  target.writeMask = write_mask(key->color_mask);
  WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
  if (key->blend_color.operation != GPU_DRAW_BLEND_NONE) {
    blend.color = blend_component(key->blend_color);
    blend.alpha = blend_component(key->blend_alpha);
    target.blend = &blend;
  }
  WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
  fragment.module = plan->programs[GPU_DRAW_STAGE_FRAGMENT]->module;
  fragment.entryPoint = view_of("fragment");
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPURenderPipelineDescriptor descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  descriptor.layout = layout;
  descriptor.vertex.module = plan->programs[GPU_DRAW_STAGE_VERTEX]->module;
  descriptor.vertex.entryPoint = view_of("vertex");
  descriptor.vertex.bufferCount = key->buffer_count;
  descriptor.vertex.buffers = buffers;
  descriptor.primitive.topology = (WGPUPrimitiveTopology)key->topology;
  if (key->strip_index_bytes != 0) {
    descriptor.primitive.stripIndexFormat =
        key->strip_index_bytes == 2 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;
  }
  descriptor.primitive.frontFace = key->front_is_clockwise ? WGPUFrontFace_CW : WGPUFrontFace_CCW;
  descriptor.primitive.cullMode = key->cull == GPU_DRAW_CULL_FRONT  ? WGPUCullMode_Front
                                  : key->cull == GPU_DRAW_CULL_BACK ? WGPUCullMode_Back
                                                                    : WGPUCullMode_None;
  descriptor.fragment = &fragment;
  const WGPUDepthStencilState depth = depth_state(key->depth_compare, key->depth_write != 0);
  if (key->has_depth) descriptor.depthStencil = &depth;
  return wgpuDeviceCreateRenderPipeline(g->device, &descriptor);
}

/* Texture and sampler n of a stage have the bindings of wgsl.h. */
static WGPUBindGroupLayout create_texture_layout(const Guest_Draw *g, const Plan *plan) {
  const WGPUBindGroupLayoutEntry entry_init = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  WGPUBindGroupLayoutEntry entries[2u * GPU_DRAW_STAGE_COUNT * SHADER_TEXTURE_COUNT];
  uint32_t count = 0;
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    const WGPUShaderStage visibility =
        stage == GPU_DRAW_STAGE_VERTEX ? WGPUShaderStage_Vertex : WGPUShaderStage_Fragment;
    for (uint32_t i = 0; i < plan->programs[stage]->texture_count; i++) {
      WGPUBindGroupLayoutEntry *texture = &entries[count++];
      *texture = entry_init;
      texture->binding = WGSL_TEXTURE_BINDING(stage, i);
      texture->visibility = visibility;
      texture->texture.sampleType = WGPUTextureSampleType_Float;
      texture->texture.viewDimension = WGPUTextureViewDimension_2D;
      WGPUBindGroupLayoutEntry *sampler = &entries[count++];
      *sampler = entry_init;
      sampler->binding = WGSL_SAMPLER_BINDING(stage, i);
      sampler->visibility = visibility;
      sampler->sampler.type = WGPUSamplerBindingType_Filtering;
    }
  }
  if (count == 0) return NULL;
  WGPUBindGroupLayoutDescriptor descriptor = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  descriptor.entryCount = count;
  descriptor.entries = entries;
  return wgpuDeviceCreateBindGroupLayout(g->device, &descriptor);
}

static void fill_pipeline(Guest_Draw *g, const Plan *plan, Pipeline *out) {
  static const WGPUShaderStage k_stages[] = {WGPUShaderStage_Vertex, WGPUShaderStage_Fragment};
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    if (!compile_program(g, plan, stage)) return;
  }
  WGPUBindGroupLayout layouts[MAX_GROUPS] = {g->environment_layout};
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    layouts[1u + stage] = create_group(g, k_stages[stage], plan->key.constant_bytes[stage],
                                       SHADER_CONSTANT_BUFFER_COUNT, &out->constants[stage]);
  }
  WGPUPipelineLayoutDescriptor descriptor = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  _Static_assert(WGSL_TEXTURE_GROUP == GROUPS, "behind the constants");
  layouts[GROUPS] = out->textures = create_texture_layout(g, plan);
  descriptor.bindGroupLayoutCount = out->textures ? MAX_GROUPS : GROUPS;
  descriptor.bindGroupLayouts = layouts;
  WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(g->device, &descriptor);
  out->pipeline = create_pipeline(g, plan, layout);
  g->counters.pipelines++;
  wgpuPipelineLayoutRelease(layout);
  for (uint32_t stage = 0; stage < STAGES; stage++) wgpuBindGroupLayoutRelease(layouts[1u + stage]);
}

static uint32_t hash_key(const Pipeline_Key *key) {
  uint32_t words[sizeof *key / sizeof(uint32_t)];
  _Static_assert(sizeof words == sizeof *key, "a key is whole words");
  memcpy(words, key, sizeof words);
  uint32_t hash = 2166136261u; /* FNV-1a, by words */
  for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) hash = (hash ^ words[i]) * 16777619u;
  return hash ^ hash >> 16;
}

/* NULL if it cannot be made; logged once. */
static const Pipeline *find_pipeline(Guest_Draw *g, const Plan *plan) {
  const Pipeline *current = g->state.pipeline;
  if (current && memcmp(&current->key, &plan->key, sizeof plan->key) == 0) return current;
  if (g->pipeline_count == GUEST_DRAW_PIPELINE_CAPACITY) forget_pipelines(g);
  uint32_t slot = hash_key(&plan->key) % PIPELINE_SLOTS;
  while (g->pipelines[slot].used &&
         memcmp(&g->pipelines[slot].key, &plan->key, sizeof plan->key) != 0) {
    slot = (slot + 1u) % PIPELINE_SLOTS;
  }
  Pipeline *found = &g->pipelines[slot];
  if (!found->used) {
    found->used = true;
    found->key = plan->key;
    g->pipeline_count++;
    fill_pipeline(g, plan, found);
  }
  return found->pipeline ? found : NULL;
}

/* ------------------------------------------------------------------ */
/* The targets.                                                         */
/* ------------------------------------------------------------------ */

static bool is_target(const Target *target, uint32_t format, const Gpu_Surface *surface,
                      const Gpu_Range *ranges) {
  Gpu_Surface other = *surface;
  other.first_range = 0;
  return target->maxwell_format == format &&
         memcmp(&target->surface, &other, sizeof other) == 0 &&
         memcmp(target->ranges, ranges + surface->first_range,
                surface->range_count * sizeof *ranges) == 0;
}

/* Whether the draw can go into the open pass. One that does not test depth
 * takes any depth target, or none. */
static bool fits_open_pass(const Guest_Draw *g, const Parts *parts) {
  const Gpu_Command_Draw *record = parts->record;
  if (g->color.width != record->width || g->color.height != record->height ||
      !is_target(&g->color, record->format, &record->target, parts->ranges)) {
    return false;
  }
  return !tests_depth(record) ||
         (g->has_depth &&
          is_target(&g->depth, record->depth.format, &record->depth.surface, parts->ranges));
}

static bool touches(const Target *target, const Gpu_Range *ranges, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (ranges[i].guest_pa >= target->end ||
        (ranges[i].guest_pa < target->first &&
         target->first - ranges[i].guest_pa >= ranges[i].size)) {
      continue;
    }
    if (gpu_ranges_overlap(&ranges[i], 1, target->ranges, target->surface.range_count)) return true;
  }
  return false;
}

/* Either target of the open pass. */
static bool touches_target(const Guest_Draw *g, const Gpu_Range *ranges, uint32_t count) {
  return touches(&g->color, ranges, count) || (g->has_depth && touches(&g->depth, ranges, count));
}

/* Vertices, indices or constants that the open pass has drawn over. Programs
 * are left out: their window goes on past their end, over anything. */
static bool reads_target(const Guest_Draw *g, const Parts *parts) {
  const Gpu_Command_Draw *record = parts->record;
  if (touches_target(g, parts->ranges + record->indices.first_range, record->indices.range_count)) {
    return true;
  }
  for (uint32_t i = 0; i < record->constant_count; i++) {
    const Gpu_Memory *memory = &parts->constants[i].memory;
    if (touches_target(g, parts->ranges + memory->first_range, memory->range_count)) return true;
  }
  for (uint32_t i = 0; i < record->stream_count; i++) {
    const Gpu_Memory *memory = &parts->streams[i].memory;
    if (touches_target(g, parts->ranges + memory->first_range, memory->range_count)) return true;
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Textures.                                                            */
/* ------------------------------------------------------------------ */

typedef enum Texture_State {
  TEXTURE_READY = 0,
  TEXTURE_REFUSED,
  TEXTURE_STORE_FIRST, /* the open pass has to be over first */
} Texture_State;

static WGPUTextureFormat host_format(const Texture_Info *info) {
  static const struct {
    WGPUTextureFormat linear, srgb;
  } k_formats[TEXTURE_FORMAT_COUNT] = {
      [TEXTURE_FORMAT_R8_UNORM] = {WGPUTextureFormat_R8Unorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_R8_SNORM] = {WGPUTextureFormat_R8Snorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RG8_UNORM] = {WGPUTextureFormat_RG8Unorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RG8_SNORM] = {WGPUTextureFormat_RG8Snorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RGBA8_UNORM] = {WGPUTextureFormat_RGBA8Unorm,
                                      WGPUTextureFormat_RGBA8UnormSrgb},
      [TEXTURE_FORMAT_RGBA8_SNORM] = {WGPUTextureFormat_RGBA8Snorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RGB10A2_UNORM] = {WGPUTextureFormat_RGB10A2Unorm,
                                        WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RG11B10_FLOAT] = {WGPUTextureFormat_RG11B10Ufloat,
                                        WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RGB9E5_FLOAT] = {WGPUTextureFormat_RGB9E5Ufloat,
                                       WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_R16_FLOAT] = {WGPUTextureFormat_R16Float, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RG16_FLOAT] = {WGPUTextureFormat_RG16Float, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_RGBA16_FLOAT] = {WGPUTextureFormat_RGBA16Float, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC1_UNORM] = {WGPUTextureFormat_BC1RGBAUnorm,
                                    WGPUTextureFormat_BC1RGBAUnormSrgb},
      [TEXTURE_FORMAT_BC2_UNORM] = {WGPUTextureFormat_BC2RGBAUnorm,
                                    WGPUTextureFormat_BC2RGBAUnormSrgb},
      [TEXTURE_FORMAT_BC3_UNORM] = {WGPUTextureFormat_BC3RGBAUnorm,
                                    WGPUTextureFormat_BC3RGBAUnormSrgb},
      [TEXTURE_FORMAT_BC4_UNORM] = {WGPUTextureFormat_BC4RUnorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC4_SNORM] = {WGPUTextureFormat_BC4RSnorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC5_UNORM] = {WGPUTextureFormat_BC5RGUnorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC5_SNORM] = {WGPUTextureFormat_BC5RGSnorm, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC6H_FLOAT] = {WGPUTextureFormat_BC6HRGBFloat, WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC6H_UFLOAT] = {WGPUTextureFormat_BC6HRGBUfloat,
                                      WGPUTextureFormat_Undefined},
      [TEXTURE_FORMAT_BC7_UNORM] = {WGPUTextureFormat_BC7RGBAUnorm,
                                    WGPUTextureFormat_BC7RGBAUnormSrgb},
  };
  return info->is_srgb ? k_formats[info->format].srgb : k_formats[info->format].linear;
}

/* The texture's memory, from the first level the program can see to the last,
 * into texture_ranges. False: it is not all mapped. */
static bool find_texture_memory(Guest_Draw *g, const Texture_Info *info, uint32_t space,
                                uint32_t *out_count) {
  Texture_Level first, last;
  texture_level(info, info->first_level, &first);
  texture_level(info, info->first_level + info->level_count - 1u, &last);
  uint64_t end = last.offset + last.bytes;
  if (info->pitch != 0) end -= last.pitch - last.row_bytes; /* the last row's padding */
  const Error error =
      address_map_translate(&g->addresses, space, info->gpu_va + first.offset, end - first.offset,
                            g->texture_ranges, GPU_COMMAND_MAX_RANGES, out_count);
  if (error_is_ok(error)) return true;
  return refuse(g, REASON_TEXTURE_MEMORY,
                error.code == RESULT_NOT_CONTIGUOUS ? "texture in too many pieces"
                                                    : "texture outside mapped memory",
                (uint32_t)(info->gpu_va >> 8));
}

static uint64_t hash_memory(const Gpu_Range *ranges, uint32_t count) {
  uint64_t hash = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint8_t *host = NULL; /* the address map holds nothing but guest RAM */
    if (vmm_layout_physical_to_host(ranges[i].guest_pa, ranges[i].size, &host).code == RESULT_OK) {
      hash = texture_hash(hash, host, ranges[i].size);
    }
  }
  return hash;
}

/* The part of `count` ranges from `offset` on, in place. */
static void skip_ranges(Gpu_Range *ranges, uint32_t *count, uint64_t offset) {
  uint32_t skipped = 0;
  while (skipped < *count && offset >= ranges[skipped].size) offset -= ranges[skipped++].size;
  *count -= skipped;
  memmove(ranges, ranges + skipped, *count * sizeof *ranges);
  if (*count == 0) return;
  ranges[0].guest_pa += offset;
  ranges[0].size -= offset;
}

/* texture_ranges into the texture. Uses them up, and the window. */
static bool upload_texture(Guest_Draw *g, const Texture *texture, uint32_t range_count) {
  const Texture_Info *info = &texture->info;
  const uint32_t block = texture_format_block_size((Texture_Format)info->format);
  upload_window(g);
  uint64_t offset = 0;
  for (uint32_t i = 0; i < info->level_count; i++) {
    Texture_Level level;
    texture_level(info, info->first_level + i, &level);
    if (i > 0) skip_ranges(g->texture_ranges, &range_count, level.offset - offset);
    offset = level.offset;
    const Gpu_Surface surface = {
        .layout = info->pitch != 0 ? GPU_SURFACE_PITCH : GPU_SURFACE_BLOCK_LINEAR,
        .range_count = range_count,
        .pitch = (int32_t)level.pitch,
        .rows = level.rows,
        .block_height_log2 = level.block_height_log2,
    };
    const Gpu_Rect all = {0, 0, level.row_bytes, level.rows};
    Gpu_Surface_View view;
    if (!gpu_surface_open(&surface, g->texture_ranges, range_count, &view) ||
        !gpu_surface_contains(&view, &all)) {
      return false;
    }
    WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    to.texture = texture->texture;
    to.mipLevel = i;
    WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    layout.bytesPerRow = level.row_bytes;
    const uint32_t rows_at_once = WINDOW_BYTES / level.row_bytes;
    for (uint32_t y = 0; y < level.rows; y += rows_at_once) {
      const uint32_t left = level.rows - y;
      const uint32_t rows = left < rows_at_once ? left : rows_at_once;
      for (uint32_t row = 0; row < rows; row++) {
        gpu_surface_read(&view, 0, y + row, g->window + (size_t)row * level.row_bytes,
                         level.row_bytes);
      }
      to.origin.y = y * block;
      const WGPUExtent3D size = {.width = align_up(level.width, block),
                                 .height = rows * block,
                                 .depthOrArrayLayers = 1};
      wgpuQueueWriteTexture(g->queue, &to, g->window, (size_t)rows * level.row_bytes, &layout,
                            &size);
    }
  }
  g->counters.texture_uploads++;
  return true;
}

static uint64_t gpu_bytes_of(const Texture_Info *info) {
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < info->level_count; i++) {
    Texture_Level level;
    texture_level(info, info->first_level + i, &level);
    bytes += (uint64_t)level.row_bytes * level.rows;
  }
  return bytes;
}

static bool is_in_use(const Guest_Draw *g, const Texture *texture) {
  return texture->used == g->adding || (g->open && texture->pass == g->pass_number);
}

/* Room for one more texture of that size. */
static Texture_State make_texture_room(Guest_Draw *g, uint64_t bytes) {
  if (bytes > GUEST_DRAW_TEXTURE_BYTES) {
    (void)refuse(g, REASON_TEXTURE_MEMORY, "texture larger than the cache", (uint32_t)bytes);
    return TEXTURE_REFUSED;
  }
  while (g->texture_count == GUEST_DRAW_TEXTURE_CAPACITY ||
         g->counters.texture_bytes + bytes > GUEST_DRAW_TEXTURE_BYTES) {
    Texture *oldest = NULL;
    for (uint32_t i = 0; i < GUEST_DRAW_TEXTURE_CAPACITY; i++) {
      Texture *texture = &g->textures[i];
      if (texture->serial == 0 || is_in_use(g, texture)) continue;
      if (!oldest || texture->used < oldest->used) oldest = texture;
    }
    if (oldest) {
      forget_texture(g, oldest);
    } else if (g->open) {
      return TEXTURE_STORE_FIRST;
    } else {
      (void)refuse(g, REASON_TEXTURE_MEMORY, "textures of one draw larger than the cache",
                   (uint32_t)bytes);
      return TEXTURE_REFUSED;
    }
  }
  return TEXTURE_READY;
}

/* A texture that is not in the cache yet; without its pixels. */
static Texture_State add_texture(Guest_Draw *g, const Texture_Info *info, uint32_t space,
                                 Texture **out) {
  const WGPUTextureFormat format = host_format(info);
  Texture_Level level;
  texture_level(info, info->first_level, &level);
  const uint32_t block = texture_format_block_size((Texture_Format)info->format);
  if (block > 1 && (!g->has_bc || level.width % block != 0 || level.height % block != 0)) {
    (void)refuse(g, REASON_TEXTURE_DEVICE, "BC texture that this device does not take",
                 level.width << 16 | level.height);
    return TEXTURE_REFUSED;
  }
  const uint64_t bytes = gpu_bytes_of(info);
  const Texture_State room = make_texture_room(g, bytes);
  if (room != TEXTURE_READY) return room;
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  descriptor.size = (WGPUExtent3D){level.width, level.height, 1};
  descriptor.format = format;
  descriptor.mipLevelCount = info->level_count;
  WGPUTexture texture = wgpuDeviceCreateTexture(g->device, &descriptor);
  WGPUTextureView view = texture ? wgpuTextureCreateView(texture, NULL) : NULL;
  if (!view) {
    release_texture(&texture);
    (void)refuse(g, REASON_DEVICE, "WebGPU gave no texture", level.width);
    return TEXTURE_REFUSED;
  }
  uint32_t slot = 0;
  while (g->textures[slot].serial != 0) slot++;
  uint32_t *bucket = bucket_of(g, info);
  g->textures[slot] = (Texture){.info = *info,
                                .space = space,
                                .next = *bucket,
                                .serial = ++g->last_serial,
                                .texture = texture,
                                .view = view,
                                .gpu_bytes = bytes};
  *bucket = slot;
  g->texture_count++;
  g->counters.texture_bytes += bytes;
  *out = &g->textures[slot];
  return TEXTURE_READY;
}

static Texture *lookup_texture(const Guest_Draw *g, const Texture_Info *info, uint32_t space) {
  for (uint32_t i = *bucket_of(g, info); i != NOTHING; i = g->textures[i].next) {
    Texture *texture = &g->textures[i];
    if (texture->space == space && memcmp(&texture->info, info, sizeof *info) == 0) return texture;
  }
  return NULL;
}

static bool may_touch(const Target *target, const Texture *texture) {
  return texture->first < target->end && target->first < texture->end;
}

/* The WebGPU texture, with the pixels that are in guest memory now. */
static Texture_State find_texture(Guest_Draw *g, const Texture_Info *info, uint32_t space,
                                  Texture **out) {
  Texture *texture = lookup_texture(g, info, space);
  const bool is_checked = texture && texture->checked == g->epoch;
  if (is_checked &&
      !(g->open && (may_touch(&g->color, texture) ||
                    (g->has_depth && may_touch(&g->depth, texture))))) {
    *out = texture;
    return TEXTURE_READY;
  }
  uint32_t range_count = 0;
  if (!find_texture_memory(g, info, space, &range_count)) return TEXTURE_REFUSED;
  if (g->open && touches_target(g, g->texture_ranges, range_count)) return TEXTURE_STORE_FIRST;
  if (!is_checked) {
    const bool is_new = texture == NULL;
    if (is_new) {
      const Texture_State added = add_texture(g, info, space, &texture);
      if (added != TEXTURE_READY) return added;
    }
    /* First the hash, then the pixels: what changes in between is noticed. */
    const uint64_t hash = hash_memory(g->texture_ranges, range_count);
    g->counters.texture_checks++;
    const bool has_changed = is_new || texture->hash != hash;
    if (has_changed && g->open && texture->pass == g->pass_number) return TEXTURE_STORE_FIRST;
    texture->hash = hash;
    texture->first = UINT64_MAX;
    texture->end = 0;
    for (uint32_t i = 0; i < range_count; i++) {
      const Gpu_Range *range = &g->texture_ranges[i];
      const uint64_t end = range->guest_pa + range->size;
      if (range->guest_pa < texture->first) texture->first = range->guest_pa;
      if (end > texture->end) texture->end = end;
    }
    if (has_changed && !upload_texture(g, texture, range_count)) {
      forget_texture(g, texture);
      (void)refuse(g, REASON_TEXTURE_MEMORY, "texture outside its memory", info->width);
      return TEXTURE_REFUSED;
    }
    texture->checked = g->epoch;
  }
  *out = texture;
  return TEXTURE_READY;
}

static WGPUSampler create_sampler(const Guest_Draw *g, const Texture_Sampler *info) {
  static const WGPUAddressMode k_wraps[] = {
      [TEXTURE_WRAP_REPEAT] = WGPUAddressMode_Repeat,
      [TEXTURE_WRAP_MIRRORED_REPEAT] = WGPUAddressMode_MirrorRepeat,
      [TEXTURE_WRAP_CLAMP_TO_EDGE] = WGPUAddressMode_ClampToEdge,
  };
  WGPUSamplerDescriptor descriptor = WGPU_SAMPLER_DESCRIPTOR_INIT;
  descriptor.addressModeU = k_wraps[info->wrap_u];
  descriptor.addressModeV = k_wraps[info->wrap_v];
  descriptor.magFilter = info->magnify_linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
  descriptor.minFilter = info->minify_linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
  descriptor.mipmapFilter =
      info->levels_linear ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
  descriptor.lodMinClamp = (float)info->lod_minimum / LOD_UNITS;
  descriptor.lodMaxClamp = (float)info->lod_maximum / LOD_UNITS;
  if (!info->has_levels) {
    /* Above 0, so that small pictures still take the filter for them. */
    descriptor.lodMinClamp = 0.0f;
    descriptor.lodMaxClamp = 0.25f;
  }
  const bool all_linear = info->magnify_linear && info->minify_linear && info->levels_linear;
  descriptor.maxAnisotropy = all_linear ? info->max_anisotropy : 1; /* WebGPU's condition */
  return wgpuDeviceCreateSampler(g->device, &descriptor);
}

static const Sampler *find_sampler(Guest_Draw *g, const Texture_Sampler *info) {
  for (uint32_t i = 0; i < g->sampler_count; i++) {
    if (memcmp(&g->samplers[i].info, info, sizeof *info) == 0) return &g->samplers[i];
  }
  if (g->sampler_count == GUEST_DRAW_SAMPLER_CAPACITY) return NULL;
  WGPUSampler sampler = create_sampler(g, info);
  if (!sampler) return NULL;
  g->samplers[g->sampler_count] = (Sampler){*info, ++g->last_serial, sampler};
  return &g->samplers[g->sampler_count++];
}

/* An entry of a pool. */
static Texture_State read_descriptor(Guest_Draw *g, const Gpu_Draw_Textures *textures,
                                     uint64_t pool, uint32_t index, uint32_t last,
                                     uint32_t out[TEXTURE_DESCRIPTOR_WORDS]) {
  const uint32_t bytes = TEXTURE_DESCRIPTOR_WORDS * WORD;
  Gpu_Range ranges[2];
  uint32_t count = 0;
  if (index > last ||
      !error_is_ok(address_map_translate(&g->addresses, textures->space,
                                         pool + (uint64_t)index * bytes, bytes, ranges, 2,
                                         &count))) {
    (void)refuse(g, REASON_HANDLE, "texture handle outside its pool", index);
    return TEXTURE_REFUSED;
  }
  if (g->open && touches_target(g, ranges, count)) return TEXTURE_STORE_FIRST;
  (void)gpu_ranges_read(ranges, count, 0, out, bytes);
  return TEXTURE_READY;
}

static Texture_State plan_texture(Guest_Draw *g, const Parts *parts, Plan *plan, uint32_t stage,
                                  uint32_t number, const Gpu_Memory *handles) {
  const Gpu_Draw_Textures *textures = &parts->record->textures;
  const uint32_t offset = plan->programs[stage]->textures[number];
  uint32_t handle = 0;
  if (!handles || (uint64_t)offset + sizeof handle > handles->size) {
    (void)refuse(g, REASON_HANDLE, "texture handle outside its constant buffer", offset);
    return TEXTURE_REFUSED;
  }
  (void)gpu_ranges_read(parts->ranges + handles->first_range, handles->range_count, offset,
                        &handle, sizeof handle);
  const uint32_t header_index = handle & TEXTURE_HANDLE_HEADER_MASK;
  const uint32_t sampler_index =
      textures->sampler_is_header ? header_index : handle >> TEXTURE_HANDLE_SAMPLER_SHIFT;
  uint32_t words[TEXTURE_DESCRIPTOR_WORDS];
  uint32_t failed = 0;
  Texture_State state = read_descriptor(g, textures, textures->header_pool, header_index,
                                        textures->header_last, words);
  if (state != TEXTURE_READY) return state;
  Texture_Info info;
  Error error = texture_decode_header(words, &info, &failed);
  if (!error_is_ok(error)) {
    (void)refuse(g, REASON_TEXTURE, error.message, failed);
    return TEXTURE_REFUSED;
  }
  state = read_descriptor(g, textures, textures->sampler_pool, sampler_index,
                          textures->sampler_last, words);
  if (state != TEXTURE_READY) return state;
  Texture_Sampler sampler;
  error = texture_decode_sampler(words, &sampler, &failed);
  if (error_is_ok(error) && info.is_srgb && !sampler.converts_srgb) {
    error = ERR(RESULT_NOT_IMPLEMENTED, "sRGB texture read as it is stored");
  }
  if (!error_is_ok(error)) {
    (void)refuse(g, REASON_SAMPLER, error.message, failed);
    return TEXTURE_REFUSED;
  }

  /* What WebGPU has no words for goes into the shader. */
  uint32_t key = (uint32_t)(info.lod_bias + sampler.lod_bias) << KEY_BIAS_SHIFT;
  for (uint32_t i = 0; i < 4; i++) key |= (uint32_t)info.swizzle[i] << i * KEY_SWIZZLE_BITS;
  plan->key.textures[stage][number] = key;
  memset(info.swizzle, 0, sizeof info.swizzle);
  info.lod_bias = sampler.lod_bias = 0;
  sampler.converts_srgb = 0;

  plan->samplers[stage][number] = find_sampler(g, &sampler);
  if (!plan->samplers[stage][number]) {
    (void)refuse(g, REASON_DEVICE, "WebGPU gave no sampler", g->sampler_count);
    return TEXTURE_REFUSED;
  }
  state = find_texture(g, &info, textures->space, &plan->textures[stage][number]);
  if (state == TEXTURE_READY) plan->textures[stage][number]->used = g->adding;
  return state;
}

static Texture_State plan_textures(Guest_Draw *g, const Parts *parts, Plan *plan) {
  const Gpu_Command_Draw *record = parts->record;
  g->adding++;
  /* While no draw holds one: there is room for all that this one needs. */
  if (g->sampler_count + 2u * SHADER_TEXTURE_COUNT > GUEST_DRAW_SAMPLER_CAPACITY) {
    forget_texture_groups(g);
    forget_samplers(g);
  }
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    if (plan->programs[stage]->texture_count == 0) continue;
    const Gpu_Memory *handles = NULL;
    for (uint32_t i = 0; i < record->constant_count; i++) {
      const Gpu_Draw_Constant *constant = &parts->constants[i];
      if (constant->stage == stage && constant->slot == record->textures.constant_slot) {
        handles = &constant->memory;
      }
    }
    for (uint32_t i = 0; i < plan->programs[stage]->texture_count; i++) {
      const Texture_State state = plan_texture(g, parts, plan, stage, i, handles);
      if (state != TEXTURE_READY) return state;
    }
  }
  return TEXTURE_READY;
}

/* The bind group of the draw's textures, made anew if it is not the one kept
 * in its slot. NULL if WebGPU gives none. */
static const Texture_Group *find_texture_group(Guest_Draw *g, const Plan *plan,
                                               const Pipeline *pipeline) {
  Texture_Group_Key key;
  memset(&key, 0, sizeof key);
  const WGPUBindGroupEntry entry_init = WGPU_BIND_GROUP_ENTRY_INIT;
  WGPUBindGroupEntry entries[2u * GPU_DRAW_STAGE_COUNT * SHADER_TEXTURE_COUNT];
  uint32_t count = 0;
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    key.counts[stage] = plan->programs[stage]->texture_count;
    for (uint32_t i = 0; i < key.counts[stage]; i++) {
      const Texture *texture = plan->textures[stage][i];
      const Sampler *sampler = plan->samplers[stage][i];
      key.serials[stage][i][0] = texture->serial;
      key.serials[stage][i][1] = sampler->serial;
      entries[count] = entry_init;
      entries[count].binding = WGSL_TEXTURE_BINDING(stage, i);
      entries[count++].textureView = texture->view;
      entries[count] = entry_init;
      entries[count].binding = WGSL_SAMPLER_BINDING(stage, i);
      entries[count++].sampler = sampler->sampler;
    }
  }
  Texture_Group *slot =
      &g->texture_groups[texture_hash(0, (const uint8_t *)&key, sizeof key) % TEXTURE_GROUP_SLOTS];
  if (slot->serial != 0 && memcmp(&slot->key, &key, sizeof key) == 0) return slot;
  if (slot->group) wgpuBindGroupRelease(slot->group); /* a pass that uses it keeps it */
  WGPUBindGroupDescriptor descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  descriptor.layout = pipeline->textures;
  descriptor.entryCount = count;
  descriptor.entries = entries;
  *slot = (Texture_Group){.key = key, .serial = ++g->last_serial};
  slot->group = wgpuDeviceCreateBindGroup(g->device, &descriptor);
  if (slot->group) return slot;
  slot->serial = 0;
  return NULL;
}

/* Every texture that has some of these ranges is looked at again. */
static void distrust_textures(Guest_Draw *g, const Gpu_Range *ranges, uint32_t count) {
  uint32_t left = g->texture_count;
  for (uint32_t i = 0; left > 0; i++) {
    Texture *texture = &g->textures[i];
    if (texture->serial == 0) continue;
    left--;
    for (uint32_t k = 0; k < count && texture->checked == g->epoch; k++) {
      if (ranges[k].guest_pa < texture->end &&
          (ranges[k].guest_pa >= texture->first ||
           texture->first - ranges[k].guest_pa < ranges[k].size)) {
        texture->checked = 0;
      }
    }
  }
}

/* The target in guest memory, for the pixels that the color target has: a
 * depth target can be larger. False if it does not lie in its memory. */
static bool find_target(Target *target, uint32_t format, const Gpu_Surface *surface,
                        const Parts *parts) {
  const Gpu_Command_Draw *record = parts->record;
  const Gpu_Rect all = {0, 0, record->width * PIXEL_BYTES, record->height};
  target->maxwell_format = format;
  target->surface = *surface;
  target->surface.first_range = 0;
  memcpy(target->ranges, parts->ranges + surface->first_range,
         surface->range_count * sizeof *target->ranges);
  if (!gpu_surface_open(&target->surface, target->ranges, surface->range_count, &target->view) ||
      !gpu_surface_contains(&target->view, &all) ||
      !gpu_surface_rows_are_apart(&target->view, &all)) {
    return false;
  }
  target->first = UINT64_MAX;
  target->end = 0;
  for (uint32_t i = 0; i < surface->range_count; i++) {
    const Gpu_Range *range = &target->ranges[i]; /* in guest RAM: it cannot wrap */
    if (range->guest_pa < target->first) target->first = range->guest_pa;
    const uint64_t end = range->guest_pa + range->size;
    if (end > target->end) target->end = end;
  }
  return true;
}

/* The targets of the pass that this draw will start. False: it is skipped. */
static bool find_targets(Guest_Draw *g, const Parts *parts) {
  const Gpu_Command_Draw *record = parts->record;
  g->has_depth = false;
  if (!find_target(&g->color, record->format, &record->target, parts)) {
    return refuse(g, REASON_TARGET, "target outside its memory", record->width);
  }
  if (record->depth.format == 0) return true;
  const char *problem = NULL;
  if (record->depth.format != MAXWELL_DEPTH_D32_FLOAT) {
    problem = "depth target format";
  } else if (!find_target(&g->depth, record->depth.format, &record->depth.surface, parts)) {
    problem = "depth target outside its memory";
  } else if (touches(&g->color, g->depth.ranges, g->depth.surface.range_count)) {
    problem = "color and depth target in the same memory";
  }
  g->has_depth = problem == NULL;
  return !problem || !tests_depth(record) ||
         refuse(g, REASON_DEPTH_TARGET, problem, record->depth.format);
}

static uint32_t readback_row(uint32_t width) {
  return align_up(width * PIXEL_BYTES, ROW_ALIGNMENT);
}

static WGPUTexture create_texture(const Guest_Draw *g, WGPUTextureFormat format,
                                  WGPUTextureUsage usage, uint32_t width, uint32_t height) {
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage = usage;
  descriptor.size = (WGPUExtent3D){.width = width, .height = height, .depthOrArrayLayers = 1};
  descriptor.format = format;
  return wgpuDeviceCreateTexture(g->device, &descriptor);
}

static bool has_shape(const Target *target, WGPUTextureFormat format, uint32_t width,
                      uint32_t height) {
  return target->texture && target->format == format && target->width == width &&
         target->height == height;
}

static bool create_target(const Guest_Draw *g, Target *target, WGPUTextureFormat format,
                          WGPUTextureUsage usage, uint32_t width, uint32_t height) {
  release_target(target);
  target->texture = create_texture(
      g, format, usage | WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc, width,
      height);
  target->readback = create_buffer(g, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst,
                                   (uint64_t)readback_row(width) * height);
  if (target->texture) target->texture_view = wgpuTextureCreateView(target->texture, NULL);
  target->format = format;
  target->width = width;
  target->height = height;
  return target->texture_view && target->readback;
}

/* Takes each pixel's depth from an ordinary texture, over the whole target. */
static const char k_depth_loader[] =
    "@group(0) @binding(0) var depths: texture_2d<f32>;\n"
    "@vertex fn vertex(@builtin(vertex_index) index: u32) -> @builtin(position) vec4<f32> {\n"
    "  let corner = vec2<f32>(f32(index & 1u), f32(index >> 1u));\n"
    "  return vec4<f32>(corner * 4.0 - 1.0, 0.0, 1.0);\n"
    "}\n"
    "@fragment fn fragment(@builtin(position) at: vec4<f32>) -> @builtin(frag_depth) f32 {\n"
    "  return textureLoad(depths, vec2<i32>(at.xy), 0).r;\n"
    "}\n";

static bool create_depth_loader(Guest_Draw *g) {
  if (g->depth_loader) return true;
  WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  entry.visibility = WGPUShaderStage_Fragment;
  entry.texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
  entry.texture.viewDimension = WGPUTextureViewDimension_2D;
  WGPUBindGroupLayoutDescriptor group = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  group.entryCount = 1;
  group.entries = &entry;
  if (!g->depth_upload_layout) {
    g->depth_upload_layout = wgpuDeviceCreateBindGroupLayout(g->device, &group);
  }
  WGPUPipelineLayoutDescriptor layout_descriptor = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  layout_descriptor.bindGroupLayoutCount = 1;
  layout_descriptor.bindGroupLayouts = &g->depth_upload_layout;
  WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
  source.code = view_of(k_depth_loader);
  WGPUShaderModuleDescriptor module_descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  module_descriptor.nextInChain = &source.chain;
  if (!g->depth_upload_layout) return false;
  WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(g->device, &layout_descriptor);
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(g->device, &module_descriptor);
  if (layout && module) {
    const WGPUDepthStencilState depth = depth_state(GPU_DRAW_COMPARE_ALWAYS, true);
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view_of("fragment");
    WGPURenderPipelineDescriptor descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    descriptor.layout = layout;
    descriptor.vertex.module = module;
    descriptor.vertex.entryPoint = view_of("vertex");
    descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    descriptor.depthStencil = &depth;
    descriptor.fragment = &fragment;
    g->depth_loader = wgpuDeviceCreateRenderPipeline(g->device, &descriptor);
  }
  if (module) wgpuShaderModuleRelease(module);
  if (layout) wgpuPipelineLayoutRelease(layout);
  return g->depth_loader != NULL;
}

/* The texture that depths are uploaded to, of the depth target's shape. */
static bool create_depth_upload(Guest_Draw *g) {
  if (g->depth_upload_group) wgpuBindGroupRelease(g->depth_upload_group);
  g->depth_upload_group = NULL;
  release_texture(&g->depth_upload);
  g->depth_upload = create_texture(g, WGPUTextureFormat_R32Float,
                                   WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst,
                                   g->depth.width, g->depth.height);
  WGPUTextureView view = g->depth_upload ? wgpuTextureCreateView(g->depth_upload, NULL) : NULL;
  if (!view) return false;
  WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
  entry.textureView = view;
  WGPUBindGroupDescriptor descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  descriptor.layout = g->depth_upload_layout;
  descriptor.entryCount = 1;
  descriptor.entries = &entry;
  g->depth_upload_group = wgpuDeviceCreateBindGroup(g->device, &descriptor);
  wgpuTextureViewRelease(view);
  return g->depth_upload_group != NULL;
}

static bool create_targets(Guest_Draw *g, WGPUTextureFormat format, uint32_t width,
                           uint32_t height) {
  if (!has_shape(&g->color, format, width, height) &&
      !create_target(g, &g->color, format, WGPUTextureUsage_CopyDst, width, height)) {
    return false;
  }
  if (!g->has_depth || has_shape(&g->depth, DEPTH_FORMAT, width, height)) return true;
  return create_depth_loader(g) &&
         create_target(g, &g->depth, DEPTH_FORMAT, WGPUTextureUsage_None, width, height) &&
         create_depth_upload(g);
}

/* Guest memory into a texture, as many rows at a time as the window holds:
 * nothing else is in it before the first draw. */
static void upload_target(Guest_Draw *g, Target *target, WGPUTexture texture) {
  const uint32_t row_bytes = target->width * PIXEL_BYTES;
  const uint32_t rows_at_once = WINDOW_BYTES / row_bytes;
  WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  to.texture = texture;
  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.bytesPerRow = row_bytes;
  for (uint32_t y = 0; y < target->height; y += rows_at_once) {
    const uint32_t left = target->height - y;
    const uint32_t rows = left < rows_at_once ? left : rows_at_once;
    for (uint32_t row = 0; row < rows; row++) {
      gpu_surface_read(&target->view, 0, y + row, g->window + (size_t)row * row_bytes, row_bytes);
    }
    to.origin.y = y;
    const WGPUExtent3D size = {.width = target->width, .height = rows, .depthOrArrayLayers = 1};
    wgpuQueueWriteTexture(g->queue, &to, g->window, (size_t)rows * row_bytes, &layout, &size);
  }
}

static WGPURenderPassDepthStencilAttachment depth_attachment(const Guest_Draw *g,
                                                             WGPULoadOp load) {
  WGPURenderPassDepthStencilAttachment depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
  depth.view = g->depth.texture_view;
  depth.depthLoadOp = load;
  depth.depthStoreOp = WGPUStoreOp_Store;
  depth.depthClearValue = 0.0f;
  return depth;
}

/* A pass of its own in front of the draws': what it draws with does not
 * depend on their color target. */
static bool load_depth(Guest_Draw *g) {
  upload_target(g, &g->depth, g->depth_upload);
  const WGPURenderPassDepthStencilAttachment depth = depth_attachment(g, WGPULoadOp_Clear);
  WGPURenderPassDescriptor descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  descriptor.depthStencilAttachment = &depth;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(g->encoder, &descriptor);
  if (!pass) return false;
  wgpuRenderPassEncoderSetPipeline(pass, g->depth_loader);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, g->depth_upload_group, 0, NULL);
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);
  wgpuRenderPassEncoderRelease(pass);
  g->counters.depth_loads++;
  return true;
}

static bool begin_pass(Guest_Draw *g) {
  g->encoder = wgpuDeviceCreateCommandEncoder(g->device, NULL);
  if (!g->encoder || (g->has_depth && !load_depth(g))) return false;
  WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  color.view = g->color.texture_view;
  color.loadOp = WGPULoadOp_Load;
  color.storeOp = WGPUStoreOp_Store;
  const WGPURenderPassDepthStencilAttachment depth = depth_attachment(g, WGPULoadOp_Load);
  WGPURenderPassDescriptor descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  descriptor.colorAttachmentCount = 1;
  descriptor.colorAttachments = &color;
  if (g->has_depth) descriptor.depthStencilAttachment = &depth;
  g->pass = wgpuCommandEncoderBeginRenderPass(g->encoder, &descriptor);
  return g->pass != NULL;
}

/* Starts a pass on what find_targets found. */
static bool open_pass(Guest_Draw *g, const Gpu_Command_Draw *record, WGPUTextureFormat format) {
  if (!create_targets(g, format, record->width, record->height)) {
    release_targets(g);
    return refuse(g, REASON_DEVICE, "WebGPU gave no texture", record->width);
  }
  upload_target(g, &g->color, g->color.texture);
  if (!begin_pass(g)) {
    release_pass(g);
    return refuse(g, REASON_DEVICE, "WebGPU gave no pass", 0);
  }
  memset(&g->state, 0, sizeof g->state);
  g->pass_number++;
  g->left = record->width;
  g->top = record->height;
  g->right = g->bottom = 0;
  g->depth_written = false;
  g->open = true;
  g->counters.loads++;
  return true;
}

/* ------------------------------------------------------------------ */
/* Drawing.                                                             */
/* ------------------------------------------------------------------ */

static bool same_slice(Slice a, Slice b) { return a.at == b.at && a.bytes == b.bytes; }

static void bind_group(Guest_Draw *g, uint32_t index, WGPUBindGroup group, bool is_new,
                       const uint32_t *offsets, uint32_t count) {
  uint32_t *told = g->state.offsets[index];
  if (!is_new && memcmp(told, offsets, count * sizeof *offsets) == 0) return;
  memcpy(told, offsets, count * sizeof *offsets);
  set_bind_group(g->pass, index, group, count, offsets);
}

static void bind_constants(Guest_Draw *g, const Parts *parts, const Plan *plan,
                           const Pipeline *pipeline) {
  const bool is_new = g->state.pipeline != pipeline;
  const bool is_first = g->state.pipeline == NULL;
  const uint32_t environment = stream_bytes(g, &plan->environment, sizeof plan->environment,
                                            UNIFORM_ALIGNMENT, &g->last_environment)
                                   .at;
  bind_group(g, 0, g->environment, is_first, &environment, 1);
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    uint32_t offsets[MAX_UNIFORM_BUFFERS];
    uint32_t count = 0;
    for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
      const uint32_t bytes = plan->key.constant_bytes[stage][i];
      if (bytes == 0) continue;
      offsets[count++] = stream_guest(g, parts->ranges, plan->constants[stage][i], 0, bytes,
                                      UNIFORM_ALIGNMENT, &g->last_constants[stage][i])
                             .at;
    }
    bind_group(g, 1u + stage, pipeline->constants[stage], is_new, offsets, count);
  }
}

static void bind_vertices(Guest_Draw *g, const Parts *parts, const Plan *plan) {
  for (uint32_t i = 0; i < plan->key.buffer_count; i++) {
    const Gpu_Draw_Stream *stream = plan->streams[i];
    const uint32_t bytes = align_up((uint32_t)vertex_bytes(plan, i), WORD);
    const Slice slice = stream_guest(g, parts->ranges, &stream->memory,
                                     plan->base_vertex * stream->stride, bytes, WORD,
                                     &g->last_vertices[i]);
    if (same_slice(slice, g->state.vertices[i])) continue;
    g->state.vertices[i] = slice;
    wgpuRenderPassEncoderSetVertexBuffer(g->pass, i, g->stream, slice.at, slice.bytes);
  }
}

/* A fan's corners so far: the first, which all triangles share, and the last. */
typedef struct Fan {
  uint32_t first, last;
} Fan;

/* The triangles that end in corners `start` and on. Each begins with the
 * corner that WebGPU takes flat inputs from: the first but for the shared one.
 * The order around it stays, and with it which side is the front. */
static uint32_t fan_triangles(Fan *fan, uint32_t start, const uint32_t *corners, uint32_t count,
                              uint32_t out[INDEX_CHUNK * TRIANGLE_VERTICES]) {
  uint32_t made = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (start + i == 0) fan->first = corners[i];
    if (start + i >= TRIANGLE_VERTICES - 1) {
      out[made++] = fan->last;
      out[made++] = corners[i];
      out[made++] = fan->first;
    }
    fan->last = corners[i];
  }
  return made;
}

static void stream_indices(Guest_Draw *g, const Plan *plan, const uint32_t *indices,
                           uint32_t count) {
  uint16_t narrow[INDEX_CHUNK * TRIANGLE_VERTICES];
  const uint8_t *from = (const uint8_t *)indices;
  if (plan->index_bytes == sizeof narrow[0]) {
    for (uint32_t i = 0; i < count; i++) narrow[i] = (uint16_t)indices[i];
    from = (const uint8_t *)narrow;
  }
  const uint32_t bytes = count * plan->index_bytes;
  for (uint32_t written = 0; written < bytes;) {
    uint32_t size = bytes - written;
    uint8_t *to = stream_room(g, &size);
    memcpy(to, from + written, size);
    written += size;
  }
}

static void bind_indices(Guest_Draw *g, const Parts *parts, const Plan *plan) {
  const uint32_t start = stream_begin(g, (uint32_t)plan->count * plan->index_bytes, WORD);
  Fan fan = {0};
  for (uint32_t done = 0; done < parts->record->count;) {
    uint32_t indices[INDEX_CHUNK], triangles[INDEX_CHUNK * TRIANGLE_VERTICES];
    const uint32_t count = read_indices(parts, plan, done, indices);
    if (is_fan(parts->record)) {
      stream_indices(g, plan, triangles, fan_triangles(&fan, done, indices, count, triangles));
    } else {
      stream_indices(g, plan, indices, count);
    }
    done += count;
  }
  const Slice slice = stream_end(g, start, &g->last_indices);
  if (same_slice(slice, g->state.indices) && g->state.index_bytes == plan->index_bytes) return;
  g->state.indices = slice;
  g->state.index_bytes = plan->index_bytes;
  wgpuRenderPassEncoderSetIndexBuffer(
      g->pass, g->stream, plan->index_bytes == 2 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32,
      slice.at, slice.bytes);
}

static void encode_draw(Guest_Draw *g, const Parts *parts, const Plan *plan,
                        const Pipeline *pipeline, const Texture_Group *textures) {
  const Gpu_Command_Draw *record = parts->record;
  bind_constants(g, parts, plan, pipeline);
  if (textures && textures->serial != g->state.texture_group) {
    g->state.texture_group = textures->serial;
    set_bind_group(g->pass, WGSL_TEXTURE_GROUP, textures->group, 0, NULL);
  }
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    for (uint32_t i = 0; i < plan->programs[stage]->texture_count; i++) {
      plan->textures[stage][i]->pass = g->pass_number;
    }
  }
  if (g->state.pipeline != pipeline) {
    wgpuRenderPassEncoderSetPipeline(g->pass, pipeline->pipeline);
    g->state.pipeline = pipeline;
  }
  const uint32_t scissor[4] = {record->scissor_x, record->scissor_y, record->scissor_width,
                               record->scissor_height};
  if (memcmp(scissor, g->state.scissor, sizeof scissor) != 0) {
    memcpy(g->state.scissor, scissor, sizeof scissor);
    wgpuRenderPassEncoderSetScissorRect(g->pass, scissor[0], scissor[1], scissor[2], scissor[3]);
  }
  if (!g->state.knows_depth_range ||
      memcmp(plan->depth_range, g->state.depth_range, sizeof plan->depth_range) != 0) {
    memcpy(g->state.depth_range, plan->depth_range, sizeof plan->depth_range);
    g->state.knows_depth_range = true;
    wgpuRenderPassEncoderSetViewport(g->pass, 0.0f, 0.0f, (float)record->width,
                                     (float)record->height, plan->depth_range[0],
                                     plan->depth_range[1]);
  }
  if (plan->uses_blend_constant &&
      (!g->state.knows_blend_constant ||
       memcmp(plan->blend_constant, g->state.blend_constant, sizeof plan->blend_constant) != 0)) {
    memcpy(g->state.blend_constant, plan->blend_constant, sizeof plan->blend_constant);
    g->state.knows_blend_constant = true;
    const WGPUColor constant = {plan->blend_constant[0], plan->blend_constant[1],
                                plan->blend_constant[2], plan->blend_constant[3]};
    wgpuRenderPassEncoderSetBlendConstant(g->pass, &constant);
  }
  bind_vertices(g, parts, plan);
  if (plan->index_bytes == 0) {
    wgpuRenderPassEncoderDraw(g->pass, record->count, 1,
                              (uint32_t)(plan->first_vertex - plan->base_vertex),
                              record->instance);
  } else {
    bind_indices(g, parts, plan);
    wgpuRenderPassEncoderDrawIndexed(
        g->pass, (uint32_t)plan->count, 1, 0, (int32_t)plan->index_offset, record->instance);
  }
  const uint32_t right = record->scissor_x + record->scissor_width;
  const uint32_t bottom = record->scissor_y + record->scissor_height;
  if (record->scissor_x < g->left) g->left = record->scissor_x;
  if (record->scissor_y < g->top) g->top = record->scissor_y;
  if (right > g->right) g->right = right;
  if (bottom > g->bottom) g->bottom = bottom;
  g->depth_written |= writes_depth(record);
}

static Guest_Draw_Result skipped(Guest_Draw *g) {
  g->counters.skipped++;
  return GUEST_DRAW_DONE;
}

Guest_Draw_Result guest_draw_add(Guest_Draw *g, const Gpu_Command_Draw *record) {
  if (g->store != STORE_NONE) return GUEST_DRAW_STORE_FIRST;
  Parts parts;
  if (!take_apart(record, &parts)) {
    (void)refuse(g, REASON_RECORD, "bad record", record->header.size);
    return skipped(g);
  }
  if (is_fan(record) && record->count < TRIANGLE_VERTICES) return skipped(g); /* nothing to see */
  if (g->open && (!fits_open_pass(g, &parts) || reads_target(g, &parts))) {
    return GUEST_DRAW_STORE_FIRST;
  }
  Plan plan;
  if (!make_plan(g, &parts, &plan)) return skipped(g);
  if (stream_needed(&plan) > GUEST_DRAW_STREAM_BYTES - g->cursor) {
    return GUEST_DRAW_STORE_FIRST;
  }
  if (!plan.programs[GPU_DRAW_STAGE_FRAGMENT]->has_color) plan.key.color_mask = 0;
  if (plan.key.color_mask == 0) { /* WebGPU blends no color that is not there */
    memset(&plan.key.blend_color, 0, sizeof plan.key.blend_color);
    memset(&plan.key.blend_alpha, 0, sizeof plan.key.blend_alpha);
  }
  if (plan.key.color_mask == 0 && !writes_depth(record)) return skipped(g); /* nothing to see */
  const Texture_State textures = plan_textures(g, &parts, &plan);
  if (textures == TEXTURE_STORE_FIRST) return GUEST_DRAW_STORE_FIRST;
  if (textures == TEXTURE_REFUSED) return skipped(g);
  if (!g->open && !find_targets(g, &parts)) return skipped(g);
  plan.key.has_depth = g->has_depth;
  if (g->has_depth) {
    plan.key.depth_compare = (uint8_t)record->depth.compare;
    plan.key.depth_write = writes_depth(record);
  }
  const Pipeline *pipeline = find_pipeline(g, &plan);
  if (!pipeline) return skipped(g);
  const Texture_Group *group =
      pipeline->textures ? find_texture_group(g, &plan, pipeline) : NULL;
  if ((pipeline->textures && !group) || (!g->open && !open_pass(g, record, plan.format))) {
    return skipped(g);
  }
  encode_draw(g, &parts, &plan, pipeline, group);
  g->counters.draws++;
  return GUEST_DRAW_DONE;
}

/* ------------------------------------------------------------------ */
/* Storing.                                                             */
/* ------------------------------------------------------------------ */

/* The ranges of memory that a record may write, and for a copy also those it
 * reads. `source_count`: how many of them it only reads. */
static const Gpu_Range *ranges_of(const Gpu_Command_Header *record, uint32_t *out_count,
                                  uint32_t *source_count) {
  *out_count = *source_count = 0;
  size_t fixed = 0;
  switch ((Gpu_Command_Type)record->type) {
    case GPU_COMMAND_WRITE: fixed = sizeof(Gpu_Command_Write); break;
    case GPU_COMMAND_COPY: fixed = sizeof(Gpu_Command_Copy); break;
    case GPU_COMMAND_CLEAR_COLOR: fixed = sizeof(Gpu_Command_Clear_Color); break;
    case GPU_COMMAND_CLEAR_DEPTH: fixed = sizeof(Gpu_Command_Clear_Depth); break;
    default: return NULL;
  }
  if (record->size < fixed) return NULL; /* the executor skips it */
  uint64_t count = (record->size - fixed) / sizeof(Gpu_Range);
  if (record->type == GPU_COMMAND_WRITE) { /* data follows the ranges */
    const Gpu_Command_Write *write = (const void *)record;
    if (write->destination.range_count < count) count = write->destination.range_count;
  }
  *out_count = (uint32_t)count;
  if (record->type == GPU_COMMAND_COPY) {
    const Gpu_Surface *destination = &((const Gpu_Command_Copy *)record)->destination;
    *source_count = destination->first_range < count ? destination->first_range : 0;
  }
  return (const void *)((const uint8_t *)record + fixed);
}

bool guest_draw_blocks(const Guest_Draw *g, const Gpu_Command_Header *record) {
  if (!g->open) return false;
  switch ((Gpu_Command_Type)record->type) {
    case GPU_COMMAND_SYNCPOINT:
    case GPU_COMMAND_SEMAPHORE:
    case GPU_COMMAND_BARRIER: return true;
    default: break; /* DRAW: guest_draw_add decides */
  }
  uint32_t count, source_count;
  const Gpu_Range *ranges = ranges_of(record, &count, &source_count);
  return ranges && touches_target(g, ranges, count);
}

void guest_draw_observe(Guest_Draw *g, const Gpu_Command_Header *record) {
  switch ((Gpu_Command_Type)record->type) {
    case GPU_COMMAND_MAP: {
      const Error error = address_map_apply(&g->addresses, (const void *)record);
      if (!error_is_ok(error)) (void)refuse(g, REASON_ADDRESS_MAP, error.message, record->size);
      g->epoch++; /* other memory may be where a texture was */
      return;
    }
    case GPU_COMMAND_SYNCPOINT:
    case GPU_COMMAND_SEMAPHORE:
    case GPU_COMMAND_BARRIER: g->epoch++; return;
    default: break;
  }
  uint32_t count, source_count;
  const Gpu_Range *ranges = ranges_of(record, &count, &source_count);
  if (ranges) distrust_textures(g, ranges + source_count, count - source_count);
}

/* The pixels of a target that are read back. */
typedef struct Area {
  uint32_t x, y, width, height;
} Area;

static Area drawn_area(const Guest_Draw *g) {
  return (Area){g->left, g->top, g->right - g->left, g->bottom - g->top};
}
/* WebGPU copies a depth texture only as a whole. */
static Area whole_area(const Target *target) {
  return (Area){0, 0, target->width, target->height};
}

static void copy_to_readback(Guest_Draw *g, const Target *target, Area area) {
  WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  from.texture = target->texture;
  from.origin.x = area.x;
  from.origin.y = area.y;
  WGPUTexelCopyBufferInfo to = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
  to.buffer = target->readback;
  to.layout.bytesPerRow = readback_row(area.width);
  const WGPUExtent3D size = {
      .width = area.width, .height = area.height, .depthOrArrayLayers = 1};
  wgpuCommandEncoderCopyTextureToBuffer(g->encoder, &from, &to, &size);
}

static void map_readback(Guest_Draw *g, const Target *target, Area area) {
  const WGPUBufferMapCallbackInfo mapped = {.mode = g->callback_mode,
                                            .callback = on_mapped,
                                            .userdata1 = (void *)(uintptr_t)g->id};
  const size_t bytes = (size_t)readback_row(area.width) * area.height;
  g->answers_missing++;
  (void)wgpuBufferMapAsync(target->readback, WGPUMapMode_Read, 0, bytes, mapped);
}

void guest_draw_store(Guest_Draw *g) {
  if (!g->open) return;
  upload_window(g);
  /* Whatever was wrong with the pass comes out when it is finished. Pixels
   * from a pass that was refused must not reach the guest. */
  wgpuDevicePushErrorScope(g->device, WGPUErrorFilter_Validation);
  wgpuRenderPassEncoderEnd(g->pass);
  copy_to_readback(g, &g->color, drawn_area(g));
  if (g->depth_written) copy_to_readback(g, &g->depth, whole_area(&g->depth));
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(g->encoder, NULL);
  if (commands) {
    wgpuQueueSubmit(g->queue, 1, &commands);
    wgpuCommandBufferRelease(commands);
  }
  release_pass(g);

  g->store = STORE_WAITS;
  g->answers_missing = 1; /* the error scope's; each buffer adds its own */
  g->store_failed = commands == NULL;
  const WGPUPopErrorScopeCallbackInfo scope = {
      .mode = g->callback_mode, .callback = on_error_scope, .userdata1 = (void *)(uintptr_t)g->id};
  (void)wgpuDevicePopErrorScope(g->device, scope);
  map_readback(g, &g->color, drawn_area(g));
  if (g->depth_written) map_readback(g, &g->depth, whole_area(&g->depth));

  /* The next pass writes the stream anew: the queue keeps the order. */
  g->cursor = g->window_start = 0;
  memset(&g->last_environment, 0, sizeof g->last_environment);
  memset(&g->last_indices, 0, sizeof g->last_indices);
  memset(g->last_constants, 0, sizeof g->last_constants);
  memset(g->last_vertices, 0, sizeof g->last_vertices);
}

/* What was drawn into guest memory, through the window. `area` is what was
 * read back: that much, or more. */
static bool write_back(Guest_Draw *g, Target *target, Area area) {
  const Area drawn = drawn_area(g);
  const uint32_t row_bytes = readback_row(area.width);
  const uint32_t rows_at_once = WINDOW_BYTES / row_bytes;
  const uint32_t skipped_rows = drawn.y - area.y;
  const uint32_t skipped_bytes = (drawn.x - area.x) * PIXEL_BYTES;
  for (uint32_t y = 0; y < drawn.height; y += rows_at_once) {
    const uint32_t left = drawn.height - y;
    const uint32_t count = left < rows_at_once ? left : rows_at_once;
    if (wgpuBufferReadMappedRange(target->readback, (size_t)(skipped_rows + y) * row_bytes,
                                  g->window, (size_t)count * row_bytes) != WGPUStatus_Success) {
      return false;
    }
    for (uint32_t row = 0; row < count; row++) {
      gpu_surface_write(&target->view, drawn.x * PIXEL_BYTES, drawn.y + y + row,
                        g->window + (size_t)row * row_bytes + skipped_bytes,
                        drawn.width * PIXEL_BYTES);
    }
  }
  wgpuBufferUnmap(target->readback);
  return true;
}

bool guest_draw_poll(Guest_Draw *g) {
  if (g->store == STORE_NONE) return false;
  if (g->answers_missing > 0) return true;
  g->store = STORE_NONE;
  distrust_textures(g, g->color.ranges, g->color.surface.range_count);
  if (g->depth_written) distrust_textures(g, g->depth.ranges, g->depth.surface.range_count);
  if (!g->store_failed && write_back(g, &g->color, drawn_area(g)) &&
      (!g->depth_written || write_back(g, &g->depth, whole_area(&g->depth)))) {
    g->counters.stores++;
    if (g->depth_written) g->counters.depth_stores++;
  } else {
    release_targets(g); /* of a device that is gone, or in a state unknown */
  }
  return false;
}

void guest_draw_counters(const Guest_Draw *g, Guest_Draw_Counters *out) { *out = g->counters; }
