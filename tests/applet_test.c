/**
 * core/hle/services/applet SVC-path test: libnx's applet startup over a
 * domain, then every interface through plain sessions.
 */
#define CHECK_NAME "applet_test"
#include "check.h"

#include "hle/kernel/svc_sync.h"
#include "vi_client.h"

#define SVC_CREATE_THREAD 0x08u
#define SVC_START_THREAD 0x09u

#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u
#define NO_MESSAGES 0x680u
#define VI_FAILED 0x272u
#define CUR_PROCESS 0xFFFF8001u

#define MESSAGE_EXIT 4u
#define MESSAGE_FOCUS 15u

/* ------------------------------------------------------------------ */
/* A domain client (libnx cmif.h with a domain's object id).            */
/* ------------------------------------------------------------------ */

typedef struct Domain_Reply {
  Fixture_Libnx_Response view;
  uint32_t words[8]; /* payload, then out object ids */
} Domain_Reply;

static uint32_t domain_request(uint32_t session, uint32_t object, uint32_t command,
                               const void *data, uint32_t size, bool pid_and_process,
                               Domain_Reply *reply) {
  uint8_t buf[FIXTURE_IPC_BUFFER_BYTES];
  memset(buf, FILL, sizeof buf);
  const uint32_t words = (16u + 16u + 16u + size + 3u) / 4u;
  uint32_t offset = 0;
  put32(buf, &offset, 4u);
  put32(buf, &offset, words | (pid_and_process ? 0x80000000u : 0u));
  if (pid_and_process) {
    put32(buf, &offset, 1u | 1u << 1); /* pid, one copy handle */
    offset += 8;
    put32(buf, &offset, CUR_PROCESS);
  }
  offset = (offset + 15u) & ~15u;
  put32(buf, &offset, 1u | (16u + size) << 16); /* SendMessage */
  put32(buf, &offset, object);
  put32(buf, &offset, 0);
  put32(buf, &offset, 0);
  put32(buf, &offset, 0x49434653u);
  put32(buf, &offset, 0);
  put32(buf, &offset, command);
  put32(buf, &offset, 0);
  if (size) memcpy(buf + offset, data, size);
  write_guest(g_thread->tls_gva, buf, sizeof buf);
  regs()->x[0] = session;
  CHECK(svc(SVC_SEND_SYNC_REQUEST) == 0);
  read_guest(g_thread->tls_gva, buf, sizeof buf);
  CHECK(fixture_libnx_read(buf, true, &reply->view));
  memcpy(reply->words, buf + reply->view.data_offset, sizeof reply->words);
  return reply->view.result;
}

/* ConvertCurrentObjectToDomain. */
static uint32_t convert_to_domain(uint32_t session) {
  uint8_t buf[FIXTURE_IPC_BUFFER_BYTES];
  memset(buf, FILL, sizeof buf);
  uint32_t offset = 0;
  put32(buf, &offset, 5u); /* Control */
  put32(buf, &offset, 8u);
  offset = 16;
  put32(buf, &offset, 0x49434653u);
  put32(buf, &offset, 0);
  put32(buf, &offset, 0);
  put32(buf, &offset, 0);
  write_guest(g_thread->tls_gva, buf, sizeof buf);
  regs()->x[0] = session;
  CHECK(svc(SVC_SEND_SYNC_REQUEST) == 0);
  read_guest(g_thread->tls_gva, buf, sizeof buf);
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read(buf, false, &view) && view.result == 0);
  return fixture_read_u32(buf, view.data_offset);
}

/* ------------------------------------------------------------------ */
/* Plain sessions.                                                      */
/* ------------------------------------------------------------------ */

static uint32_t g_proxy, g_state, g_self, g_window, g_functions;

static uint32_t open_interface(uint32_t command) {
  uint32_t session = 0;
  CHECK(get_session(g_proxy, command, NULL, 0, &session) == 0);
  return session;
}

static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  const uint32_t root = get_service("appletOE");
  const uint64_t reserved = 0;
  const Message open = {.command = 0, .data = &reserved, .data_size = 8, .send_pid = true,
                        .handle_count = 1, .handles = {CUR_PROCESS}};
  Fixture_Libnx_Response view;
  CHECK(vi_command(root, &open, NULL, 0, &view) == 0 && view.num_move_handles == 1);
  g_proxy = view.move_handles[0];
  CHECK(close_handle(root) == 0);
  g_state = open_interface(0);
  g_self = open_interface(1);
  g_window = open_interface(2);
  g_functions = open_interface(20);
}

/* A command without arguments whose answer is up to two words. */
static uint32_t get(uint32_t session, uint32_t command, uint32_t out[2]) {
  const Message m = {.command = command};
  Fixture_Libnx_Response view;
  out[0] = out[1] = 0x55555555u;
  return vi_command(session, &m, out, 2, &view);
}

static uint32_t receive(void) {
  uint32_t out[2];
  const uint32_t result = get(g_state, 1, out);
  if (result != 0) {
    CHECK(result == NO_MESSAGES);
    return 0;
  }
  return out[0];
}

static bool signaled(uint32_t handle) {
  const uint32_t result = wait_handle(handle, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}

/* ------------------------------------------------------------------ */
/* Tests.                                                               */
/* ------------------------------------------------------------------ */

/* appletInitialize for an application, then what __appInit's callers read. */
static void test_libnx_startup(void) {
  load_program();
  const uint32_t session = get_service("appletOE");
  const uint32_t root = convert_to_domain(session);
  Domain_Reply reply;
  const uint64_t reserved = 0;
  CHECK(domain_request(session, root, 0, &reserved, 8, true, &reply) == 0);
  CHECK(reply.view.num_out_objects == 1 && reply.view.num_move_handles == 0);
  const uint32_t proxy = reply.words[0];

  static const uint32_t k_commands[8] = {0, 1, 2, 3, 4, 1000, 11, 20};
  uint32_t objects[8];
  for (uint32_t i = 0; i < 8; i++) {
    CHECK(domain_request(session, proxy, k_commands[i], NULL, 0, false, &reply) == 0);
    CHECK(reply.view.num_out_objects == 1 && reply.words[0] != 0);
    objects[i] = reply.words[0];
    for (uint32_t j = 0; j < i; j++) CHECK(objects[j] != objects[i]);
  }
  const uint32_t state = objects[0], self = objects[1], window = objects[2], functions = objects[7];

  CHECK(domain_request(session, state, 0, NULL, 0, false, &reply) == 0);
  CHECK(reply.view.num_copy_handles == 1);
  const uint32_t event = reply.view.copy_handles[0];
  CHECK(signaled(event));
  CHECK(domain_request(session, state, 9, NULL, 0, false, &reply) == 0);
  CHECK((reply.words[0] & 0xFF) == 1); /* in focus: libnx does not wait */
  CHECK(domain_request(session, window, 1, NULL, 0, false, &reply) == 0);
  CHECK(reply.words[0] == 0x51 && reply.words[1] == 0); /* the process id */
  CHECK(domain_request(session, window, 10, NULL, 0, false, &reply) == 0);
  CHECK(domain_request(session, functions, 40, NULL, 0, false, &reply) == 0);
  CHECK((reply.words[0] & 0xFF) == 1);
  static const uint8_t k_focus_mode[3] = {1, 1, 0};
  CHECK(domain_request(session, self, 13, k_focus_mode, 3, false, &reply) == 0);
  const uint8_t on = 1;
  CHECK(domain_request(session, self, 16, &on, 1, false, &reply) == 0);
  CHECK(domain_request(session, self, 11, &on, 1, false, &reply) == 0);
  CHECK(domain_request(session, self, 12, &on, 1, false, &reply) == 0);
  CHECK(domain_request(session, state, 5, NULL, 0, false, &reply) == 0);
  CHECK((reply.words[0] & 0xFF) == 0);
  CHECK(domain_request(session, state, 6, NULL, 0, false, &reply) == 0 && reply.words[0] == 0);
  /* appletMainLoop: one message, then none. */
  CHECK(domain_request(session, state, 1, NULL, 0, false, &reply) == 0);
  CHECK(reply.words[0] == MESSAGE_FOCUS && !signaled(event));
  CHECK(domain_request(session, state, 1, NULL, 0, false, &reply) == NO_MESSAGES);
}

static void test_messages(void) {
  restart();
  uint32_t event = 0, again = 0;
  CHECK(get_event(g_state, 0, NULL, 0, &event) == 0 && signaled(event));
  CHECK(signaled(event)); /* waiting does not clear it */
  applet_request_exit(emu.applet);
  applet_request_exit(emu.applet); /* one of each kind */
  CHECK(receive() == MESSAGE_FOCUS && signaled(event));
  CHECK(receive() == MESSAGE_EXIT && !signaled(event));
  CHECK(receive() == 0 && !signaled(event));

  /* An exit request wakes a waiting thread. */
  (void)wait_handle(event, UINT64_MAX);
  CHECK(g_thread->run_state == THREAD_WAITING);
  applet_request_exit(emu.applet);
  CHECK(g_thread->run_state != THREAD_WAITING && g_thread->wait_status == THREAD_WAIT_SIGNALED);
  CHECK(receive() == MESSAGE_EXIT);

  /* Every handle is the same event, with its state of the moment. */
  CHECK(get_event(g_state, 0, NULL, 0, &again) == 0 && again != event && !signaled(again));
  CHECK(close_handle(event) == 0);
  applet_request_exit(emu.applet);
  CHECK(signaled(again));

  /* The next program starts over, whatever this one left. */
  restart();
  CHECK(receive() == MESSAGE_FOCUS && receive() == 0);
  CHECK(get_event(g_state, 0, NULL, 0, &event) == 0 && !signaled(event));
}

static void test_state(void) {
  restart();
  uint32_t out[2];
  CHECK(get(g_state, 5, out) == 0 && (out[0] & 0xFF) == 0); /* handheld */
  CHECK(get(g_state, 6, out) == 0 && out[0] == 0);
  CHECK(get(g_state, 8, out) == 0 && (out[0] & 0xFF) == 0);
  CHECK(get(g_state, 9, out) == 0 && (out[0] & 0xFF) == 1);
  CHECK(get(g_state, 60, out) == 0 && out[0] == 1280 && out[1] == 720);
  uint32_t event = 0;
  CHECK(get_event(g_state, 61, NULL, 0, &event) == 0 && !signaled(event));
  CHECK(get_event(g_self, 91, NULL, 0, &event) == 0 && !signaled(event));
  CHECK(get(g_self, 90, out) == 0 && out[0] == 0 && out[1] == 0);
  CHECK(get(g_window, 1, out) == 0 && out[0] == 0x51 && out[1] == 0);
  CHECK(get(g_functions, 40, out) == 0 && (out[0] & 0xFF) == 1);

  /* Accepted, no effect. */
  static const uint32_t k_self[] = {1, 2, 10, 11, 12, 13, 14, 16, 65};
  const uint32_t argument = 1;
  for (uint32_t i = 0; i < 9; i++) CHECK(vi_simple(g_self, k_self[i], &argument, 4) == 0);
  CHECK(vi_simple(g_state, 66, &argument, 4) == 0 && vi_simple(g_window, 10, NULL, 0) == 0);

  /* Read back. */
  CHECK(get(g_self, 63, out) == 0 && out[0] == 0 && get(g_self, 69, out) == 0 && (out[0] & 0xFF) == 0);
  const uint32_t extension = 2;
  CHECK(vi_simple(g_self, 62, &extension, 4) == 0 && vi_simple(g_self, 68, &argument, 1) == 0);
  CHECK(get(g_self, 63, out) == 0 && out[0] == 2 && get(g_self, 69, out) == 0 && (out[0] & 0xFF) == 1);
  const Message no_data[2] = {{.command = 62, .no_slack = true}, {.command = 68, .no_slack = true}};
  Fixture_Libnx_Response view;
  for (uint32_t i = 0; i < 2; i++) {
    CHECK(vi_command(g_self, &no_data[i], NULL, 0, &view) == CMIF_INVALID_REQUEST);
  }

  /* Unknown commands, and the interfaces that only open. */
  CHECK(vi_simple(g_self, 9999, NULL, 0) == NOT_IMPLEMENTED);
  CHECK(vi_simple(g_proxy, 5, NULL, 0) == NOT_IMPLEMENTED);
  static const uint32_t k_empty[] = {3, 4, 11, 1000};
  for (uint32_t i = 0; i < 4; i++) {
    CHECK(vi_simple(open_interface(k_empty[i]), 0, NULL, 0) == NOT_IMPLEMENTED);
  }
  uint32_t none = 0;
  CHECK(find_service("appletAE", &none) != 0);

  restart();
  CHECK(get(g_self, 63, out) == 0 && out[0] == 0 && get(g_self, 69, out) == 0 && (out[0] & 0xFF) == 0);
}

/* viCreateLayer's path when the applet resource user id is not 0. */
static void test_managed_layers(void) {
  restart();
  vi_initialize();
  uint64_t ids[VI_MAX_LAYERS];
  uint32_t out[2];
  for (uint32_t i = 0; i < VI_MAX_LAYERS; i++) {
    CHECK(get(g_self, 40, out) == 0);
    memcpy(&ids[i], out, sizeof ids[i]);
    CHECK(ids[i] != 0 && (i == 0 || ids[i] != ids[i - 1]));
  }
  CHECK(get(g_self, 40, out) == VI_FAILED);
  struct {
    char display[0x40];
    uint64_t layer, user;
  } in = {.display = "Default", .layer = ids[0], .user = 0x51};
  const Message open = {.command = 2020, .data = &in, .data_size = sizeof in, .send_pid = true,
                        .out_count = 1, .out = {{WINDOW_GVA, 0x100}}};
  uint64_t size = 0;
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_vi, &open, &size, 2, &view) == 0);
  const Layer layer = {.id = ids[0], .binder = window_binder_id(size)};
  CHECK(bq_connect(&layer, 2, NULL) == 0); /* the queue behind it answers */
  restart();
  CHECK(get(g_self, 40, out) == 0); /* the layers went with the program */
}

/* ISelfController Exit, sent by a second thread. */
static void test_exit(void) {
  restart();
  regs()->x[1] = emu.process.entry_point;
  regs()->x[2] = 0;
  regs()->x[3] = g_scratch + 0x9000u;
  regs()->x[4] = 0x2C;
  regs()->x[5] = 0xFFFFFFFEu; /* the process's core */
  CHECK(svc(SVC_CREATE_THREAD) == 0);
  const uint32_t handle = (uint32_t)regs()->x[1];
  regs()->x[0] = handle;
  CHECK(svc(SVC_START_THREAD) == 0);
  Guest_Thread *main_thread = g_thread;
  Guest_Thread *second = NULL;
  for (uint32_t slot = 0; slot < THREAD_POOL_CAPACITY; slot++) {
    Guest_Thread *thread = thread_pool_get(&emu.threads, slot);
    if (thread && thread != main_thread) second = thread;
  }
  CHECK(second != NULL);
  g_thread = second;
  (void)vi_simple(g_self, 0, NULL, 0);
  g_thread = main_thread;
  CHECK(main_thread->run_state == THREAD_DEAD && second->run_state == THREAD_DEAD);
  const Scheduler_Slice slice = emulator_run_slice(&emu, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED && slice.stop_reason == SCHEDULER_STOP_ALL_EXITED);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  test_libnx_startup();
  test_messages();
  test_state();
  test_managed_layers();
  test_exit();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
