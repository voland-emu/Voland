/**
 * A program that shows one frame: libnx's startup in requests built ahead
 * of time, which a short A64 loop copies into the TLS block and sends,
 * checking each Result. It
 * runs through the interpreter, the kernel, sm:, nvdrv and vi:, as homebrew
 * does. The picture is 64x32: pixel (x, y) is R = 4x, G = 8y, B = 128.
 *
 * It relies on homebrew loading at 0x8000000 without an ASLR seed, and on
 * the first file, nvmap object and binder ids being 1. Include after check.h.
 */
#ifndef VOLAND_TESTS_FRAME_PROGRAM_H
#define VOLAND_TESTS_FRAME_PROGRAM_H

#include "vi_client.h"

#define FRAME_PROGRAM_WIDTH 64u
#define FRAME_PROGRAM_HEIGHT 32u
#define FRAME_PROGRAM_OBJECT_BYTES 0x2000u /* RGBA, 4 bytes a pixel */

/* .data: where the code expects things. */
#define FP_DATA_GVA 0x8010000u
#define FP_SLOTS 0x0000u /* u32 values, see FP_Slot */
#define FP_PORT_NAME 0x0080u
#define FP_STEP_COUNT 0x0084u
#define FP_STEPS 0x1000u
#define FP_PARCELS 0x6000u
#define FP_PATH 0x7400u
#define FP_WINDOW 0x7800u
#define FP_REPLY 0x7C00u
#define FP_TRANSFER 0x8000u
#define FP_EXPECTED 0x9000u /* what FP_COMPARE steps compare with */
#define FP_READ 0xA000u     /* a buffer for the program's own reads */
#define FP_PIXELS 0xC000u
#define FP_DEPTH 0xE000u /* gpu_draw_program.h's depth buffer */
#define FP_IOCTLS 0x10000u
#define FP_DATA_BYTES 0x11000u
#define FP_RODATA_BYTES 0xF000u /* padding that puts .data at FP_DATA_GVA */

#define FP_MAX_STEPS 71u
#define FP_NO_PATCH 0x1FCu /* past the message: the copy does no harm */

typedef enum FP_Slot {
  FP_SM,
  FP_MEMORY, /* the transfer memory */
  FP_NVDRV,
  FP_ROOT,
  FP_DISPLAY,
  FP_BINDER,
  FP_DISCARD,
  FP_FIRST_FREE_SLOT, /* for programs built on this one; 32 in all */
} FP_Slot;

typedef enum FP_Kind {
  FP_SEND,    /* the message; its Result must be `expected_result` */
  FP_MAP,     /* MapSharedMemory(session, message: u64 address, u64 size, read-only) */
  FP_COMPARE, /* message: u64 address, u64 address, u64 size; equal or stop */
  FP_WAIT,    /* WaitSynchronization(session, no timeout) */
} FP_Kind;

typedef struct FP_Step {
  uint32_t session;      /* slot: where the message goes */
  uint32_t save;         /* slot: for the first handle in the response... */
  uint32_t patch;        /* slot: a value to put into the message... */
  uint32_t patch_offset; /* ...at this byte */
  uint32_t kind;
  uint32_t save_from; /* ...or, if not 0, for the word this far after "SFCO" */
  uint32_t expected_result;
  uint32_t reserved;
  uint8_t message[FIXTURE_IPC_BUFFER_BYTES];
} FP_Step;
#define FP_REPLY_DATA 16u /* save_from: the first payload word */
_Static_assert(sizeof(FP_Step) == 0x120, "the code steps by this");
_Static_assert(FP_STEPS + FP_MAX_STEPS * sizeof(FP_Step) <= FP_PARCELS, "the steps fit");

/* clang -target arm64, from:
 *
 *   x21 = slots; x1 = "sm:"; svc #0x1F; if (w0) goto bad; slots[SM] = w1
 *   x1 = transfer memory, x2 = 0x1000, x3 = 0; svc #0x15
 *   if (w0) goto bad; slots[MEMORY] = w1
 *   x22 = tpidrro_el0; x19 = steps; w20 = step count
 *   do {
 *     x24 = &slots[step->session]
 *     if (step->kind is not FP_SEND) { its SVC or loop; if (it failed) goto bad; continue }
 *     copy 0x100 bytes from x19 + 0x20 to x22
 *     *(u32 *)(x22 + step->patch_offset) = slots[step->patch]
 *     w0 = *x24; svc #0x21; if (w0) goto bad
 *     x9 = "SFCO" in the reply, at a multiple of 16 below 0x80; if (none) goto bad
 *     if (*(u32 *)(x9 + 8) != step->expected_result) goto bad
 *     slots[step->save] = step->save_from ? *(u32 *)(x9 + step->save_from) : *(u32 *)(x22 + 12)
 *     x19 += 0x120
 *   } while (--w20)
 *   SleepThread(100 ms); ExitThread()
 * bad: brk #0
 */
static const uint32_t k_frame_program_code[] = {
    0xD2800015u, 0xF2A10035u, 0xD2801001u, 0xF2A10021u, 0xD40003E1u, 0x35000AC0u, 0xB90002A1u,
    0xD2900001u, 0xF2A10021u, 0xD2820002u, 0xD2800003u, 0xD40002A1u, 0x350009E0u, 0xB90006A1u,
    0xD53BD076u, 0xD2820013u, 0xF2A10033u, 0xB94086B4u, 0xB9400268u, 0x8B080AB8u, 0xB9401268u,
    0x7100051Fu, 0x54000600u, 0x7100091Fu, 0x54000680u, 0x71000D1Fu, 0x54000760u, 0xD2800009u,
    0x9100826Au, 0xF869694Bu, 0xF8296ACBu, 0x91002129u, 0xF104013Fu, 0x54FFFF81u, 0xB9400A68u,
    0xB8687AA9u, 0xB9400E6Au, 0xB82A6AC9u, 0xB9400300u, 0xD4000421u, 0x35000660u, 0x5288CA6Bu,
    0x72A9E86Bu, 0xD2800009u, 0x91004129u, 0xF102013Fu, 0x540005A0u, 0xB8696AC8u, 0x6B0B011Fu,
    0x54FFFF61u, 0x8B160129u, 0xB9400928u, 0xB9401A6Au, 0x6B0A011Fu, 0x540004A1u, 0xB940166Au,
    0x8B0A0129u, 0x910032CBu, 0x7100015Fu, 0x9A890169u, 0xB9400129u, 0xB9400668u, 0xB8287AA9u,
    0x91048273u, 0x71000694u, 0x54FFFA21u, 0xD29C2000u, 0xF2A0BEA0u, 0xD4000161u, 0xD4000141u,
    0xB9400300u, 0xA9420A61u, 0x52800023u, 0xD4000261u, 0x35000220u, 0x17FFFFF4u, 0xA9420A61u,
    0xF9401A63u, 0x38401424u, 0x38401445u, 0x6B05009Fu, 0x54000141u, 0xF1000463u, 0x54FFFF61u,
    0x17FFFFEBu, 0xAA1803E1u, 0x52800022u, 0x92800003u, 0xD4000301u, 0x35000040u, 0x17FFFFE5u,
    0xD4200000u,
};

typedef struct FP_Builder {
  uint8_t data[FP_DATA_BYTES];
  uint32_t steps, parcels, ioctls, files;
} FP_Builder;

static inline FP_Step *fp_send(FP_Builder *b, FP_Slot session, FP_Slot save, const Message *m) {
  CHECK(b->steps < FP_MAX_STEPS);
  FP_Step *step = (FP_Step *)(void *)(b->data + FP_STEPS) + b->steps++;
  *step = (FP_Step){.session = session, .save = save, .patch_offset = FP_NO_PATCH};
  if (m) build_message(m, step->message);
  return step;
}

static inline void fp_get_service(FP_Builder *b, const char *name, FP_Slot save) {
  uint8_t padded[8] = {0};
  memcpy(padded, name, strlen(name));
  (void)fp_send(b, FP_SM, save, &(Message){.command = 1, .data = padded, .data_size = 8});
}

static inline void fp_ioctl(FP_Builder *b, uint32_t file, uint32_t request, const void *arg) {
  const uint32_t size = request >> 16 & 0x3FFFu;
  const uint32_t offset = FP_IOCTLS + 0x40u * b->ioctls++;
  CHECK(size <= 0x40 && offset + size <= FP_DATA_BYTES);
  memcpy(b->data + offset, arg, size);
  const uint32_t words[2] = {file, request};
  const Buffer buffer = {FP_DATA_GVA + offset, size};
  (void)fp_send(b, FP_NVDRV, FP_DISCARD,
                &(Message){.command = 1, .data = words, .data_size = 8, .in_count = 1,
                           .out_count = 1, .in = {buffer}, .out = {buffer}});
}

/* A transaction with binder 1, its parcel at `offset`. */
static inline void fp_transact_at(FP_Builder *b, uint32_t offset, uint32_t code,
                                  Test_Parcel *parcel) {
  seal_parcel(parcel);
  memcpy(b->data + offset, parcel->bytes, PARCEL_BYTES);
  const uint32_t words[3] = {1, code, 0};
  (void)fp_send(b, FP_BINDER, FP_DISCARD,
                &(Message){.command = 3, .data = words, .data_size = 12, .in_count = 1,
                           .out_count = 1, .in = {{FP_DATA_GVA + offset, PARCEL_BYTES}},
                           .out = {{FP_DATA_GVA + FP_REPLY, PARCEL_BYTES}}});
}

static inline void fp_transact(FP_Builder *b, uint32_t code, Test_Parcel *parcel) {
  const uint32_t offset = FP_PARCELS + PARCEL_BYTES * b->parcels++;
  CHECK(offset + PARCEL_BYTES <= FP_PATH);
  fp_transact_at(b, offset, code, parcel);
}

/* The n-th call opens file n. */
static inline void fp_open_file(FP_Builder *b, const char *path) {
  const uint32_t offset = FP_PATH + 0x20u * b->files++;
  const uint32_t size = (uint32_t)strlen(path);
  CHECK(size <= 0x20 && offset + size <= FP_WINDOW);
  memcpy(b->data + offset, path, size);
  (void)fp_send(b, FP_NVDRV, FP_DISCARD,
                &(Message){.command = 0, .plain_in = 1, .in_count = 1,
                           .in = {{FP_DATA_GVA + offset, size}}});
}

/* An nvmap object, through file 1; the n-th call makes handle n. */
static inline void fp_create_object(FP_Builder *b, uint32_t handle, uint32_t data_offset,
                                    uint32_t size) {
  const uint32_t create[2] = {size, 0};
  fp_ioctl(b, 1, 0xC0080101u, create);
  const uint32_t alloc[8] = {handle, 0, 0, 0x1000, 0, 0, FP_DATA_GVA + data_offset, 0};
  fp_ioctl(b, 1, 0xC0200104u, alloc);
}

static inline void fp_open_driver(FP_Builder *b) {
  fp_get_service(b, "nvdrv", FP_NVDRV);
  const uint32_t size = 0x1000;
  FP_Step *initialize = fp_send(b, FP_NVDRV, FP_DISCARD,
                                &(Message){.command = 3, .data = &size, .data_size = 4,
                                           .handle_count = 2, .handles = {0xFFFF8001u, 0}});
  initialize->patch = FP_MEMORY;
  initialize->patch_offset = 16; /* two header words, the handle word, one handle */
  fp_open_file(b, "/dev/nvmap");
  fp_create_object(b, 1, FP_PIXELS, FRAME_PROGRAM_OBJECT_BYTES);
}

static inline void fp_open_display(FP_Builder *b) {
  fp_get_service(b, "vi:u", FP_ROOT);
  const uint32_t policy = 0;
  (void)fp_send(b, FP_ROOT, FP_DISPLAY, &(Message){.data = &policy, .data_size = 4});
  (void)fp_send(b, FP_DISPLAY, FP_BINDER, &(Message){.command = 100});
}

static inline void fp_open_stray_layer(FP_Builder *b) {
  const uint64_t layer[2] = {0, 1};
  (void)fp_send(b, FP_DISPLAY, FP_DISCARD,
                &(Message){.command = 2030, .data = layer, .data_size = 16, .out_count = 1,
                           .out = {{FP_DATA_GVA + FP_WINDOW, 0x100}}});
}

static inline Surface fp_surface(void) {
  return (Surface){.nvmap_id = 1, .width = FRAME_PROGRAM_WIDTH, .height = FRAME_PROGRAM_HEIGHT,
                   .format = 1, .layout = 3, .pitch = FRAME_PROGRAM_WIDTH * 4,
                   .block_height_log2 = 1};
}

/* What object 1 holds as one frame through binder 1, once syncpoint 1 has
 * reached `threshold` (0: at once). */
static inline void fp_present(FP_Builder *b, uint32_t threshold) {
  Test_Parcel p = new_parcel();
  const uint32_t connect[3] = {0, 2, 0};
  add_bytes(&p, connect, sizeof connect);
  fp_transact(b, BQ_CONNECT, &p);

  const Surface surface = fp_surface();
  uint32_t words[GRAPHIC_BUFFER_WORDS];
  build_graphic_buffer(&surface, words);
  p = new_parcel();
  add_u32(&p, 0);
  add_u32(&p, 1);
  add_object(&p, words, sizeof words);
  fp_transact(b, BQ_SET_PREALLOCATED_BUFFER, &p);

  p = new_parcel();
  const uint32_t dequeue[5] = {0, surface.width, surface.height, 1, 0xB00};
  add_bytes(&p, dequeue, sizeof dequeue);
  fp_transact(b, BQ_DEQUEUE_BUFFER, &p);
  p = new_parcel();
  add_u32(&p, 0);
  fp_transact(b, BQ_REQUEST_BUFFER, &p);
  p = new_parcel();
  const Bq_Input input = {.swap_interval = 1, .fence_count = threshold != 0,
                          .fences = {threshold != 0, threshold}};
  add_u32(&p, 0);
  add_object(&p, &input, sizeof input);
  fp_transact(b, BQ_QUEUE_BUFFER, &p);
}

static inline void fp_show_frame(FP_Builder *b) {
  const Surface surface = fp_surface();
  for (uint32_t y = 0; y < FRAME_PROGRAM_HEIGHT; y++) {
    for (uint32_t x = 0; x < FRAME_PROGRAM_WIDTH; x++) {
      const uint8_t pixel[4] = {(uint8_t)(4 * x), (uint8_t)(8 * y), 128, 0};
      memcpy(b->data + FP_PIXELS + tiled_offset(&surface, 4 * x, y), pixel, 4);
    }
  }
  fp_present(b, 0);
}

static inline void fp_begin(FP_Builder *b) {
  memset(b, 0, sizeof *b);
  memcpy(b->data + FP_PORT_NAME, "sm:", 4);
}

static inline void fp_finish_with_code(FP_Builder *b, const uint32_t *code, size_t code_size,
                                       const void *romfs, size_t romfs_size, Fixture_Buffer *out) {
  static const uint8_t k_padding[FP_RODATA_BYTES];
  memcpy(b->data + FP_STEP_COUNT, &b->steps, 4);
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof params);
  params.text = code;
  params.text_size = code_size;
  params.rodata = k_padding;
  params.rodata_size = sizeof k_padding;
  params.data = b->data;
  params.data_size = sizeof b->data;
  params.append_assets = romfs != NULL;
  params.romfs = romfs;
  params.romfs_size = romfs_size;
  fixture_build_nro(&params, out);
}

/* The NRO. Free it with fixture_buffer_free. */
static inline void fp_finish(FP_Builder *b, const void *romfs, size_t romfs_size,
                             Fixture_Buffer *out) {
  fp_finish_with_code(b, k_frame_program_code, sizeof k_frame_program_code, romfs, romfs_size, out);
}

static inline void build_frame_program(Fixture_Buffer *out) {
  static FP_Builder b;
  fp_begin(&b);
  fp_open_driver(&b);
  fp_open_display(&b);
  fp_open_stray_layer(&b);
  fp_show_frame(&b);
  fp_finish(&b, NULL, 0, out);
}

#endif /* VOLAND_TESTS_FRAME_PROGRAM_H */
