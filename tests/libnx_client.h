/**
 * A libnx program's side of IPC, for service tests that go through the SVC
 * path: requests are built as bytes in the thread's TLS block the way
 * libnx builds them (serviceDispatch, sf/cmif.h), with literal offsets
 * rather than ipc.h's constants, and answers are read back from guest
 * memory. One emulator per test binary. Include after check.h.
 */
#ifndef VOLAND_TESTS_LIBNX_CLIENT_H
#define VOLAND_TESTS_LIBNX_CLIENT_H

#include "emulator.h"
#include "ipc_fixtures.h"
#include "loader_fixtures.h"

#include <string.h>

#define SVC_CLOSE_HANDLE 0x16u
#define SVC_CONNECT_TO_NAMED_PORT 0x1Fu
#define SVC_SEND_SYNC_REQUEST 0x21u

#define FILL 0xAAu

static Emulator emu;
static Guest_Thread *g_thread; /* the caller of every SVC */
static uint64_t g_scratch;     /* the main thread's stack, used for guest buffers */

#define NAME_GVA (g_scratch + 0xA000u) /* get_service's */

static inline CPU_Register_File *regs(void) {
  return emu.cpu_backend->get_register_file(g_thread->cpu_state);
}

static inline uint32_t svc(uint32_t id) {
  emu.scheduler.current = g_thread;
  hle_on_svc(g_thread->cpu_state, id, &emu.hle);
  emu.scheduler.current = NULL;
  return (uint32_t)regs()->x[0];
}

static inline void write_guest(uint64_t gva, const void *data, uint64_t size) {
  CHECK_OK(vmm_write_block(emu.vmm, gva, data, size));
}
static inline void read_guest(uint64_t gva, void *out, uint64_t size) {
  CHECK_OK(vmm_read_block(emu.vmm, gva, out, size));
}

/* What `source` reads must stay as it is until the program is unloaded. */
static inline void load_source(const Byte_Source *source) {
  CHECK_OK(emulator_load_program(&emu, source, 0));
  g_thread = &emu.main_thread;
  g_scratch = emu.process.main_thread_stack.base;
}

static inline void load_program(void) {
  static uint8_t text[0x1000];
  for (size_t i = 0; i < sizeof(text); i += 4) memcpy(text + i, "\x00\x00\x00\x14", 4); /* b . */
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof(params));
  params.text = text;
  params.text_size = sizeof(text);
  static Fixture_Buffer image; /* the emulator reads it until unload */
  fixture_buffer_free(&image);
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  load_source(&source);
}

typedef struct Buffer {
  uint64_t gva;
  uint64_t size;
} Buffer;

typedef struct Message {
  uint32_t command;
  const void *data;
  uint32_t data_size;
  uint32_t handle_count;
  uint32_t handles[2];
  bool send_pid;
  uint32_t plain_in; /* leading in buffers with no pointer twin (Open's path) */
  uint32_t in_count, out_count;
  Buffer in[2], out[2];
  bool no_slack;    /* declare no more data than there is, unlike libnx */
  bool as_pointers; /* auto buffers go through X/C instead of A/B */
  bool in_statics;  /* the in buffers are pointers and have no A twin */
} Message;

static inline void put32(uint8_t *buf, uint32_t *offset, uint32_t value) {
  memcpy(buf + *offset, &value, 4);
  *offset += 4;
}

static inline void put_map_descriptor(uint8_t *buf, uint32_t *offset, Buffer b) {
  put32(buf, offset, (uint32_t)b.size);
  put32(buf, offset, (uint32_t)b.gva);
  put32(buf, offset, (uint32_t)((b.gva >> 36) & 0x7u) << 2 | (uint32_t)((b.size >> 32) & 0xFu) << 24 |
                         (uint32_t)((b.gva >> 32) & 0xFu) << 28);
}

/* The request's bytes, as they go into the TLS block. */
static inline void build_message(const Message *m, uint8_t buf[FIXTURE_IPC_BUFFER_BYTES]) {
  const Buffer none = {0, 0};
  memset(buf, FILL, FIXTURE_IPC_BUFFER_BYTES);
  const uint32_t statics = m->in_count - m->plain_in;
  const bool special = m->handle_count > 0 || m->send_pid;
  uint32_t offset = 0;
  /* 16 of alignment slack, the 16-byte header, the payload, a u16 size per
   * out pointer. */
  const uint32_t words =
      m->no_slack ? (8u + 16u + m->data_size) / 4u /* the header is at 8, its data at 16 */
                  : (16u + 16u + m->data_size + 2u * m->out_count + 3u) / 4u;
  const uint32_t in_maps = m->in_statics ? 0 : m->in_count;
  put32(buf, &offset, 4u | statics << 16 | in_maps << 20 | m->out_count << 24);
  put32(buf, &offset, words | (m->out_count ? 2u + m->out_count : 0u) << 10 |
                          (special ? 0x80000000u : 0u));
  if (special) {
    put32(buf, &offset, (m->send_pid ? 1u : 0u) | m->handle_count << 1);
    if (m->send_pid) offset += 8;
    for (uint32_t i = 0; i < m->handle_count; i++) put32(buf, &offset, m->handles[i]);
  }
  for (uint32_t i = m->plain_in; i < m->in_count; i++) {
    const Buffer b = m->as_pointers || m->in_statics ? m->in[i] : none;
    put32(buf, &offset, (uint32_t)((b.gva >> 36) & 0x3Fu) << 6 |
                            (uint32_t)((b.gva >> 32) & 0xFu) << 12 | (uint32_t)b.size << 16);
    put32(buf, &offset, (uint32_t)b.gva);
  }
  for (uint32_t i = 0; i < in_maps; i++) {
    put_map_descriptor(buf, &offset, m->as_pointers && i >= m->plain_in ? none : m->in[i]);
  }
  for (uint32_t i = 0; i < m->out_count; i++) {
    put_map_descriptor(buf, &offset, m->as_pointers ? none : m->out[i]);
  }
  const uint32_t data_start = offset;
  offset = (offset + 15u) & ~15u;
  put32(buf, &offset, 0x49434653u); /* "SFCI" */
  put32(buf, &offset, 0);
  put32(buf, &offset, m->command);
  put32(buf, &offset, 0);
  if (m->data_size) memcpy(buf + offset, m->data, m->data_size);
  offset = data_start + words * 4u;
  for (uint32_t i = 0; i < m->out_count; i++) {
    const Buffer b = m->as_pointers ? m->out[i] : none;
    put32(buf, &offset, (uint32_t)b.gva);
    put32(buf, &offset, (uint32_t)((b.gva >> 32) & 0xFFFFu) | (uint32_t)b.size << 16);
  }
  CHECK(offset <= FIXTURE_IPC_BUFFER_BYTES);
}

/* Returns SendSyncRequest's own result; *view is the response if it is 0. */
static inline uint32_t send_message(uint32_t session, const Message *m, Fixture_Libnx_Response *view,
                                    uint8_t tls[FIXTURE_IPC_BUFFER_BYTES]) {
  uint8_t buf[FIXTURE_IPC_BUFFER_BYTES];
  build_message(m, buf);
  write_guest(g_thread->tls_gva, buf, sizeof(buf));
  regs()->x[0] = session;
  const uint32_t result = svc(SVC_SEND_SYNC_REQUEST);
  if (result != 0) return result;
  read_guest(g_thread->tls_gva, tls, FIXTURE_IPC_BUFFER_BYTES);
  CHECK(fixture_libnx_read_response(tls, view));
  return 0;
}

static inline uint32_t close_handle(uint32_t handle) {
  regs()->x[0] = handle;
  return svc(SVC_CLOSE_HANDLE);
}

/* smGetService: its Result; the session goes to *out. */
static inline uint32_t find_service(const char *name, uint32_t *out) {
  write_guest(NAME_GVA, "sm:", 4);
  regs()->x[1] = NAME_GVA;
  CHECK(svc(SVC_CONNECT_TO_NAMED_PORT) == 0);
  const uint32_t sm = (uint32_t)regs()->x[1];
  uint8_t padded[8] = {0};
  memcpy(padded, name, strlen(name));
  const Message m = {.command = 1, .data = padded, .data_size = 8};
  Fixture_Libnx_Response view;
  uint8_t tls[FIXTURE_IPC_BUFFER_BYTES];
  CHECK(send_message(sm, &m, &view, tls) == 0);
  CHECK(close_handle(sm) == 0);
  CHECK(view.num_move_handles == (view.result == 0 ? 1u : 0u));
  if (view.result == 0) *out = view.move_handles[0];
  return view.result;
}

static inline uint32_t get_service(const char *name) {
  uint32_t session = 0;
  CHECK(find_service(name, &session) == 0);
  return session;
}

#endif /* VOLAND_TESTS_LIBNX_CLIENT_H */
