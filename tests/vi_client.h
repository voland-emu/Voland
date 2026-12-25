/**
 * A libnx program's side of vi: and the buffer queue, on top of
 * libnx_client.h: what viInitialize, viCreateLayer, nwindowCreate and
 * framebufferCreate send. Layouts and numbers are literals from libnx
 * 846b36e and switchbrew, not from vi's headers.
 */
#ifndef VOLAND_TESTS_VI_CLIENT_H
#define VOLAND_TESTS_VI_CLIENT_H

#include "libnx_client.h"

#define SVC_WAIT_SYNCHRONIZATION 0x18u
#define KERNEL_TIMED_OUT 0xEA01u

#define PARCEL_IN_GVA (g_scratch + 0x0000u)
#define PARCEL_OUT_GVA (g_scratch + 0x1000u)
#define WINDOW_GVA (g_scratch + 0x2000u)
#define LIST_GVA (g_scratch + 0xB000u)
#define PIXELS_GVA (g_scratch + 0x10000u)
#define PARCEL_BYTES 0x400u

enum {
  BQ_REQUEST_BUFFER = 1,
  BQ_DEQUEUE_BUFFER = 3,
  BQ_QUEUE_BUFFER = 7,
  BQ_CANCEL_BUFFER = 8,
  BQ_QUERY = 9,
  BQ_CONNECT = 10,
  BQ_DISCONNECT = 11,
  BQ_SET_PREALLOCATED_BUFFER = 14,
};

static uint32_t g_vi;     /* IApplicationDisplayService */
static uint32_t g_binder; /* IHOSBinderDriver */

typedef struct Layer {
  uint64_t id;
  int32_t binder;
  uint32_t event; /* 0: not asked for */
} Layer;

/* The CMIF Result; the first `out_words` payload words go to `out`. */
static inline uint32_t vi_command(uint32_t session, const Message *m, void *out,
                                  uint32_t out_words, Fixture_Libnx_Response *view) {
  uint8_t tls[FIXTURE_IPC_BUFFER_BYTES];
  CHECK(send_message(session, m, view, tls) == 0);
  if (view->result == 0 && out_words) memcpy(out, tls + view->data_offset, out_words * 4u);
  return view->result;
}

/* A command that takes a payload and answers with a Result alone. */
static inline uint32_t vi_simple(uint32_t session, uint32_t id, const void *data, uint32_t size) {
  const Message m = {.command = id, .data = data, .data_size = size};
  Fixture_Libnx_Response view;
  return vi_command(session, &m, NULL, 0, &view);
}

static inline uint32_t get_session(uint32_t session, uint32_t id, const void *data, uint32_t size,
                                   uint32_t *out) {
  const Message m = {.command = id, .data = data, .data_size = size};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(session, &m, NULL, 0, &view);
  CHECK(view.num_move_handles == (result == 0 ? 1u : 0u));
  if (result == 0) *out = view.move_handles[0];
  return result;
}

/* A command that answers with a copied event handle. */
static inline uint32_t get_event(uint32_t session, uint32_t id, const void *data, uint32_t size,
                                 uint32_t *out) {
  const Message m = {.command = id, .data = data, .data_size = size};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(session, &m, NULL, 0, &view);
  CHECK(view.num_copy_handles == (result == 0 ? 1u : 0u));
  if (result == 0) *out = view.copy_handles[0];
  return result;
}

/* viInitialize(Default) as far as vi:u goes. */
static inline void vi_initialize(void) {
  const uint32_t root = get_service("vi:u");
  const uint32_t policy = 0;
  CHECK(get_session(root, 0, &policy, 4, &g_vi) == 0);
  CHECK(close_handle(root) == 0);
  CHECK(get_session(g_vi, 100, NULL, 0, &g_binder) == 0);
}

static inline uint32_t open_display(const char *name, uint64_t *out_id) {
  char padded[0x40] = {0};
  memcpy(padded, name, strlen(name));
  const Message m = {.command = 1010, .data = padded, .data_size = sizeof padded};
  Fixture_Libnx_Response view;
  return vi_command(g_vi, &m, out_id, 2, &view);
}

/* The binder id in the native window a layer command wrote. */
static inline int32_t window_binder_id(uint64_t window_size) {
  uint32_t words[64];
  CHECK(window_size >= 16 + 12 && window_size <= 0x100);
  read_guest(WINDOW_GVA, words, sizeof words);
  CHECK(words[1] <= window_size && words[1] + words[0] <= window_size && words[0] >= 12);
  return (int32_t)words[words[1] / 4 + 2];
}

static inline uint32_t create_stray_layer(uint64_t display, Layer *out) {
  const uint64_t in[2] = {1, display};
  const Message m = {.command = 2030, .data = in, .data_size = 16, .out_count = 1,
                     .out = {{WINDOW_GVA, 0x100}}};
  uint64_t reply[2] = {0, 0};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_vi, &m, reply, 4, &view);
  memset(out, 0, sizeof(*out));
  if (result == 0) {
    out->id = reply[0];
    out->binder = window_binder_id(reply[1]);
  }
  return result;
}

/* ------------------------------------------------------------------ */
/* Parcels.                                                             */
/* ------------------------------------------------------------------ */

typedef struct Test_Parcel {
  uint8_t bytes[PARCEL_BYTES]; /* the payload is at 16 */
  uint32_t size;               /* of the payload */
} Test_Parcel;

static inline void add_bytes(Test_Parcel *p, const void *data, uint32_t size) {
  CHECK(16u + p->size + size + 3u < PARCEL_BYTES);
  memcpy(p->bytes + 16 + p->size, data, size);
  p->size += (size + 3u) & ~3u;
}
static inline void add_u32(Test_Parcel *p, uint32_t value) { add_bytes(p, &value, 4); }
static inline void add_object(Test_Parcel *p, const void *data, uint32_t size) {
  add_u32(p, size);
  add_u32(p, 0);
  add_bytes(p, data, size);
}

static inline Test_Parcel new_parcel(void) {
  static const char k_name[] = "android.gui.IGraphicBufferProducer";
  Test_Parcel p;
  memset(&p, 0, sizeof p);
  add_u32(&p, 0x100);
  add_u32(&p, sizeof(k_name) - 1u);
  uint8_t wide[2 * sizeof(k_name)] = {0};
  for (size_t i = 0; i < sizeof(k_name); i++) wide[2 * i] = (uint8_t)k_name[i];
  add_bytes(&p, wide, sizeof wide);
  return p;
}

/* Fills in the header. */
static inline void seal_parcel(Test_Parcel *p) {
  const uint32_t header[4] = {p->size, 16, 0, 16u + p->size};
  memcpy(p->bytes, header, sizeof header);
}

static bool g_transact_mapped;  /* TransactParcel rather than the Auto form */
static bool g_transact_pointer; /* the Auto form with pointer buffers */

/* Returns the CMIF Result. *reply is the reply's payload, read from 0. */
static inline uint32_t transact(int32_t binder, uint32_t code, Test_Parcel *in, uint32_t *reply,
                                uint32_t *out_reply_size) {
  seal_parcel(in);
  write_guest(PARCEL_IN_GVA, in->bytes, PARCEL_BYTES);
  static const uint8_t k_zero[PARCEL_BYTES];
  write_guest(PARCEL_OUT_GVA, k_zero, PARCEL_BYTES);
  const uint32_t args[3] = {(uint32_t)binder, code, 0};
  const Message m = {.command = g_transact_mapped ? 0u : 3u, .data = args, .data_size = 12,
                     .plain_in = g_transact_mapped ? 1u : 0u, .in_count = 1, .out_count = 1,
                     .in = {{PARCEL_IN_GVA, PARCEL_BYTES}}, .out = {{PARCEL_OUT_GVA, PARCEL_BYTES}},
                     .as_pointers = g_transact_pointer};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_binder, &m, NULL, 0, &view);
  if (result != 0) return result;
  uint8_t out[PARCEL_BYTES];
  read_guest(PARCEL_OUT_GVA, out, sizeof out);
  uint32_t reply_header[4];
  memcpy(reply_header, out, sizeof reply_header);
  CHECK(reply_header[1] == 16 && reply_header[0] <= PARCEL_BYTES - 16 && reply_header[2] == 0);
  CHECK(reply_header[3] == 16 + reply_header[0]);
  if (reply) memcpy(reply, out + 16, reply_header[0]);
  if (out_reply_size) *out_reply_size = reply_header[0];
  return 0;
}

typedef struct Bq_Output {
  uint32_t width, height, transform_hint, pending;
} Bq_Output;

/* The functions below return the status inside the reply. */

static inline int32_t bq_one_word(const Layer *layer, uint32_t code, uint32_t value) {
  Test_Parcel p = new_parcel();
  add_u32(&p, value);
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  CHECK(transact(layer->binder, code, &p, reply, &size) == 0 && size == 4);
  return (int32_t)reply[0];
}

static inline int32_t bq_connect(const Layer *layer, uint32_t api, Bq_Output *out) {
  Test_Parcel p = new_parcel();
  add_u32(&p, 0);
  add_u32(&p, api);
  add_u32(&p, 0);
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  CHECK(transact(layer->binder, BQ_CONNECT, &p, reply, &size) == 0 && size == 20);
  if (out) memcpy(out, reply, sizeof(*out));
  return (int32_t)reply[4];
}

static inline int32_t bq_dequeue(const Layer *layer, bool async, uint32_t *out_slot) {
  Test_Parcel p = new_parcel();
  const uint32_t args[5] = {async, 1280, 720, 1, 0xB00};
  add_bytes(&p, args, sizeof args);
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  CHECK(transact(layer->binder, BQ_DEQUEUE_BUFFER, &p, reply, &size) == 0);
  /* slot, 1, a fence of 36 bytes without points, the status */
  CHECK(size == 4 + 4 + 8 + 36 + 4 && reply[1] == 1 && reply[2] == 36 && reply[3] == 0);
  CHECK(reply[4] == 0);
  *out_slot = reply[0];
  return (int32_t)reply[13];
}

static inline int32_t bq_request(const Layer *layer, uint32_t slot) {
  Test_Parcel p = new_parcel();
  add_u32(&p, slot);
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  CHECK(transact(layer->binder, BQ_REQUEST_BUFFER, &p, reply, &size) == 0);
  if (reply[0] == 0) {
    CHECK(size == 8);
    return (int32_t)reply[1];
  }
  CHECK(size == 4 + 8 + reply[1] + 4 && reply[2] == 0 && reply[3] == 0x47424652u);
  return (int32_t)reply[3 + reply[1] / 4];
}

typedef struct Bq_Input {
  uint32_t timestamp[2];
  int32_t is_auto_timestamp;
  int32_t crop[4]; /* left, top, right, bottom */
  int32_t scaling_mode;
  uint32_t transform, sticky_transform, unknown, swap_interval;
  uint32_t fence_count;
  uint32_t fences[8]; /* id, threshold */
} Bq_Input;
_Static_assert(sizeof(Bq_Input) == 84, "libnx's BqBufferInput");

static inline int32_t bq_queue(const Layer *layer, uint32_t slot, const Bq_Input *input,
                               Bq_Output *out) {
  Test_Parcel p = new_parcel();
  add_u32(&p, slot);
  add_object(&p, input, sizeof(*input));
  uint32_t reply[PARCEL_BYTES / 4];
  uint32_t size = 0;
  CHECK(transact(layer->binder, BQ_QUEUE_BUFFER, &p, reply, &size) == 0 && size == 20);
  if (out) memcpy(out, reply, sizeof(*out));
  return (int32_t)reply[4];
}

static inline void bq_cancel(const Layer *layer, uint32_t slot) {
  Test_Parcel p = new_parcel();
  const uint32_t fence[9] = {0};
  add_u32(&p, slot);
  add_object(&p, fence, sizeof fence);
  uint32_t size = 1;
  CHECK(transact(layer->binder, BQ_CANCEL_BUFFER, &p, NULL, &size) == 0 && size == 0);
}

/* What framebufferCreate fills an NvGraphicBuffer with. */
typedef struct Surface {
  uint32_t nvmap_id;
  uint32_t width, height;
  uint32_t format; /* Android's: 1 RGBA, 2 RGBX, 4 RGB565, 5 BGRA, 7 RGBA4444 */
  uint32_t layout; /* 1 pitch, 3 block linear */
  uint32_t pitch;
  uint32_t offset;
  uint32_t block_height_log2;
} Surface;

#define GRAPHIC_BUFFER_WORDS (10u + 81u)
#define PLANE_WORD (10u + 13u) /* the first plane, in the object below */

static inline void build_graphic_buffer(const Surface *s, uint32_t words[GRAPHIC_BUFFER_WORDS]) {
  const uint32_t bytes_per_pixel = s->format == 4 || s->format == 7 ? 2 : 4;
  memset(words, 0, GRAPHIC_BUFFER_WORDS * 4);
  const uint32_t header[10] = {0x47424652u, s->width, s->height, s->pitch / bytes_per_pixel,
                               s->format,   0xB00,    42,        0, 0, 81};
  memcpy(words, header, sizeof header);
  const uint32_t native[13] = {0xFFFFFFFFu, s->nvmap_id, 0, 0xDAFFCAFFu, 42, 0, 0xB00,
                               s->format,   s->format,   s->pitch / bytes_per_pixel, 0, 1, 0};
  memcpy(words + 10, native, sizeof native);
  const uint32_t plane[10] = {s->width, s->height, 0, 0, s->layout, s->pitch, 0, s->offset,
                              0xFE, s->block_height_log2};
  memcpy(words + PLANE_WORD, plane, sizeof plane);
}

static inline void bq_set_object(const Layer *layer, uint32_t slot, const void *object,
                                 uint32_t size) {
  Test_Parcel p = new_parcel();
  add_u32(&p, slot);
  add_u32(&p, object != NULL);
  if (object) add_object(&p, object, size);
  uint32_t reply_size = 1;
  CHECK(transact(layer->binder, BQ_SET_PREALLOCATED_BUFFER, &p, NULL, &reply_size) == 0);
  CHECK(reply_size == 0);
}

static inline void bq_set_buffer(const Layer *layer, uint32_t slot, const Surface *surface) {
  uint32_t words[GRAPHIC_BUFFER_WORDS];
  build_graphic_buffer(surface, words);
  bq_set_object(layer, slot, words, sizeof words);
}

/* ------------------------------------------------------------------ */
/* Pixels.                                                              */
/* ------------------------------------------------------------------ */

/* Where byte column x of row y is in a block-linear surface (the Tegra X1
 * manual's address bits), written apart from core/gpu/block_linear.c. */
static inline uint32_t tiled_offset(const Surface *s, uint32_t x, uint32_t y) {
  const uint32_t rows = 8u << s->block_height_log2;
  const uint32_t inside = (x & 15) | (y & 1) << 4 | (x & 16) << 1 | (y & 6) << 5 | (x & 32) << 3;
  return y / rows * rows * s->pitch + x / 64 * 64 * rows + y % rows / 8 * 512 + inside;
}

static inline uint32_t wait_handle(uint32_t handle, uint64_t timeout_ns) {
  write_guest(LIST_GVA, &handle, 4);
  regs()->x[1] = LIST_GVA;
  regs()->x[2] = 1;
  regs()->x[3] = timeout_ns;
  return svc(SVC_WAIT_SYNCHRONIZATION);
}

#endif /* VOLAND_TESTS_VI_CLIENT_H */
