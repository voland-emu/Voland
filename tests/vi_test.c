/**
 * core/hle/services/vi SVC-path test (docs/DESIGN.md §12 item 7, §13):
 * every request goes in as bytes in the thread's TLS block and through
 * SendSyncRequest, on the noop backend. Frames are written to guest memory
 * the way a program would and read back from the framebuffer region.
 */
#define CHECK_NAME "vi_test"
#include "check.h"

#include "gpu/framebuffer.h"
#include "hle/kernel/svc_sync.h"
#include "vi_client.h"

#include <stdlib.h>

#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_CREATE_TRANSFER_MEMORY 0x15u

#define VI_FAILED 0x272u
#define VI_NOT_AVAILABLE 0xA72u
#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u

#define VSYNC 17000000u /* cycles: 1020 MHz / 60 */
#define DISPLAY 1u

#define NO_ERROR 0
#define WOULD_BLOCK (-11)
#define BAD_VALUE (-22)
#define NO_INIT (-19)
#define PERMISSION_DENIED (-1)
#define UNKNOWN_TRANSACTION (-74)

#define HEAP_BYTES 0x2000000u
#define TRANSFER_BYTES 0x200000u

static uint32_t g_nvdrv, g_nvmap; /* the driver's session and its /dev/nvmap */
static uint64_t g_heap;           /* free for pixels */
static uint64_t g_vsync;          /* vsyncs so far */

static uint32_t events_in_use(void) {
  svc_sync_sweep_events(&emu.hle);
  uint32_t count = 0;
  for (uint32_t i = 0; i < EVENT_POOL_CAPACITY; i++) {
    count += emu.hle.events.slots[i].state != EVENT_SLOT_FREE ? 1u : 0u;
  }
  return count;
}

static bool signaled(uint32_t handle) {
  const uint32_t result = wait_handle(handle, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}

/* ------------------------------------------------------------------ */
/* The driver, as far as a buffer needs it.                             */
/* ------------------------------------------------------------------ */

static void nv_check(const Message *m, uint32_t *out, uint32_t words) {
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_nvdrv, m, out, words, &view) == 0);
}

static void nvmap_ioctl(uint32_t request, void *arg) {
  const uint32_t size = request >> 16 & 0x3FFFu;
  const uint32_t data[2] = {g_nvmap, request};
  write_guest(WINDOW_GVA, arg, size);
  const Message m = {.command = 1, .data = data, .data_size = 8, .in_count = 1, .out_count = 1,
                     .in = {{WINDOW_GVA, size}}, .out = {{WINDOW_GVA, size}}};
  uint32_t error = 1;
  nv_check(&m, &error, 1);
  CHECK(error == 0);
  read_guest(WINDOW_GVA, arg, size);
}

/* An object over guest memory at `gva`; 0 leaves it unallocated. */
static uint32_t create_object(uint64_t gva, uint32_t size) {
  uint32_t create[2] = {size, 0};
  nvmap_ioctl(0xC0080101u, create);
  if (gva != 0) {
    uint32_t alloc[8] = {create[1], 0, 0, 0x1000, 0, 0, (uint32_t)gva, (uint32_t)(gva >> 32)};
    nvmap_ioctl(0xC0200104u, alloc);
  }
  return create[1];
}

static uint32_t references(uint32_t object) {
  const Nvmap_Object *found = nvmap_find(&emu.nvdrv->nvmap, object);
  return found ? found->references : 0;
}

static void consume_all(void) { framebuffer_consume(framebuffer_published_count()); }

/* A new program that has opened the driver and vi. */
static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  g_vsync = 0;
  consume_all();
  regs()->x[1] = HEAP_BYTES;
  CHECK(svc(SVC_SET_HEAP_SIZE) == 0);
  g_heap = regs()->x[1] + TRANSFER_BYTES;
  regs()->x[2] = TRANSFER_BYTES;
  regs()->x[3] = 0;
  CHECK(svc(SVC_CREATE_TRANSFER_MEMORY) == 0);
  const uint32_t memory = (uint32_t)regs()->x[1];
  g_nvdrv = get_service("nvdrv");
  const uint32_t size = TRANSFER_BYTES;
  const Message initialize = {.command = 3, .data = &size, .data_size = 4, .handle_count = 2,
                              .handles = {0xFFFF8001u, memory}};
  uint32_t out[2] = {1, 1};
  nv_check(&initialize, out, 1);
  CHECK(out[0] == 0 && close_handle(memory) == 0);
  write_guest(WINDOW_GVA, "/dev/nvmap", 10);
  const Message open = {.command = 0, .plain_in = 1, .in_count = 1, .in = {{WINDOW_GVA, 10}}};
  nv_check(&open, out, 2);
  CHECK(out[1] == 0);
  g_nvmap = out[0];
  vi_initialize();
  CHECK(events_in_use() == 0);
}

/* The next vsync, by its place on the grid. */
static void vsync(void) { vi_update(emu.vi, ++g_vsync * VSYNC); }

/* ------------------------------------------------------------------ */
/* Pictures.                                                            */
/* ------------------------------------------------------------------ */

static uint32_t pixel_bytes(uint32_t format) { return format == 4 || format == 7 ? 2 : 4; }

/* The raw pixel at (x, y) of picture `seed`: every bit varies. */
static uint32_t raw_pixel(uint32_t seed, uint32_t x, uint32_t y) {
  uint32_t v = (x + 1) * 2654435761u ^ (y + 1) * 2246822519u ^ (seed + 1) * 3266489917u;
  v ^= v >> 15;
  return v * 668265263u;
}

/* 0xBBGGRR. */
static uint32_t shown_colour(uint32_t format, uint32_t raw) {
  uint32_t r = raw & 0xFF, g = raw >> 8 & 0xFF, b = raw >> 16 & 0xFF;
  if (format == 5) {
    const uint32_t swap = r;
    r = b;
    b = swap;
  } else if (format == 4) {
    const uint32_t r5 = raw >> 11 & 31, g6 = raw >> 5 & 63, b5 = raw & 31;
    r = r5 * 8 + r5 / 4;
    g = g6 * 4 + g6 / 16;
    b = b5 * 8 + b5 / 4;
  } else if (format == 7) {
    r = (raw & 15) * 17;
    g = (raw >> 4 & 15) * 17;
    b = (raw >> 8 & 15) * 17;
  }
  return r | g << 8 | b << 16;
}

static uint32_t surface_bytes(const Surface *s) {
  if (s->layout == 1) return (s->height - 1) * s->pitch + s->width * pixel_bytes(s->format);
  const uint32_t rows = 8u << s->block_height_log2;
  return (s->height + rows - 1) / rows * rows * s->pitch;
}

static void draw(const Surface *s, uint64_t gva, uint32_t seed) {
  const uint32_t size = surface_bytes(s);
  const uint32_t bytes = pixel_bytes(s->format);
  uint8_t *image = malloc(size);
  CHECK(image != NULL);
  memset(image, 0xEE, size);
  for (uint32_t y = 0; y < s->height; y++) {
    for (uint32_t x = 0; x < s->width; x++) {
      const uint32_t raw = raw_pixel(seed, x, y);
      const uint32_t at = s->layout == 3 ? tiled_offset(s, x * bytes, y) : y * s->pitch + x * bytes;
      CHECK(at + bytes <= size);
      memcpy(image + at, &raw, bytes);
    }
  }
  write_guest(gva + s->offset, image, size);
  free(image);
}

typedef struct View {
  uint32_t left, top, width, height;
  bool flip_h, flip_v;
} View;

/* The newest frame is this part of picture `seed`; frees every slot. */
static void expect_view(const Surface *s, uint32_t seed, View v) {
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  CHECK(info.width == v.width && info.height == v.height && info.format == FRAMEBUFFER_FORMAT_RGBA8);
  for (uint32_t y = 0; y < v.height; y++) {
    for (uint32_t x = 0; x < v.width; x++) {
      const uint32_t from_x = v.left + (v.flip_h ? v.width - 1 - x : x);
      const uint32_t from_y = v.top + (v.flip_v ? v.height - 1 - y : y);
      uint32_t got = 0;
      memcpy(&got, pixels + (y * v.width + x) * 4, 4);
      CHECK(got == (0xFF000000u | shown_colour(s->format, raw_pixel(seed, from_x, from_y))));
    }
  }
  framebuffer_consume(ticket);
}
static void expect_frame(const Surface *s, uint32_t seed) {
  expect_view(s, seed, (View){.width = s->width, .height = s->height});
}

/* ------------------------------------------------------------------ */
/* A layer with buffers in it.                                          */
/* ------------------------------------------------------------------ */

#define MAX_BUFFERS 3u

typedef struct Client {
  Layer layer;
  Surface surface; /* of buffer 0 */
  uint32_t objects[MAX_BUFFERS];
  uint64_t memory[MAX_BUFFERS];
} Client;

/* 32x16 RGBA, two GOBs wide and one block of two GOBs high. */
static const Surface k_small = {.width = 32, .height = 16, .format = 1, .layout = 3, .pitch = 128,
                                .block_height_log2 = 1};

static uint32_t layer_event(const Layer *layer) {
  const uint32_t in[2] = {(uint32_t)layer->binder, 15};
  uint32_t event = 0;
  CHECK(get_event(g_binder, 2, in, 8, &event) == 0);
  return event;
}

/* Connects to an open layer and gives it buffers. */
static Client fill_layer(Layer layer, Surface surface, uint32_t buffers) {
  Client c = {.layer = layer, .surface = surface};
  c.layer.event = layer_event(&c.layer);
  CHECK(bq_connect(&c.layer, 2, NULL) == NO_ERROR);
  uint64_t gva = g_heap;
  for (uint32_t i = 0; i < buffers; i++) {
    const uint32_t size = (surface.offset + surface_bytes(&surface) + 0xFFFu) & ~0xFFFu;
    c.memory[i] = gva;
    c.objects[i] = create_object(gva, size);
    gva += size;
    surface.nvmap_id = c.objects[i];
    if (i == 0) c.surface = surface;
    bq_set_buffer(&c.layer, i, &surface);
    CHECK(references(c.objects[i]) == 2);
  }
  return c;
}

static Client new_client(Surface surface, uint32_t buffers) {
  Layer layer;
  CHECK(create_stray_layer(DISPLAY, &layer) == 0);
  return fill_layer(layer, surface, buffers);
}

static const Bq_Input k_input = {.swap_interval = 1};

/* Dequeues, requests, draws and queues; returns the slot. */
static uint32_t show(const Client *c, uint32_t seed, const Bq_Input *input) {
  uint32_t slot = 999;
  CHECK(bq_dequeue(&c->layer, false, &slot) == NO_ERROR && slot < MAX_BUFFERS);
  CHECK(bq_request(&c->layer, slot) == NO_ERROR);
  draw(&c->surface, c->memory[slot], seed);
  CHECK(bq_queue(&c->layer, slot, input, NULL) == NO_ERROR);
  return slot;
}

static uint32_t published(void) { return framebuffer_published_count(); }

/* ------------------------------------------------------------------ */
/* Tests.                                                               */
/* ------------------------------------------------------------------ */

/* What libnx's viInitialize, viOpenDefaultDisplay, viCreateLayer and
 * nwindowCreate send, in their order. */
static void test_startup(void) {
  restart();
  uint32_t none = 0;
  CHECK(find_service("vi:m", &none) != 0 && find_service("vi:s", &none) != 0);

  uint64_t display = 0;
  CHECK(open_display("Default", &display) == 0 && display == DISPLAY);
  CHECK(open_display("External", &display) == VI_FAILED);
  CHECK(open_display("", &display) == VI_FAILED && open_display("Default2", &display) == VI_FAILED);
  display = 0;
  const Message open_default = {.command = 1011};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_vi, &open_default, &display, 2, &view) == 0 && display == DISPLAY);
  const Message resolution = {.command = 1102, .data = &display, .data_size = 8};
  uint64_t size[2] = {0, 0};
  CHECK(vi_command(g_vi, &resolution, size, 4, &view) == 0 && size[0] == 1280 && size[1] == 720);

  Layer layer;
  CHECK(create_stray_layer(display, &layer) == 0 && layer.id != 0 && layer.binder > 0);
  uint8_t window[64];
  read_guest(WINDOW_GVA, window, sizeof window);
  const uint32_t binder = (uint32_t)layer.binder;
  const uint32_t expected[15] = {40, 16, 4, 56, 2, 0, binder, 0, 0, 0, 0x70736964u, 0x00767264u, 0, 0, 0};
  CHECK(memcmp(window, expected, sizeof expected) == 0); /* "dispdrv" */

  const uint64_t scaling[2] = {2, layer.id};
  CHECK(vi_simple(g_vi, 2101, scaling, 16) == 0);
  const int32_t adjust[3] = {layer.binder, 1, 0};
  CHECK(vi_simple(g_binder, 1, adjust, 12) == 0);
  layer.event = layer_event(&layer);
  CHECK(!signaled(layer.event));
  Bq_Output out = {0};
  CHECK(bq_connect(&layer, 2, &out) == NO_ERROR);
  CHECK(out.width == 1280 && out.height == 720 && out.transform_hint == 0 && out.pending == 0);
  CHECK(!signaled(layer.event)); /* connected, but no buffer */

  CHECK(vi_simple(g_vi, 2031, &layer.id, 8) == 0);
  CHECK(vi_simple(g_vi, 2031, &layer.id, 8) == VI_FAILED);
  CHECK(vi_simple(g_vi, 1020, &display, 8) == 0);
  CHECK(close_handle(layer.event) == 0 && events_in_use() == 0);
}

static void test_first_frame(void) {
  restart();
  const Surface surface = {.width = 1280, .height = 720, .format = 1, .layout = 3, .pitch = 5120,
                           .block_height_log2 = 4};
  const Client c = new_client(surface, 2);
  CHECK(signaled(c.layer.event));
  const uint32_t before = published();
  CHECK(show(&c, 1, &k_input) == 0);
  CHECK(published() == before); /* not before the vsync */
  CHECK(signaled(c.layer.event)); /* the other buffer */
  vsync();
  CHECK(published() == before + 1);
  Framebuffer_Info info;
  const uint8_t *pixels;
  uint32_t ticket;
  CHECK(framebuffer_acquire(&info, &pixels, &ticket) && info.guest_va == c.memory[0]);
  expect_frame(&c.surface, 1);
  vsync();
  CHECK(published() == before + 1); /* nothing new to show */
}

static void test_pictures(void) {
  static const uint32_t formats[] = {1, 2, 4, 5, 7};
  for (uint32_t i = 0; i < 5; i++) {
    for (uint32_t layout = 1; layout <= 3; layout += 2) {
      restart();
      /* A width that ends inside a GOB, a height inside a block. */
      const Client c = new_client((Surface){.width = 77, .height = 45, .format = formats[i],
                                            .layout = layout, .pitch = 320, .offset = 0x1000,
                                            .block_height_log2 = 2}, 1);
      (void)show(&c, i, &k_input);
      vsync();
      expect_frame(&c.surface, i);
    }
  }

  static const struct {
    uint32_t transform;
    bool h, v;
  } flips[] = {{1, true, false}, {2, false, true}, {3, true, true}, {4, false, false}, {5, true, false}};
  for (uint32_t i = 0; i < 5; i++) {
    restart();
    const Client c = new_client((Surface){.width = 77, .height = 45, .format = 1, .layout = 3,
                                          .pitch = 320, .block_height_log2 = 0}, 1);
    Bq_Input input = k_input;
    input.transform = flips[i].transform;
    const int32_t crop[4] = {19, 9, 70, 42};
    memcpy(input.crop, crop, sizeof crop);
    (void)show(&c, i, &input);
    vsync();
    expect_view(&c.surface, i, (View){19, 9, 51, 33, flips[i].h, flips[i].v});
  }

  /* A pitch surface whose last pixel is the last mapped byte. */
  restart();
  const Client last = new_client(k_small, 1);
  Surface edge = {.width = 77, .height = 45, .format = 1, .layout = 1, .pitch = 320};
  edge.offset = 0x4000 - surface_bytes(&edge);
  const uint64_t end = g_heap - TRANSFER_BYTES + HEAP_BYTES;
  edge.nvmap_id = create_object(end - 0x4000, 0x4000);
  bq_set_buffer(&last.layer, 0, &edge);
  uint32_t slot;
  CHECK(bq_dequeue(&last.layer, false, &slot) == NO_ERROR && bq_request(&last.layer, slot) == NO_ERROR);
  draw(&edge, end - 0x4000, 8);
  CHECK(bq_queue(&last.layer, slot, &k_input, NULL) == NO_ERROR);
  vsync();
  expect_frame(&edge, 8);

  /* The largest frame there is. */
  restart();
  const Client large = new_client((Surface){.width = 1920, .height = 1080, .format = 1, .layout = 3,
                                            .pitch = 7680, .block_height_log2 = 4}, 1);
  (void)show(&large, 9, &k_input);
  vsync();
  expect_frame(&large.surface, 9);
}

static void test_pacing(void) {
  restart();
  Client c = new_client(k_small, 3);
  const uint32_t start = published();
  for (uint32_t i = 0; i < 3; i++) (void)show(&c, i, &k_input);
  vi_update(emu.vi, VSYNC - 1);
  CHECK(published() == start);
  for (uint32_t i = 0; i < 3; i++) {
    vsync();
    vi_update(emu.vi, g_vsync * VSYNC + VSYNC - 1); /* the same one */
    CHECK(published() == start + i + 1);
    expect_frame(&c.surface, i);
  }

  /* Interval 2: every other vsync. */
  Bq_Input input = k_input;
  input.swap_interval = 2;
  (void)show(&c, 10, &input);
  (void)show(&c, 11, &input);
  vsync();
  expect_frame(&c.surface, 10);
  vsync();
  CHECK(published() == start + 4);
  vsync();
  expect_frame(&c.surface, 11);

  /* Interval 0: only the newest is seen. */
  vsync();
  input.swap_interval = 0;
  for (uint32_t i = 20; i < 23; i++) (void)show(&c, i, &input);
  vsync();
  CHECK(published() == start + 6);
  expect_frame(&c.surface, 22);
  /* Interval 1 behind it is not skipped to. */
  (void)show(&c, 30, &input);
  (void)show(&c, 31, &k_input);
  vsync();
  expect_frame(&c.surface, 30);
  vsync();
  expect_frame(&c.surface, 31);

  /* An idle spell that ends between two vsyncs: one run, same grid. */
  (void)show(&c, 40, &k_input);
  (void)show(&c, 41, &k_input);
  g_vsync += 1000;
  vi_update(emu.vi, g_vsync * VSYNC + VSYNC / 2);
  expect_frame(&c.surface, 40);
  const uint32_t now = published();
  vi_update(emu.vi, (g_vsync + 1) * VSYNC - 1);
  CHECK(published() == now);
  vsync();
  expect_frame(&c.surface, 41);
}

static void test_fences(void) {
  restart();
  const Client c = new_client(k_small, 3);
  Syncpoint_Table *syncpoints = &emu.nvdrv->syncpoints;
  const uint32_t a = syncpoint_allocate(syncpoints);
  const uint32_t b = syncpoint_allocate(syncpoints);
  (void)syncpoint_reserve(syncpoints, a, 2);
  (void)syncpoint_reserve(syncpoints, b, 1);
  Bq_Input input = k_input;
  input.fence_count = 2;
  input.fences[0] = a;
  input.fences[1] = 2;
  input.fences[2] = b;
  input.fences[3] = 1;
  const uint32_t start = published();
  (void)show(&c, 1, &input);
  vsync();
  syncpoint_increment(syncpoints, a);
  syncpoint_increment(syncpoints, a);
  vsync();
  CHECK(published() == start); /* b is missing */
  syncpoint_increment(syncpoints, b);
  CHECK(published() == start);
  vsync();
  CHECK(published() == start + 1);
  expect_frame(&c.surface, 1);

  /* No fence, or no such syncpoint: nothing to wait for. */
  input.fences[0] = 0xFFFFFFFFu;
  input.fences[2] = 5000;
  (void)show(&c, 2, &input);
  vsync();
  expect_frame(&c.surface, 2);

  /* Interval 0 does not drop a frame for one that is not ready. */
  input.swap_interval = 0;
  input.fence_count = 1;
  (void)show(&c, 3, &input);
  (void)syncpoint_reserve(syncpoints, a, 1);
  input.fences[0] = a;
  input.fences[1] = 3;
  (void)show(&c, 4, &input);
  vsync();
  expect_frame(&c.surface, 3);
  const uint32_t now = published();
  vsync();
  CHECK(published() == now);
  syncpoint_increment(syncpoints, a);
  vsync();
  expect_frame(&c.surface, 4);
}

static void test_backpressure(void) {
  restart();
  const Client c = new_client(k_small, 3);
  for (uint32_t i = 0; i < 3; i++) {
    CHECK(signaled(c.layer.event));
    (void)show(&c, i, &k_input);
  }
  uint32_t slot;
  CHECK(!signaled(c.layer.event));
  CHECK(bq_dequeue(&c.layer, true, &slot) == WOULD_BLOCK);
  CHECK(bq_dequeue(&c.layer, false, &slot) == WOULD_BLOCK);
  const uint32_t start = published();
  vsync();
  vsync();
  CHECK(published() == start + 2 && signaled(c.layer.event));
  vsync();
  vsync();
  CHECK(published() == start + 2); /* both framebuffer slots are taken */
  consume_all();
  vsync();
  CHECK(published() == start + 3);
  expect_frame(&c.surface, 2);

  /* The frames an interval-0 one replaced are free even if it has to wait. */
  (void)show(&c, 5, &k_input);
  vsync();
  (void)show(&c, 6, &k_input);
  vsync();
  Bq_Input input = k_input;
  input.swap_interval = 0;
  for (uint32_t i = 7; i < 10; i++) (void)show(&c, i, &input);
  CHECK(!signaled(c.layer.event));
  vsync();
  CHECK(published() == start + 5 && signaled(c.layer.event));
  consume_all();
  vsync();
  expect_frame(&c.surface, 9);
}

/* A thread asleep on an event, and time that skips to the vsync. */
static void test_waits(void) {
  emu.deterministic_time = true;
  restart();
  Client c = new_client(k_small, 1);
  (void)show(&c, 1, &k_input);
  const uint64_t grid = emu.scheduler.vt / VSYNC;
  (void)wait_handle(c.layer.event, UINT64_MAX);
  CHECK(g_thread->run_state == THREAD_WAITING);
  CHECK(vi_next_deadline(emu.vi, emu.scheduler.vt) == (grid + 1) * VSYNC);
  CHECK(emulator_run_slice(&emu, 1, 0).kind == SCHEDULER_SLICE_RUNNING);
  if (g_thread->run_state == THREAD_WAITING) (void)emulator_run_slice(&emu, 20, 0);
  CHECK(g_thread->wait_status == THREAD_WAIT_SIGNALED && emu.vi->vsync_count == grid + 1);
  expect_frame(&c.surface, 1);

  /* The queue is empty: nothing to wake up for until the vsync event. */
  CHECK(vi_next_deadline(emu.vi, 0) == SCHEDULER_NO_DEADLINE);
  const uint64_t display = DISPLAY;
  uint32_t event = 0, again = 0;
  CHECK(get_event(g_vi, 5202, &display, 8, &event) == 0);
  CHECK(!signaled(event));
  CHECK(vi_next_deadline(emu.vi, 0) == VSYNC && vi_next_deadline(emu.vi, VSYNC - 1) == VSYNC);
  CHECK(vi_next_deadline(emu.vi, VSYNC) == 2 * VSYNC);
  const uint64_t count = emu.vi->vsync_count;
  (void)wait_handle(event, UINT64_MAX);
  CHECK(g_thread->run_state == THREAD_WAITING);
  for (int i = 0; i < 40 && g_thread->run_state == THREAD_WAITING; i++) {
    (void)emulator_run_slice(&emu, 1, 0);
  }
  CHECK(g_thread->wait_status == THREAD_WAIT_SIGNALED && emu.vi->vsync_count == count + 1);
  CHECK(signaled(event));

  /* One event, however often it is asked for; no reader, no deadline. */
  const uint32_t events = events_in_use();
  CHECK(get_event(g_vi, 5202, &display, 8, &again) == 0 && signaled(again));
  CHECK(events_in_use() == events);
  CHECK(close_handle(event) == 0 && vi_next_deadline(emu.vi, 0) == VSYNC);
  CHECK(close_handle(again) == 0 && vi_next_deadline(emu.vi, 0) == SCHEDULER_NO_DEADLINE);
  CHECK(get_event(g_vi, 5202, &display, 8, &again) == 0 && vi_next_deadline(emu.vi, 0) == VSYNC);
  emu.deterministic_time = false;
}

static void test_bad_frames(void) {
  static const struct {
    uint32_t word, value; /* in the graphic buffer object */
  } bad[] = {
      {4, 3},                    /* format */
      {4, 0},
      {PLANE_WORD + 4, 2},       /* layout: tiled */
      {PLANE_WORD + 9, 6},       /* block height */
      {PLANE_WORD + 5, 120},     /* pitch: not whole GOBs */
      {PLANE_WORD + 5, 64},      /* less than a row */
      {PLANE_WORD + 5, 0},
      {PLANE_WORD + 7, 0x1000},  /* offset: outside the object */
      {PLANE_WORD + 7, 0xFFFFF000u},
      {PLANE_WORD + 1, 0x1000},  /* height: likewise */
      {PLANE_WORD + 0, 31},      /* the plane is smaller than the buffer */
      {PLANE_WORD + 0, 0x40000020u},
      {PLANE_WORD + 1, 15},
      {1, 0},                    /* an empty buffer */
      {2, 0},
  };
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    restart();
    const Client c = new_client(k_small, 1);
    uint32_t words[GRAPHIC_BUFFER_WORDS];
    build_graphic_buffer(&c.surface, words);
    words[bad[i].word] = bad[i].value;
    bq_set_object(&c.layer, 0, words, sizeof words);
    const uint32_t before = published();
    (void)show(&c, 1, &k_input);
    CHECK(!signaled(c.layer.event));
    vsync();
    CHECK(published() == before && signaled(c.layer.event));
    /* The layer is none the worse for it. */
    bq_set_buffer(&c.layer, 0, &c.surface);
    (void)show(&c, 2, &k_input);
    vsync();
    expect_frame(&c.surface, 2);
  }

  /* Larger than a framebuffer slot, in each direction. */
  for (uint32_t i = 0; i < 2; i++) {
    restart();
    const Client c = new_client((Surface){.width = i ? 16 : 1921, .height = i ? 1081 : 8, .format = 1,
                                          .layout = 1, .pitch = i ? 64 : 7744}, 1);
    const uint32_t before = published();
    (void)show(&c, 1, &k_input);
    vsync();
    CHECK(published() == before && signaled(c.layer.event));
  }

  /* No memory behind the object, then memory that is not mapped. */
  for (uint32_t i = 0; i < 2; i++) {
    restart();
    const Client c = new_client(k_small, 1);
    Surface surface = c.surface;
    surface.nvmap_id = create_object(i ? c.memory[0] : 0, 0x1000);
    if (i) emu.nvdrv->nvmap.objects[surface.nvmap_id - 1].address = 0x1000;
    bq_set_buffer(&c.layer, 0, &surface);
    const uint32_t before = published();
    uint32_t slot;
    CHECK(bq_dequeue(&c.layer, false, &slot) == NO_ERROR && bq_request(&c.layer, slot) == NO_ERROR);
    CHECK(bq_queue(&c.layer, slot, &k_input, NULL) == NO_ERROR);
    vsync();
    CHECK(published() == before && signaled(c.layer.event));
  }
}

static void test_references(void) {
  restart();
  Client c = new_client(k_small, 2);
  const uint32_t other = create_object(g_heap + 0x100000, 0x1000);
  Surface surface = c.surface;
  surface.nvmap_id = other;
  bq_set_buffer(&c.layer, 0, &surface);
  CHECK(references(c.objects[0]) == 1 && references(other) == 2);
  bq_set_buffer(&c.layer, 0, &surface); /* the same one again */
  CHECK(references(other) == 2);

  /* Refused: the old buffer stays. */
  uint32_t words[GRAPHIC_BUFFER_WORDS];
  build_graphic_buffer(&c.surface, words);
  words[0] = 0;
  bq_set_object(&c.layer, 0, words, sizeof words);
  bq_set_buffer(&c.layer, 64, &c.surface);
  CHECK(references(other) == 2 && references(c.objects[0]) == 1);
  /* An object that does not exist: the slot is empty. */
  surface.nvmap_id = 4000;
  bq_set_buffer(&c.layer, 0, &surface);
  CHECK(references(other) == 1);
  uint32_t slot;
  CHECK(bq_dequeue(&c.layer, false, &slot) == NO_ERROR && slot == 1);
  CHECK(!signaled(c.layer.event));

  /* Taken away, even while the program holds it. */
  bq_set_object(&c.layer, 1, NULL, 0);
  CHECK(references(c.objects[1]) == 1);
  bq_set_object(&c.layer, 1, NULL, 0);
  bq_set_object(&c.layer, 1000, NULL, 0);
  CHECK(references(c.objects[1]) == 1);

  /* Disconnect, layer destruction. */
  bq_set_buffer(&c.layer, 5, &c.surface);
  CHECK(references(c.objects[0]) == 2);
  CHECK(bq_one_word(&c.layer, BQ_DISCONNECT, 1) == BAD_VALUE && references(c.objects[0]) == 2);
  CHECK(bq_one_word(&c.layer, BQ_DISCONNECT, 2) == NO_ERROR && references(c.objects[0]) == 1);
  CHECK(!signaled(c.layer.event));
  CHECK(bq_connect(&c.layer, 2, NULL) == NO_ERROR);
  bq_set_buffer(&c.layer, 0, &c.surface);
  (void)show(&c, 1, &k_input);
  const uint32_t before = published();
  CHECK(vi_simple(g_vi, 2031, &c.layer.id, 8) == 0);
  CHECK(references(c.objects[0]) == 1);
  vsync();
  CHECK(published() == before && !signaled(c.layer.event));

  /* Unload with everything in use; the next program starts from nothing. */
  c = new_client(k_small, 2);
  (void)show(&c, 1, &k_input);
  uint32_t event = 0;
  const uint64_t display = DISPLAY;
  CHECK(get_event(g_vi, 5202, &display, 8, &event) == 0);
  restart(); /* checks that no event is left */
  CHECK(references(1) == 0 && vi_next_deadline(emu.vi, 0) == SCHEDULER_NO_DEADLINE);
  Layer layer;
  CHECK(create_stray_layer(DISPLAY, &layer) == 0 && layer.id == 1 && layer.binder == 1);
}

static uint32_t open_layer(const char *display, uint64_t id, Layer *out) {
  uint8_t in[0x50] = {0};
  memcpy(in, display, strlen(display));
  memcpy(in + 0x40, &id, 8);
  const Message m = {.command = 2020, .data = in, .data_size = sizeof in, .send_pid = true,
                     .out_count = 1, .out = {{WINDOW_GVA, 0x100}}};
  uint64_t size = 0;
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_vi, &m, &size, 2, &view);
  if (result == 0) *out = (Layer){.id = id, .binder = window_binder_id(size)};
  return result;
}

/* What an application does: its layer comes from the applet service
 * (ISelfController CreateManagedDisplayLayer), its pictures go to vi. */
static void test_applet_layer(void) {
  restart();
  const uint32_t applet = get_service("appletOE");
  uint32_t proxy = 0, self = 0;
  CHECK(get_session(applet, 0, NULL, 0, &proxy) == 0 && get_session(proxy, 1, NULL, 0, &self) == 0);
  uint64_t id = 0;
  const Message create = {.command = 40};
  Fixture_Libnx_Response view;
  CHECK(vi_command(self, &create, &id, 2, &view) == 0);
  Layer layer;
  CHECK(open_layer("Default", id, &layer) == 0);
  const Client c = fill_layer(layer, k_small, 2);
  (void)show(&c, 7, &k_input);
  const uint32_t before = published();
  vsync();
  CHECK(published() == before + 1);
  expect_frame(&c.surface, 7);
}

static void test_layers(void) {
  restart();
  /* A managed layer. */
  uint64_t id = 0;
  Layer managed, none;
  CHECK(vi_create_managed_layer(emu.vi, &id));
  CHECK(open_layer("Other", id, &none) == VI_FAILED && open_layer("Default", id + 1, &none) == VI_FAILED);
  CHECK(vi_simple(g_vi, 2021, &id, 8) == VI_FAILED); /* not open yet */
  const int32_t adjust[3] = {1, 1, 0};
  CHECK(vi_simple(g_binder, 1, adjust, 12) == VI_FAILED);
  CHECK(open_layer("Default", id, &managed) == 0 && open_layer("Default", id, &none) == VI_FAILED);
  CHECK(bq_connect(&managed, 2, NULL) == NO_ERROR);
  CHECK(vi_simple(g_vi, 2031, &id, 8) == VI_FAILED); /* not a stray one */
  const uint32_t object = create_object(g_heap, 0x1000);
  Surface surface = k_small;
  surface.nvmap_id = object;
  bq_set_buffer(&managed, 0, &surface);
  CHECK(references(object) == 2);
  CHECK(vi_simple(g_vi, 2021, &id, 8) == 0 && references(object) == 1);
  CHECK(vi_simple(g_binder, 1, adjust, 12) == VI_FAILED);
  CHECK(open_layer("Default", id, &managed) == 0 && bq_connect(&managed, 2, NULL) == NO_ERROR);
  bq_set_buffer(&managed, 0, &surface);
  CHECK(!vi_destroy_managed_layer(emu.vi, id + 1) && vi_destroy_managed_layer(emu.vi, id));
  CHECK(references(object) == 1 && !vi_destroy_managed_layer(emu.vi, id));

  /* Four at most, of either kind. */
  Layer layers[4];
  CHECK(create_stray_layer(DISPLAY, &layers[0]) == 0 && create_stray_layer(DISPLAY, &layers[1]) == 0);
  CHECK(create_stray_layer(DISPLAY, &layers[2]) == 0 && vi_create_managed_layer(emu.vi, &id));
  const uint32_t events = events_in_use();
  CHECK(create_stray_layer(DISPLAY, &none) == VI_FAILED && !vi_create_managed_layer(emu.vi, &id));
  CHECK(events_in_use() == events);
  CHECK(open_layer("Default", layers[0].id, &none) == VI_FAILED); /* stray */
  CHECK(!vi_destroy_managed_layer(emu.vi, layers[0].id));
  CHECK(layers[1].id > layers[0].id && layers[1].binder > layers[0].binder);
  CHECK(vi_simple(g_vi, 2031, &layers[1].id, 8) == 0 && create_stray_layer(DISPLAY, &layers[3]) == 0);
  CHECK(layers[3].id > layers[2].id && layers[3].binder > layers[2].binder);

  /* The newest one that has queued a frame is seen; the other still runs. */
  restart();
  const Client old = new_client(k_small, 2);
  const Client new = new_client(k_small, 2); /* the same memory, drawn below */
  (void)show(&old, 1, &k_input);
  vsync();
  expect_frame(&old.surface, 1); /* the newer one has shown nothing yet */
  (void)show(&new, 2, &k_input);
  (void)show(&old, 3, &k_input);
  (void)show(&old, 4, &k_input);
  draw(&new.surface, new.memory[0], 2);
  CHECK(!signaled(old.layer.event));
  const uint32_t before = published();
  vsync();
  CHECK(published() == before + 1 && signaled(old.layer.event));
  expect_frame(&new.surface, 2);
  vsync();
  CHECK(published() == before + 1); /* the old one stays hidden */
  CHECK(vi_simple(g_vi, 2031, &new.layer.id, 8) == 0);
  (void)show(&old, 5, &k_input);
  vsync();
  expect_frame(&old.surface, 5);

  /* A managed layer that was closed counts as new when it opens again. */
  CHECK(vi_create_managed_layer(emu.vi, &id) && open_layer("Default", id, &managed) == 0);
  CHECK(bq_connect(&managed, 2, NULL) == NO_ERROR);
  const Client top = {.layer = managed, .surface = old.surface, .memory = {old.memory[0]}};
  bq_set_buffer(&managed, 0, &old.surface);
  (void)show(&top, 6, &k_input);
  vsync();
  expect_frame(&old.surface, 6);
  CHECK(vi_simple(g_vi, 2021, &id, 8) == 0 && open_layer("Default", id, &managed) == 0);
  (void)show(&old, 7, &k_input);
  vsync();
  expect_frame(&old.surface, 7);
}

static uint32_t short_command(uint32_t session, uint32_t id, const void *data, uint32_t size) {
  const Message m = {.command = id, .data = data, .data_size = size, .no_slack = true};
  Fixture_Libnx_Response view;
  return vi_command(session, &m, NULL, 0, &view);
}

static void test_refusals(void) {
  restart();
  Client c = new_client(k_small, 1);
  const uint32_t events = events_in_use();
  const uint8_t zeros[0x50] = {0};
  const uint32_t root = get_service("vi:u");
  uint32_t session = 0;
  const uint32_t privileged = 1;
  CHECK(get_session(root, 0, &privileged, 4, &session) == VI_NOT_AVAILABLE);
  for (uint32_t id = 101; id <= 103; id++) CHECK(get_session(g_vi, id, NULL, 0, &session) == VI_NOT_AVAILABLE);
  CHECK(vi_simple(root, 1, NULL, 0) == NOT_IMPLEMENTED);
  CHECK(vi_simple(g_vi, 1, NULL, 0) == NOT_IMPLEMENTED);
  CHECK(vi_simple(g_binder, 4, NULL, 0) == NOT_IMPLEMENTED);

  /* Payloads four bytes short. */
  CHECK(short_command(root, 0, NULL, 0) == CMIF_INVALID_REQUEST);
  static const struct {
    uint32_t id, size;
  } display_commands[] = {{1010, 0x40}, {1020, 8}, {1102, 8},  {2020, 0x50}, {2021, 8},
                          {2030, 16},   {2031, 8}, {2101, 16}, {5202, 8}};
  for (size_t i = 0; i < sizeof display_commands / sizeof display_commands[0]; i++) {
    CHECK(short_command(g_vi, display_commands[i].id, zeros, display_commands[i].size - 4) ==
          CMIF_INVALID_REQUEST);
    /* Whole, but every name and id in it is unknown. */
    CHECK(short_command(g_vi, display_commands[i].id, zeros, display_commands[i].size) == VI_FAILED);
  }
  CHECK(short_command(g_binder, 0, zeros, 8) == CMIF_INVALID_REQUEST);
  CHECK(short_command(g_binder, 1, zeros, 8) == CMIF_INVALID_REQUEST);
  CHECK(short_command(g_binder, 2, zeros, 4) == CMIF_INVALID_REQUEST);
  CHECK(short_command(g_binder, 1, zeros, 12) == VI_FAILED);
  CHECK(short_command(g_binder, 2, zeros, 8) == VI_FAILED);
  CHECK(short_command(g_binder, 3, zeros, 12) == CMIF_INVALID_REQUEST); /* no buffers */

  /* A layer whose window cannot be written is not created. */
  const uint64_t create[2] = {0, DISPLAY};
  const Buffer windows[3] = {{WINDOW_GVA, 0x3B}, {0x1000, 0x100}, {0, 0}};
  for (uint32_t i = 0; i < 3; i++) {
    const Message m = {.command = 2030, .data = create, .data_size = 16, .out_count = i < 2,
                       .out = {windows[i]}};
    Fixture_Libnx_Response view;
    CHECK(vi_command(g_vi, &m, NULL, 0, &view) != 0);
  }
  CHECK(events_in_use() == events);

  /* Transactions. */
  Test_Parcel p = new_parcel();
  CHECK(transact(c.layer.binder + 1, BQ_QUERY, &p, NULL, NULL) == VI_FAILED);
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  static const uint32_t unknown[] = {0, 2, 4, 5, 6, 12, 13, 15, 0xFFFFFFFFu};
  for (size_t i = 0; i < sizeof unknown / sizeof unknown[0]; i++) {
    CHECK(transact(c.layer.binder, unknown[i], &p, reply, &size) == 0);
    CHECK(size == 4 && (int32_t)reply[0] == UNKNOWN_TRANSACTION);
  }
  p.bytes[16 + 8] ^= 1; /* the interface's first letter */
  CHECK(transact(c.layer.binder, BQ_DEQUEUE_BUFFER, &p, reply, &size) == 0);
  CHECK(size == 4 && (int32_t)reply[0] == PERMISSION_DENIED && signaled(c.layer.event));

  /* Parcels that end after the token. */
  static const uint32_t codes[] = {BQ_REQUEST_BUFFER, BQ_DEQUEUE_BUFFER, BQ_QUEUE_BUFFER, BQ_QUERY,
                                   BQ_CONNECT, BQ_DISCONNECT};
  for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
    p = new_parcel();
    CHECK(transact(c.layer.binder, codes[i], &p, reply, &size) == 0);
    CHECK(size >= 4 && (int32_t)reply[size / 4 - 1] == BAD_VALUE);
  }
  p = new_parcel();
  CHECK(transact(c.layer.binder, BQ_CANCEL_BUFFER, &p, reply, &size) == 0 && size == 0);
  CHECK(transact(c.layer.binder, BQ_SET_PREALLOCATED_BUFFER, &p, reply, &size) == 0 && size == 0);
  CHECK(signaled(c.layer.event) && references(c.objects[0]) == 2);

  uint32_t slot;
  CHECK(bq_request(&c.layer, 0) == BAD_VALUE && bq_queue(&c.layer, 0, &k_input, NULL) == BAD_VALUE);
  CHECK(bq_dequeue(&c.layer, false, &slot) == NO_ERROR && !signaled(c.layer.event));
  CHECK(bq_queue(&c.layer, slot, &k_input, NULL) == BAD_VALUE); /* never requested */
  bq_cancel(&c.layer, slot);
  CHECK(signaled(c.layer.event));
  Bq_Output out;
  CHECK(bq_connect(&c.layer, 2, &out) == BAD_VALUE && out.width == 1280);
  CHECK(bq_one_word(&c.layer, BQ_DISCONNECT, 2) == NO_ERROR);
  CHECK(bq_dequeue(&c.layer, false, &slot) == NO_INIT);
}

/* The two other ways to send a transaction. */
static void test_transact_forms(void) {
  for (uint32_t i = 0; i < 2; i++) {
    restart();
    g_transact_mapped = i == 0;
    g_transact_pointer = i == 1;
    if (i == 1) {
      /* vi: offers no pointer buffer, so nothing can arrive in one. */
      Layer layer;
      CHECK(create_stray_layer(DISPLAY, &layer) == 0);
      Test_Parcel p = new_parcel();
      (void)transact(layer.binder, BQ_QUERY, &p, NULL, NULL);
    } else {
      const Client c = new_client(k_small, 1);
      (void)show(&c, 1, &k_input);
      vsync();
      expect_frame(&c.surface, 1);
    }
  }
  g_transact_mapped = false;
  g_transact_pointer = false;
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  test_startup();
  test_first_frame();
  test_pictures();
  test_pacing();
  test_fences();
  test_backpressure();
  test_waits();
  test_bad_frames();
  test_references();
  test_applet_layer();
  test_layers();
  test_refusals();
  test_transact_forms();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
