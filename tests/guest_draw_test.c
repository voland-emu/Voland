/**
 * core/gpu/renderer/guest_draw.h on a real WebGPU adapter: draw records in,
 * pixels in guest memory out. Directly, and through renderer_drain for the
 * order of draws and other records. Only built with GPU_BACKEND=webgpu;
 * exits with SKIP_EXIT_CODE without an adapter.
 */
#define CHECK_NAME "guest_draw_test"
#include "check.h"

#include <math.h>
#include <string.h>

#include "common/layout.h"
#include "gpu/command_stream.h"
#include "gpu/completion.h"
#include "gpu/maxwell.h"
#include "gpu/renderer/guest_draw.h"
#include "gpu/renderer/renderer.h"
#include "gpu/shader/decompiler.h"
#include "gpu/surface.h"
#include "gpu/texture/decode.h"
#include "shader_assembler.h"

#define SKIP_EXIT_CODE 77
#define SIZE 64u /* of the target, both ways */
/* Guest physical addresses. */
#define TARGET 0x000000u
#define OTHER_TARGET 0x010000u
#define DEPTH 0x020000u /* of the same shape */
#define OTHER_DEPTH 0x030000u
#define VERTEX_PROGRAM 0x100000u
#define FRAGMENT_PROGRAM 0x120000u
#define CONSTANTS 0x140000u
#define FRAGMENT_CONSTANTS 0x150000u
#define INDICES 0x160000u
#define VERTICES 0x200000u
#define HANDLES 0x3F0000u
#define HEADERS 0x400000u
#define SAMPLERS 0x410000u
#define TEXELS 0x500000u
#define MEMORY 0x2000000u
#define BACKGROUND 0x40302010u

typedef struct Gpu {
  WGPUInstance instance;
  WGPUAdapter adapter;
  WGPUDevice device;
  WGPUQueue queue;
  bool done;
  bool errors_expected;
  bool has_bc;
  uint32_t errors;
} Gpu;

static Gpu g_gpu;
static Guest_Draw *g_draw;
static Arena g_arena;

/* ---- WebGPU ------------------------------------------------------------ */

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message,
                       void *userdata, void *unused) {
  (void)status, (void)message, (void)userdata, (void)unused;
  g_gpu.adapter = adapter;
  g_gpu.done = true;
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message,
                      void *userdata, void *unused) {
  (void)status, (void)message, (void)userdata, (void)unused;
  g_gpu.device = device;
  g_gpu.done = true;
}

static void on_error(WGPUDevice const *device, WGPUErrorType type, WGPUStringView message,
                     void *userdata, void *unused) {
  (void)device, (void)type, (void)userdata, (void)unused;
  if (g_gpu.errors_expected) return;
  fprintf(stderr, "[" CHECK_NAME "] WebGPU: %.*s\n", (int)message.length, message.data);
  g_gpu.errors++;
}

static void wait_done(void) {
  while (!g_gpu.done) wgpuInstanceProcessEvents(g_gpu.instance);
  g_gpu.done = false;
}

static void open_adapter(void) { /* good for one device */
  const WGPURequestAdapterCallbackInfo adapter = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                                  .callback = on_adapter};
  (void)wgpuInstanceRequestAdapter(g_gpu.instance, NULL, adapter);
  wait_done();
}

static void open_device(bool with_bc) {
  WGPUDeviceDescriptor descriptor = WGPU_DEVICE_DESCRIPTOR_INIT;
  const WGPUFeatureName bc = WGPUFeatureName_TextureCompressionBC;
  g_gpu.has_bc = with_bc && wgpuAdapterHasFeature(g_gpu.adapter, bc);
  descriptor.requiredFeatureCount = g_gpu.has_bc;
  descriptor.requiredFeatures = &bc;
  descriptor.uncapturedErrorCallbackInfo.callback = on_error;
  const WGPURequestDeviceCallbackInfo device = {.mode = WGPUCallbackMode_AllowProcessEvents,
                                                .callback = on_device};
  (void)wgpuAdapterRequestDevice(g_gpu.adapter, &descriptor, device);
  wait_done();
  CHECK(g_gpu.device != NULL);
  g_gpu.queue = wgpuDeviceGetQueue(g_gpu.device);
}

static bool open_gpu(void) {
  g_gpu.instance = wgpuCreateInstance(NULL);
  CHECK(g_gpu.instance != NULL);
  open_adapter();
  if (!g_gpu.adapter) return false;
  open_device(true);
  return true;
}

/* ---- Guest memory ------------------------------------------------------ */

static uint8_t *at(uint32_t guest_pa) {
  return (uint8_t *)(uintptr_t)layout_get()->guest_ram_base + guest_pa;
}

static uint32_t pixel(uint32_t x, uint32_t y) {
  uint32_t value;
  memcpy(&value, at(TARGET) + (y * SIZE + x) * 4u, 4);
  return value;
}

static void fill(uint32_t target, uint32_t value) {
  for (uint32_t i = 0; i < SIZE * SIZE; i++) memcpy(at(target) + i * 4u, &value, 4);
}

static void put_program(uint32_t guest_pa, const Assembled *program) {
  memset(at(guest_pa), 0xCC, SHADER_MAX_BYTES);
  memcpy(at(guest_pa), program->bytes, program->size);
}

/* ---- Records ----------------------------------------------------------- */

typedef struct Draw {
  Gpu_Command_Draw record;
  Gpu_Range ranges[64];
  Gpu_Draw_Constant constants[40];
  Gpu_Draw_Stream streams[32];
  Gpu_Draw_Attribute attributes[40];
} Draw;

static Gpu_Memory add_range(Draw *draw, uint32_t guest_pa, uint32_t size) {
  const uint32_t first = draw->record.range_count++;
  draw->ranges[first] = (Gpu_Range){guest_pa, size};
  return (Gpu_Memory){first, 1, size};
}

static void add_constant(Draw *draw, uint32_t stage, uint32_t slot, uint32_t guest_pa,
                         uint32_t size) {
  draw->constants[draw->record.constant_count++] =
      (Gpu_Draw_Constant){stage, slot, add_range(draw, guest_pa, size)};
}

static void add_stream(Draw *draw, uint32_t index, uint32_t stride, uint32_t guest_pa,
                       uint32_t size) {
  draw->streams[draw->record.stream_count++] =
      (Gpu_Draw_Stream){index, stride, add_range(draw, guest_pa, size)};
}

static uint32_t attribute(uint32_t stream, uint32_t offset, uint32_t size, uint32_t type) {
  return stream | offset << MAXWELL_ATTRIBUTE_OFFSET_SHIFT | size << MAXWELL_ATTRIBUTE_SIZE_SHIFT |
         type << MAXWELL_ATTRIBUTE_TYPE_SHIFT;
}

static void add_attribute(Draw *draw, uint32_t index, uint32_t value) {
  draw->attributes[draw->record.attribute_count++] = (Gpu_Draw_Attribute){index, value};
}

static void set_target(Draw *draw, uint32_t guest_pa) {
  draw->record.target = (Gpu_Surface){.layout = GPU_SURFACE_PITCH,
                                      .first_range = add_range(draw, guest_pa, SIZE * SIZE * 4).first_range,
                                      .range_count = 1,
                                      .pitch = SIZE * 4,
                                      .rows = SIZE};
}

static void set_depth(Draw *draw, uint32_t guest_pa, uint32_t compare, bool write) {
  draw->record.depth = (Gpu_Draw_Depth){
      .surface = {.layout = GPU_SURFACE_PITCH,
                  .first_range = add_range(draw, guest_pa, SIZE * SIZE * 4).first_range,
                  .range_count = 1,
                  .pitch = SIZE * 4,
                  .rows = SIZE},
      .format = MAXWELL_DEPTH_D32_FLOAT,
      .compare = compare,
      .write = write};
}

static float depth_at(uint32_t guest_pa, uint32_t x, uint32_t y) {
  float value;
  memcpy(&value, at(guest_pa) + (y * SIZE + x) * 4u, 4);
  return value;
}

static void fill_depth(uint32_t guest_pa, float value) {
  uint32_t bits;
  memcpy(&bits, &value, 4);
  fill(guest_pa, bits);
}

static void set_indices(Draw *draw, uint32_t size, uint32_t count) {
  draw->record.index_bytes = size;
  draw->record.count = count;
  draw->record.indices = add_range(draw, INDICES, size * count);
}

typedef struct Vertex {
  float position[3];
  float color[3];
} Vertex;

/* The state of deko3d's examples: a viewport with row 0 at the top. */
static Draw plain_draw(void) {
  Draw draw;
  memset(&draw, 0, sizeof draw);
  Gpu_Command_Draw *record = &draw.record;
  set_target(&draw, TARGET);
  record->format = MAXWELL_COLOR_A8B8G8R8;
  record->width = record->height = SIZE;
  record->color_mask = 0xF;
  const float half = SIZE / 2.0f;
  record->viewport_scale[0] = half;
  record->viewport_scale[1] = -half;
  record->viewport_scale[2] = 1.0f;
  record->viewport_offset[0] = record->viewport_offset[1] = half;
  record->scissor_width = record->scissor_height = SIZE;
  record->depth_clip = GPU_DRAW_CLIP_ZERO_TO_ONE;
  record->topology = MAXWELL_TOPOLOGY_TRIANGLES;
  record->count = 3;
  record->programs[0] = add_range(&draw, VERTEX_PROGRAM, SHADER_MAX_BYTES);
  record->programs[1] = add_range(&draw, FRAGMENT_PROGRAM, SHADER_MAX_BYTES);
  return draw;
}

/* Vertices of `Vertex` in stream 0. */
static Draw vertex_draw(uint32_t vertices) {
  Draw draw = plain_draw();
  draw.record.count = vertices;
  add_stream(&draw, 0, sizeof(Vertex), VERTICES, vertices * (uint32_t)sizeof(Vertex));
  add_attribute(&draw, 0, attribute(0, 0, MAXWELL_ATTRIBUTE_SIZE_32_32_32, MAXWELL_ATTRIBUTE_TYPE_FLOAT));
  add_attribute(&draw, 1, attribute(0, 12, MAXWELL_ATTRIBUTE_SIZE_32_32_32, MAXWELL_ATTRIBUTE_TYPE_FLOAT));
  return draw;
}

static void put_vertices(uint32_t first, const Vertex *vertices, uint32_t count) {
  memcpy(at(VERTICES) + first * sizeof(Vertex), vertices, count * sizeof(Vertex));
}

/* Pixels to clip space. */
static Vertex corner(float x, float y, float red, float green, float blue) {
  return (Vertex){{x / 32.0f - 1.0f, 1.0f - y / 32.0f, 0.5f}, {red, green, blue}};
}

/* Two triangles over the pixels from (x0, y0) up to (x1, y1), clockwise. */
static void put_rectangle(uint32_t first, float x0, float y0, float x1, float y1, float red,
                          float green, float blue) {
  const Vertex a = corner(x0, y0, red, green, blue), b = corner(x1, y0, red, green, blue);
  const Vertex c = corner(x0, y1, red, green, blue), d = corner(x1, y1, red, green, blue);
  put_vertices(first, (const Vertex[]){a, b, c, c, b, d}, 6);
}

/* The record as it is in the ring: packed. */
static const Gpu_Command_Draw *pack(const Draw *draw) {
  static uint64_t packed[GPU_COMMAND_MAX_BYTES / 8];
  uint8_t *to = (uint8_t *)packed;
  const Gpu_Command_Draw *record = &draw->record;
  const size_t sizes[] = {sizeof *record, record->range_count * sizeof(Gpu_Range),
                          record->constant_count * sizeof(Gpu_Draw_Constant),
                          record->stream_count * sizeof(Gpu_Draw_Stream),
                          record->attribute_count * sizeof(Gpu_Draw_Attribute)};
  const void *parts[] = {record, draw->ranges, draw->constants, draw->streams, draw->attributes};
  for (uint32_t i = 0; i < 5; i++) {
    memcpy(to, parts[i], sizes[i]);
    to += sizes[i];
  }
  const uint32_t size = ((uint32_t)(to - (uint8_t *)packed) + 7u) & ~7u;
  ((Gpu_Command_Header *)packed)[0] = (Gpu_Command_Header){GPU_COMMAND_DRAW, size};
  return (const Gpu_Command_Draw *)packed;
}

static void finish_store(void) {
  while (guest_draw_poll(g_draw)) wgpuInstanceProcessEvents(g_gpu.instance);
}

static Guest_Draw_Counters counters(void) {
  Guest_Draw_Counters now;
  guest_draw_counters(g_draw, &now);
  return now;
}

/* Adds it, storing before if it asks for that. True if it was drawn. */
static bool add(const Draw *draw) {
  const Gpu_Command_Draw *record = pack(draw);
  const Guest_Draw_Counters before = counters();
  if (guest_draw_add(g_draw, record) == GUEST_DRAW_STORE_FIRST) {
    guest_draw_store(g_draw);
    CHECK(guest_draw_add(g_draw, record) == GUEST_DRAW_STORE_FIRST); /* one is under way */
    finish_store();
    CHECK(guest_draw_add(g_draw, record) == GUEST_DRAW_DONE);
  }
  const Guest_Draw_Counters after = counters();
  CHECK(after.draws + after.skipped == before.draws + before.skipped + 1);
  return after.draws != before.draws;
}

static void store(void) {
  guest_draw_store(g_draw);
  finish_store();
  CHECK(g_gpu.errors == 0);
}

/* On a fresh background, alone. */
static bool draw_alone(const Draw *draw) {
  fill(TARGET, BACKGROUND);
  const bool drawn = add(draw);
  store();
  return drawn;
}

/* Every pixel inside the rectangle has one value, all others the background. */
static bool shows_rectangle(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t value) {
  for (uint32_t y = 0; y < SIZE; y++) {
    for (uint32_t x = 0; x < SIZE; x++) {
      const bool inside = x >= x0 && x < x1 && y >= y0 && y < y1;
      if (pixel(x, y) == (inside ? value : BACKGROUND)) continue;
      fprintf(stderr, "pixel %u, %u is %08x\n", x, y, pixel(x, y));
      return false;
    }
  }
  return true;
}
#define shows_nothing() shows_rectangle(0, 0, 0, 0, 0)

static void put_plain_programs(void) {
  Assembled program;
  sa_buffer_vertex_program(&program);
  put_program(VERTEX_PROGRAM, &program);
  sa_color_fragment_program(&program);
  put_program(FRAGMENT_PROGRAM, &program);
}

static void restart(void) {
  guest_draw_destroy(g_draw);
  arena_reset(&g_arena);
  CHECK_OK(guest_draw_create(g_gpu.device, g_gpu.queue, WGPUCallbackMode_AllowProcessEvents,
                             &g_arena, &g_draw));
  put_plain_programs();
}

/* ---- Tests ------------------------------------------------------------- */

static void test_create(void) {
  Arena small;
  CHECK(arena_create(&small, GUEST_DRAW_ARENA_BYTES / 2));
  Guest_Draw *draw = (Guest_Draw *)&small;
  CHECK_CODE(guest_draw_create(g_gpu.device, g_gpu.queue, WGPUCallbackMode_AllowProcessEvents,
                               &small, &draw),
             RESULT_OUT_OF_MEMORY);
  CHECK(draw == NULL);
  CHECK_CODE(guest_draw_create(NULL, g_gpu.queue, WGPUCallbackMode_AllowProcessEvents, &small, &draw),
             RESULT_INVALID_ARGUMENT);
  CHECK_CODE(guest_draw_create(g_gpu.device, NULL, WGPUCallbackMode_AllowProcessEvents, &small, &draw),
             RESULT_INVALID_ARGUMENT);
  CHECK_CODE(guest_draw_create(g_gpu.device, g_gpu.queue, WGPUCallbackMode_AllowProcessEvents, NULL, &draw),
             RESULT_INVALID_ARGUMENT);
  CHECK_CODE(guest_draw_create(g_gpu.device, g_gpu.queue, WGPUCallbackMode_AllowProcessEvents, &small, NULL),
             RESULT_INVALID_ARGUMENT);
  arena_destroy(&small);
  guest_draw_destroy(NULL);
}

static void test_rectangle(void) {
  restart();
  put_rectangle(0, 16, 8, 48, 40, 1.0f, 0.2f, 0.4f);
  Draw draw = vertex_draw(6);
  guest_draw_store(g_draw); /* nothing to store */
  CHECK(!guest_draw_poll(g_draw));
  CHECK(draw_alone(&draw));
  CHECK(shows_rectangle(16, 8, 48, 40, 0xFF6633FF));
  const Guest_Draw_Counters now = counters();
  CHECK(now.draws == 1 && now.skipped == 0 && now.loads == 1 && now.stores == 1);
  CHECK(now.shaders == 2 && now.pipelines == 1);

  /* From another vertex on, and one draw over another. */
  put_rectangle(1000, 0, 0, 64, 64, 0.0f, 0.0f, 1.0f);
  put_rectangle(6, 24, 0, 32, 64, 0.0f, 1.0f, 0.0f);
  draw = vertex_draw(6);
  draw.streams[0].memory.size = draw.ranges[draw.streams[0].memory.first_range].size = 0x10000;
  fill(TARGET, BACKGROUND);
  CHECK(add(&draw));
  draw.record.first = 6;
  CHECK(add(&draw));
  store();
  CHECK(pixel(16, 8) == 0xFF6633FF && pixel(24, 8) == 0xFF00FF00 && pixel(31, 63) == 0xFF00FF00);
  CHECK(pixel(32, 8) == 0xFF6633FF && pixel(32, 7) == BACKGROUND);
  draw.record.first = 1000;
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFFFF0000));
  CHECK(counters().shaders == 2 && counters().pipelines == 1);
}

/* Weights of a pixel's center in a triangle given in pixels. */
static void test_interpolation(void) {
  restart();
  const float x[3] = {4, 60, 12}, y[3] = {4, 20, 58};
  put_vertices(0, (const Vertex[]){corner(x[0], y[0], 1, 0, 0), corner(x[1], y[1], 0, 1, 0),
                                   corner(x[2], y[2], 0, 0, 1)}, 3);
  const Draw draw = vertex_draw(3);
  CHECK(draw_alone(&draw));
  const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
  uint32_t inside = 0;
  for (uint32_t row = 0; row < SIZE; row++) {
    for (uint32_t column = 0; column < SIZE; column++) {
      const float px = (float)column + 0.5f, py = (float)row + 0.5f;
      float weights[3], lowest = 1;
      for (uint32_t i = 0; i < 3; i++) {
        const uint32_t a = (i + 1) % 3, b = (i + 2) % 3;
        weights[i] = ((x[a] - px) * (y[b] - py) - (x[b] - px) * (y[a] - py)) / area;
        if (weights[i] < lowest) lowest = weights[i];
      }
      const uint32_t value = pixel(column, row);
      if (lowest < -0.001f) CHECK(value == BACKGROUND);
      if (lowest < 0.001f) continue;
      inside++;
      for (uint32_t i = 0; i < 3; i++) {
        CHECK(fabsf((float)(value >> 8 * i & 0xFF) - 255.0f * weights[i]) <= 1.0f);
      }
      CHECK(value >> 24 == 0xFF);
    }
  }
  CHECK(inside > 1200);
}

/* Vertex numbers pick what is drawn, from constants. */
static void test_vertex_numbers(void) {
  restart();
  Assembled program;
  sa_table_vertex_program(&program); /* positions at 0, colors at 0x30 */
  put_program(VERTEX_PROGRAM, &program);
  float table[4 * 12] = {0};
  const float positions[4][2] = {{-1, 1}, {1, 1}, {-1, -1}, {0, 0}};
  for (uint32_t i = 0; i < 3; i++) {
    table[4 * i] = positions[i][0];
    table[4 * i + 1] = positions[i][1];
    table[4 * i + 3] = 1.0f;
    table[4 * (i + 3) + 1] = 1.0f;
    table[4 * (i + 3) + 3] = 1.0f;
  }
  memcpy(at(CONSTANTS), table, sizeof table);
  Draw draw = plain_draw();
  add_constant(&draw, 0, 1, CONSTANTS, 0x60);
  CHECK(draw_alone(&draw));
  CHECK(pixel(0, 0) == 0xFF00FF00 && pixel(40, 20) == 0xFF00FF00 && pixel(40, 30) == BACKGROUND);

  /* Numbers count from 0 whatever the first vertex: 3 to 5 are colors. */
  draw.record.first = 1;
  CHECK(draw_alone(&draw) && pixel(0, 0) == BACKGROUND);
  /* Through indices, with an offset. */
  const uint16_t indices[] = {10, 11, 12};
  memcpy(at(INDICES), indices, sizeof indices);
  draw.record.first = 0;
  set_indices(&draw, 2, 3);
  draw.record.vertex_offset = -10;
  CHECK(draw_alone(&draw) && pixel(0, 0) == 0xFF00FF00);
  draw.record.vertex_number_offset = 1; /* WebGPU cannot do that */
  CHECK(!draw_alone(&draw) && shows_nothing());
  draw.record.vertex_number_offset = 0;

  /* The instance's number, as a color. */
  sa_begin_vertex(&program);
  sa_op(&program, SA_ALD(4, SA_INSTANCE_INDEX, 1));
  sa_op(&program, SA_ALD(0, SA_GENERIC(0), 3));
  sa_op(&program, SA_MOV32I(3, 0x3F800000));
  sa_op(&program, SA_MOV(5, 3));
  sa_op(&program, SA_MOV(6, 3));
  sa_op(&program, SA_MOV(7, 3));
  sa_op(&program, SA_AST(SA_POSITION, 0, 4));
  sa_op(&program, SA_AST(SA_GENERIC(0), 4, 4));
  sa_op(&program, SA_EXIT);
  put_program(VERTEX_PROGRAM, &program);
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  Draw instance = vertex_draw(6);
  instance.record.instance = 0x3F000000; /* 0.5 */
  CHECK(draw_alone(&instance));
  const uint32_t red = pixel(5, 5) & 0xFF;
  CHECK((red == 127 || red == 128) && pixel(5, 5) >> 8 == 0xFFFFFF);
}

static void test_culling(void) {
  restart();
  put_vertices(0, (const Vertex[]){corner(0, 0, 1, 1, 1), corner(64, 0, 1, 1, 1),
                                   corner(0, 64, 1, 1, 1)}, 3); /* clockwise on the screen */
  for (uint32_t i = 0; i < 24; i++) {
    Draw draw = vertex_draw(3);
    const bool flipped = i / 12 != 0; /* the viewport the other way up mirrors it */
    if (flipped) draw.record.viewport_scale[1] = 32.0f;
    draw.record.topology = i / 6 % 2 ? MAXWELL_TOPOLOGY_TRIANGLE_STRIP : MAXWELL_TOPOLOGY_TRIANGLES;
    draw.record.front_is_clockwise = i / 3 % 2;
    draw.record.cull = i % 3;
    const bool is_front = (draw.record.front_is_clockwise != 0) != flipped;
    const bool culled = draw.record.cull == (is_front ? GPU_DRAW_CULL_FRONT : GPU_DRAW_CULL_BACK);
    CHECK(draw_alone(&draw));
    CHECK(pixel(10, flipped ? 53 : 10) == (culled ? BACKGROUND : 0xFFFFFFFF));
    CHECK(pixel(10, flipped ? 13 : 50) == (culled ? BACKGROUND : 0xFFFFFFFF));
    CHECK(pixel(60, flipped ? 5 : 58) == BACKGROUND);
  }
}

static void test_viewport_and_scissor(void) {
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 0, 0);
  Draw draw = vertex_draw(6);
  draw.record.viewport_scale[0] = 10; /* 12 to 32, and -8 to 24: past the edge */
  draw.record.viewport_offset[0] = 22;
  draw.record.viewport_scale[1] = -16;
  draw.record.viewport_offset[1] = 8;
  CHECK(draw_alone(&draw) && shows_rectangle(12, 0, 32, 24, 0xFF0000FF));

  draw = vertex_draw(6);
  draw.record.scissor_x = 5;
  draw.record.scissor_y = 7;
  draw.record.scissor_width = 20;
  draw.record.scissor_height = 3;
  CHECK(draw_alone(&draw) && shows_rectangle(5, 7, 25, 10, 0xFF0000FF));
  /* Two in one pass: each has its own. */
  fill(TARGET, BACKGROUND);
  CHECK(add(&draw));
  draw.record.scissor_x = 40;
  draw.record.scissor_y = 50;
  CHECK(add(&draw));
  store();
  CHECK(pixel(5, 7) == 0xFF0000FF && pixel(24, 9) == 0xFF0000FF && pixel(59, 52) == 0xFF0000FF);
  CHECK(pixel(25, 9) == BACKGROUND && pixel(39, 50) == BACKGROUND && pixel(40, 53) == BACKGROUND);
}

/* The rectangle at some depth, and which clip modes let it through. */
static void test_depth_clip(void) {
  static const struct {
    float z;
    bool zero_to_one, minus_one_to_one;
  } k_cases[] = {{-1.5f, false, false}, {-0.5f, false, true}, {0.5f, true, true}, {1.5f, false, false}};
  restart();
  for (uint32_t i = 0; i < 4; i++) {
    Vertex vertices[3] = {corner(0, 0, 1, 1, 1), corner(128, 0, 1, 1, 1), corner(0, 128, 1, 1, 1)};
    for (uint32_t k = 0; k < 3; k++) vertices[k].position[2] = k_cases[i].z;
    put_vertices(0, vertices, 3);
    Draw draw = vertex_draw(3);
    CHECK(draw_alone(&draw) && (pixel(9, 9) == 0xFFFFFFFF) == k_cases[i].zero_to_one);
    draw.record.depth_clip = GPU_DRAW_CLIP_MINUS_ONE_TO_ONE;
    CHECK(draw_alone(&draw) && (pixel(9, 9) == 0xFFFFFFFF) == k_cases[i].minus_one_to_one);
    draw.record.depth_clip = GPU_DRAW_CLIP_NONE;
    CHECK(draw_alone(&draw) && pixel(9, 9) == 0xFFFFFFFF);
  }

  /* A program that shows its depth: right where WebGPU's is the guest's. */
  Assembled program;
  sa_begin_fragment(&program);
  sa_op(&program, SA_IPA_PASS(0, SA_POSITION + 8));
  sa_op(&program, SA_MOV(1, 0));
  sa_op(&program, SA_MOV(2, 0));
  sa_op(&program, SA_MOV(3, 0));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0); /* z is 0.5 */
  Draw draw = vertex_draw(6);
  CHECK(draw_alone(&draw) && ((pixel(3, 3) & 0xFF) == 127 || (pixel(3, 3) & 0xFF) == 128));
  draw.record.depth_clip = GPU_DRAW_CLIP_MINUS_ONE_TO_ONE;
  CHECK(!draw_alone(&draw));
  draw.record.viewport_scale[2] = draw.record.viewport_offset[2] = 0.5f;
  CHECK(draw_alone(&draw) && ((pixel(3, 3) & 0xFF) == 191 || (pixel(3, 3) & 0xFF) == 192));
  draw.record.viewport_offset[2] = 0.25f;
  CHECK(!draw_alone(&draw));
  draw.record.viewport_scale[2] = 0.25f;
  draw.record.viewport_offset[2] = 0.75f;
  CHECK(draw_alone(&draw) && ((pixel(3, 3) & 0xFF) == 223 || (pixel(3, 3) & 0xFF) == 224));
  draw.record.depth_clip = GPU_DRAW_CLIP_NONE;
  CHECK(!draw_alone(&draw) && shows_nothing());
}

/* A rectangle over everything, at one depth. */
static Draw flat_draw(float z) {
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  for (uint32_t i = 0; i < 6; i++) memcpy(at(VERTICES) + i * sizeof(Vertex) + 8, &z, 4);
  return vertex_draw(6);
}

/* Every comparison with a nearer, an equal and a farther depth in memory. */
static void test_depth_compare(void) {
  static const float k_depths[3] = {0.25f, 0.5f, 0.75f};
  static const bool k_passes[9][3] = {
      [GPU_DRAW_COMPARE_NEVER] = {false, false, false},
      [GPU_DRAW_COMPARE_LESS] = {false, false, true},
      [GPU_DRAW_COMPARE_EQUAL] = {false, true, false},
      [GPU_DRAW_COMPARE_LESS_EQUAL] = {false, true, true},
      [GPU_DRAW_COMPARE_GREATER] = {true, false, false},
      [GPU_DRAW_COMPARE_NOT_EQUAL] = {true, false, true},
      [GPU_DRAW_COMPARE_GREATER_EQUAL] = {true, true, false},
      [GPU_DRAW_COMPARE_ALWAYS] = {true, true, true},
  };
  restart();
  for (uint32_t i = 0; i < 32; i++) {
    const uint32_t compare = 1 + i % 8;
    const bool write = i % 16 >= 8, has_color = i < 16;
    for (uint32_t p = 0; p < SIZE * SIZE; p++) memcpy(at(DEPTH) + p * 4, &k_depths[p % 3], 4);
    Draw draw = flat_draw(0.5f);
    set_depth(&draw, DEPTH, compare, write);
    if (!has_color) draw.record.color_mask = 0;
    const uint64_t depth_stores = counters().depth_stores;
    CHECK(draw_alone(&draw) == (has_color || write));
    CHECK(counters().depth_stores == depth_stores + (write ? 1u : 0u));
    for (uint32_t p = 0; p < SIZE * SIZE; p++) {
      const uint32_t x = p % SIZE, y = p / SIZE;
      const bool passes = k_passes[compare][p % 3];
      const float expected = passes && write ? 0.5f : k_depths[p % 3];
      if (pixel(x, y) != (passes && has_color ? 0xFFFFFFFF : BACKGROUND) ||
          depth_at(DEPTH, x, y) != expected) {
        fprintf(stderr, "comparison %u, write %d: pixel %u, %u is %08x, %f\n", compare, write, x, y,
                pixel(x, y), (double)depth_at(DEPTH, x, y));
        CHECK(false);
      }
    }
  }
}

/* A discarded pixel leaves color and depth alone, and one that a loop had to
 * decide about does, too: 2 is taken from x until it is 1 or less, and what is
 * below 0 then is discarded. */
static void test_discard(void) {
  enum { LOOP = 1 }; /* the instruction */
  restart();
  Assembled program;
  sa_begin_fragment(&program);
  sa_may_discard(&program);
  sa_op(&program, SA_IPA_PASS(0, SA_POSITION + 0));
  sa_op(&program, SA_FADD_I(0, 0, 0xC0000000)); /* - 2 */
  sa_op(&program, SA_FSETP_I(0, 1, 0, SA_GT, 0x3F800000));
  sa_op(&program, SA_IF(0, SA_BRA | sa_to(&program, LOOP)));
  sa_op(&program, SA_FSETP(2, 7, 0, SA_LT, SA_RZ));
  sa_op(&program, SA_IF(2, SA_KIL));
  for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_MOV32I(i, 0x3F800000));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  const float far_away = 0.75f;
  for (uint32_t p = 0; p < SIZE * SIZE; p++) memcpy(at(DEPTH) + p * 4, &far_away, 4);
  Draw draw = flat_draw(0.5f);
  set_depth(&draw, DEPTH, GPU_DRAW_COMPARE_LESS, true);
  CHECK(draw_alone(&draw));
  for (uint32_t p = 0; p < SIZE * SIZE; p++) {
    const uint32_t x = p % SIZE, y = p / SIZE;
    const bool kept = x > 0 && x % 2 == 0; /* 2.5, 4.5 and so on end at 0.5 */
    if ((pixel(x, y) != BACKGROUND) != kept || depth_at(DEPTH, x, y) != (kept ? 0.5f : 0.75f)) {
      fprintf(stderr, "pixel %u, %u is %08x, %f\n", x, y, pixel(x, y), (double)depth_at(DEPTH, x, y));
      CHECK(false);
    }
  }
}

/* What a depth becomes in memory, and what is compared. */
static void test_depth_range(void) {
  static const struct {
    float scale, offset;
    bool minus_one_to_one;
    float z, depth;
  } k_cases[] = {
      {1, 0, false, 0.25f, 0.25f},       {1, 0, false, 0, 0},
      {1, 0, false, 1, 1},               {0.5f, 0.25f, false, 0.5f, 0.5f},
      {0.5f, 0.25f, false, 0.25f, 0.375f}, {-1, 1, false, 0.25f, 0.75f},
      {-0.5f, 0.75f, false, 0.25f, 0.625f}, {0.5f, 0.5f, true, -0.5f, 0.25f},
      {0.5f, 0.5f, true, 0.5f, 0.75f},   {-0.5f, 0.5f, true, 0.5f, 0.25f},
      {0.25f, 0.5f, true, -1, 0.25f},    {0, 0.375f, false, 0.5f, 0.375f},
      {1.0000001f, 0, false, 0.5f, 0.5f},
  };
  restart();
  for (uint32_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    Draw draw = flat_draw(k_cases[i].z);
    draw.record.viewport_scale[2] = k_cases[i].scale;
    draw.record.viewport_offset[2] = k_cases[i].offset;
    if (k_cases[i].minus_one_to_one) draw.record.depth_clip = GPU_DRAW_CLIP_MINUS_ONE_TO_ONE;
    set_depth(&draw, DEPTH, GPU_DRAW_COMPARE_ALWAYS, true);
    fill_depth(DEPTH, 0.125f);
    CHECK(draw_alone(&draw) && pixel(9, 9) == 0xFFFFFFFF);
    const float got = depth_at(DEPTH, 9, 9);
    if (fabsf(got - k_cases[i].depth) > 1e-6f) fprintf(stderr, "range %u: %f\n", i, (double)got);
    CHECK(fabsf(got - k_cases[i].depth) <= 1e-6f);
    /* Nearer and farther than that, by the guest's numbers. */
    draw.record.depth.compare = GPU_DRAW_COMPARE_LESS;
    fill_depth(DEPTH, k_cases[i].depth - 0.001f);
    CHECK(draw_alone(&draw) && shows_nothing());
    fill_depth(DEPTH, k_cases[i].depth + 0.001f);
    CHECK(draw_alone(&draw) &&
          (pixel(9, 9) == 0xFFFFFFFF) == (k_cases[i].depth < 1.0f));
  }
}

/* A larger, block-linear depth target in two pieces, with random depths. */
static void test_depth_memory(void) {
  enum { PITCH = 512, ROWS = 80, BYTES = PITCH * 96, FIRST = 0x3000 };
  restart();
  Draw draw = flat_draw(0.5f);
  set_depth(&draw, DEPTH, GPU_DRAW_COMPARE_ALWAYS, true);
  const uint32_t first_range = draw.record.range_count;
  draw.ranges[first_range] = (Gpu_Range){DEPTH + 0x10000, FIRST};
  draw.ranges[first_range + 1] = (Gpu_Range){DEPTH, BYTES - FIRST};
  draw.record.range_count += 2;
  const Gpu_Surface surface = {.layout = GPU_SURFACE_BLOCK_LINEAR, .first_range = first_range,
                               .range_count = 2, .pitch = PITCH, .rows = ROWS,
                               .block_height_log2 = 1};
  draw.record.depth.surface = surface;
  draw.record.scissor_x = 13;
  draw.record.scissor_y = 9;
  draw.record.scissor_width = 30;
  draw.record.scissor_height = 21;
  Gpu_Surface alone = surface;
  alone.first_range = 0;
  Gpu_Surface_View view;
  CHECK(gpu_surface_open(&alone, &draw.ranges[first_range], 2, &view));
  static float before[ROWS][PITCH / 4], after[ROWS][PITCH / 4];
  uint64_t state = 1;
  for (uint32_t y = 0; y < ROWS; y++) {
    for (uint32_t x = 0; x < PITCH / 4; x++) {
      const uint32_t bits = (uint32_t)(sa_random(&state) % 0x3F800001u);
      memcpy(&before[y][x], &bits, 4);
      /* Outside what is drawn anything can be there, and stays. */
      if (x >= 43) before[y][x] = 5.0f;
    }
    gpu_surface_write(&view, 0, y, (const uint8_t *)before[y], PITCH);
  }
  /* A second draw compares with the depths as they were loaded. */
  Draw equal = draw;
  equal.record.depth.compare = GPU_DRAW_COMPARE_NEVER;
  CHECK(add(&equal) && add(&draw));
  store();
  for (uint32_t y = 0; y < ROWS; y++) {
    gpu_surface_read(&view, 0, y, (uint8_t *)after[y], PITCH);
    for (uint32_t x = 0; x < PITCH / 4; x++) {
      const bool inside = x >= 13 && x < 43 && y >= 9 && y < 30;
      CHECK(after[y][x] == (inside ? 0.5f : before[y][x]));
    }
  }

  /* Drawn around, a depth goes through the textures: bit for bit, but for
   * numbers too small to be normal. */
  for (uint32_t y = 0; y < SIZE; y++) {
    gpu_surface_write(&view, 0, y, (const uint8_t *)before[y], PITCH);
  }
  Draw never = draw;
  never.record.depth.compare = GPU_DRAW_COMPARE_NEVER;
  CHECK(add(&never));
  store();
  for (uint32_t y = 0; y < SIZE; y++) {
    gpu_surface_read(&view, 0, y, (uint8_t *)after[y], PITCH);
    for (uint32_t x = 0; x < PITCH / 4; x++) {
      const float was = before[y][x];
      CHECK(after[y][x] == was || (was < 1.17549435e-38f && after[y][x] == 0.0f));
    }
  }
}

/* When draws share a pass, and what a pass costs. */
static void test_depth_passes(void) {
  restart();
  fill_depth(DEPTH, 1.0f);
  fill_depth(OTHER_DEPTH, 1.0f);
  Draw tested = flat_draw(0.5f), named = vertex_draw(6), plain = vertex_draw(6);
  Draw other = vertex_draw(6), unusable = vertex_draw(6);
  set_depth(&tested, DEPTH, GPU_DRAW_COMPARE_LESS, true);
  set_depth(&named, DEPTH, GPU_DRAW_COMPARE_NONE, true); /* writes nothing without a test */
  set_depth(&other, OTHER_DEPTH, GPU_DRAW_COMPARE_LESS, true);
  set_depth(&unusable, TARGET, GPU_DRAW_COMPARE_NONE, false);
  /* All in one: it is attached from the first draw on. */
  CHECK(add(&named) && add(&tested) && add(&plain) && add(&unusable) && add(&tested));
  Guest_Draw_Counters now = counters();
  CHECK(now.stores == 0 && now.loads == 1 && now.depth_loads == 1);
  store();
  now = counters();
  CHECK(now.stores == 1 && now.depth_stores == 1 && depth_at(DEPTH, 5, 5) == 0.5f);
  /* Never written: not stored. */
  CHECK(add(&named));
  store();
  CHECK(counters().depth_loads == 2 && counters().depth_stores == 1 && counters().stores == 2);
  /* Without one first, the test has to wait. */
  CHECK(add(&plain) && counters().depth_loads == 2);
  CHECK(add(&tested) && counters().stores == 3 && counters().depth_loads == 3);
  /* Another depth target. */
  CHECK(add(&other) && counters().stores == 4 && counters().depth_loads == 4);
  store();
  CHECK(depth_at(OTHER_DEPTH, 5, 5) == 0.5f && counters().depth_stores == 3);
  /* One that cannot be used is left out where nothing asks for it. */
  CHECK(add(&unusable));
  store();
  CHECK(counters().depth_loads == 4 && counters().depth_stores == 3);
  /* Reading what the pass has drawn depths over. */
  CHECK(add(&tested));
  Draw reads = vertex_draw(6);
  add_constant(&reads, 1, 6, DEPTH + 0x3FF0, 32);
  const uint64_t stores = counters().stores;
  CHECK(add(&reads) && counters().stores == stores + 1);
  store();

  /* Near and far in either order give the same picture. */
  for (uint32_t i = 0; i < 2; i++) {
    fill_depth(DEPTH, 1.0f);
    fill(TARGET, BACKGROUND);
    for (uint32_t k = 0; k < 2; k++) {
      const bool is_near = (i ^ k) != 0;
      put_rectangle(6 * k, is_near ? 8 : 0, 0, is_near ? 40 : 64, 64, is_near, !is_near, 0);
      const float z = is_near ? 0.25f : 0.5f;
      for (uint32_t v = 0; v < 6; v++) {
        memcpy(at(VERTICES) + (6 * k + v) * sizeof(Vertex) + 8, &z, 4);
      }
    }
    Draw both = vertex_draw(6);
    set_depth(&both, DEPTH, GPU_DRAW_COMPARE_LESS, true);
    CHECK(add(&both));
    both.record.first = 6;
    both.ranges[both.streams[0].memory.first_range].size = both.streams[0].memory.size = 288;
    CHECK(add(&both));
    store();
    CHECK(pixel(7, 9) == 0xFF00FF00 && pixel(8, 9) == 0xFF0000FF && pixel(39, 9) == 0xFF0000FF &&
          pixel(40, 9) == 0xFF00FF00);
  }
}

static void test_formats_and_mask(void) {
  static const struct {
    uint32_t format, value;
  } k_formats[] = {
      {MAXWELL_COLOR_A8R8G8B8, 0xFFFF3366},     {MAXWELL_COLOR_A8B8G8R8, 0xFF6633FF},
      {MAXWELL_COLOR_X8R8G8B8, 0x40FF3366},     {MAXWELL_COLOR_X8B8G8R8, 0x406633FF},
      {MAXWELL_COLOR_A8RL8GL8BL8, 0xFFFF7CAA},  {MAXWELL_COLOR_A8BL8GL8RL8, 0xFFAA7CFF},
      {MAXWELL_COLOR_X8RL8GL8BL8, 0x40FF7CAA},  {MAXWELL_COLOR_X8BL8GL8RL8, 0x40AA7CFF},
  };
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1.0f, 0.2f, 0.4f);
  Draw draw = vertex_draw(6);
  for (uint32_t i = 0; i < sizeof k_formats / sizeof k_formats[0]; i++) {
    draw.record.format = k_formats[i].format;
    CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, k_formats[i].value));
  }
  draw.record.format = MAXWELL_COLOR_A8B8G8R8;
  for (uint32_t mask = 1; mask < 16; mask++) {
    uint32_t bits = 0;
    for (uint32_t i = 0; i < 4; i++) bits |= mask >> i & 1u ? 0xFFu << 8 * i : 0u;
    draw.record.color_mask = mask;
    CHECK(draw_alone(&draw));
    CHECK(shows_rectangle(0, 0, 64, 64, (0xFF6633FF & bits) | (BACKGROUND & ~bits)));
  }
  draw.record.color_mask = 0;
  CHECK(!draw_alone(&draw) && shows_nothing());
  draw.record.format = MAXWELL_COLOR_X8B8G8R8; /* there is no alpha to write */
  draw.record.color_mask = GPU_CLEAR_ALPHA;
  CHECK(!draw_alone(&draw) && shows_nothing());
}

/* A program whose color is constant buffer 1's first four floats. */
static void put_flat_program(void) {
  Assembled program;
  sa_begin_fragment(&program);
  for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_MOV_C(i, SA_C(1, 4 * i)));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
}

/* Over the whole target, in the color at FRAGMENT_CONSTANTS + `offset`. */
static Draw blend_draw(uint32_t offset, const float color[4]) {
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  memcpy(at(FRAGMENT_CONSTANTS + offset), color, 16);
  Draw draw = vertex_draw(6);
  add_constant(&draw, 1, 1, FRAGMENT_CONSTANTS + offset, 16);
  return draw;
}

static float unit(float value) { return value < 0 ? 0 : value > 1 ? 1 : value; }

static float to_linear(float value) {
  return value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
}
static float from_linear(float value) {
  return value <= 0.0031308f ? value * 12.92f : 1.055f * powf(value, 1 / 2.4f) - 0.055f;
}

static float factor_of(uint32_t factor, uint32_t i, const float source[4], const float old[4],
                       const float constant[4]) {
  float value = 0;
  switch (factor) {
    case GPU_DRAW_FACTOR_ZERO: return 0;
    case GPU_DRAW_FACTOR_ONE: return 1;
    case GPU_DRAW_FACTOR_SOURCE_COLOR:
    case GPU_DRAW_FACTOR_INVERSE_SOURCE_COLOR: value = source[i]; break;
    case GPU_DRAW_FACTOR_SOURCE_ALPHA:
    case GPU_DRAW_FACTOR_INVERSE_SOURCE_ALPHA: value = source[3]; break;
    case GPU_DRAW_FACTOR_DESTINATION_ALPHA:
    case GPU_DRAW_FACTOR_INVERSE_DESTINATION_ALPHA: value = old[3]; break;
    case GPU_DRAW_FACTOR_DESTINATION_COLOR:
    case GPU_DRAW_FACTOR_INVERSE_DESTINATION_COLOR: value = old[i]; break;
    case GPU_DRAW_FACTOR_SOURCE_ALPHA_SATURATED:
      return i == 3 ? 1 : fminf(source[3], 1 - old[3]);
    case GPU_DRAW_FACTOR_CONSTANT_COLOR:
    case GPU_DRAW_FACTOR_INVERSE_CONSTANT_COLOR: value = constant[i]; break;
    case GPU_DRAW_FACTOR_CONSTANT_ALPHA:
    case GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA: value = constant[3]; break;
    default: CHECK(false);
  }
  const bool inverse = factor != GPU_DRAW_FACTOR_SOURCE_COLOR && factor % 2 == (factor < 12 ? 0 : 1);
  return inverse ? 1 - value : value;
}

/* What a pixel of memory becomes. */
static uint32_t blended(const Gpu_Command_Draw *record, const float source[4], uint32_t was) {
  const uint32_t format = record->format;
  const bool has_alpha = format == MAXWELL_COLOR_A8B8G8R8 || format == MAXWELL_COLOR_A8R8G8B8 ||
                         format == MAXWELL_COLOR_A8BL8GL8RL8 || format == MAXWELL_COLOR_A8RL8GL8BL8;
  const bool is_srgb = format == MAXWELL_COLOR_A8BL8GL8RL8 || format == MAXWELL_COLOR_A8RL8GL8BL8 ||
                       format == MAXWELL_COLOR_X8BL8GL8RL8 || format == MAXWELL_COLOR_X8RL8GL8BL8;
  const bool blue_first = format == MAXWELL_COLOR_A8R8G8B8 || format == MAXWELL_COLOR_X8R8G8B8 ||
                          format == MAXWELL_COLOR_A8RL8GL8BL8 || format == MAXWELL_COLOR_X8RL8GL8BL8;
  float old[4];
  for (uint32_t i = 0; i < 4; i++) {
    const uint32_t byte = blue_first && i < 3 ? 2 - i : i;
    old[i] = (float)(was >> 8 * byte & 0xFF) / 255.0f;
    if (is_srgb && i < 3) old[i] = to_linear(old[i]);
  }
  if (!has_alpha) old[3] = 1;
  uint32_t result = has_alpha ? 0 : was & 0xFF000000;
  for (uint32_t i = 0; i < (has_alpha ? 4u : 3u); i++) {
    const Gpu_Draw_Blend_Function *f = i == 3 ? &record->blend.alpha : &record->blend.color;
    const float a = source[i] * factor_of(f->source, i, source, old, record->blend.constant);
    const float b = old[i] * factor_of(f->destination, i, source, old, record->blend.constant);
    float value = 0;
    switch (f->operation) {
      case GPU_DRAW_BLEND_ADD: value = a + b; break;
      case GPU_DRAW_BLEND_SUBTRACT: value = a - b; break;
      case GPU_DRAW_BLEND_REVERSE_SUBTRACT: value = b - a; break;
      case GPU_DRAW_BLEND_MINIMUM: value = fminf(source[i], old[i]); break;
      case GPU_DRAW_BLEND_MAXIMUM: value = fmaxf(source[i], old[i]); break;
      default: CHECK(false);
    }
    value = unit(value);
    if (is_srgb && i < 3) value = from_linear(value);
    const uint32_t byte = blue_first && i < 3 ? 2 - i : i;
    result |= (uint32_t)(value * 255.0f + 0.5f) << 8 * byte;
  }
  return result;
}

/* Software adapters blend in steps of 1/255: the color, a factor and each
 * product are rounded by themselves, half a step each. A wrong factor or
 * operation is much further off for some of the pixels. */
#define BLEND_TOLERANCE 3

static bool is_close(uint32_t a, uint32_t b) {
  for (uint32_t i = 0; i < 32; i += 8) {
    const int32_t difference = (int32_t)(a >> i & 0xFF) - (int32_t)(b >> i & 0xFF);
    if (difference < -BLEND_TOLERANCE || difference > BLEND_TOLERANCE) return false;
  }
  return true;
}

/* Alone, over pixels of all kinds. */
static void check_blend(const Draw *draw, const float source[4]) {
  static uint32_t before[SIZE * SIZE];
  uint64_t state = 1;
  for (uint32_t i = 0; i < SIZE * SIZE; i++) {
    before[i] = (uint32_t)sa_random(&state);
    if (i % 5 == 0) before[i] |= 0xFF0000FF;
    if (i % 7 == 0) before[i] &= 0x00FFFF00;
  }
  memcpy(at(TARGET), before, sizeof before);
  CHECK(add(draw));
  store();
  const Gpu_Draw_Blend *blend = &draw->record.blend;
  for (uint32_t i = 0; i < SIZE * SIZE; i++) {
    const uint32_t expected = blended(&draw->record, source, before[i]);
    if (is_close(pixel(i % SIZE, i / SIZE), expected)) continue;
    fprintf(stderr, "format 0x%x, color %u %u %u, alpha %u %u %u: %08x became %08x, not %08x\n",
            draw->record.format, blend->color.operation, blend->color.source,
            blend->color.destination, blend->alpha.operation, blend->alpha.source,
            blend->alpha.destination, before[i], pixel(i % SIZE, i / SIZE), expected);
    CHECK(false);
  }
}

#define IS_COLOR_CONSTANT(f) ((f) == 12 || (f) == 13)
#define IS_ALPHA_CONSTANT(f) ((f) == 14 || (f) == 15)
#define FUNCTION(...) ((Gpu_Draw_Blend_Function){__VA_ARGS__})
#define OVER FUNCTION(GPU_DRAW_BLEND_ADD, GPU_DRAW_FACTOR_SOURCE_ALPHA, \
                      GPU_DRAW_FACTOR_INVERSE_SOURCE_ALPHA)

static void test_blending(void) {
  static const uint32_t k_formats[] = {
      MAXWELL_COLOR_A8R8G8B8,    MAXWELL_COLOR_A8B8G8R8,    MAXWELL_COLOR_X8R8G8B8,
      MAXWELL_COLOR_X8B8G8R8,    MAXWELL_COLOR_A8RL8GL8BL8, MAXWELL_COLOR_A8BL8GL8RL8,
      MAXWELL_COLOR_X8RL8GL8BL8, MAXWELL_COLOR_X8BL8GL8RL8,
  };
  static const float k_source[4] = {0.9f, 0.3f, 0.05f, 0.6f};
  static const float k_constant[4] = {0.2f, 0.8f, 0.5f, 0.7f};
  restart();
  put_flat_program();
  Draw draw = blend_draw(0, k_source);
  Gpu_Draw_Blend *blend = &draw.record.blend;
  /* Every pair of factors, for color and for alpha. */
  uint32_t skipped = 0;
  for (uint32_t i = 0; i < 15 * 15; i++) {
    const uint32_t source = 1 + i / 15, destination = 1 + i % 15;
    blend->color = FUNCTION(1 + i % 3, source, destination);
    blend->alpha = FUNCTION(1 + i / 3 % 3, destination, source);
    memcpy(blend->constant, k_constant, sizeof k_constant);
    if ((IS_COLOR_CONSTANT(source) && IS_ALPHA_CONSTANT(destination)) ||
        (IS_ALPHA_CONSTANT(source) && IS_COLOR_CONSTANT(destination))) {
      CHECK(!draw_alone(&draw) && shows_nothing());
      skipped++;
      continue;
    }
    check_blend(&draw, k_source);
  }
  CHECK(skipped == 8);
  /* Each factor and operation on each kind of target. */
  for (uint32_t f = 0; f < sizeof k_formats / sizeof k_formats[0]; f++) {
    draw.record.format = k_formats[f];
    for (uint32_t factor = 1; factor <= 15; factor++) {
      blend->color = blend->alpha = FUNCTION(1 + factor % 3, 2, factor);
      check_blend(&draw, k_source);
      blend->color = FUNCTION(1, factor, 1);
      check_blend(&draw, k_source);
    }
    for (uint32_t operation = 4; operation <= 5; operation++) { /* any factors */
      blend->color = FUNCTION(operation, 12, 14);
      blend->alpha = FUNCTION(9 - operation, 1, 1);
      check_blend(&draw, k_source);
    }
  }
  draw.record.format = MAXWELL_COLOR_A8B8G8R8;

  /* Alpha takes the constant's alpha, by either name. */
  blend->color = FUNCTION(1, GPU_DRAW_FACTOR_CONSTANT_COLOR, 1);
  blend->alpha = FUNCTION(1, GPU_DRAW_FACTOR_CONSTANT_ALPHA, GPU_DRAW_FACTOR_INVERSE_CONSTANT_COLOR);
  check_blend(&draw, k_source);

  /* Constants are cut to [0, 1], and one that is no number is 0. */
  static const float k_white[4] = {1, 1, 1, 1};
  draw = blend_draw(0, k_white);
  blend->color = blend->alpha = FUNCTION(1, GPU_DRAW_FACTOR_CONSTANT_COLOR, 1);
  memcpy(blend->constant, (const float[]){7, -1, NAN, INFINITY}, 16);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF0000FF));

  /* Only the channels that are written. */
  blend->color = blend->alpha = FUNCTION(1, 2, 1);
  draw.record.color_mask = GPU_CLEAR_GREEN;
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, BACKGROUND | 0xFF00));
  CHECK(g_gpu.errors == 0);
}

/* Several blended draws in one pass. */
static void test_blending_order(void) {
  restart();
  put_flat_program();
  /* Half red, then half green over it: not the same the other way around. */
  static const float k_red[4] = {1, 0, 0, 0.5f}, k_green[4] = {0, 1, 0, 0.5f};
  const Draw plain = blend_draw(0x300, (const float[]){0, 0, 0, 1});
  Draw red = blend_draw(0x100, k_red), green = blend_draw(0x200, k_green);
  red.record.blend.color = green.record.blend.color = OVER;
  red.record.blend.alpha = green.record.blend.alpha = OVER;
  const uint64_t loads = counters().loads;
  CHECK(add(&plain) && add(&red) && add(&green));
  store();
  CHECK(counters().loads == loads + 1 && is_close(pixel(9, 9), 0x9F008040 | 0x00000000));
  CHECK(add(&plain) && add(&green) && add(&red));
  store();
  CHECK(is_close(pixel(9, 9), 0x9F004080));

  /* The constant changes between two draws, and is 0 for one of them. */
  Draw left = blend_draw(0x400, (const float[]){1, 1, 1, 1});
  left.record.blend.color = left.record.blend.alpha = FUNCTION(1, GPU_DRAW_FACTOR_CONSTANT_COLOR, 1);
  memcpy(left.record.blend.constant, (const float[]){1, 0, 1, 0}, 16);
  Draw middle = left, right = left;
  left.record.scissor_width = middle.record.scissor_width = right.record.scissor_width = 16;
  middle.record.scissor_x = 16;
  right.record.scissor_x = 32;
  memset(middle.record.blend.constant, 0, 16);
  right.record.blend.color = FUNCTION(1, GPU_DRAW_FACTOR_CONSTANT_ALPHA, 1);
  memcpy(right.record.blend.constant, (const float[]){0, 0, 0, 1}, 16);
  fill(TARGET, BACKGROUND);
  CHECK(add(&left) && add(&middle) && add(&right));
  store();
  CHECK(pixel(0, 0) == 0x00FF00FF && pixel(16, 0) == 0 && pixel(32, 0) == 0xFFFFFFFF &&
        pixel(48, 0) == BACKGROUND);

  /* Blended where the depth test lets it, on what was drawn before. */
  Draw near = blend_draw(0x100, k_red);
  near.record.blend = red.record.blend;
  near.record.scissor_width = 32;
  set_depth(&near, DEPTH, GPU_DRAW_COMPARE_LESS, true);
  Draw equal = near;
  equal.record.scissor_width = SIZE;
  fill(TARGET, 0xFF000000);
  fill_depth(DEPTH, 1.0f);
  CHECK(add(&near) && add(&equal)); /* on the left the second is not less */
  store();
  CHECK(is_close(pixel(0, 0), pixel(63, 63)) && is_close(pixel(0, 0), 0xBF000080));
  CHECK(depth_at(DEPTH, 0, 0) == 0.5f && depth_at(DEPTH, 63, 63) == 0.5f);

  /* A program without color that writes depth: there is nothing to blend. */
  Assembled program;
  sa_begin_fragment(&program);
  sa_header_bits(&program, 576, 4, 0);
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  fill_depth(DEPTH, 1.0f);
  CHECK(draw_alone(&near) && shows_nothing() && depth_at(DEPTH, 0, 0) == 0.5f);
}

static void put_indices(uint32_t size, const uint32_t *values, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) memcpy(at(INDICES) + i * size, &values[i], size);
}

static void test_indices(void) {
  restart();
  for (uint32_t size = 1; size <= 4; size *= 2) {
    /* The four corners are vertices 200 to 203. */
    const Vertex corners[] = {corner(8, 8, 0, 1, 0), corner(24, 8, 0, 1, 0), corner(8, 40, 0, 1, 0),
                              corner(24, 40, 0, 1, 0)};
    memset(at(VERTICES), 0, 300 * sizeof(Vertex));
    put_vertices(200, corners, 4);
    Draw draw = vertex_draw(300);
    put_indices(size, (const uint32_t[]){200, 201, 202, 202, 201, 203}, 6);
    set_indices(&draw, size, 6);
    CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 24, 40, 0xFF00FF00));
    put_indices(size, (const uint32_t[]){150, 151, 152, 152, 151, 153}, 6);
    draw.record.vertex_offset = 50;
    CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 24, 40, 0xFF00FF00));
    put_indices(size, (const uint32_t[]){250, 251, 252, 252, 251, 253}, 6);
    draw.record.vertex_offset = -50;
    CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 24, 40, 0xFF00FF00));
    draw.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_STRIP;
    draw.record.count = 4;
    put_indices(size, (const uint32_t[]){250, 251, 252, 253}, 4);
    CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 24, 40, 0xFF00FF00));
    draw.record.vertex_offset = -251;
    CHECK(!draw_alone(&draw) && shows_nothing());
  }

  /* Too far apart for 16 bits. */
  const uint32_t far = 70000;
  put_rectangle(0, 8, 8, 24, 40, 0, 1, 0);
  put_rectangle(far, 0, 0, 64, 64, 1, 0, 0);
  Draw wide = vertex_draw(far + 6);
  put_indices(4, (const uint32_t[]){0, 1, 2, far, far + 1, far + 2, 3, 4, 5}, 9);
  set_indices(&wide, 4, 9);
  CHECK(draw_alone(&wide) && pixel(2, 2) == 0xFF0000FF && pixel(20, 38) == 0xFF00FF00);

  /* The highest number in a strip, which would start a new one in WebGPU. */
  for (uint32_t size = 1; size <= 4; size *= 2) {
    const uint32_t highest = size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF;
    Draw draw = vertex_draw(4);
    put_vertices(0, (const Vertex[]){corner(8, 8, 0, 1, 0), corner(24, 8, 0, 1, 0),
                                     corner(8, 40, 0, 1, 0), corner(24, 40, 0, 1, 0)}, 4);
    put_indices(size, (const uint32_t[]){highest - 3, highest - 2, highest - 1, highest}, 4);
    set_indices(&draw, size, 4);
    draw.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_STRIP;
    draw.record.vertex_offset = -(int32_t)(highest - 3);
    CHECK(draw_alone(&draw) == (size != 4));
    CHECK(size == 4 ? shows_nothing() : shows_rectangle(8, 8, 24, 40, 0xFF00FF00));
  }
}

static void test_topologies(void) {
  restart();
  put_vertices(0, (const Vertex[]){corner(4.5f, 4.5f, 1, 1, 1), corner(40.5f, 4.5f, 1, 1, 1),
                                   corner(40.5f, 30.5f, 1, 1, 1), corner(4.5f, 30.5f, 1, 1, 1)}, 4);
  Draw draw = vertex_draw(4);
  draw.record.topology = MAXWELL_TOPOLOGY_POINTS;
  CHECK(draw_alone(&draw));
  uint32_t count = 0;
  for (uint32_t i = 0; i < SIZE * SIZE; i++) count += pixel(i % SIZE, i / SIZE) != BACKGROUND;
  CHECK(count == 4 && pixel(4, 4) == 0xFFFFFFFF && pixel(40, 30) == 0xFFFFFFFF);
  draw.record.topology = MAXWELL_TOPOLOGY_LINES; /* 0 to 1, 2 to 3 */
  CHECK(draw_alone(&draw) && pixel(20, 4) == 0xFFFFFFFF && pixel(20, 30) == 0xFFFFFFFF);
  CHECK(pixel(40, 15) == BACKGROUND && pixel(20, 15) == BACKGROUND);
  draw.record.topology = MAXWELL_TOPOLOGY_LINE_STRIP;
  CHECK(draw_alone(&draw) && pixel(20, 4) == 0xFFFFFFFF && pixel(20, 30) == 0xFFFFFFFF);
  CHECK(pixel(40, 15) == 0xFFFFFFFF && pixel(20, 15) == BACKGROUND);
  draw.record.topology = 7; /* quads */
  CHECK(!draw_alone(&draw) && shows_nothing());
}

/* Corners of a clockwise hexagon, which a fan from any of them fills. */
static void put_hexagon(uint32_t first, float green, float blue) {
  static const float k_corners[6][2] = {{8, 8}, {40, 8}, {56, 32}, {40, 56}, {8, 56}, {0, 32}};
  for (uint32_t i = 0; i < 6; i++) {
    const Vertex vertex = corner(k_corners[i][0], k_corners[i][1], 0, green, blue);
    put_vertices(first + i, &vertex, 1);
  }
}
/* `filled`: how many of its triangles are there, from corner 0 on. */
static bool shows_hexagon(uint32_t filled, uint32_t color) {
  static const uint32_t k_inside[4][2] = {{44, 24}, {44, 40}, {20, 50}, {3, 32}};
  for (uint32_t i = 0; i < 4; i++) {
    const uint32_t value = pixel(k_inside[i][0], k_inside[i][1]);
    if (value != (i < filled ? color : BACKGROUND)) return false;
  }
  return pixel(60, 10) == BACKGROUND && pixel(1, 60) == BACKGROUND;
}

static void test_fans(void) {
  restart();
  memset(at(VERTICES), 0, 310 * sizeof(Vertex));
  put_hexagon(0, 1, 0);
  Draw draw = vertex_draw(6);
  draw.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
  CHECK(draw_alone(&draw) && shows_hexagon(4, 0xFF00FF00));
  /* As many triangles as corners but two; fewer than three corners are none. */
  for (uint32_t count = 0; count <= 6; count++) {
    draw.record.count = count;
    CHECK(draw_alone(&draw) == (count >= 3));
    CHECK(count < 3 ? shows_nothing() : shows_hexagon(count - 2, 0xFF00FF00));
  }
  /* From another vertex on, and through indices of each size. */
  put_hexagon(200, 0, 1);
  draw = vertex_draw(300);
  draw.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
  draw.record.first = 200;
  draw.record.count = 6;
  CHECK(draw_alone(&draw) && shows_hexagon(4, 0xFFFF0000));
  draw.record.first = 0;
  for (uint32_t size = 1; size <= 4; size *= 2) {
    Draw indexed = draw;
    put_indices(size, (const uint32_t[]){150, 151, 152, 153, 154, 155}, 6);
    set_indices(&indexed, size, 6);
    indexed.record.vertex_offset = 50;
    CHECK(draw_alone(&indexed) && shows_hexagon(4, 0xFFFF0000));
    indexed.record.vertex_offset = -151;
    CHECK(!draw_alone(&indexed) && shows_nothing());
  }
  /* The highest number is a vertex like any other. */
  put_indices(2, (const uint32_t[]){65530, 65531, 65532, 65533, 65534, 65535}, 6);
  Draw high = draw;
  set_indices(&high, 2, 6);
  high.record.vertex_offset = 200 - 65530;
  CHECK(draw_alone(&high) && shows_hexagon(4, 0xFFFF0000));

  /* Culling: as a list, either way up. */
  put_hexagon(0, 1, 0);
  for (uint32_t i = 0; i < 12; i++) {
    Draw culling = vertex_draw(6);
    culling.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
    const bool flipped = i / 6 != 0;
    if (flipped) culling.record.viewport_scale[1] = 32.0f;
    culling.record.front_is_clockwise = i / 3 % 2;
    culling.record.cull = i % 3;
    const bool is_front = (culling.record.front_is_clockwise != 0) != flipped;
    const bool culled =
        culling.record.cull == (is_front ? GPU_DRAW_CULL_FRONT : GPU_DRAW_CULL_BACK);
    CHECK(draw_alone(&culling) && pixel(44, flipped ? 39 : 24) == (culled ? BACKGROUND : 0xFF00FF00));
    CHECK(pixel(3, 32) == (culled ? BACKGROUND : 0xFF00FF00));
  }

  /* Corners in more than one piece of indices, and more than 16 bits can
   * name: a disk around the picture's center, with a hole for the last piece. */
  const uint32_t corners[2] = {1001, 70001};
  for (uint32_t i = 0; i < 2; i++) {
    const uint32_t count = corners[i];
    const Vertex center = corner(32, 32, 0, 1, 0);
    put_vertices(0, &center, 1);
    for (uint32_t k = 1; k < count; k++) { /* three quarters of it, clockwise from the right */
      const float angle = 4.712389f * (float)(k - 1) / (float)(count - 2);
      const Vertex rim = corner(32 + 30 * cosf(angle), 32 + 30 * sinf(angle), 0, 1, 0);
      put_vertices(k, &rim, 1);
    }
    Draw disk = vertex_draw(count);
    disk.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
    CHECK(draw_alone(&disk));
    for (uint32_t y = 0; y < SIZE; y++) {
      for (uint32_t x = 0; x < SIZE; x++) {
        const float dx = (float)x + 0.5f - 32, dy = (float)y + 0.5f - 32;
        const float radius = sqrtf(dx * dx + dy * dy);
        if (fabsf(radius - 30) < 0.5f) continue;
        const bool inside = radius < 30 && !(dx > 0 && dy < 0);
        CHECK(pixel(x, y) == (inside ? 0xFF00FF00 : BACKGROUND));
      }
    }
  }
  /* More triangles than the stream buffer has room for. */
  Draw large = vertex_draw(6);
  large.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
  large.record.count = 700000;
  CHECK(!draw_alone(&large) && shows_nothing());
  large.record.count = UINT32_MAX;
  CHECK(!draw_alone(&large) && shows_nothing());

  /* Flat inputs: each triangle has the color of its first corner that is not
   * the shared one. */
  Assembled program;
  sa_begin_fragment(&program);
  sa_interpolate(&program, 0, 1);
  for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_IPA_CONSTANT(i, SA_GENERIC(0) + 4 * i));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  put_vertices(0, (const Vertex[]){corner(0, 0, 1, 1, 1), corner(64, 0, 1, 0, 0),
                                   corner(64, 64, 0, 1, 0), corner(0, 64, 0, 0, 1)}, 4);
  Draw flat = vertex_draw(4);
  flat.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
  CHECK(draw_alone(&flat) && pixel(50, 10) == 0xFF0000FF && pixel(10, 50) == 0xFF00FF00);
  flat.record.flat_takes_last = 1;
  CHECK(!draw_alone(&flat) && shows_nothing());

  /* The program reads vertex numbers: 0 is the color at 0x30, and so on. */
  put_plain_programs();
  sa_table_vertex_program(&program);
  put_program(VERTEX_PROGRAM, &program);
  const float table[6][4] = {{-1, 1, 0, 1}, {1, 1, 0, 1}, {-1, -1, 0, 1},
                             {0, 1, 0, 1},  {0, 1, 0, 1}, {0, 1, 0, 1}};
  memcpy(at(CONSTANTS), table, sizeof table);
  Draw numbers = plain_draw();
  numbers.record.topology = MAXWELL_TOPOLOGY_TRIANGLE_FAN;
  add_constant(&numbers, 0, 1, CONSTANTS, 0x60);
  CHECK(draw_alone(&numbers) && pixel(0, 0) == 0xFF00FF00 && pixel(40, 30) == BACKGROUND);
  numbers.record.first = 1; /* they are the vertices' own: 1 to 3, a line */
  CHECK(draw_alone(&numbers) && pixel(0, 0) == BACKGROUND);
}

/* A second stream with one attribute, shown as the color. */
static void test_attribute_formats(void) {
#define A(size) MAXWELL_ATTRIBUTE_SIZE_##size
#define T(type) MAXWELL_ATTRIBUTE_TYPE_##type
#define ONE 0x3F800000u
#define FIFTH 0x3E4CCCCDu
  static const struct {
    uint32_t size, type;
    uint32_t words[4];
    uint32_t color; /* missing components are 0, 0, 1 */
    bool swap, integer;
  } k_cases[] = {
      {A(32_32_32_32), T(FLOAT), {ONE, FIFTH, 0, FIFTH}, 0x330033FF, false, false},
      {A(32_32_32), T(FLOAT), {ONE, FIFTH, ONE, 0}, 0xFFFF33FF, false, false},
      {A(32_32), T(FLOAT), {FIFTH, ONE, ONE, 0}, 0xFF00FF33, false, false},
      {A(32), T(FLOAT), {FIFTH, ONE, ONE, 0}, 0xFF000033, false, false},
      {A(16_16_16_16), T(FLOAT), {0x3C003C00, 0x3C000000}, 0xFF00FFFF, false, false},
      {A(16_16), T(FLOAT), {0x3C000000}, 0xFF00FF00, false, false},
      {A(16_16_16_16), T(UNORM), {0x3333FFFF, 0xFFFF0000}, 0xFF0033FF, false, false},
      {A(16_16), T(UNORM), {0x3333FFFF}, 0xFF0033FF, false, false},
      {A(16_16_16_16), T(SNORM), {0x80007FFF, 0x7FFF7FFF}, 0xFFFF00FF, false, false},
      {A(16_16), T(SNORM), {0x7FFF8001}, 0xFF00FF00, false, false},
      {A(8_8_8_8), T(UNORM), {0x80FF3366}, 0x80FF3366, false, false},
      {A(8_8_8_8), T(SNORM), {0x7F80007F}, 0xFF0000FF, false, false},
      {A(8_8_8_8), T(UNORM), {0x80FF3366}, 0x806633FF, true, false},
      /* Integers: shown as (value << 23), which is 1.0 for 127. */
      {A(32_32_32_32), T(UINT), {127, 0, 127, 127}, 0xFFFF00FF, false, true},
      {A(32_32_32), T(UINT), {0, 127, 127}, 0x00FFFF00, false, true},
      {A(32_32), T(SINT), {127, 127}, 0x0000FFFF, false, true},
      {A(32), T(SINT), {127}, 0x000000FF, false, true},
      {A(32), T(UINT), {127}, 0x000000FF, false, true},
      {A(32_32), T(UINT), {0, 127}, 0x0000FF00, false, true},
      {A(32_32_32), T(SINT), {127, 0, 127}, 0x00FF00FF, false, true},
      {A(32_32_32_32), T(SINT), {0, 127, 0, 127}, 0xFF00FF00, false, true},
      {A(16_16_16_16), T(UINT), {127, 127u << 16}, 0xFF0000FF, false, true},
      {A(16_16_16_16), T(SINT), {127u << 16, 127}, 0x00FFFF00, false, true},
      {A(16_16), T(UINT), {127u << 16}, 0x0000FF00, false, true},
      {A(16_16), T(SINT), {127}, 0x000000FF, false, true},
      {A(8_8_8_8), T(UINT), {0x7F007F00}, 0xFF00FF00, false, true},
      {A(8_8_8_8), T(SINT), {0x007F007F}, 0x00FF00FF, false, true},
  };
  restart();
  Assembled floats, integers;
  for (uint32_t kind = 0; kind < 2; kind++) {
    Assembled *program = kind ? &integers : &floats;
    sa_begin_vertex(program);
    sa_op(program, SA_ALD(0, SA_GENERIC(0), 3));
    sa_op(program, SA_ALD(4, SA_GENERIC(7), 4));
    sa_op(program, SA_MOV32I(3, ONE));
    for (uint32_t i = 4; kind && i < 8; i++) sa_op(program, SA_SHL_I(i, i, 23));
    sa_op(program, SA_AST(SA_POSITION, 0, 4));
    sa_op(program, SA_AST(SA_GENERIC(0), 4, 4));
    sa_op(program, SA_EXIT);
  }
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  for (uint32_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    put_program(VERTEX_PROGRAM, k_cases[i].integer ? &integers : &floats);
    for (uint32_t k = 0; k < 6; k++) memcpy(at(0x300000) + 8 + k * 32, k_cases[i].words, 16);
    Draw draw = vertex_draw(6);
    draw.record.attribute_count = 1;
    add_stream(&draw, 21, 32, 0x300000, 6 * 32);
    add_attribute(&draw, 7, attribute(21, 8, k_cases[i].size, k_cases[i].type) |
                                (k_cases[i].swap ? MAXWELL_ATTRIBUTE_SWAP_RED_BLUE : 0u));
    CHECK(draw_alone(&draw));
    if (pixel(30, 30) != k_cases[i].color) {
      fprintf(stderr, "attribute case %u: %08x, not %08x\n", i, pixel(30, 30), k_cases[i].color);
      CHECK(false);
    }
  }

  /* Without the attribute: 0, 0, 0, 1. From a stream with no memory: 0. */
  put_program(VERTEX_PROGRAM, &floats);
  Draw draw = vertex_draw(6);
  CHECK(draw_alone(&draw) && pixel(30, 30) == 0xFF000000);
  add_stream(&draw, 3, 16, 0, 0);
  draw.streams[1].memory = (Gpu_Memory){0};
  add_attribute(&draw, 7, attribute(3, 0, A(32_32_32_32), T(FLOAT)));
  CHECK(draw_alone(&draw) && pixel(30, 30) == 0x00000000);
  /* One value for every vertex: a stride of 0. */
  memcpy(at(0x300000), (const uint32_t[]){FIFTH, ONE, 0, ONE}, 16);
  draw.streams[1] = (Gpu_Draw_Stream){3, 0, add_range(&draw, 0x300000, 16)};
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF00FF33));
  /* The last vertices past the end of the stream: 0. */
  draw.streams[1].stride = 16;
  for (uint32_t k = 0; k < 6; k++) memcpy(at(0x300000) + k * 16, (const uint32_t[]){ONE, ONE, ONE, ONE}, 16);
  draw.streams[1].memory.size = draw.ranges[draw.streams[1].memory.first_range].size = 48;
  CHECK(draw_alone(&draw) && pixel(2, 2) == 0xFFFFFFFF && pixel(62, 62) == 0);
#undef A
#undef T
}

/* c1 and c3 of the fragment stage: color = c1[0].xyz + c3 at the offset in
 * c1[1].x, and alpha 1. */
static void put_constant_program(void) {
  Assembled program;
  sa_begin_fragment(&program);
  sa_op(&program, SA_MOV_C(4, SA_C(1, 16)));
  for (uint32_t i = 0; i < 3; i++) {
    sa_op(&program, SA_LDC(8, 3, 4, 4 * i));
    sa_op(&program, SA_FADD_C(i, 8, SA_C(1, 4 * i)));
  }
  sa_op(&program, SA_MOV32I(3, ONE));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
}

static void test_constants(void) {
  restart();
  put_constant_program();
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  const uint32_t low[5] = {0, ONE, 0, 0, 0x1F0};
  memcpy(at(FRAGMENT_CONSTANTS), low, sizeof low);
  const uint32_t high[3] = {ONE, 0, FIFTH};
  memset(at(CONSTANTS), 0, 0x2000);
  memcpy(at(CONSTANTS) + 0x1F0, high, sizeof high);
  Draw draw = vertex_draw(6);
  add_constant(&draw, 0, 1, VERTICES, 0x100); /* the vertex stage reads none */
  CHECK(draw_alone(&draw) && pixel(1, 1) == 0xFF000000); /* not bound: 0 */
  add_constant(&draw, 1, 1, FRAGMENT_CONSTANTS, 20);
  add_constant(&draw, 1, 3, CONSTANTS, 0x1FC);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF33FFFF));
  /* Bound to nothing: 0. */
  const Gpu_Memory bound = draw.constants[2].memory;
  draw.constants[2].memory = (Gpu_Memory){0};
  CHECK(draw_alone(&draw) && pixel(1, 1) == 0xFF00FF00);
  draw.constants[2].memory = bound;
  const uint32_t pipelines = counters().pipelines;
  /* Cut off before the last word; a size that rounds to the same shader. */
  draw.constants[2].memory.size = draw.ranges[draw.constants[2].memory.first_range].size = 0x1F8;
  CHECK(draw_alone(&draw) && pixel(1, 1) == 0xFF00FFFF);
  CHECK(counters().pipelines == pipelines);
  /* Twice the size is another one. */
  draw.constants[2].memory.size = draw.ranges[draw.constants[2].memory.first_range].size = 0x201;
  CHECK(draw_alone(&draw) && pixel(1, 1) == 0xFF33FFFF);
  CHECK(counters().pipelines == pipelines + 1);

  /* Changed between two draws of one pass: each has its own. */
  fill(TARGET, BACKGROUND);
  draw.record.scissor_width = 32;
  CHECK(add(&draw));
  memcpy(at(FRAGMENT_CONSTANTS), (const uint32_t[]){0, 0, ONE, 0, 0x800}, 20);
  draw.record.scissor_x = 32;
  CHECK(add(&draw));
  memset(at(FRAGMENT_CONSTANTS), 0, 20);
  store();
  CHECK(pixel(31, 9) == 0xFF33FFFF && pixel(32, 9) == 0xFFFF0000);

  /* Seven buffers are the most, with the renderer's own. */
  for (uint32_t used = 7; used <= 8; used++) {
    Assembled program;
    sa_begin_fragment(&program);
    for (uint32_t i = 0; i < used; i++) sa_op(&program, SA_MOV_C(i % 3, SA_C(2 * i, 0)));
    sa_op(&program, SA_MOV32I(3, ONE));
    sa_op(&program, SA_EXIT);
    put_program(FRAGMENT_PROGRAM, &program);
    draw = vertex_draw(6);
    for (uint32_t i = 0; i < used; i++) {
      memcpy(at(CONSTANTS) + 0x100 * i, &(uint32_t){i == used - 1 ? ONE : 0}, 4);
      add_constant(&draw, 1, 2 * i, CONSTANTS + 0x100 * i, 16);
    }
    CHECK(draw_alone(&draw) == (used == 7));
    CHECK(used == 8 || pixel(1, 1) == 0xFF0000FF);
  }
}

static void test_targets(void) {
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  /* Two targets in turn: storing comes between them. */
  Draw first = vertex_draw(6), second = vertex_draw(6);
  second.ranges[second.record.target.first_range].guest_pa = OTHER_TARGET;
  second.record.scissor_width = 10;
  fill(TARGET, BACKGROUND);
  fill(OTHER_TARGET, 0x11111111);
  CHECK(add(&first) && add(&first) && counters().stores == 0);
  CHECK(add(&second) && counters().stores == 1 && counters().loads == 2);
  CHECK(shows_rectangle(0, 0, 64, 64, 0xFFFFFFFF));
  store();
  uint32_t value[2];
  memcpy(value, at(OTHER_TARGET) + 9 * 4, 8);
  CHECK(value[0] == 0xFFFFFFFF && value[1] == 0x11111111);

  /* A smaller, block-linear target in two pieces, 50 by 37 pixels. */
  Draw block = vertex_draw(6);
  Gpu_Command_Draw *record = &block.record;
  const uint32_t first_range = record->range_count;
  block.ranges[first_range] = (Gpu_Range){OTHER_TARGET + 0x4000, 0x1000};
  block.ranges[first_range + 1] = (Gpu_Range){OTHER_TARGET, 0x4000};
  record->range_count += 2;
  record->target = (Gpu_Surface){.layout = GPU_SURFACE_BLOCK_LINEAR, .first_range = first_range,
                                 .range_count = 2, .pitch = 256, .rows = 37, .block_height_log2 = 1};
  record->width = 50;
  record->height = 37;
  record->scissor_x = 13;
  record->scissor_y = 9;
  record->scissor_width = 30;
  record->scissor_height = 21;
  memset(at(OTHER_TARGET), 0x22, 0x5000);
  CHECK(add(&block));
  store();
  Gpu_Surface surface = record->target;
  surface.first_range = 0;
  Gpu_Surface_View view;
  CHECK(gpu_surface_open(&surface, &block.ranges[first_range], 2, &view));
  for (uint32_t y = 0; y < 37; y++) {
    for (uint32_t x = 0; x < 64; x++) {
      uint32_t shown;
      gpu_surface_read(&view, x * 4, y, (uint8_t *)&shown, 4);
      CHECK(shown == (x >= 13 && x < 43 && y >= 9 && y < 30 ? 0xFFFFFFFF : 0x22222222));
    }
  }

  /* It is one target, wherever its ranges are in the record. */
  uint64_t stores = counters().stores;
  CHECK(add(&block) && add(&block) && counters().stores == stores);
  store();
  /* The same width, but other rows: another texture. */
  Draw low = vertex_draw(6);
  low.record.height = low.record.scissor_height = low.record.target.rows = 20;
  fill(TARGET, BACKGROUND);
  CHECK(add(&low));
  store();
  CHECK(pixel(63, 19) == 0xFFFFFFFF && pixel(0, 20) == BACKGROUND);
  CHECK(draw_alone(&first) && shows_rectangle(0, 0, 64, 64, 0xFFFFFFFF));
}

/* What a draw reads and the open pass has drawn: in memory first. Memory
 * right before and after the target does not count. */
static void test_overlaps(void) {
  static const struct {
    int32_t offset; /* from the target's start; the memory has 144 bytes */
    bool overlaps;
  } k_cases[] = {{-144, false}, {-140, true},          {0, true},
                 {8192, true},  {SIZE * SIZE * 4 - 4, true}, {SIZE * SIZE * 4, false}};
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  for (uint32_t i = 0; i < 6; i++) memcpy(at(INDICES) + 4 * i, &i, 4);
  for (uint32_t i = 0; i < 6; i++) {
    for (uint32_t kind = 0; kind < 3; kind++) {
      Draw draw = vertex_draw(6);
      const uint32_t target = OTHER_TARGET;
      draw.ranges[draw.record.target.first_range].guest_pa = target;
      CHECK(add(&draw));
      const uint64_t stores = counters().stores;
      const uint64_t memory = (uint64_t)((int64_t)target + k_cases[i].offset);
      uint32_t range = draw.streams[0].memory.first_range; /* 144 bytes too */
      if (kind == 1) {
        set_indices(&draw, 4, 6);
        range = draw.record.indices.first_range;
        draw.ranges[range].size = draw.record.indices.size = 144;
      } else if (kind == 2) {
        add_constant(&draw, 1, 5, CONSTANTS, 16); /* not the first one */
        add_constant(&draw, 1, 6, CONSTANTS, 144);
        range = draw.constants[1].memory.first_range;
      }
      draw.ranges[range].guest_pa = memory;
      (void)add(&draw);
      CHECK(counters().stores == stores + (k_cases[i].overlaps ? 1u : 0u));
      store();
    }
  }
}

/* More than one window of pixels, which is loaded and stored in strips. */
static void test_large_target(void) {
  enum { WIDTH = 1000, HEIGHT = 700, PITCH = 4096, PLACE = 0x1000000, DEPTHS = 0x1400000 };
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 0, 0);
  Draw draw = vertex_draw(6);
  Gpu_Command_Draw *record = &draw.record;
  draw.ranges[record->target.first_range] = (Gpu_Range){PLACE, PITCH * HEIGHT};
  record->target.pitch = PITCH;
  record->target.rows = record->height = HEIGHT;
  record->width = WIDTH;
  record->scissor_width = WIDTH - 200;
  record->scissor_height = HEIGHT - 10;
  record->scissor_x = 100;
  record->scissor_y = 5;
  record->viewport_scale[0] = record->viewport_offset[0] = WIDTH / 2.0f;
  record->viewport_offset[1] = HEIGHT / 2.0f;
  record->viewport_scale[1] = -(HEIGHT / 2.0f);
  /* A half-transparent color would show a row that was loaded wrongly; so
   * does leaving out a channel. */
  record->color_mask = GPU_CLEAR_RED;
  for (uint32_t i = 0; i < PITCH * HEIGHT / 4; i++) {
    const uint32_t value = i * 0x9E3779B1u;
    memcpy(at(PLACE) + i * 4, &value, 4);
    const float depth = (float)(value >> 8) / 16777216.0f;
    memcpy(at(DEPTHS) + i * 4, &depth, 4);
  }
  set_depth(&draw, DEPTHS, GPU_DRAW_COMPARE_ALWAYS, true);
  draw.ranges[record->depth.surface.first_range].size = PITCH * HEIGHT;
  record->depth.surface.pitch = PITCH;
  record->depth.surface.rows = HEIGHT;
  CHECK(add(&draw));
  store();
  for (uint32_t i = 0; i < PITCH * HEIGHT / 4; i++) {
    const uint32_t x = i % (PITCH / 4), y = i / (PITCH / 4);
    uint32_t value;
    memcpy(&value, at(PLACE) + i * 4, 4);
    const bool inside = x >= 100 && x < WIDTH - 100 && y >= 5 && y < HEIGHT - 5;
    CHECK(value == (i * 0x9E3779B1u | (inside ? 0xFFu : 0u)));
    float depth;
    memcpy(&depth, at(DEPTHS) + i * 4, 4);
    CHECK(depth == (inside ? 0.5f : (float)(i * 0x9E3779B1u >> 8) / 16777216.0f));
  }

  /* As wide as they get. */
  draw = vertex_draw(6);
  draw.record.width = 8192;
  draw.record.height = draw.record.scissor_height = draw.record.target.rows = 1;
  draw.record.target.pitch = 8192 * 4;
  draw.record.scissor_x = 8191;
  draw.record.scissor_width = 1;
  draw.record.viewport_scale[0] = draw.record.viewport_offset[0] = 4096;
  draw.ranges[0] = (Gpu_Range){PLACE, 8192 * 4};
  memset(at(PLACE), 0, 8192 * 4);
  CHECK(add(&draw));
  store();
  CHECK(*at(PLACE + 8191 * 4) == 0xFF && *at(PLACE + 8190 * 4) == 0);
}

/* A piece of every skip, and that it leaves the target alone. */
/* Translated, but a record cannot say yet which texture. */
/* ---- Textures ----------------------------------------------------------- */

/* All of the memory, at this address of this space. */
#define TEXTURE_SPACE 3u
#define TEXTURE_VA 0x1000000000ull
#define SCATTERED_VA 0x2000000000ull
#define SAMPLE_WORD 8u /* the handle's place in its constant buffer */

typedef struct Words {
  uint32_t w[TEXTURE_DESCRIPTOR_WORDS];
} Words;

static void observe_map(uint64_t gpu_va, uint64_t size, uint32_t count, const Gpu_Range *ranges) {
  static struct {
    Gpu_Command_Map record;
    Gpu_Range ranges[GPU_COMMAND_MAX_RANGES];
  } map;
  map.record = (Gpu_Command_Map){
      .header = {GPU_COMMAND_MAP, (uint32_t)(sizeof map.record + count * sizeof *ranges)},
      .gpu_va = gpu_va, .size = size, .space = TEXTURE_SPACE, .range_count = count};
  if (count > 0) memcpy(map.ranges, ranges, count * sizeof *ranges);
  guest_draw_observe(g_draw, &map.record.header);
}

static void observe_fence(void) {
  const Gpu_Command_Syncpoint fence = {.header = {GPU_COMMAND_SYNCPOINT, sizeof fence}};
  if (guest_draw_blocks(g_draw, &fence.header)) store();
  guest_draw_observe(g_draw, &fence.header);
}

/* 2D, RGBA8, all its levels in view. Block-linear if `pitch` is 0. */
static Words texture_header(uint32_t guest_pa, uint32_t width, uint32_t height, uint32_t block_height,
                            uint32_t pitch, uint32_t levels) {
  const uint64_t va = TEXTURE_VA + guest_pa;
  Words words = {{0x08 | 02222u << 7 | 05432u << 19, (uint32_t)va,
                  (uint32_t)(va >> 32) | (pitch ? 2u : 3u) << 21,
                  pitch ? pitch / 32 : block_height << 3 | (levels - 1) << 28,
                  (width - 1) | 1u << 23, (height - 1) | 1u << 31, 0, (levels - 1) << 4}};
  return words;
}

static Words with_format(Words words, uint32_t number, uint32_t type) {
  words.w[0] = (words.w[0] & ~0x7FFFFu) | number | type * 01111u << 7;
  return words;
}

/* Clamped, nearest, all levels, converts sRGB. */
static const Words k_nearest = {{2u | 2u << 3 | 1u << 13, 1u | 1u << 4 | 2u << 6, 0xFFFu << 12}};
static const Words k_linear = {{2u | 2u << 3 | 1u << 13, 2u | 2u << 4 | 3u << 6, 0xFFFu << 12}};

static void put_header(uint32_t index, Words words) { memcpy(at(HEADERS) + index * 32, words.w, 32); }
static void put_sampler(uint32_t index, Words words) { memcpy(at(SAMPLERS) + index * 32, words.w, 32); }
static void put_handle(uint32_t place, uint32_t header, uint32_t sampler) {
  const uint32_t handle = header | sampler << 20;
  memcpy(at(HANDLES) + place * 256 + SAMPLE_WORD * 4, &handle, 4);
}

/* Attribute 0's first two components are the coordinates; `op` samples to 0. */
static void put_sampling_program(uint64_t op) {
  Assembled program;
  sa_begin_fragment(&program);
  sa_interpolate(&program, 0, 2);
  sa_op(&program, SA_IPA_PASS(4, SA_POSITION + 12));
  sa_op(&program, SA_RCP(4, 4));
  sa_op(&program, SA_IPA_MULTIPLY(0, SA_GENERIC(0) + 0, 4));
  sa_op(&program, SA_IPA_MULTIPLY(1, SA_GENERIC(0) + 4, 4));
  sa_op(&program, SA_IPA_MULTIPLY(5, SA_GENERIC(0) + 8, 4)); /* a level or a bias */
  sa_op(&program, op);
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
}
#define SAMPLE SA_TEX(0, 0, 255, SAMPLE_WORD, 15)
#define SAMPLE_LEVEL (SA_TEX(0, 0, 5, SAMPLE_WORD, 15) | SA_TEX_LL)

static void put_textured(uint32_t first, float x0, float y0, float x1, float y1, float u0, float v0,
                         float u1, float v1, float level) {
  const Vertex a = corner(x0, y0, u0, v0, level), b = corner(x1, y0, u1, v0, level);
  const Vertex c = corner(x0, y1, u0, v1, level), d = corner(x1, y1, u1, v1, level);
  put_vertices(first, (const Vertex[]){a, b, c, c, b, d}, 6);
}

/* With the handle at `place`. Six vertices of twelve. */
static Draw textured_draw(uint32_t place) {
  Draw draw = vertex_draw(12);
  draw.record.count = 6;
  add_constant(&draw, 1, 2, HANDLES + place * 256, 256);
  draw.record.textures = (Gpu_Draw_Textures){.header_pool = TEXTURE_VA + HEADERS,
                                             .sampler_pool = TEXTURE_VA + SAMPLERS,
                                             .header_last = 0x7FF,
                                             .sampler_last = 0x7FF,
                                             .space = TEXTURE_SPACE,
                                             .constant_slot = 2};
  return draw;
}

/* Header 0, sampler 0 (nearest) and 1 (linear), handle 0 for both 0. */
static void restart_textures(void) {
  restart();
  observe_map(TEXTURE_VA, MEMORY, 1, &(Gpu_Range){0, MEMORY});
  memset(at(HEADERS), 0, 0x20000);
  put_sampler(0, k_nearest);
  put_sampler(1, k_linear);
  put_handle(0, 0, 0);
  put_sampling_program(SAMPLE);
}

/* Where byte x of row y of a level is. Block-linear: GOBs of 64 bytes by 8
 * rows, in blocks one GOB wide; in a GOB, bits x0-3 y0 x4 y1 y2 x5. */
static uint32_t place_of(const Texture_Info *info, const Texture_Level *level, uint32_t x, uint32_t y) {
  if (info->pitch) return (uint32_t)level->offset + y * info->pitch + x;
  const uint32_t gobs = 1u << level->block_height_log2;
  const uint32_t across = (level->row_bytes + 63) / 64;
  const uint32_t gob = (y / 8 / gobs * across + x / 64) * gobs + y / 8 % gobs;
  return (uint32_t)level->offset + gob * 512 + (x & 15) + (y & 1) * 16 + (x >> 4 & 1) * 32 +
         (y >> 1 & 3) * 64 + (x >> 5 & 1) * 256;
}

static Texture_Info info_of(Words words) {
  Texture_Info info;
  uint32_t failed;
  CHECK_OK(texture_decode_header(words.w, &info, &failed));
  return info;
}

/* One texel or block. */
static void put_block(const Texture_Info *info, uint32_t level_number, uint32_t guest_pa, uint32_t x,
                      uint32_t y, const void *bytes) {
  const uint32_t size = texture_format_block_bytes((Texture_Format)info->format);
  Texture_Level level;
  texture_level(info, level_number, &level);
  for (uint32_t i = 0; i < size; i++) {
    *at(guest_pa + place_of(info, &level, x * size + i, y)) = ((const uint8_t *)bytes)[i];
  }
}

static void put_solid(Words words, uint32_t level_number, uint32_t guest_pa, uint32_t color) {
  const Texture_Info info = info_of(words);
  Texture_Level level;
  texture_level(&info, level_number, &level);
  for (uint32_t y = 0; y < level.height; y++) {
    for (uint32_t x = 0; x < level.width; x++) put_block(&info, level_number, guest_pa, x, y, &color);
  }
}

static bool is_near(uint32_t a, uint32_t b, int32_t steps) {
  for (uint32_t i = 0; i < 32; i += 8) {
    const int32_t difference = (int32_t)(a >> i & 0xFF) - (int32_t)(b >> i & 0xFF);
    if (difference < -steps || difference > steps) return false;
  }
  return true;
}

static uint32_t to_rgba(const float color[4]) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < 4; i++) {
    const float c = color[i] > 1 ? 1 : color[i] > 0 ? color[i] : 0;
    value |= (uint32_t)(c * 255.0f + 0.5f) << i * 8;
  }
  return value;
}

/* A float of 5 bits of exponent and `mantissa` bits; no infinities. */
static float small_float(uint32_t bits, uint32_t mantissa, bool has_sign) {
  const uint32_t exponent = bits >> mantissa & 31, fraction = bits & ((1u << mantissa) - 1);
  const float one = (float)(1u << mantissa);
  const float value = exponent == 0 ? ldexpf((float)fraction / one, -14)
                                    : ldexpf(1.0f + (float)fraction / one, (int)exponent - 15);
  return has_sign && bits >> (mantissa + 5) & 1 ? -value : value;
}

static float from_srgb(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }

/* A texel, or a block of one color, at random; and what the shader gets. */
static void make_block(Texture_Format format, uint64_t *state, uint8_t bytes[16], float color[4]) {
  const uint64_t random = sa_random(state);
  color[0] = color[1] = color[2] = 0;
  color[3] = 1;
  memset(bytes, 0, 16);
  memcpy(bytes, &random, 8);
  const uint32_t word = (uint32_t)random;
  const uint32_t channels = texture_format_block_bytes(format);
  switch (format) {
    case TEXTURE_FORMAT_R8_UNORM:
    case TEXTURE_FORMAT_RG8_UNORM:
    case TEXTURE_FORMAT_RGBA8_UNORM:
      for (uint32_t i = 0; i < channels; i++) color[i] = bytes[i] / 255.0f;
      return;
    case TEXTURE_FORMAT_R8_SNORM:
    case TEXTURE_FORMAT_RG8_SNORM:
    case TEXTURE_FORMAT_RGBA8_SNORM:
      for (uint32_t i = 0; i < channels; i++) color[i] = (float)(int8_t)bytes[i] / 127.0f;
      return;
    case TEXTURE_FORMAT_RGB10A2_UNORM:
      for (uint32_t i = 0; i < 3; i++) color[i] = (float)(word >> 10 * i & 1023) / 1023.0f;
      color[3] = (float)(word >> 30) / 3.0f;
      return;
    case TEXTURE_FORMAT_RG11B10_FLOAT: {
      /* Exponents up to 14: below 1. */
      const uint32_t value = word & ~(1u << 10 | 1u << 21 | 1u << 31);
      memcpy(bytes, &value, 4);
      color[0] = small_float(value & 0x7FF, 6, false);
      color[1] = small_float(value >> 11 & 0x7FF, 6, false);
      color[2] = small_float(value >> 22, 5, false);
      return;
    }
    case TEXTURE_FORMAT_RGB9E5_FLOAT: {
      const uint32_t value = (word & 0x7FFFFFF) | (13u + word % 3) << 27;
      memcpy(bytes, &value, 4);
      for (uint32_t i = 0; i < 3; i++) {
        color[i] = ldexpf((float)(value >> 9 * i & 511), (int)(value >> 27) - 15 - 9);
      }
      return;
    }
    case TEXTURE_FORMAT_R16_FLOAT:
    case TEXTURE_FORMAT_RG16_FLOAT:
    case TEXTURE_FORMAT_RGBA16_FLOAT:
      for (uint32_t i = 0; i < channels / 2; i++) {
        uint16_t half = (uint16_t)((random >> 16 * i & 0xBFFF));
        memcpy(bytes + 2 * i, &half, 2);
        color[i] = small_float(half, 10, true);
      }
      return;
    /* The first of a block's two colors, for all its pixels. */
    case TEXTURE_FORMAT_BC1_UNORM:
    case TEXTURE_FORMAT_BC2_UNORM:
    case TEXTURE_FORMAT_BC3_UNORM: {
      memset(bytes, 0, 16);
      const uint32_t at_color = format == TEXTURE_FORMAT_BC1_UNORM ? 0 : 8;
      const uint16_t packed = (uint16_t)word;
      memcpy(bytes + at_color, &packed, 2);
      color[0] = (float)(packed >> 11) / 31.0f;
      color[1] = (float)(packed >> 5 & 63) / 63.0f;
      color[2] = (float)(packed & 31) / 31.0f;
      if (format == TEXTURE_FORMAT_BC2_UNORM) memset(bytes, (int)(word >> 16 & 15) * 17, 8);
      if (format == TEXTURE_FORMAT_BC2_UNORM) color[3] = (float)(word >> 16 & 15) / 15.0f;
      if (format == TEXTURE_FORMAT_BC3_UNORM) bytes[0] = (uint8_t)(word >> 16);
      if (format == TEXTURE_FORMAT_BC3_UNORM) color[3] = bytes[0] / 255.0f;
      return;
    }
    case TEXTURE_FORMAT_BC4_UNORM:
    case TEXTURE_FORMAT_BC4_SNORM:
    case TEXTURE_FORMAT_BC5_UNORM:
    case TEXTURE_FORMAT_BC5_SNORM: {
      const bool is_signed = format == TEXTURE_FORMAT_BC4_SNORM || format == TEXTURE_FORMAT_BC5_SNORM;
      const uint8_t values[2] = {(uint8_t)word, (uint8_t)(word >> 8)};
      memset(bytes, 0, 16);
      for (uint32_t i = 0; i < channels / 8; i++) {
        bytes[8 * i] = values[i];
        color[i] = is_signed ? (float)(int8_t)values[i] / 127.0f : values[i] / 255.0f;
      }
      return;
    }
    case TEXTURE_FORMAT_BC6H_FLOAT:
    case TEXTURE_FORMAT_BC6H_UFLOAT: {
      /* Mode 11: two colors of 3 times 10 bits. */
      uint64_t low = 3;
      for (uint32_t i = 0; i < 3; i++) {
        const uint32_t x = word >> 10 * i & 511;
        low |= (uint64_t)x << (5 + 10 * i);
        const bool is_signed = format == TEXTURE_FORMAT_BC6H_FLOAT;
        const uint32_t wide = x == 0 ? 0 : is_signed ? x == 511 ? 0x7FFF : ((x << 15) + 0x4000) >> 9
                                                     : ((x << 16) + 0x8000) >> 10;
        color[i] = small_float(is_signed ? wide * 31 >> 5 : wide * 31 >> 6, 10, false);
      }
      memset(bytes, 0, 16);
      memcpy(bytes, &low, 8);
      return;
    }
    case TEXTURE_FORMAT_BC7_UNORM: {
      /* Mode 6: two colors of 4 times 7 bits, and a lowest bit for each. */
      uint64_t low = 1u << 6, high = random >> 32 & 1;
      for (uint32_t i = 0; i < 4; i++) {
        const uint32_t x = word >> 7 * i & 127;
        low |= (uint64_t)x << (7 + 14 * i);
        color[i] = (float)(x << 1 | (uint32_t)(low >> 63)) / 255.0f;
      }
      low |= (random >> 33 & 1) << 63;
      for (uint32_t i = 0; i < 4; i++) {
        color[i] = (float)((word >> 7 * i & 127) << 1 | (uint32_t)(low >> 63)) / 255.0f;
      }
      memset(bytes, 0, 16);
      memcpy(bytes, &low, 8);
      (void)high; /* the second color's: not used */
      return;
    }
    case TEXTURE_FORMAT_NONE:
    case TEXTURE_FORMAT_COUNT: break;
  }
  CHECK(false);
}

/* Every format, block-linear and with a pitch, also as sRGB. */
static void test_texture_formats(void) {
  static const struct {
    uint8_t format, number, type, has_srgb;
  } k_formats[] = {
      {TEXTURE_FORMAT_R8_UNORM, 0x1D, 2, 0},     {TEXTURE_FORMAT_R8_SNORM, 0x1D, 1, 0},
      {TEXTURE_FORMAT_RG8_UNORM, 0x18, 2, 0},    {TEXTURE_FORMAT_RG8_SNORM, 0x18, 1, 0},
      {TEXTURE_FORMAT_RGBA8_UNORM, 0x08, 2, 1},  {TEXTURE_FORMAT_RGBA8_SNORM, 0x08, 1, 0},
      {TEXTURE_FORMAT_RGB10A2_UNORM, 0x09, 2, 0}, {TEXTURE_FORMAT_RG11B10_FLOAT, 0x21, 7, 0},
      {TEXTURE_FORMAT_RGB9E5_FLOAT, 0x20, 7, 0}, {TEXTURE_FORMAT_R16_FLOAT, 0x1B, 7, 0},
      {TEXTURE_FORMAT_RG16_FLOAT, 0x0C, 7, 0},   {TEXTURE_FORMAT_RGBA16_FLOAT, 0x03, 7, 0},
      {TEXTURE_FORMAT_BC1_UNORM, 0x24, 2, 1},    {TEXTURE_FORMAT_BC2_UNORM, 0x25, 2, 1},
      {TEXTURE_FORMAT_BC3_UNORM, 0x26, 2, 1},    {TEXTURE_FORMAT_BC4_UNORM, 0x27, 2, 0},
      {TEXTURE_FORMAT_BC4_SNORM, 0x27, 1, 0},    {TEXTURE_FORMAT_BC5_UNORM, 0x28, 2, 0},
      {TEXTURE_FORMAT_BC5_SNORM, 0x28, 1, 0},    {TEXTURE_FORMAT_BC6H_FLOAT, 0x10, 7, 0},
      {TEXTURE_FORMAT_BC6H_UFLOAT, 0x11, 7, 0},  {TEXTURE_FORMAT_BC7_UNORM, 0x17, 2, 1},
  };
  const uint32_t count = sizeof k_formats / sizeof k_formats[0];
  CHECK(count == TEXTURE_FORMAT_COUNT - 1);
  restart_textures();
  put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, 0);
  const Draw draw = textured_draw(0);
  uint64_t state = 7;
  for (uint32_t i = 0; i < count * 4; i++) {
    const uint32_t row = i % count;
    const bool is_srgb = i >= 2 * count, has_pitch = i / count % 2 != 0;
    const Texture_Format format = (Texture_Format)k_formats[row].format;
    const uint32_t block = texture_format_block_size(format);
    if ((is_srgb && !k_formats[row].has_srgb) || (block > 1 && !g_gpu.has_bc)) continue;
    Words words = texture_header(TEXELS, 32, 32, 1, has_pitch ? 288 : 0, 1);
    words = with_format(words, k_formats[row].number, k_formats[row].type);
    if (is_srgb) words.w[4] |= 1u << 22;
    const Texture_Info info = info_of(words);
    uint32_t expected[32][32];
    for (uint32_t y = 0; y < 32 / block; y++) {
      for (uint32_t x = 0; x < 32 / block; x++) {
        uint8_t bytes[16];
        float color[4];
        make_block(format, &state, bytes, color);
        for (uint32_t k = 0; is_srgb && k < 3; k++) color[k] = from_srgb(color[k]);
        put_block(&info, 0, TEXELS, x, y, bytes);
        for (uint32_t k = 0; k < block * block; k++) {
          expected[y * block + k / block][x * block + k % block] = to_rgba(color);
        }
      }
    }
    put_header(0, words);
    observe_fence();
    CHECK(draw_alone(&draw));
    for (uint32_t k = 0; k < 32 * 32; k++) {
      const uint32_t shown = pixel(k % 32, k / 32), wanted = expected[k / 32][k % 32];
      /* BC1 to 3: GPUs round 5 and 6 bits to 8 before they decode sRGB. */
      const int32_t steps = is_srgb && block > 1 ? 3 : 1;
      if (!is_near(shown, wanted, steps)) {
        fprintf(stderr, "format %u, texel %u: %08x, not %08x\n", format, k, shown, wanted);
      }
      CHECK(is_near(shown, wanted, steps));
    }
  }
}

/* RGBA8 at random; two windows of the target's size show all of 100x70. */
static void check_texels(Words words, uint32_t guest_pa, uint32_t mask) {
  const Texture_Info info = info_of(words);
  Texture_Level level;
  texture_level(&info, 0, &level);
  const Draw draw = textured_draw(0);
  for (uint32_t window = 0; window < 4; window++) {
    const uint32_t x0 = window % 2 ? info.width - SIZE : 0, y0 = window / 2 ? info.height - SIZE : 0;
    const float width = (float)info.width, height = (float)info.height;
    put_textured(0, 0, 0, SIZE, SIZE, (float)x0 / width, (float)y0 / height,
                 (float)(x0 + SIZE) / width, (float)(y0 + SIZE) / height, 0);
    CHECK(draw_alone(&draw));
    for (uint32_t i = 0; i < SIZE * SIZE; i++) {
      uint32_t wanted, x = x0 + i % SIZE, y = y0 + i / SIZE;
      uint32_t place = place_of(&info, &level, x * 4, y);
      if (mask) place = (place & 0xFFF) | (place >> 12 ^ mask) << 12;
      memcpy(&wanted, at(guest_pa) + place, 4);
      CHECK(pixel(i % SIZE, i / SIZE) == wanted);
    }
  }
}

static void test_texture_layouts(void) {
  restart_textures();
  uint64_t state = 3;
  for (uint32_t i = 0; i < 0x40000; i++) *at(TEXELS + i) = (uint8_t)sa_random(&state);
  for (uint32_t block_height = 0; block_height <= 5; block_height++) {
    const Words words = texture_header(TEXELS, 100, 70, block_height, 0, 1);
    put_header(0, words);
    check_texels(words, TEXELS, 0);
  }
  Words words = texture_header(TEXELS + 32, 100, 70, 0, 416, 1);
  put_header(0, words);
  check_texels(words, TEXELS + 32, 0);

  /* Its pages in another order: page n at n ^ 5. */
  Gpu_Range ranges[16];
  for (uint32_t i = 0; i < 16; i++) ranges[i] = (Gpu_Range){TEXELS + (i ^ 5) * 0x1000, 0x1000};
  observe_map(SCATTERED_VA, 0x10000, 16, ranges);
  words = texture_header(0, 100, 70, 2, 0, 1);
  words.w[2] = (words.w[2] & ~0xFFFFu) | (uint32_t)(SCATTERED_VA >> 32);
  put_header(0, words);
  check_texels(words, TEXELS, 5);

  /* One wider than a window of the upload ring has rows for at once. */
  words = texture_header(TEXELS, 2048, 1024, 4, 0, 1);
  put_header(0, words);
  const Texture_Info info = info_of(words);
  Texture_Level level;
  texture_level(&info, 0, &level);
  for (uint32_t y = 0; y < 1024; y++) {
    for (uint32_t x = 0; x < 2048; x += 32) {
      const uint32_t value = x << 16 | y;
      memcpy(at(TEXELS) + place_of(&info, &level, x * 4, y), &value, 4);
    }
  }
  observe_fence();
  put_textured(0, 0, 0, SIZE, SIZE, 0.5f / 2048 - 0.5f / 64, 0.5f / 1024 - 0.5f / 64,
               1 + 0.5f / 2048 - 0.5f / 64, 1 + 0.5f / 1024 - 0.5f / 64, 0);
  const Draw draw = textured_draw(0);
  CHECK(draw_alone(&draw));
  for (uint32_t i = 0; i < SIZE * SIZE; i++) {
    CHECK(pixel(i % SIZE, i / SIZE) == ((i % SIZE * 32) << 16 | i / SIZE * 16));
  }
}

static void test_texture_filters(void) {
  restart_textures();
  /* Black and white halves, 2x1. */
  const uint32_t texels[2] = {0xFF000000, 0xFFFFFFFF};
  memcpy(at(TEXELS), texels, 8);
  put_header(0, texture_header(TEXELS, 2, 1, 0, 32, 1));
  put_textured(0, 0, 0, SIZE, SIZE, -1, 0, 3, 1, 0); /* 16 pixels for each 1 */
  const Draw draw = textured_draw(0);
  static const char *const k_nearest_shows[3] = {"01010101", "10011001", "00011111"};
  for (uint32_t wrap = 0; wrap < 3; wrap++) {
    for (uint32_t is_v = 0; is_v < 2; is_v++) {
      Words sampler = k_nearest;
      sampler.w[0] = (sampler.w[0] & ~(7u | 7u << 3)) | (is_v ? 2u | wrap << 3 : wrap | 2u << 3);
      put_sampler(0, sampler);
      put_header(0, is_v ? texture_header(TEXELS + 0x100, 1, 2, 0, 32, 1)
                         : texture_header(TEXELS, 2, 1, 0, 32, 1));
      memcpy(at(TEXELS + 0x100), &texels[0], 4);
      memcpy(at(TEXELS + 0x120), &texels[1], 4);
      put_textured(0, 0, 0, SIZE, SIZE, is_v ? 0 : -1, is_v ? -1 : 0, is_v ? 1 : 3, is_v ? 3 : 1, 0);
      CHECK(draw_alone(&draw));
      for (uint32_t i = 0; i < SIZE; i++) {
        const uint32_t shown = is_v ? pixel(9, i) : pixel(i, 9);
        CHECK(shown == texels[k_nearest_shows[wrap][i / 8] - '0']);
      }
    }
  }
  /* Linear, made larger: a ramp between the texels' centers. */
  put_handle(0, 0, 1);
  put_header(0, texture_header(TEXELS, 2, 1, 0, 32, 1));
  put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  CHECK(draw_alone(&draw));
  CHECK(pixel(5, 9) == texels[0] && pixel(60, 9) == texels[1] && is_near(pixel(32, 9), 0xFF828282, 3));
  /* Only for one of the directions. */
  for (uint32_t i = 0; i < 4; i++) {
    Words sampler = k_nearest;
    const bool magnify = i & 1, minify = i >> 1;
    sampler.w[1] = (magnify ? 2u : 1u) | (minify ? 2u : 1u) << 4 | 1u << 6;
    put_sampler(1, sampler);
    put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
    CHECK(draw_alone(&draw));
    const uint32_t large = pixel(32, 9);
    CHECK((large != texels[0] && large != texels[1]) == magnify);
    /* Smaller: a texel's edge is in the middle of one of 4 pixels. */
    put_header(0, texture_header(TEXELS + 0x1000, 8, 8, 0, 32, 1));
    for (uint32_t k = 0; k < 64; k++) memcpy(at(TEXELS + 0x1000) + k * 4, &texels[k % 2], 4);
    put_textured(0, 0, 0, 4, 4, 0, 0, 1, 1, 0);
    observe_fence();
    CHECK(draw_alone(&draw));
    CHECK((pixel(1, 1) != texels[0] && pixel(1, 1) != texels[1]) == minify);
    put_header(0, texture_header(TEXELS, 2, 1, 0, 32, 1));
  }
}

/* 32x32, a color for each of six levels. */
static uint32_t level_color(uint32_t level) { return 0xFF000000u | (level * 40 + 20) | (250 - level * 40) << 8; }

static void test_texture_levels(void) {
  restart_textures();
  Words words = texture_header(TEXELS, 32, 32, 2, 0, 6);
  for (uint32_t i = 0; i < 6; i++) put_solid(words, i, TEXELS, level_color(i));
  put_header(0, words);
  Draw draw = textured_draw(0);

  put_sampling_program(SAMPLE_LEVEL);
  for (uint32_t i = 0; i < 8; i++) {
    put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, (float)i);
    CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(i < 5 ? i : 5));
  }
  /* Part of the chain, as if there were nothing else. */
  words.w[7] = 2 | 3u << 4;
  put_header(0, words);
  for (uint32_t i = 0; i < 4; i++) {
    put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, (float)i);
    CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(i == 0 ? 2 : 3));
  }
  words.w[7] = 5u << 4;
  put_header(0, words);
  /* The sampler's limits; and halfway between two levels. */
  Words sampler = k_nearest;
  sampler.w[2] = 256 | 768u << 12;
  put_sampler(0, sampler);
  put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, 0);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(1));
  put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, 5);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(3));
  put_sampler(0, k_linear);
  put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, 1.5f);
  CHECK(draw_alone(&draw) && is_near(pixel(9, 9), 0xFF000000 | 80 | 190 << 8, 2));
  /* Without levels. */
  sampler = k_nearest;
  sampler.w[1] = 1 | 1u << 4 | 1u << 6;
  put_sampler(0, sampler);
  put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, 3);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(0));

  /* From the size on the screen: with each kind of bias, one level each. */
  put_sampler(0, k_nearest);
  put_sampling_program(SAMPLE);
  put_textured(0, 0, 0, 16, 16, 0, 0, 1, 1, 0);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(1));
  words.w[6] = 256u << 6;
  put_header(0, words);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(2));
  sampler = k_nearest;
  sampler.w[1] |= 256u << 12;
  put_sampler(0, sampler);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(3));
  put_sampling_program(SA_TEX(0, 0, 5, SAMPLE_WORD, 15) | SA_TEX_LB);
  put_textured(0, 0, 0, 16, 16, 0, 0, 1, 1, 1);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(4));
  words.w[6] = (uint32_t)(-512 & 0x1FFF) << 6;
  put_header(0, words);
  CHECK(draw_alone(&draw) && pixel(9, 9) == level_color(1));

  /* Longer and longer chains, as long as sizes allow. */
  put_sampling_program(SAMPLE_LEVEL);
  put_sampler(0, k_nearest);
  words = texture_header(TEXELS, 200, 60, 3, 0, 8);
  for (uint32_t i = 0; i < 8; i++) put_solid(words, i, TEXELS, level_color(i % 6));
  put_header(0, words);
  observe_fence();
  for (uint32_t i = 0; i < 8; i++) {
    put_textured(0, 0, 0, 32, 32, 0, 0, 1, 1, (float)i);
    CHECK(draw_alone(&draw) && pixel(31, 31) == level_color(i % 6));
  }
}

static void test_texture_components(void) {
  restart_textures();
  Words words = texture_header(TEXELS, 4, 4, 0, 0, 1);
  put_solid(words, 0, TEXELS, 0x40302010);
  put_textured(0, 0, 0, SIZE, 32, 0, 0, 1, 1, 0);
  put_textured(6, 0, 32, SIZE, SIZE, 0, 0, 1, 1, 0);
  static const struct {
    uint32_t swizzle, shows;
  } k_cases[] = {{05432, 0x40302010}, {02345, 0x10203040}, {07432, 0xFF302010},
                 {00000, 0x00000000}, {05252, 0x40104010}, {07777, 0xFFFFFFFF}};
  Draw draw = textured_draw(0);
  for (uint32_t i = 0; i < 6; i++) {
    words.w[0] = (words.w[0] & 0x7FFFF) | k_cases[i].swizzle << 19;
    put_header(0, words);
    CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 32, k_cases[i].shows));
  }
  CHECK(counters().texture_uploads == 1 && counters().pipelines == 6);

  /* The sampler with the header's number. */
  put_header(3, words);
  put_sampler(3, k_nearest);
  put_sampler(9, (Words){{7}}); /* no such way to wrap */
  put_handle(0, 3, 9);
  CHECK(!draw_alone(&draw));
  draw.record.textures.sampler_is_header = 1;
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 32, 0xFFFFFFFF));

  /* Two textures in a fragment program, one also in the vertex program, which
   * takes its color for the coordinates. */
  Assembled program;
  sa_begin_vertex(&program);
  sa_op(&program, SA_ALD(0, SA_GENERIC(0), 3));
  sa_op(&program, SA_ALD(4, SA_GENERIC(1), 2));
  sa_op(&program, SA_MOV32I(3, 0x3F800000));
  sa_op(&program, SA_AST(SA_POSITION, 0, 4));
  sa_op(&program, SA_TEX(4, 4, 255, SAMPLE_WORD, 15) | SA_TEX_LZ);
  sa_op(&program, SA_AST(SA_GENERIC(0), 4, 4));
  sa_op(&program, SA_EXIT);
  put_program(VERTEX_PROGRAM, &program);
  sa_begin_fragment(&program);
  sa_interpolate(&program, 0, 2);
  sa_op(&program, SA_IPA_PASS(4, SA_POSITION + 12));
  sa_op(&program, SA_RCP(4, 4));
  for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_IPA_MULTIPLY(i, SA_GENERIC(0) + 4 * i, 4));
  sa_op(&program, SA_MOV32I(8, 0));
  sa_op(&program, SA_MOV32I(9, 0));
  sa_op(&program, SA_TEX(2, 8, 255, SAMPLE_WORD, 1));     /* red */
  sa_op(&program, SA_TEX(3, 8, 255, SAMPLE_WORD + 1, 2)); /* green */
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  const uint32_t colors[3] = {0x00000011 | 0x2200, 0x33, 0x4400};
  for (uint32_t i = 0; i < 3; i++) {
    const Words header = texture_header(TEXELS + 0x1000 + i * 0x1000, 4, 4, 0, 0, 1);
    put_solid(header, 0, TEXELS + 0x1000 + i * 0x1000, colors[i]);
    put_header(4 + i, header);
  }
  const uint32_t handles[3] = {4, 5, 6};
  memcpy(at(HANDLES) + SAMPLE_WORD * 4, &handles[1], 8);
  memcpy(at(HANDLES) + 256 + SAMPLE_WORD * 4, &handles[0], 4);
  draw = textured_draw(0);
  add_constant(&draw, 0, 2, HANDLES + 256, 256);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 32, 0x44332211));
}

/* Two rectangles that show their textures' first texel. */
static void test_texture_order(void) {
  restart_textures();
  const Words red = texture_header(TEXELS, SIZE, SIZE, 0, SIZE * 4, 1);
  const Words target = texture_header(OTHER_TARGET, SIZE, SIZE, 0, SIZE * 4, 1);
  put_solid(red, 0, TEXELS, 0xFF0000FF);
  fill(OTHER_TARGET, 0xFF00FF00);
  put_header(0, red);
  put_header(1, target);
  put_handle(1, 1, 0);
  put_textured(0, 0, 0, 32, SIZE, 0, 0, 1, 1, 0);
  put_textured(6, 32, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  Draw left = textured_draw(0), right = textured_draw(1);
  right.record.first = 6;

  /* Different ones in one pass. */
  fill(TARGET, BACKGROUND);
  CHECK(add(&left) && add(&right) && counters().stores == 0);
  store();
  CHECK(pixel(5, 5) == 0xFF0000FF && pixel(40, 5) == 0xFF00FF00 && counters().texture_uploads == 2);

  /* Written by a command between two draws of one pass: each has its own. */
  Draw again = textured_draw(0);
  again.record.first = 6;
  fill(TARGET, BACKGROUND);
  CHECK(add(&left));
  struct {
    Gpu_Command_Write record;
    Gpu_Range range;
  } write = {.record = {.header = {GPU_COMMAND_WRITE, sizeof write},
                        .destination = {.range_count = 1, .pitch = 4, .rows = 1},
                        .rect = {.width_bytes = 4, .rows = 1}},
             .range = {TEXELS + SIZE * SIZE * 4 - 4, 4}};
  CHECK(!guest_draw_blocks(g_draw, &write.record.header));
  guest_draw_observe(g_draw, &write.record.header);
  put_solid(red, 0, TEXELS, 0xFFFF0000);
  const uint64_t stores = counters().stores;
  CHECK(add(&again) && counters().stores == stores + 1);
  store();
  CHECK(pixel(5, 5) == 0xFF0000FF && pixel(40, 5) == 0xFFFF0000);
  /* Written, but the same: nothing to do. */
  CHECK(add(&left));
  guest_draw_observe(g_draw, &write.record.header);
  const Guest_Draw_Counters before = counters();
  CHECK(add(&again) && counters().stores == before.stores &&
        counters().texture_uploads == before.texture_uploads &&
        counters().texture_checks == before.texture_checks + 1);
  store();

  /* The handle and the header are read at the draw. */
  fill(TARGET, BACKGROUND);
  CHECK(add(&left));
  put_handle(0, 1, 0);
  CHECK(add(&again));
  store();
  CHECK(pixel(5, 5) == 0xFFFF0000 && pixel(40, 5) == 0xFF00FF00);
  put_handle(0, 0, 0);

  /* Drawn to, then read. */
  Draw to_texture = textured_draw(0);
  to_texture.ranges[to_texture.record.target.first_range].guest_pa = OTHER_TARGET;
  fill(TARGET, BACKGROUND);
  CHECK(add(&to_texture) && add(&right));
  store();
  CHECK(pixel(40, 0) == 0xFFFF0000 && pixel(63, 0) == 0xFF00FF00);
  /* From the target itself: what was there before. */
  fill(OTHER_TARGET, 0xFF00FF00);
  observe_fence();
  Draw to_itself = textured_draw(1);
  to_itself.record.first = 6;
  to_itself.ranges[to_itself.record.target.first_range].guest_pa = OTHER_TARGET;
  CHECK(add(&to_texture) && add(&to_itself));
  store();
  uint32_t shown;
  memcpy(&shown, at(OTHER_TARGET) + 40 * 4, 4);
  CHECK(shown == 0xFFFF0000); /* the left half of the texture is in the right */
  /* Its header drawn over: stored first, and then it is no header. */
  Draw to_headers = textured_draw(0);
  to_headers.ranges[to_headers.record.target.first_range].guest_pa = HEADERS;
  CHECK(add(&to_headers) && !add(&left));
  store();
}

static void test_texture_cache(void) {
  restart_textures();
  const Words words = texture_header(TEXELS, 16, 16, 0, 0, 1);
  put_solid(words, 0, TEXELS, 0xFF0000FF);
  put_header(0, words);
  put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  const Draw draw = textured_draw(0);
  Guest_Draw_Counters now;
#define EXPECT(uploads, checks, bytes)                                            \
  do {                                                                            \
    now = counters();                                                             \
    CHECK(now.texture_uploads == (uploads) && now.texture_checks == (checks) &&   \
          now.texture_bytes == (bytes));                                          \
  } while (0)
  for (uint32_t i = 0; i < 3; i++) CHECK(draw_alone(&draw));
  EXPECT(1, 1, 1024);
  /* After a fence it is looked at, and uploaded if it is another. */
  observe_fence();
  CHECK(draw_alone(&draw) && draw_alone(&draw));
  EXPECT(1, 2, 1024);
  put_solid(words, 0, TEXELS, 0xFF00FF00);
  observe_fence();
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF00FF00));
  EXPECT(2, 3, 1024);
  /* One byte, the last of its padding too: only what it may show counts. */
  *at(TEXELS + 1023) ^= 1;
  observe_fence();
  CHECK(draw_alone(&draw) && pixel(63, 63) == 0xFE00FF00 && pixel(0, 0) == 0xFF00FF00);
  EXPECT(3, 4, 1024);
  /* A copy from it leaves it alone, one to it does not; nor does a clear. */
  struct {
    Gpu_Command_Copy record;
    Gpu_Range ranges[2];
  } copy = {.record = {.header = {GPU_COMMAND_COPY, sizeof copy},
                       .source = {.range_count = 1, .pitch = 64, .rows = 16},
                       .destination = {.first_range = 1, .range_count = 1, .pitch = 64, .rows = 16}},
            .ranges = {{TEXELS, 1024}, {OTHER_TARGET, 1024}}};
  guest_draw_observe(g_draw, &copy.record.header);
  CHECK(draw_alone(&draw));
  EXPECT(3, 4, 1024);
  copy.ranges[1].guest_pa = TEXELS - 1000;
  guest_draw_observe(g_draw, &copy.record.header);
  CHECK(draw_alone(&draw));
  EXPECT(3, 5, 1024);
  copy.record.header.size = sizeof copy.record - 8; /* not one that is carried out */
  guest_draw_observe(g_draw, &copy.record.header);
  CHECK(draw_alone(&draw));
  EXPECT(3, 5, 1024);
  /* Another place behind the same address, and none. */
  put_solid(texture_header(TEXELS + 0x4000, 16, 16, 0, 0, 1), 0, TEXELS + 0x4000, 0xFFFF00FF);
  observe_map(TEXTURE_VA + TEXELS, 0x1000, 1, &(Gpu_Range){TEXELS + 0x4000, 0x1000});
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFFFF00FF));
  observe_map(TEXTURE_VA + TEXELS, 0x1000, 0, NULL);
  CHECK(!draw_alone(&draw));
  observe_map(TEXTURE_VA, MEMORY, 1, &(Gpu_Range){0, MEMORY});
  CHECK(draw_alone(&draw) && pixel(0, 0) == 0xFF00FF00);
#undef EXPECT

  /* More textures than are kept, then the first again. */
  for (uint32_t i = 0; i < GUEST_DRAW_TEXTURE_CAPACITY + 10; i++) {
    const uint32_t color = 0xFF000000 | i;
    memcpy(at(TEXELS + 0x10000) + i * 32, &color, 4);
    put_header(0, texture_header(TEXELS + 0x10000 + i * 32, 1, 1, 0, 32, 1));
    CHECK(add(&draw));
    if (i % 100 == 0) store();
    if (i % 100 == 0) CHECK(pixel(9, 9) == color);
  }
  store();
  CHECK(pixel(9, 9) == (0xFF000000 | (GUEST_DRAW_TEXTURE_CAPACITY + 9)));
  CHECK(counters().texture_bytes == GUEST_DRAW_TEXTURE_CAPACITY * 4);
  put_header(0, words);
  const uint64_t uploads = counters().texture_uploads;
  CHECK(draw_alone(&draw) && pixel(0, 0) == 0xFF00FF00 && counters().texture_uploads == uploads + 1);

  /* 64 MiB each: four fit. The memory behind them is the same 16 MiB. */
  for (uint32_t i = 0; i < 6; i++) {
    for (uint32_t k = 0; k < 4; k++) {
      observe_map(SCATTERED_VA + (uint64_t)i * 0x4000000 + k * 0x1000000, 0x1000000, 1,
                  &(Gpu_Range){0x1000000, 0x1000000});
    }
  }
  for (uint32_t i = 0; i < 6; i++) {
    Words large = texture_header(0, 4096, 4096, 4, 0, 1);
    const uint64_t va = SCATTERED_VA + (uint64_t)i * 0x4000000;
    large.w[1] = (uint32_t)va;
    large.w[2] = (uint32_t)(va >> 32) | 3u << 21;
    put_header(0, large);
    CHECK(add(&draw) && counters().texture_bytes <= GUEST_DRAW_TEXTURE_BYTES);
  }
  store();
  CHECK(counters().texture_bytes == GUEST_DRAW_TEXTURE_BYTES);

  /* More samplers than are kept. */
  restart_textures();
  put_header(0, words);
  for (uint32_t i = 0; i < GUEST_DRAW_SAMPLER_CAPACITY + 50; i++) {
    Words sampler = k_nearest;
    sampler.w[2] = i << 12;
    put_sampler(0, sampler);
    CHECK(add(&draw));
  }
  store();
  CHECK(pixel(0, 0) == 0xFF00FF00 && counters().texture_uploads == 1);
}

static void test_texture_skips(void) {
  restart_textures();
  const Words good = texture_header(TEXELS, 16, 16, 0, 0, 1);
  put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
#define SKIPS(...)                                       \
  do {                                                   \
    Draw draw = textured_draw(0);                        \
    Gpu_Draw_Textures *t = &draw.record.textures;        \
    Words h = good, s = k_nearest;                       \
    (void)t, (void)h, (void)s;                           \
    put_handle(0, 0, 0);                                 \
    __VA_ARGS__;                                         \
    put_header(0, h);                                    \
    put_sampler(0, s);                                   \
    CHECK(!draw_alone(&draw) && shows_nothing());        \
  } while (0)
  /* No handle. */
  SKIPS(draw.record.constant_count = 0);
  SKIPS(t->constant_slot = 3);
  SKIPS(draw.constants[0].stage = 0);
  SKIPS(draw.constants[0].memory.size = SAMPLE_WORD * 4 + 3);
  /* Not in the pools, or those not in memory. */
  SKIPS(t->header_last = 0; put_header(1, good); put_handle(0, 1, 0));
  SKIPS(t->sampler_last = 0; put_sampler(1, k_nearest); put_handle(0, 0, 1));
  SKIPS(t->header_pool = 0);
  SKIPS(t->header_pool = UINT64_MAX - 7);
  SKIPS(t->sampler_pool = TEXTURE_VA + MEMORY - 16);
  SKIPS(t->space = TEXTURE_SPACE + 1);
  SKIPS(t->space = UINT32_MAX);
  /* What decode.h refuses: one of each. */
  SKIPS(h.w[4] = (h.w[4] & ~(15u << 23)) | 2u << 23);
  SKIPS(h.w[0] = (h.w[0] & ~127u) | 1);
  SKIPS(h.w[7] = 1);
  SKIPS(s.w[0] = 3);
  SKIPS(s.w[1] = 0);
  /* sRGB as it is stored. */
  SKIPS(h.w[4] |= 1u << 22; s.w[0] &= ~(1u << 13));
  /* Not all of it mapped. */
  SKIPS(h = texture_header(MEMORY - 512, 16, 16, 0, 0, 1));
  SKIPS(h.w[2] = 3u << 21);
  /* Blocks of 4 pixels, but not a whole number of them. */
  SKIPS(h = with_format(texture_header(TEXELS, 18, 16, 0, 0, 1), 0x24, 2));
  SKIPS(h = with_format(texture_header(TEXELS, 16, 1, 0, 0, 1), 0x24, 2));
  /* More than the cache holds: 512 MiB, all of it mapped. */
  for (uint32_t i = 0; i < 32; i++) {
    observe_map(SCATTERED_VA + i * 0x1000000ull, 0x1000000, 1, &(Gpu_Range){0x1000000, 0x1000000});
  }
  SKIPS(h = with_format(texture_header(0, 8192, 8192, 4, 0, 1), 0x03, 7);
        h.w[1] = 0; h.w[2] = (uint32_t)(SCATTERED_VA >> 32) | 3u << 21);
  /* In more pieces than are looked at. */
  static Gpu_Range pieces[GPU_COMMAND_MAX_RANGES];
  for (uint32_t i = 0; i < GPU_COMMAND_MAX_RANGES; i++) pieces[i] = (Gpu_Range){0x1000000 + i % 2 * 0x2000, 0x1000};
  for (uint32_t i = 0; i < 2; i++) {
    observe_map(SCATTERED_VA + i * (uint64_t)GPU_COMMAND_MAX_RANGES * 0x1000,
                (uint64_t)GPU_COMMAND_MAX_RANGES * 0x1000, GPU_COMMAND_MAX_RANGES, pieces);
  }
  SKIPS(h = texture_header(0, 4096, 2048, 4, 0, 1);
        h.w[1] = 0; h.w[2] = (uint32_t)(SCATTERED_VA >> 32) | 3u << 21);
#undef SKIPS
  CHECK(counters().draws == 0 && counters().texture_uploads == 0 && counters().texture_bytes == 0);
  /* A bad MAP record changes nothing. */
  Gpu_Command_Map bad = {.header = {GPU_COMMAND_MAP, sizeof bad}, .gpu_va = TEXTURE_VA,
                         .size = MEMORY, .space = TEXTURE_SPACE, .range_count = 5};
  guest_draw_observe(g_draw, &bad.header);
  put_solid(good, 0, TEXELS, 0xFF0000FF);
  put_header(0, good);
  const Draw draw = textured_draw(0);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF0000FF));
}

/* Headers and samplers with bits changed: nothing WebGPU refuses. */
static void test_texture_noise(void) {
  restart_textures();
  put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  const Draw draw = textured_draw(0);
  uint64_t state = 11;
  for (uint32_t i = 0; i < 4000; i++) {
    const uint32_t levels = 1 + (uint32_t)sa_random(&state) % 5;
    Words header = texture_header(TEXELS, 16 + (uint32_t)sa_random(&state) % 80, 16, i % 6, i % 4 ? 0 : 512,
                                  i % 4 ? levels : 1);
    static const uint8_t k_numbers[][2] = {{0x08, 2}, {0x24, 2}, {0x17, 2}, {0x03, 7}, {0x20, 7}, {0x10, 7}};
    header = with_format(header, k_numbers[i % 6][0], k_numbers[i % 6][1]);
    Words sampler = i % 2 ? k_linear : k_nearest;
    for (uint32_t k = 0; k < i % 3; k++) {
      header.w[sa_random(&state) % 8] ^= 1u << sa_random(&state) % 32;
      sampler.w[sa_random(&state) % 3] ^= 1u << sa_random(&state) % 32;
    }
    put_header(0, header);
    put_sampler(0, sampler);
    (void)add(&draw);
    if (i % 50 == 0) observe_fence();
  }
  store();
  if (counters().draws < 1500 || counters().skipped < 500) {
    fprintf(stderr, "%u drawn\n", (uint32_t)counters().draws);
  }
  CHECK(counters().draws > 1500 && counters().skipped > 500);
}

/* A device that was not asked for BC formats. */
static void test_no_bc(void) {
  const Gpu before = g_gpu;
  open_adapter();
  CHECK(g_gpu.adapter != NULL);
  open_device(false);
  restart_textures();
  put_textured(0, 0, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  const Draw draw = textured_draw(0);
  put_header(0, with_format(texture_header(TEXELS, 16, 16, 0, 0, 1), 0x24, 2));
  CHECK(!draw_alone(&draw) && shows_nothing());
  const Words words = texture_header(TEXELS, 16, 16, 0, 0, 1);
  put_solid(words, 0, TEXELS, 0xFF0000FF);
  put_header(0, words);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF0000FF));
  guest_draw_destroy(g_draw);
  g_draw = NULL;
  wgpuQueueRelease(g_gpu.queue);
  wgpuDeviceRelease(g_gpu.device);
  wgpuAdapterRelease(g_gpu.adapter);
  g_gpu.adapter = before.adapter;
  g_gpu.device = before.device;
  g_gpu.queue = before.queue;
  g_gpu.has_bc = before.has_bc;
}

static void test_skips(void) {
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
#define SKIPS(...)                                \
  do {                                            \
    Draw draw = vertex_draw(6);                   \
    Gpu_Command_Draw *r = &draw.record;           \
    (void)r;                                      \
    __VA_ARGS__;                                  \
    CHECK(!draw_alone(&draw) && shows_nothing()); \
  } while (0)
#define F32X3 attribute(0, 0, MAXWELL_ATTRIBUTE_SIZE_32_32_32, MAXWELL_ATTRIBUTE_TYPE_FLOAT)
  SKIPS(r->width = 8193);
  /* Depth: on the draw above, a test that would pass. */
#define DEPTH_SKIPS(...) SKIPS(set_depth(&draw, DEPTH, GPU_DRAW_COMPARE_ALWAYS, true); __VA_ARGS__)
  fill_depth(DEPTH, 0.75f);
  DEPTH_SKIPS(r->depth.format = MAXWELL_DEPTH_D24_S8_UNORM);
  DEPTH_SKIPS(r->depth.format = 0);
  DEPTH_SKIPS(r->depth.compare = 9);
  DEPTH_SKIPS(r->depth.surface.first_range = 5);
  DEPTH_SKIPS(r->depth.surface.range_count = 0xFFFFFFFF);
  DEPTH_SKIPS(r->depth.surface.pitch = SIZE * 4 - 4);
  DEPTH_SKIPS(r->depth.surface.rows = 8; r->depth.surface.layout = GPU_SURFACE_BLOCK_LINEAR);
  DEPTH_SKIPS(draw.ranges[r->depth.surface.first_range].size -= 4);
  DEPTH_SKIPS(draw.ranges[r->depth.surface.first_range].guest_pa = TARGET);
  DEPTH_SKIPS(draw.ranges[r->depth.surface.first_range].guest_pa = TARGET + SIZE * SIZE * 4 - 4);
  DEPTH_SKIPS(r->depth_clip = GPU_DRAW_CLIP_NONE);
  DEPTH_SKIPS(r->viewport_scale[2] = 1.5f);
  DEPTH_SKIPS(r->viewport_offset[2] = -0.25f);
  DEPTH_SKIPS(r->viewport_scale[2] = NAN);
  DEPTH_SKIPS(r->depth_clip = GPU_DRAW_CLIP_MINUS_ONE_TO_ONE);
  for (uint32_t i = 0; i < SIZE * SIZE; i++) CHECK(depth_at(DEPTH, i % SIZE, i / SIZE) == 0.75f);
#undef DEPTH_SKIPS
#define BLEND_SKIPS(...) SKIPS(r->blend.color = r->blend.alpha = OVER; __VA_ARGS__)
  BLEND_SKIPS(r->blend.color.operation = 6);
  BLEND_SKIPS(r->blend.color.operation = 0);
  BLEND_SKIPS(r->blend.alpha.operation = 0);
  BLEND_SKIPS(r->blend.color.source = 0);
  BLEND_SKIPS(r->blend.color.destination = 16);
  BLEND_SKIPS(r->blend.alpha.source = 16);
  BLEND_SKIPS(r->blend.alpha.destination = 0);
#undef BLEND_SKIPS
  SKIPS(r->height = 8193);
  SKIPS(r->format = MAXWELL_COLOR_R5G6B5);
  SKIPS(r->count = 0);
  SKIPS(r->scissor_width = 0);
  SKIPS(r->scissor_height = 0);
  SKIPS(r->scissor_x = 1);
  SKIPS(r->scissor_y = 1);
  SKIPS(r->scissor_x = 0xFFFFFFFF);
  SKIPS(r->depth_clip = 3);
  SKIPS(r->range_count = 0xFFFFFFFF; r->range_count = 2); /* streams name others */
  SKIPS(r->indices = (Gpu_Memory){4, 1, 4});
  SKIPS(r->indices = (Gpu_Memory){0xFFFFFFFF, 1, 4});
  SKIPS(r->target.first_range = 4);
  SKIPS(r->target.range_count = 5);
  SKIPS(r->target.rows = 64; r->target.pitch = 128);
  SKIPS(draw.ranges[0].size -= 4);
  SKIPS(draw.ranges[0].guest_pa = 0xFFFFFFFFFFFFF000u);
  SKIPS(add_constant(&draw, 2, 0, CONSTANTS, 16));
  SKIPS(add_constant(&draw, 0, 18, CONSTANTS, 16));
  SKIPS(add_attribute(&draw, 32, F32X3));
  SKIPS(draw.attributes[0].value = F32X3 + 1);                           /* no such stream */
  SKIPS(draw.attributes[0].value |= MAXWELL_ATTRIBUTE_SWAP_RED_BLUE);
  SKIPS(draw.attributes[0].value = attribute(0, 0, 0x30, 2));            /* 10_10_10_2 */
  SKIPS(draw.attributes[0].value = attribute(0, 2, MAXWELL_ATTRIBUTE_SIZE_32, 7));
  SKIPS(draw.attributes[1].value += 1u << MAXWELL_ATTRIBUTE_OFFSET_SHIFT << 2); /* past the stride */
  SKIPS(draw.attributes[1].value = attribute(0, 12, MAXWELL_ATTRIBUTE_SIZE_8_8_8_8,
                                            MAXWELL_ATTRIBUTE_TYPE_SNORM) |
                                   MAXWELL_ATTRIBUTE_SWAP_RED_BLUE);
  SKIPS(draw.streams[0].stride = 26);
  SKIPS(draw.streams[0].stride = 2052);
  SKIPS(set_indices(&draw, 3, 6));
  SKIPS(set_indices(&draw, 4, 6); r->count = 0x300000);
  SKIPS(r->first = 0xFFFFFFFE);
  SKIPS(r->count = 400000);                                              /* over 8 MiB */
  SKIPS(r->programs[0].range_count = 0);
  SKIPS(r->programs[0] = r->programs[1]);
  SKIPS(r->programs[1] = r->programs[0]);
#undef SKIPS
  CHECK(counters().draws == 0 && counters().loads == 0 && counters().pipelines <= 1);

  /* Records shorter than what they say is in them. */
  for (uint32_t i = 0; i < 6; i++) {
    Draw draw = vertex_draw(6);
    add_constant(&draw, 0, 1, CONSTANTS, 16);
    Gpu_Command_Draw *record = (Gpu_Command_Draw *)(uintptr_t)pack(&draw);
    if (i == 0) record->header.size -= 8;
    if (i == 1) record->header.size = sizeof *record - 8;
    if (i == 2) record->range_count += 1;
    if (i == 3) record->constant_count += 1;
    if (i == 4) record->stream_count += 1;
    if (i == 5) record->attribute_count += 2;
    const uint64_t skipped = counters().skipped;
    CHECK(guest_draw_add(g_draw, record) == GUEST_DRAW_DONE && counters().skipped == skipped + 1);
  }
  /* The widest stride there is. */
  Draw strides = vertex_draw(6);
  strides.record.count = 3;
  strides.streams[0].stride = 2048;
  strides.streams[0].memory.size = strides.ranges[strides.streams[0].memory.first_range].size = 3 * 2048;
  for (uint32_t i = 0; i < 3; i++) memmove(at(VERTICES) + 2048 * (2 - i), at(VERTICES) + 24 * (2 - i), 24);
  CHECK(draw_alone(&strides) && pixel(3, 3) == 0xFFFFFFFF);

  /* Which vertex a flat input has does not matter without one. */
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  Draw smooth = vertex_draw(6);
  smooth.record.flat_takes_last = 1;
  CHECK(draw_alone(&smooth) && shows_rectangle(0, 0, 64, 64, 0xFFFFFFFF));

  /* Flat inputs: WebGPU has the first vertex's. */
  Assembled program;
  sa_begin_fragment(&program);
  sa_interpolate(&program, 0, 1);
  for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_IPA_CONSTANT(i, SA_GENERIC(0) + 4 * i));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  put_vertices(0, (const Vertex[]){corner(0, 0, 1, 0, 0), corner(128, 0, 0, 1, 0),
                                   corner(0, 128, 0, 0, 1)}, 3);
  Draw draw = vertex_draw(3);
  CHECK(draw_alone(&draw) && shows_rectangle(0, 0, 64, 64, 0xFF0000FF));
  draw.record.flat_takes_last = 1;
  CHECK(!draw_alone(&draw) && shows_nothing());
  draw.record.topology = MAXWELL_TOPOLOGY_POINTS; /* one vertex is both */
  CHECK(draw_alone(&draw));

  /* No color: nothing to see. */
  sa_begin_fragment(&program);
  sa_header_bits(&program, 576, 4, 0);
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  draw = vertex_draw(3);
  CHECK(!draw_alone(&draw) && shows_nothing());

  /* Cut short, then whole again: another program, though it begins alike. */
  put_plain_programs();
  for (uint32_t size = 0; size <= 0x6C; size += 4) {
    draw = vertex_draw(3);
    draw.record.programs[1].size = draw.ranges[draw.record.programs[1].first_range].size = size;
    CHECK(!draw_alone(&draw));
    draw = vertex_draw(3);
    CHECK(draw_alone(&draw));
  }

  /* An instruction nobody knows; the same program again is not tried again,
   * and changed after that instruction it still is the same. */
  sa_begin_fragment(&program);
  sa_op(&program, 0x123);
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  CHECK(!draw_alone(&draw));
  const uint32_t shaders = counters().shaders;
  memset(at(FRAGMENT_PROGRAM) + program.size, 0x77, 64);
  CHECK(!draw_alone(&draw) && counters().shaders == shaders);
  /* The very same but for that instruction. */
  sa_begin_fragment(&program);
  sa_op(&program, SA_MOV32I(0, ONE));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM, &program);
  /* Two: the vertex shader is written anew for one that takes no inputs. */
  CHECK(draw_alone(&draw) && counters().shaders == shaders + 2);
  put_plain_programs();
  draw = vertex_draw(3);
  CHECK(draw_alone(&draw));
  put_program(FRAGMENT_PROGRAM, &program); /* both are kept */
  CHECK(draw_alone(&draw) && counters().shaders == shaders + 2);
}

/* More data than the window holds, and more draws than the buffer does. */
static void test_large(void) {
  restart();
  const uint32_t vertices = 120000; /* 2.9 MB */
  memset(at(VERTICES), 0, vertices * sizeof(Vertex));
  put_rectangle(vertices - 6, 8, 8, 16, 16, 1, 0, 0);
  Draw draw = vertex_draw(vertices);
  CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 16, 16, 0xFF0000FF));
  /* In two pieces that are not in order, cut inside a vertex. */
  const uint32_t range = draw.streams[0].memory.first_range;
  const uint32_t cut = 0x100000 + 10;
  memmove(at(0x800000), at(VERTICES) + cut, vertices * sizeof(Vertex) - cut);
  memset(at(VERTICES) + cut, 0xEE, 0x1000);
  draw.ranges[range].size = cut;
  draw.ranges[range + 1] = (Gpu_Range){0x800000, vertices * sizeof(Vertex) - cut};
  draw.record.range_count++;
  draw.streams[0].memory.range_count = 2;
  CHECK(draw_alone(&draw) && shows_rectangle(8, 8, 16, 16, 0xFF0000FF));

  /* Different ones: three do not fit at once. The third stores the others. */
  const uint64_t stores = counters().stores;
  draw = vertex_draw(vertices);
  memset(at(VERTICES), 0, (vertices + 32) * sizeof(Vertex));
  for (uint32_t i = 0; i < 3; i++) {
    put_rectangle(i * 6, (float)(8 * i), 0, (float)(8 * i + 8), 8, 0, 1, 0);
  }
  draw.ranges[range].size = draw.streams[0].memory.size = (vertices + 32) * sizeof(Vertex);
  fill(TARGET, BACKGROUND);
  for (uint32_t i = 0; i < 3; i++) {
    draw.record.first = i * 6;
    CHECK(add(&draw));
    CHECK(counters().stores == stores + (i == 2 ? 1 : 0));
  }
  store();
  CHECK(shows_rectangle(0, 0, 24, 8, 0xFF00FF00));

  /* Indices over a window's end: 700000 bytes each time. */
  put_rectangle(0, 0, 0, 64, 64, 0, 1, 0);
  draw = vertex_draw(6);
  uint16_t *indices = (uint16_t *)(void *)at(0x1000000);
  set_indices(&draw, 2, 350001);
  draw.ranges[draw.record.indices.first_range].guest_pa = 0x1000000;
  for (uint32_t i = 0; i < 350001; i++) indices[i] = i < 349995 ? 0 : (uint16_t)(i - 349995);
  fill(TARGET, BACKGROUND);
  for (uint32_t i = 0; i < 4; i++) {
    draw.record.scissor_width = 16;
    draw.record.scissor_x = 16 * i;
    indices[0] = (uint16_t)i; /* so that they are not the same */
    CHECK(add(&draw));
  }
  store();
  CHECK(shows_rectangle(0, 0, 64, 64, 0xFF00FF00));
}

/* More programs and pipelines than are kept. */
static void test_caches(void) {
  restart();
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  Draw draw = vertex_draw(6);
  fill(TARGET, BACKGROUND);
  for (uint32_t i = 0; i < GUEST_DRAW_SHADER_CAPACITY + 40; i++) {
    Assembled program;
    sa_begin_fragment(&program);
    sa_op(&program, SA_MOV32I(0, i % 2 ? ONE : 0));
    sa_op(&program, SA_MOV32I(1, i / 2 % 2 ? ONE : 0));
    sa_op(&program, SA_MOV32I(3, ONE));
    sa_op(&program, SA_MOV32I(9, i)); /* makes it another one */
    sa_op(&program, SA_EXIT);
    put_program(FRAGMENT_PROGRAM, &program);
    draw.record.scissor_x = i % 64;
    draw.record.scissor_y = i / 64;
    draw.record.scissor_width = draw.record.scissor_height = 1;
    CHECK(add(&draw));
  }
  store();
  for (uint32_t i = 0; i < GUEST_DRAW_SHADER_CAPACITY + 40; i++) {
    CHECK(pixel(i % 64, i / 64) == (0xFF000000 | (i % 2 ? 0xFFu : 0) | (i / 2 % 2 ? 0xFF00u : 0)));
  }
  CHECK(counters().stores == 1);
  /* Pipelines of two programs: by the stride of the vertices. */
  restart();
  draw = vertex_draw(6);
  fill(TARGET, BACKGROUND);
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  uint32_t made = 0;
  for (uint32_t stride = 24; made < GUEST_DRAW_PIPELINE_CAPACITY + 20; made++) {
    draw.streams[0].stride = stride + made % 500 * 4;
    draw.record.color_mask = made < 500 ? 0xF : 0x7;
    CHECK(add(&draw));
  }
  store();
  CHECK(counters().pipelines == made && counters().shaders == 2);
}

/* Records with anything in them: no crash, and nothing WebGPU refuses. */
static void test_noise(void) {
  restart();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  put_indices(2, (const uint32_t[]){0, 1, 2, 2, 1, 3}, 6);
  uint64_t state = 0x9E3779B97F4A7C15ull;
  const uint64_t start = counters().draws;
  for (uint32_t i = 0; i < 6000; i++) {
    Draw draw = vertex_draw(6);
    if (i % 2) set_indices(&draw, 2, 6);
    add_constant(&draw, (uint32_t)sa_random(&state) % 2, (uint32_t)sa_random(&state) % 18, CONSTANTS,
                 0x100);
    if (i % 3) set_depth(&draw, i % 5 ? DEPTH : OTHER_DEPTH, i % 9, i % 2 != 0);
    const uint32_t changes = (uint32_t)(sa_random(&state) % 4);
    const Gpu_Command_Draw *packed = pack(&draw);
    uint32_t words[1024];
    const uint32_t count = packed->header.size / 4;
    memcpy(words, packed, packed->header.size);
    for (uint32_t k = 0; k < changes; k++) {
      static const uint32_t k_values[] = {0, 1, 2, 3, 5, 8, 64, 0xFF, 0xFFFF, 0x7FFFFFFF, 0xFFFFFFFF};
      const uint32_t where = 2 + (uint32_t)(sa_random(&state) % (count - 2));
      const uint32_t pick = (uint32_t)(sa_random(&state) % 14);
      words[where] = pick < 11 ? k_values[pick]
                     : pick < 13 ? words[where] ^ 1u << sa_random(&state) % 32
                                 : (uint32_t)sa_random(&state);
    }
    _Alignas(8) uint8_t record[sizeof words];
    memcpy(record, words, packed->header.size);
    while (guest_draw_add(g_draw, (const void *)record) == GUEST_DRAW_STORE_FIRST) {
      guest_draw_store(g_draw);
      finish_store();
    }
    if (i % 100 == 0) put_plain_programs(); /* a target may have been anywhere */
  }
  store();
  if (counters().draws - start < 2000 || counters().skipped < 1000) fprintf(stderr, "%u drawn\n", (uint32_t)(counters().draws - start));
  CHECK(counters().draws - start > 2000 && counters().skipped > 1000);
}

/* ---- Through the renderer ---------------------------------------------- */

static void *reserve(Gpu_Command_Type type, uint32_t bytes) {
  void *record = gpu_ring_reserve(type, bytes);
  CHECK(record != NULL);
  return record;
}

static void push_draw(const Draw *draw) {
  const Gpu_Command_Draw *packed = pack(draw);
  void *record = reserve(GPU_COMMAND_DRAW, packed->header.size);
  memcpy(record, packed, packed->header.size);
  gpu_ring_commit();
}

static void push_syncpoint(uint32_t value) {
  Gpu_Command_Syncpoint *record = reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  record->syncpoint_id = 1;
  record->value = value;
  gpu_ring_commit();
}

static void push_clear(uint32_t guest_pa, float red) {
  struct {
    Gpu_Command_Clear_Color record;
    Gpu_Range range;
  } *clear = reserve(GPU_COMMAND_CLEAR_COLOR, sizeof *clear);
  clear->record.target = (Gpu_Surface){.layout = GPU_SURFACE_PITCH, .range_count = 1, .pitch = SIZE * 4,
                                       .rows = SIZE};
  clear->record.format = MAXWELL_COLOR_A8B8G8R8;
  clear->record.channels = 0xF;
  memcpy(&clear->record.value[0], &red, 4);
  clear->record.width = clear->record.height = SIZE;
  clear->range = (Gpu_Range){guest_pa, SIZE * SIZE * 4};
  gpu_ring_commit();
}

static void push_depth_clear(uint32_t guest_pa, float value) {
  struct {
    Gpu_Command_Clear_Depth record;
    Gpu_Range range;
  } *clear = reserve(GPU_COMMAND_CLEAR_DEPTH, sizeof *clear);
  clear->record.target = (Gpu_Surface){.layout = GPU_SURFACE_PITCH, .range_count = 1,
                                       .pitch = SIZE * 4, .rows = SIZE};
  clear->record.format = MAXWELL_DEPTH_D32_FLOAT;
  clear->record.value = value;
  clear->record.width = clear->record.height = SIZE;
  clear->range = (Gpu_Range){guest_pa, SIZE * SIZE * 4};
  gpu_ring_commit();
}

static void push_copy(uint32_t from, uint32_t to) {
  struct {
    Gpu_Command_Copy record;
    Gpu_Range ranges[2];
  } *copy = reserve(GPU_COMMAND_COPY, sizeof *copy);
  copy->record.source = (Gpu_Surface){.range_count = 1, .pitch = SIZE * 4, .rows = SIZE};
  copy->record.destination = copy->record.source;
  copy->record.destination.first_range = 1;
  copy->record.destination_rect = (Gpu_Rect){.width_bytes = SIZE * 4, .rows = SIZE};
  copy->ranges[0] = (Gpu_Range){from, SIZE * SIZE * 4};
  copy->ranges[1] = (Gpu_Range){to, SIZE * SIZE * 4};
  gpu_ring_commit();
}

static void push_write(uint32_t guest_pa, const void *data, uint32_t bytes) {
  struct {
    Gpu_Command_Write record;
    Gpu_Range range;
    uint8_t data[];
  } *write = reserve(GPU_COMMAND_WRITE, (uint32_t)sizeof *write + bytes);
  write->record.destination = (Gpu_Surface){.range_count = 1, .pitch = (int32_t)bytes, .rows = 1};
  write->record.rect = (Gpu_Rect){.width_bytes = bytes, .rows = 1};
  write->range = (Gpu_Range){guest_pa, bytes};
  memcpy(write->data, data, bytes);
  gpu_ring_commit();
}

/* To the end; returns how often it had to wait for the GPU. */
static uint32_t drain(Renderer *renderer) {
  uint32_t waits = 0;
  bool waited = false;
  for (;;) {
    const Renderer_Drain state = renderer_drain(renderer);
    if (state == RENDERER_DRAIN_EMPTY) return waits;
    const bool waiting = state == RENDERER_DRAIN_WAITS_FOR_GPU;
    if (waiting && !waited) waits++;
    waited = waiting;
    if (waiting) wgpuInstanceProcessEvents(g_gpu.instance);
  }
}

static Renderer *open_renderer(void) {
  const Renderer_Config config = {.device = g_gpu.device,
                                  .target_format = WGPUTextureFormat_RGBA8Unorm,
                                  .drains_ring = true,
                                  .callback_mode = WGPUCallbackMode_AllowProcessEvents};
  Renderer *renderer = NULL;
  CHECK_OK(renderer_create(&config, &renderer));
  gpu_ring_reset();
  Completion_Record done;
  while (completion_pop(&done)) {
  }
  put_plain_programs();
  return renderer;
}

static void test_order(void) {
  Renderer *renderer = open_renderer();
  put_rectangle(0, 0, 0, 32, 64, 0, 1, 0);
  const Draw draw = vertex_draw(6);
  Completion_Record done;

  /* The fence comes after the pixels. */
  fill(TARGET, BACKGROUND);
  push_draw(&draw);
  push_syncpoint(7);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_WAITS_FOR_GPU);
  CHECK(renderer_drained_records(renderer) == 1 && !completion_pop(&done) && shows_nothing());
  CHECK(drain(renderer) <= 1 && renderer_drained_records(renderer) == 2);
  CHECK(completion_pop(&done) && done.value == 7 && shows_rectangle(0, 0, 32, 64, 0xFF00FF00));
  CHECK(drain(renderer) == 0);

  /* Clear, draw, copy: each sees the one before. */
  fill(OTHER_TARGET, 0);
  push_clear(TARGET, 1.0f);
  push_draw(&draw);
  push_copy(TARGET, OTHER_TARGET);
  push_clear(TARGET, 0.0f);
  push_syncpoint(8);
  CHECK(drain(renderer) == 1 && completion_pop(&done));
  uint32_t value[2];
  memcpy(value, at(OTHER_TARGET) + 31 * 4, 8);
  CHECK(value[0] == 0xFF00FF00 && value[1] == 0x000000FF && pixel(3, 3) == 0);

  /* What does not touch the target does not wait: a constant changed between
   * two draws, and a clear of something else. */
  put_constant_program();
  put_rectangle(0, 0, 0, 64, 64, 0, 0, 0);
  Draw constant = vertex_draw(6);
  add_constant(&constant, 1, 1, FRAGMENT_CONSTANTS, 32);
  constant.record.scissor_width = 32;
  const float red[8] = {1, 0, 0}, green[8] = {0, 1, 0};
  fill(TARGET, BACKGROUND);
  push_write(FRAGMENT_CONSTANTS, red, sizeof red);
  push_draw(&constant);
  push_write(FRAGMENT_CONSTANTS, green, sizeof green);
  push_clear(OTHER_TARGET, 1.0f);
  constant.record.scissor_x = 32;
  push_draw(&constant);
  CHECK(drain(renderer) == 0 && shows_nothing());
  gpu_ring_commit();
  (void)reserve(GPU_COMMAND_BARRIER, sizeof(Gpu_Command_Header));
  gpu_ring_commit();
  CHECK(drain(renderer) == 1 && pixel(31, 0) == 0xFF0000FF && pixel(32, 0) == 0xFF00FF00);

  /* A write into the target, a copy into it, and a semaphore. */
  put_plain_programs();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  const Draw all = vertex_draw(6);
  const uint32_t dot = 0x12345678;
  push_draw(&all);
  push_write(TARGET + 4 * SIZE, &dot, 4);
  CHECK(drain(renderer) == 1 && pixel(0, 1) == dot && pixel(1, 1) == 0xFFFFFFFF);
  push_draw(&all);
  push_copy(OTHER_TARGET, TARGET);
  CHECK(drain(renderer) == 1 && shows_rectangle(0, 0, 64, 64, 0x000000FF));
  push_draw(&all);
  Gpu_Command_Semaphore *semaphore = reserve(GPU_COMMAND_SEMAPHORE, sizeof *semaphore);
  semaphore->guest_pa = CONSTANTS;
  semaphore->payload = 99;
  gpu_ring_commit();
  CHECK(drain(renderer) == 1 && pixel(5, 5) == 0xFFFFFFFF && *at(CONSTANTS) == 99);

  /* The same for depths: clear, draw, copy them, clear in front of the next
   * draw, which is then hidden. */
  Draw deep = all;
  set_depth(&deep, DEPTH, GPU_DRAW_COMPARE_LESS, true);
  fill(TARGET, BACKGROUND);
  fill_depth(DEPTH, 0.0f);
  push_depth_clear(DEPTH, 2.0f);
  push_draw(&deep);
  push_copy(DEPTH, OTHER_DEPTH);
  push_depth_clear(DEPTH, 0.25f);
  push_draw(&deep);
  push_syncpoint(9);
  CHECK(drain(renderer) >= 1 && completion_pop(&done) && done.value == 9);
  CHECK(shows_rectangle(0, 0, 64, 64, 0xFFFFFFFF) && depth_at(OTHER_DEPTH, 63, 63) == 0.5f &&
        depth_at(DEPTH, 63, 63) == 0.25f);
  push_draw(&deep); /* another depth buffer's clear does not wait */
  push_depth_clear(OTHER_DEPTH, 1.0f);
  CHECK(drain(renderer) == 0 && depth_at(OTHER_DEPTH, 0, 0) == 1.0f);

  /* Many: the limit of one call holds for draws too. */
  for (uint32_t i = 0; i < RENDERER_DRAIN_RECORDS + 1; i++) push_draw(&all);
  const uint64_t before = renderer_drained_records(renderer);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_MORE);
  CHECK(renderer_drained_records(renderer) == before + RENDERER_DRAIN_RECORDS);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_EMPTY);
  /* Gone in the middle of a store: its answers come to nobody. */
  push_syncpoint(9);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_WAITS_FOR_GPU);
  renderer_destroy(renderer);
  for (uint32_t i = 0; i < 100; i++) wgpuInstanceProcessEvents(g_gpu.instance);
  gpu_ring_reset();
  CHECK(g_gpu.errors == 0);
}

static void push_map(uint64_t gpu_va, uint32_t guest_pa, uint32_t size) {
  struct {
    Gpu_Command_Map record;
    Gpu_Range range;
  } *map = reserve(GPU_COMMAND_MAP, sizeof *map);
  map->record.gpu_va = gpu_va;
  map->record.size = size;
  map->record.space = TEXTURE_SPACE;
  map->record.range_count = 1;
  map->range = (Gpu_Range){guest_pa, size};
  gpu_ring_commit();
}

/* Handle, header, sampler and texels all written right before the draw. */
static void push_textured(const Draw *draw, uint32_t color) {
  static uint32_t texels[16];
  const Words header = texture_header(TEXELS, 4, 4, 0, 32, 1);
  const uint32_t handle = 5 | 6u << 20;
  for (uint32_t i = 0; i < 4; i++) texels[i] = color;
  for (uint32_t i = 0; i < 4; i++) push_write(TEXELS + i * 32, texels, 16);
  push_write(HEADERS + 5 * 32, header.w, 32);
  push_write(SAMPLERS + 6 * 32, k_nearest.w, 32);
  push_write(HANDLES + SAMPLE_WORD * 4, &handle, 4);
  push_draw(draw);
}

static void test_textured_order(void) {
  Renderer *renderer = open_renderer();
  put_sampling_program(SAMPLE);
  memset(at(HANDLES), 0xEE, 256);
  memset(at(HEADERS), 0xEE, 0x20000);
  put_textured(0, 0, 0, 32, SIZE, 0, 0, 1, 1, 0);
  put_textured(6, 32, 0, SIZE, SIZE, 0, 0, 1, 1, 0);
  Draw left = textured_draw(0), right = textured_draw(0);
  right.record.first = 6;
  fill(TARGET, BACKGROUND);
  push_map(TEXTURE_VA, 0, MEMORY);
  push_textured(&left, 0xFF0000FF);
  push_textured(&right, 0xFF00FF00);
  push_syncpoint(1);
  (void)drain(renderer);
  CHECK(pixel(5, 5) == 0xFF0000FF &&
        pixel(40, 5) == 0xFF00FF00);
  /* The other memory behind the addresses, between two draws. */
  memcpy(at(TEXELS + 0x100000), &(uint32_t){0xFFFFFF00}, 4);
  fill(TARGET, BACKGROUND);
  put_textured(6, 32, 0, SIZE, SIZE, 0, 0, 0.125f, 0.125f, 0);
  push_draw(&left);
  push_map(TEXTURE_VA + TEXELS, TEXELS + 0x100000, 0x1000);
  push_draw(&right);
  push_syncpoint(2);
  (void)drain(renderer);
  CHECK(pixel(5, 5) == 0xFF00FF00 && pixel(40, 5) == 0xFFFFFF00);
  CHECK(g_gpu.errors == 0);
  renderer_destroy(renderer);
}

static void test_lost_device(void) {
  Renderer *renderer = open_renderer();
  put_rectangle(0, 0, 0, 64, 64, 1, 1, 1);
  Draw draw = vertex_draw(6);
  Assembled program;
  sa_begin_fragment(&program);
  sa_op(&program, SA_TEX(0, 255, 255, SAMPLE_WORD, 15));
  sa_op(&program, SA_EXIT);
  put_program(FRAGMENT_PROGRAM + 0x8000, &program);
  Draw textured = textured_draw(0);
  textured.ranges[textured.record.programs[1].first_range].guest_pa = FRAGMENT_PROGRAM + 0x8000;
  put_header(0, texture_header(TEXELS, 4, 4, 0, 32, 1));
  put_sampler(0, k_nearest);
  put_handle(0, 0, 0);
  set_depth(&draw, DEPTH, GPU_DRAW_COMPARE_ALWAYS, true);
  fill_depth(DEPTH, 0.75f);
  fill(TARGET, BACKGROUND);
  g_gpu.errors_expected = true;
  push_draw(&draw);
  push_map(TEXTURE_VA, 0, MEMORY);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_EMPTY);
  wgpuDeviceDestroy(g_gpu.device);
  for (uint32_t i = 1; i <= 5; i++) {
    push_syncpoint(i);
    push_draw(&draw);
    push_draw(&textured);
  }
  push_clear(OTHER_TARGET, 1.0f);
  push_syncpoint(6);
  (void)drain(renderer);
  Completion_Record done = {0};
  uint32_t count = 0;
  while (completion_pop(&done)) count++;
  CHECK(count == 6 && done.value == 6 && shows_nothing() && *at(OTHER_TARGET) == 0xFF);
  CHECK(depth_at(DEPTH, 5, 5) == 0.75f);
  renderer_destroy(renderer);
}

int main(void) {
  if (!open_gpu()) {
    printf("[" CHECK_NAME "] skipped, no adapter\n");
    return SKIP_EXIT_CODE;
  }
  CHECK_OK(layout_create());
  CHECK_OK(layout_guest_ram_commit(0, MEMORY));
  CHECK(arena_create(&g_arena, GUEST_DRAW_ARENA_BYTES));
  test_create();
  test_rectangle();
  test_interpolation();
  test_vertex_numbers();
  test_culling();
  test_viewport_and_scissor();
  test_depth_clip();
  test_depth_compare();
  test_discard();
  test_depth_range();
  test_depth_memory();
  test_depth_passes();
  test_formats_and_mask();
  test_blending();
  test_blending_order();
  test_indices();
  test_topologies();
  test_fans();
  test_attribute_formats();
  test_constants();
  test_targets();
  test_overlaps();
  test_large_target();
  test_texture_formats();
  test_texture_layouts();
  test_texture_filters();
  test_texture_levels();
  test_texture_components();
  test_texture_order();
  test_texture_cache();
  test_texture_skips();
  test_texture_noise();
  test_no_bc();
  test_skips();
  test_large();
  test_caches();
  test_noise();
  guest_draw_destroy(g_draw);
  test_order();
  test_textured_order();
  test_lost_device(); /* last: the device is gone */
  arena_destroy(&g_arena);
  layout_destroy();
  wgpuQueueRelease(g_gpu.queue);
  wgpuDeviceRelease(g_gpu.device);
  wgpuAdapterRelease(g_gpu.adapter);
  wgpuInstanceRelease(g_gpu.instance);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
