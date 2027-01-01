/**
 * A program that starts the way libnx's crt does, on frame_program.h's
 * loop: sm:, set:sys, applet, hid, time and fsp-srv, then its RomFS, its
 * controllers, one frame in a layer of the applet's, and exit. Any Result
 * other than the expected one, or memory that does not hold what it should,
 * stops it at a breakpoint. Include after check.h.
 */
#ifndef VOLAND_TESTS_STARTUP_PROGRAM_H
#define VOLAND_TESTS_STARTUP_PROGRAM_H

#include "frame_program.h"

/* Free address space of a homebrew program that has no ASLR seed. */
#define SP_HID_GVA 0x1190000000ull
#define SP_TIME_GVA 0x1190100000ull
#define SP_READ_BYTES 0x1800u /* into two pages */
#define SP_CUR_PROCESS 0xFFFF8001u
#define SP_PATH_BYTES 0x301u

enum {
  SP_SET_SYS = FP_FIRST_FREE_SLOT,
  SP_APPLET,
  SP_PROXY, /* domain objects of appletOE */
  SP_STATE,
  SP_SELF,
  SP_EVENT,
  SP_LAYER,
  SP_HID,
  SP_HID_RESOURCE,
  SP_HID_MEMORY,
  SP_TIME,
  SP_CLOCK,
  SP_TIME_MEMORY,
  SP_FSP,
  SP_FSP_CLONE,
  SP_STORAGE,
  SP_SD_CARD,
  SP_FILE,
};

/* ConvertCurrentObjectToDomain (0), CloneCurrentObject (2). */
static inline void sp_control(FP_Builder *b, uint32_t session, uint32_t command, uint32_t save) {
  FP_Step *step = fp_send(b, session, save, NULL);
  uint32_t offset = 0;
  put32(step->message, &offset, 5u);
  put32(step->message, &offset, 8u);
  offset = 16;
  put32(step->message, &offset, 0x49434653u);
  put32(step->message, &offset, 0);
  put32(step->message, &offset, command);
  if (command == 0) step->save_from = FP_REPLY_DATA;
}

/* A request to the object whose id is in slot `object`. */
static inline FP_Step *sp_domain(FP_Builder *b, uint32_t session, uint32_t object, uint32_t save,
                                 uint32_t command, const void *data, uint32_t size, bool process) {
  FP_Step *step = fp_send(b, session, save, NULL);
  uint8_t *buf = step->message;
  uint32_t offset = 0;
  put32(buf, &offset, 4u);
  put32(buf, &offset, (16u + 16u + 16u + size + 3u) / 4u | (process ? 0x80000000u : 0u));
  if (process) {
    put32(buf, &offset, 1u | 1u << 1);
    offset += 8;
    put32(buf, &offset, SP_CUR_PROCESS);
  }
  offset = (offset + 15u) & ~15u;
  put32(buf, &offset, 1u | (16u + size) << 16);
  step->patch = object;
  step->patch_offset = offset;
  offset += 12;
  put32(buf, &offset, 0x49434653u);
  put32(buf, &offset, 0);
  put32(buf, &offset, command);
  put32(buf, &offset, 0);
  if (size) memcpy(buf + offset, data, size);
  return step;
}

static inline void sp_map(FP_Builder *b, uint32_t handle, uint64_t gva, uint64_t size) {
  const uint64_t arguments[2] = {gva, size};
  FP_Step *step = fp_send(b, handle, FP_DISCARD, NULL);
  step->kind = FP_MAP;
  memcpy(step->message, arguments, sizeof arguments);
}

/* The memory at `gva` must hold `data`. */
static inline void sp_expect(FP_Builder *b, uint32_t *used, uint64_t gva, const void *data,
                             uint32_t size) {
  CHECK(FP_EXPECTED + *used + size <= FP_READ);
  memcpy(b->data + FP_EXPECTED + *used, data, size);
  const uint64_t arguments[3] = {gva, FP_DATA_GVA + FP_EXPECTED + *used, size};
  *used += size;
  FP_Step *step = fp_send(b, FP_DISCARD, FP_DISCARD, NULL);
  step->kind = FP_COMPARE;
  memcpy(step->message, arguments, sizeof arguments);
}

static inline void sp_start_applet(FP_Builder *b) {
  const uint64_t reserved = 0;
  fp_get_service(b, "appletOE", SP_APPLET);
  sp_control(b, SP_APPLET, 0, FP_DISCARD);
  /* The converted session is object 1. */
  FP_Step *open = sp_domain(b, SP_APPLET, FP_DISCARD, SP_PROXY, 0, &reserved, 8, true);
  const uint32_t root = 1;
  memcpy(open->message + open->patch_offset, &root, 4);
  open->patch_offset = FP_NO_PATCH;
  open->save_from = FP_REPLY_DATA;
  sp_domain(b, SP_APPLET, SP_PROXY, SP_STATE, 0, NULL, 0, false)->save_from = FP_REPLY_DATA;
  sp_domain(b, SP_APPLET, SP_PROXY, SP_SELF, 1, NULL, 0, false)->save_from = FP_REPLY_DATA;
  /* The message event, then the "focus changed" message (15). */
  (void)sp_domain(b, SP_APPLET, SP_STATE, SP_EVENT, 0, NULL, 0, false);
  fp_send(b, SP_EVENT, FP_DISCARD, NULL)->kind = FP_WAIT;
  (void)sp_domain(b, SP_APPLET, SP_STATE, FP_DISCARD, 1, NULL, 0, false);
}

static inline void sp_start_hid(FP_Builder *b, uint32_t *expected) {
  const uint64_t user = 0;
  fp_get_service(b, "hid", SP_HID);
  (void)fp_send(b, SP_HID, SP_HID_RESOURCE,
                &(Message){.command = 0, .data = &user, .data_size = 8, .send_pid = true});
  (void)fp_send(b, SP_HID_RESOURCE, SP_HID_MEMORY, &(Message){.command = 0});
  sp_map(b, SP_HID_MEMORY, SP_HID_GVA, 0x40000);
  const uint64_t ring = 17; /* player 1's full-key states */
  sp_expect(b, expected, SP_HID_GVA + 0x9A00 + 0x28 + 8, &ring, 8);
}

static inline void sp_start_time(FP_Builder *b) {
  fp_get_service(b, "time:u", SP_TIME);
  for (uint32_t i = 0; i < 5; i++) {
    (void)fp_send(b, SP_TIME, SP_CLOCK, &(Message){.command = i});
  }
  (void)fp_send(b, SP_TIME, SP_TIME_MEMORY, &(Message){.command = 20});
  sp_map(b, SP_TIME_MEMORY, SP_TIME_GVA, 0x1000);
}

static inline void sp_start_files(FP_Builder *b, uint32_t *expected, const uint8_t *romfs,
                                  size_t romfs_size) {
  const uint64_t placeholder = 0;
  fp_get_service(b, "fsp-srv", SP_FSP);
  (void)fp_send(b, SP_FSP, FP_DISCARD,
                &(Message){.command = 1, .data = &placeholder, .data_size = 8, .send_pid = true});
  sp_control(b, SP_FSP, 2, SP_FSP_CLONE);
  /* fsdevMountSdmc, then a directory and a file in it, as programs keep settings. */
  (void)fp_send(b, SP_FSP_CLONE, SP_SD_CARD, &(Message){.command = 18});
  const Buffer directory = {FP_DATA_GVA + FP_READ + SP_READ_BYTES, SP_PATH_BYTES};
  const Buffer file = {directory.gva + 0x400, SP_PATH_BYTES};
  memcpy(b->data + FP_READ + SP_READ_BYTES, "/config", sizeof "/config");
  memcpy(b->data + FP_READ + SP_READ_BYTES + 0x400, "/config/a.txt", sizeof "/config/a.txt");
  (void)fp_send(b, SP_SD_CARD, FP_DISCARD,
                &(Message){.command = 2, .in_count = 1, .in = {directory}, .in_statics = true});
  const uint64_t create[2] = {0, 0};
  (void)fp_send(b, SP_SD_CARD, FP_DISCARD,
                &(Message){.command = 0, .data = create, .data_size = 16, .in_count = 1,
                           .in = {file}, .in_statics = true});
  const uint32_t write_append = 6;
  (void)fp_send(b, SP_SD_CARD, SP_FILE,
                &(Message){.command = 8, .data = &write_append, .data_size = 4, .in_count = 1,
                           .in = {file}, .in_statics = true});
  const uint64_t write[3] = {0, 0, 13}; /* its own name */
  (void)fp_send(b, SP_FILE, FP_DISCARD,
                &(Message){.command = 1, .data = write, .data_size = 24, .plain_in = 1,
                           .in_count = 1, .in = {{file.gva, 13}}});
  (void)fp_send(b, SP_FSP_CLONE, SP_STORAGE, &(Message){.command = 200});
  CHECK(romfs_size >= SP_READ_BYTES);
  const uint64_t offset = romfs_size - SP_READ_BYTES;
  const uint64_t range[2] = {offset, SP_READ_BYTES};
  const Buffer out = {FP_DATA_GVA + FP_READ, SP_READ_BYTES};
  (void)fp_send(b, SP_STORAGE, FP_DISCARD,
                &(Message){.command = 0, .data = range, .data_size = 16, .out_count = 1, .out = {out}});
  sp_expect(b, expected, out.gva, romfs + offset, 0x80);
  sp_expect(b, expected, out.gva + SP_READ_BYTES - 0x80, romfs + romfs_size - 0x80, 0x80);
}

/* padConfigureInput(1, standard styles); no controller is connected. */
static inline void sp_configure_input(FP_Builder *b) {
  const uint32_t revision[4] = {5, 0, 0, 0};
  const uint32_t styles[4] = {0x1F, 0, 0, 0};
  const uint32_t ids[2] = {0, 0x20};
  const uint64_t user = 0;
  (void)fp_send(b, SP_HID, FP_DISCARD, &(Message){.command = 109, .data = revision, .data_size = 16});
  memcpy(b->data + FP_REPLY, ids, sizeof ids);
  (void)fp_send(b, SP_HID, FP_DISCARD,
                &(Message){.command = 102, .data = &user, .data_size = 8, .in_count = 1,
                           .in = {{FP_DATA_GVA + FP_REPLY, sizeof ids}}, .in_statics = true});
  (void)fp_send(b, SP_HID, FP_DISCARD, &(Message){.command = 100, .data = styles, .data_size = 16});
}

/* viCreateLayer for an application: the applet makes the layer. */
static inline void sp_open_managed_layer(FP_Builder *b) {
  sp_domain(b, SP_APPLET, SP_SELF, SP_LAYER, 40, NULL, 0, false)->save_from = FP_REPLY_DATA;
  struct {
    char display[0x40];
    uint64_t layer, user;
  } in = {.display = "Default", .layer = 0xAB12CD34u, .user = 0};
  FP_Step *open = fp_send(b, FP_DISPLAY, FP_DISCARD,
                          &(Message){.command = 2020, .data = &in, .data_size = sizeof in,
                                     .send_pid = true, .out_count = 1,
                                     .out = {{FP_DATA_GVA + FP_WINDOW, 0x100}}});
  const uint32_t marker = 0xAB12CD34u;
  uint32_t at = 0;
  while (memcmp(open->message + at, &marker, 4) != 0) {
    at += 4;
    CHECK(at < FIXTURE_IPC_BUFFER_BYTES);
  }
  open->patch = SP_LAYER;
  open->patch_offset = at;
  const uint32_t none = 0;
  memcpy(open->message + at + 4, &none, 4);
}

/* The NRO with `romfs` in it. Free it with fixture_buffer_free. */
static inline void build_startup_program(const uint8_t *romfs, size_t romfs_size, Fixture_Buffer *out) {
  static FP_Builder b;
  uint32_t expected = 0;
  fp_begin(&b);
  const uint64_t reserved = 0; /* smInitialize: RegisterClient */
  (void)fp_send(&b, FP_SM, FP_DISCARD,
                &(Message){.command = 0, .data = &reserved, .data_size = 8, .send_pid = true});
  fp_get_service(&b, "set:sys", SP_SET_SYS);
  (void)fp_send(&b, SP_SET_SYS, FP_DISCARD,
                &(Message){.command = 3, .out_count = 1, .as_pointers = true,
                           .out = {{FP_DATA_GVA + FP_READ, 0x100}}});
  static const uint8_t k_version[3] = {18, 1, 0};
  sp_expect(&b, &expected, FP_DATA_GVA + FP_READ, k_version, 3);
  sp_start_applet(&b);
  sp_start_hid(&b, &expected);
  sp_start_time(&b);
  sp_start_files(&b, &expected, romfs, romfs_size);
  sp_configure_input(&b);
  fp_open_driver(&b);
  fp_open_display(&b);
  sp_open_managed_layer(&b);
  fp_show_frame(&b);
  fp_finish(&b, romfs, romfs_size, out);
}

#endif /* VOLAND_TESTS_STARTUP_PROGRAM_H */
