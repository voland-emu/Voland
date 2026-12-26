/* guest_draw.h over the standard webgpu.h. */
#include "gpu/renderer/guest_draw.h"

#include <string.h>

#include "common/log.h"
#include "gpu/maxwell.h"
#include "gpu/shader/backends/wgsl.h"
#include "gpu/shader/decompiler.h"
#include "gpu/surface.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten/em_js.h>
#endif

#define PIXEL_BYTES 4u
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
#define NOTHING UINT32_MAX

/* What is written to the stream buffer goes through a window in our own
 * memory, so that many small pieces make one upload. */
#define WINDOW_BYTES (1024u * 1024u)
#define PROGRAM_POOL_BYTES (512u * 1024u)
#define PIPELINE_SLOTS (2u * GUEST_DRAW_PIPELINE_CAPACITY) /* open addressing */
#define INDEX_CHUNK 256u
#define LOG_TEXT_BYTES 200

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
} Reason;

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
  /* Compiled for one interface; another one replaces it. */
  WGPUShaderModule module;
  Wgsl_Interface shape;
} Program;

typedef struct Key_Attribute {
  uint8_t format; /* WGPUVertexFormat */
  uint8_t buffer;
  uint16_t offset;
} Key_Attribute;

/* All that a pipeline depends on. Compared as bytes: zero what is unused. */
typedef struct Pipeline_Key {
  uint16_t programs[GPU_DRAW_STAGE_COUNT]; /* indices of the cache */
  uint8_t target_format, color_mask, topology, strip_index_bytes;
  uint8_t cull, front_is_clockwise, buffer_count, attribute_count;
  uint32_t inputs;
  uint32_t constant_bytes[GPU_DRAW_STAGE_COUNT][SHADER_CONSTANT_BUFFER_COUNT];
  Key_Attribute attributes[WGSL_MAX_LOCATIONS]; /* by location */
  uint8_t input_types[WGSL_MAX_LOCATIONS];      /* Wgsl_Input_Type */
  uint16_t strides[MAX_VERTEX_BUFFERS];
} Pipeline_Key;

typedef struct Pipeline {
  bool used;
  Pipeline_Key key;
  WGPURenderPipeline pipeline; /* NULL: it cannot be made */
  WGPUBindGroup constants[GPU_DRAW_STAGE_COUNT];
} Pipeline;

/* Bytes in the stream buffer. */
typedef struct Slice {
  uint32_t at, bytes;
} Slice;

/* What the open pass has been told, so that it is not told again. */
typedef struct Pass_State {
  const Pipeline *pipeline;
  uint32_t offsets[GROUPS][MAX_UNIFORM_BUFFERS];
  Slice vertices[MAX_VERTEX_BUFFERS];
  Slice indices;
  uint32_t index_bytes;
  uint32_t scissor[4];
} Pass_State;

typedef enum Store_State {
  STORE_NONE = 0,
  STORE_WAITS, /* for two answers: the error scope's and the buffer's */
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

  /* The target; the textures stay for the next one of the same shape. */
  bool open; /* a pass is under way */
  Gpu_Command_Draw target_record;
  Gpu_Range *target_ranges;
  uint64_t target_first, target_end; /* no range lies outside */
  Gpu_Surface_View view;
  WGPUTexture texture;
  WGPUTextureView texture_view;
  WGPUBuffer readback;
  WGPUTextureFormat texture_format;
  uint32_t texture_width, texture_height;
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
  static const WGPUBindGroupLayoutEntry k_layout_entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  static const WGPUBindGroupEntry k_entry = WGPU_BIND_GROUP_ENTRY_INIT;
  WGPUBindGroupLayoutEntry layout_entries[SHADER_CONSTANT_BUFFER_COUNT];
  WGPUBindGroupEntry entries[SHADER_CONSTANT_BUFFER_COUNT];
  uint32_t used = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (bytes[i] == 0) continue;
    WGPUBindGroupLayoutEntry *layout_entry = &layout_entries[used];
    *layout_entry = k_layout_entry;
    layout_entry->binding = i;
    layout_entry->visibility = stage;
    layout_entry->buffer.type = WGPUBufferBindingType_Uniform;
    layout_entry->buffer.hasDynamicOffset = 1;
    WGPUBindGroupEntry *entry = &entries[used++];
    *entry = k_entry;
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
  g->target_ranges = ARENA_ALLOC_ARRAY(arena, Gpu_Range, GPU_COMMAND_MAX_RANGES);
  if (!g->window || !g->program_window || !g->program_pool || !g->programs || !g->pipelines ||
      !g->translated || !g->text || !g->target_ranges) {
    return ERR(RESULT_OUT_OF_MEMORY, "guest_draw_create: arena too small");
  }
  memset(g->pipelines, 0, PIPELINE_SLOTS * sizeof *g->pipelines);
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

static void release_target(Guest_Draw *g) {
  if (g->texture_view) wgpuTextureViewRelease(g->texture_view);
  if (g->texture) {
    wgpuTextureDestroy(g->texture); /* not left to the garbage collector */
    wgpuTextureRelease(g->texture);
  }
  if (g->readback) {
    wgpuBufferDestroy(g->readback);
    wgpuBufferRelease(g->readback);
  }
  g->texture_view = NULL;
  g->texture = NULL;
  g->readback = NULL;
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
  release_target(g);
  forget_programs(g);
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
  uint64_t first_vertex, last_vertex; /* in the streams */
  uint64_t base_vertex;               /* the one at the start of the uploaded part */
  Shader_Environment environment;
} Plan;

static bool memory_is_valid(const Gpu_Command_Draw *record, const Gpu_Memory *memory) {
  return (uint64_t)memory->first_range + memory->range_count <= record->range_count;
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
  bool valid = record->target.range_count <= GPU_COMMAND_MAX_RANGES &&
               (uint64_t)record->target.first_range + record->target.range_count <=
                   record->range_count;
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
    /* What made it fail tells it from others. */
    const uint32_t failed_at = g->translated->failed_offset;
    program->bytes = size;
    program->whole_window = error.code != RESULT_NOT_IMPLEMENTED;
    if (!program->whole_window) {
      program->bytes =
          failed_at == 0 ? SHADER_HEADER_BYTES : failed_at + (uint32_t)sizeof(uint64_t);
    }
    log_warn("[renderer] %s program not translated: %s (at 0x%x: 0x%016llx)",
             stage == SHADER_STAGE_VERTEX ? "vertex" : "fragment", error.message, failed_at,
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
    return true;
  }
  return refuse(g, REASON_TARGET, "target format", record->format);
}

static bool plan_topology(Guest_Draw *g, const Gpu_Command_Draw *record, Plan *plan) {
  switch (record->topology) {
    case MAXWELL_TOPOLOGY_POINTS: plan->key.topology = WGPUPrimitiveTopology_PointList; break;
    case MAXWELL_TOPOLOGY_LINES: plan->key.topology = WGPUPrimitiveTopology_LineList; break;
    case MAXWELL_TOPOLOGY_LINE_STRIP: plan->key.topology = WGPUPrimitiveTopology_LineStrip; break;
    case MAXWELL_TOPOLOGY_TRIANGLES: plan->key.topology = WGPUPrimitiveTopology_TriangleList; break;
    case MAXWELL_TOPOLOGY_TRIANGLE_STRIP:
      plan->key.topology = WGPUPrimitiveTopology_TriangleStrip;
      break;
    default: return refuse(g, REASON_TOPOLOGY, "topology", record->topology);
  }
  plan->key.cull = (uint8_t)record->cull;
  plan->key.front_is_clockwise = record->cull != GPU_DRAW_CULL_NONE && record->front_is_clockwise;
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
  /* Depth only clips: there is no depth buffer. WebGPU always clips to
   * [0, w], so what is not clipped is moved to the middle of that. */
  switch (record->depth_clip) {
    case GPU_DRAW_CLIP_ZERO_TO_ONE: out->scale[2] = 1.0f; break;
    case GPU_DRAW_CLIP_MINUS_ONE_TO_ONE: out->scale[2] = out->offset[2] = 0.5f; break;
    case GPU_DRAW_CLIP_NONE: out->offset[2] = 0.5f; break;
    default: return refuse(g, REASON_RECORD, "clip mode", record->depth_clip);
  }
  if (plan->programs[GPU_DRAW_STAGE_FRAGMENT]->reads_depth &&
      (record->depth_clip == GPU_DRAW_CLIP_NONE || out->scale[2] != scale[2] ||
       out->offset[2] != offset[2])) {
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

/* Reads up to INDEX_CHUNK indices; returns how many. */
static uint32_t read_indices(const Parts *parts, uint32_t first, uint32_t out[INDEX_CHUNK]) {
  const Gpu_Command_Draw *record = parts->record;
  const uint32_t left = record->count - first;
  const uint32_t count = left < INDEX_CHUNK ? left : INDEX_CHUNK;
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
  if (size == 0) {
    plan->first_vertex = record->first;
    plan->last_vertex = (uint64_t)record->first + record->count - 1u;
  } else {
    if (size != 1 && size != 2 && size != 4) {
      return refuse(g, REASON_RECORD, "index size", size);
    }
    if ((uint64_t)record->count * WORD > GUEST_DRAW_STREAM_BYTES) {
      return refuse(g, REASON_SIZE, "too many indices", record->count);
    }
    uint32_t lowest = UINT32_MAX, highest = 0, indices[INDEX_CHUNK];
    for (uint32_t done = 0; done < record->count;) {
      const uint32_t count = read_indices(parts, done, indices);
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
  return true;
}

static uint64_t vertex_bytes(const Plan *plan, uint32_t buffer) {
  return (plan->last_vertex - plan->base_vertex) * plan->key.strides[buffer] + plan->reach[buffer];
}

/* An upper bound of what the draw takes of the stream buffer. */
static uint64_t stream_needed(const Plan *plan, uint32_t count) {
  uint64_t bytes = 2u * UNIFORM_ALIGNMENT; /* the environment, and once more to align it */
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
      const uint32_t size = plan->key.constant_bytes[stage][i];
      if (size > 0) bytes += size + UNIFORM_ALIGNMENT;
    }
  }
  for (uint32_t i = 0; i < plan->key.buffer_count; i++) bytes += vertex_bytes(plan, i) + 2u * WORD;
  return bytes + (uint64_t)count * plan->index_bytes + 2u * WORD;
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
  if (stream_needed(plan, record->count) <= GUEST_DRAW_STREAM_BYTES) return true;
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

static WGPURenderPipeline create_pipeline(const Guest_Draw *g, const Plan *plan,
                                          WGPUPipelineLayout layout) {
  static const WGPUVertexBufferLayout k_buffer = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
  static const WGPUVertexAttribute k_attribute = WGPU_VERTEX_ATTRIBUTE_INIT;
  const Pipeline_Key *key = &plan->key;
  WGPUVertexBufferLayout buffers[MAX_VERTEX_BUFFERS];
  WGPUVertexAttribute attributes[WGSL_MAX_LOCATIONS];
  uint32_t used = 0;
  for (uint32_t i = 0; i < key->buffer_count; i++) {
    buffers[i] = k_buffer;
    buffers[i].stepMode = WGPUVertexStepMode_Vertex;
    buffers[i].arrayStride = key->strides[i];
    buffers[i].attributes = &attributes[used];
    const uint32_t before = used;
    for (uint32_t location = 0; location < key->attribute_count; location++) {
      const Key_Attribute *attribute = &key->attributes[location];
      if (attribute->buffer != i) continue;
      attributes[used] = k_attribute;
      attributes[used].format = (WGPUVertexFormat)attribute->format;
      attributes[used].offset = attribute->offset;
      attributes[used++].shaderLocation = location;
    }
    buffers[i].attributeCount = used - before;
  }
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = plan->format;
  target.writeMask = write_mask(key->color_mask);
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
  return wgpuDeviceCreateRenderPipeline(g->device, &descriptor);
}

static void fill_pipeline(Guest_Draw *g, const Plan *plan, Pipeline *out) {
  static const WGPUShaderStage k_stages[] = {WGPUShaderStage_Vertex, WGPUShaderStage_Fragment};
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    if (!compile_program(g, plan, stage)) return;
  }
  WGPUBindGroupLayout layouts[GROUPS] = {g->environment_layout};
  for (uint32_t stage = 0; stage < STAGES; stage++) {
    layouts[1u + stage] = create_group(g, k_stages[stage], plan->key.constant_bytes[stage],
                                       SHADER_CONSTANT_BUFFER_COUNT, &out->constants[stage]);
  }
  WGPUPipelineLayoutDescriptor descriptor = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  descriptor.bindGroupLayoutCount = GROUPS;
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
/* The target.                                                          */
/* ------------------------------------------------------------------ */

static bool is_open_target(const Guest_Draw *g, const Parts *parts) {
  const Gpu_Command_Draw *a = &g->target_record;
  const Gpu_Command_Draw *b = parts->record;
  Gpu_Surface surface = b->target;
  surface.first_range = a->target.first_range;
  return a->format == b->format && a->width == b->width && a->height == b->height &&
         memcmp(&a->target, &surface, sizeof surface) == 0 &&
         memcmp(g->target_ranges, parts->ranges + b->target.first_range,
                b->target.range_count * sizeof(Gpu_Range)) == 0;
}

static bool touches_target(const Guest_Draw *g, const Gpu_Range *ranges, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (ranges[i].guest_pa >= g->target_end ||
        (ranges[i].guest_pa < g->target_first &&
         g->target_first - ranges[i].guest_pa >= ranges[i].size)) {
      continue;
    }
    if (gpu_ranges_overlap(&ranges[i], 1, g->target_ranges, g->target_record.target.range_count)) {
      return true;
    }
  }
  return false;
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

static uint32_t readback_row(uint32_t width) {
  return align_up(width * PIXEL_BYTES, ROW_ALIGNMENT);
}

static bool create_target(Guest_Draw *g, WGPUTextureFormat format, uint32_t width,
                          uint32_t height) {
  if (g->texture && g->texture_format == format && g->texture_width == width &&
      g->texture_height == height) {
    return true;
  }
  release_target(g);
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage =
      WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
  descriptor.size = (WGPUExtent3D){.width = width, .height = height, .depthOrArrayLayers = 1};
  descriptor.format = format;
  g->texture = wgpuDeviceCreateTexture(g->device, &descriptor);
  g->readback = create_buffer(g, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst,
                              (uint64_t)readback_row(width) * height);
  if (g->texture) g->texture_view = wgpuTextureCreateView(g->texture, NULL);
  g->texture_format = format;
  g->texture_width = width;
  g->texture_height = height;
  if (g->texture_view && g->readback) return true;
  release_target(g);
  return false;
}

/* Guest memory into the texture, as many rows at a time as the window holds:
 * nothing else is in it before the first draw. */
static void load_target(Guest_Draw *g) {
  const uint32_t row_bytes = g->texture_width * PIXEL_BYTES;
  const uint32_t rows_at_once = WINDOW_BYTES / row_bytes;
  WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  to.texture = g->texture;
  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.bytesPerRow = row_bytes;
  for (uint32_t y = 0; y < g->texture_height; y += rows_at_once) {
    const uint32_t left = g->texture_height - y;
    const uint32_t rows = left < rows_at_once ? left : rows_at_once;
    for (uint32_t row = 0; row < rows; row++) {
      gpu_surface_read(&g->view, 0, y + row, g->window + (size_t)row * row_bytes, row_bytes);
    }
    to.origin.y = y;
    const WGPUExtent3D size = {
        .width = g->texture_width, .height = rows, .depthOrArrayLayers = 1};
    wgpuQueueWriteTexture(g->queue, &to, g->window, (size_t)rows * row_bytes, &layout, &size);
  }
}

static bool begin_pass(Guest_Draw *g) {
  g->encoder = wgpuDeviceCreateCommandEncoder(g->device, NULL);
  if (!g->encoder) return false;
  WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
  color.view = g->texture_view;
  color.loadOp = WGPULoadOp_Load;
  color.storeOp = WGPUStoreOp_Store;
  WGPURenderPassDescriptor descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  descriptor.colorAttachmentCount = 1;
  descriptor.colorAttachments = &color;
  g->pass = wgpuCommandEncoderBeginRenderPass(g->encoder, &descriptor);
  return g->pass != NULL;
}

static bool open_target(Guest_Draw *g, const Parts *parts, WGPUTextureFormat format) {
  const Gpu_Command_Draw *record = parts->record;
  const Gpu_Rect all = {0, 0, record->width * PIXEL_BYTES, record->height};
  g->target_record = *record;
  memcpy(g->target_ranges, parts->ranges + record->target.first_range,
         record->target.range_count * sizeof(Gpu_Range));
  g->target_record.target.first_range = 0;
  if (!gpu_surface_open(&g->target_record.target, g->target_ranges, record->target.range_count,
                        &g->view) ||
      !gpu_surface_contains(&g->view, &all) || !gpu_surface_rows_are_apart(&g->view, &all)) {
    return refuse(g, REASON_TARGET, "target outside its memory", record->width);
  }
  g->target_first = UINT64_MAX;
  g->target_end = 0;
  for (uint32_t i = 0; i < record->target.range_count; i++) {
    const Gpu_Range *range = &g->target_ranges[i]; /* in guest RAM: it cannot wrap */
    if (range->guest_pa < g->target_first) g->target_first = range->guest_pa;
    const uint64_t end = range->guest_pa + range->size;
    if (end > g->target_end) g->target_end = end;
  }
  if (!create_target(g, format, record->width, record->height)) {
    return refuse(g, REASON_DEVICE, "WebGPU gave no texture", record->width);
  }
  load_target(g);
  if (!begin_pass(g)) {
    release_pass(g);
    return refuse(g, REASON_DEVICE, "WebGPU gave no pass", 0);
  }
  memset(&g->state, 0, sizeof g->state);
  g->left = record->width;
  g->top = record->height;
  g->right = g->bottom = 0;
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

static void bind_indices(Guest_Draw *g, const Parts *parts, const Plan *plan) {
  const uint32_t total = parts->record->count;
  const uint32_t start = stream_begin(g, total * plan->index_bytes, WORD);
  uint32_t indices[INDEX_CHUNK];
  for (uint32_t done = 0; done < total;) {
    const uint32_t count = read_indices(parts, done, indices);
    uint16_t narrow[INDEX_CHUNK];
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
                        const Pipeline *pipeline) {
  const Gpu_Command_Draw *record = parts->record;
  bind_constants(g, parts, plan, pipeline);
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
  bind_vertices(g, parts, plan);
  if (plan->index_bytes == 0) {
    wgpuRenderPassEncoderDraw(g->pass, record->count, 1,
                              (uint32_t)(plan->first_vertex - plan->base_vertex),
                              record->instance);
  } else {
    bind_indices(g, parts, plan);
    wgpuRenderPassEncoderDrawIndexed(
        g->pass, record->count, 1, 0,
        (int32_t)((int64_t)record->vertex_offset - (int64_t)plan->base_vertex), record->instance);
  }
  const uint32_t right = record->scissor_x + record->scissor_width;
  const uint32_t bottom = record->scissor_y + record->scissor_height;
  if (record->scissor_x < g->left) g->left = record->scissor_x;
  if (record->scissor_y < g->top) g->top = record->scissor_y;
  if (right > g->right) g->right = right;
  if (bottom > g->bottom) g->bottom = bottom;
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
  if (g->open && (!is_open_target(g, &parts) || reads_target(g, &parts))) {
    return GUEST_DRAW_STORE_FIRST;
  }
  Plan plan;
  if (!make_plan(g, &parts, &plan)) return skipped(g);
  if (stream_needed(&plan, record->count) > GUEST_DRAW_STREAM_BYTES - g->cursor) {
    return GUEST_DRAW_STORE_FIRST;
  }
  /* Without a color there is nothing to see: no depth is written either. */
  if (plan.key.color_mask == 0 || !plan.programs[GPU_DRAW_STAGE_FRAGMENT]->has_color) {
    return skipped(g);
  }
  const Pipeline *pipeline = find_pipeline(g, &plan);
  if (!pipeline || (!g->open && !open_target(g, &parts, plan.format))) return skipped(g);
  encode_draw(g, &parts, &plan, pipeline);
  g->counters.draws++;
  return GUEST_DRAW_DONE;
}

/* ------------------------------------------------------------------ */
/* Storing.                                                             */
/* ------------------------------------------------------------------ */

bool guest_draw_blocks(const Guest_Draw *g, const Gpu_Command_Header *record) {
  if (!g->open) return false;
  size_t fixed = 0;
  switch ((Gpu_Command_Type)record->type) {
    case GPU_COMMAND_SYNCPOINT:
    case GPU_COMMAND_SEMAPHORE:
    case GPU_COMMAND_BARRIER: return true;
    case GPU_COMMAND_WRITE: fixed = sizeof(Gpu_Command_Write); break;
    case GPU_COMMAND_COPY: fixed = sizeof(Gpu_Command_Copy); break;
    case GPU_COMMAND_CLEAR_COLOR: fixed = sizeof(Gpu_Command_Clear_Color); break;
    case GPU_COMMAND_DRAW: /* guest_draw_add decides */
    case GPU_COMMAND_PAD:
    default: return false;
  }
  if (record->size < fixed) return false; /* the executor skips it */
  uint64_t count = (record->size - fixed) / sizeof(Gpu_Range);
  if (record->type == GPU_COMMAND_WRITE) { /* data follows the ranges */
    const Gpu_Command_Write *write = (const void *)record;
    if (write->destination.range_count < count) count = write->destination.range_count;
  }
  const Gpu_Range *ranges = (const void *)((const uint8_t *)record + fixed);
  return touches_target(g, ranges, (uint32_t)count);
}

static void copy_to_readback(Guest_Draw *g) {
  WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  from.texture = g->texture;
  from.origin.x = g->left;
  from.origin.y = g->top;
  WGPUTexelCopyBufferInfo to = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
  to.buffer = g->readback;
  to.layout.bytesPerRow = readback_row(g->right - g->left);
  const WGPUExtent3D size = {
      .width = g->right - g->left, .height = g->bottom - g->top, .depthOrArrayLayers = 1};
  wgpuCommandEncoderCopyTextureToBuffer(g->encoder, &from, &to, &size);
}

void guest_draw_store(Guest_Draw *g) {
  if (!g->open) return;
  upload_window(g);
  /* Whatever was wrong with the pass comes out when it is finished. Pixels
   * from a pass that was refused must not reach the guest. */
  wgpuDevicePushErrorScope(g->device, WGPUErrorFilter_Validation);
  wgpuRenderPassEncoderEnd(g->pass);
  copy_to_readback(g);
  WGPUCommandBuffer commands = wgpuCommandEncoderFinish(g->encoder, NULL);
  if (commands) {
    wgpuQueueSubmit(g->queue, 1, &commands);
    wgpuCommandBufferRelease(commands);
  }
  release_pass(g);

  g->store = STORE_WAITS;
  g->answers_missing = 2;
  g->store_failed = commands == NULL;
  void *id = (void *)(uintptr_t)g->id;
  const WGPUPopErrorScopeCallbackInfo scope = {
      .mode = g->callback_mode, .callback = on_error_scope, .userdata1 = id};
  (void)wgpuDevicePopErrorScope(g->device, scope);
  const WGPUBufferMapCallbackInfo mapped = {
      .mode = g->callback_mode, .callback = on_mapped, .userdata1 = id};
  const size_t bytes = (size_t)readback_row(g->right - g->left) * (g->bottom - g->top);
  (void)wgpuBufferMapAsync(g->readback, WGPUMapMode_Read, 0, bytes, mapped);

  /* The next pass writes the stream anew: the queue keeps the order. */
  g->cursor = g->window_start = 0;
  memset(&g->last_environment, 0, sizeof g->last_environment);
  memset(&g->last_indices, 0, sizeof g->last_indices);
  memset(g->last_constants, 0, sizeof g->last_constants);
  memset(g->last_vertices, 0, sizeof g->last_vertices);
}

/* The mapped rows into guest memory, through the window. */
static bool write_back(Guest_Draw *g) {
  const uint32_t bytes = (g->right - g->left) * PIXEL_BYTES;
  const uint32_t row_bytes = readback_row(g->right - g->left);
  const uint32_t rows_at_once = WINDOW_BYTES / row_bytes;
  const uint32_t rows = g->bottom - g->top;
  for (uint32_t y = 0; y < rows; y += rows_at_once) {
    const uint32_t count = rows - y < rows_at_once ? rows - y : rows_at_once;
    if (wgpuBufferReadMappedRange(g->readback, (size_t)y * row_bytes, g->window,
                                  (size_t)count * row_bytes) != WGPUStatus_Success) {
      return false;
    }
    for (uint32_t row = 0; row < count; row++) {
      gpu_surface_write(&g->view, g->left * PIXEL_BYTES, g->top + y + row,
                        g->window + (size_t)row * row_bytes, bytes);
    }
  }
  return true;
}

bool guest_draw_poll(Guest_Draw *g) {
  if (g->store == STORE_NONE) return false;
  if (g->answers_missing > 0) return true;
  g->store = STORE_NONE;
  if (!g->store_failed && write_back(g)) {
    g->counters.stores++;
    wgpuBufferUnmap(g->readback);
  } else {
    release_target(g); /* of a device that is gone, or in a state unknown */
  }
  return false;
}

void guest_draw_counters(const Guest_Draw *g, Guest_Draw_Counters *out) { *out = g->counters; }
