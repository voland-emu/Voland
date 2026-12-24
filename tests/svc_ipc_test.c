/**
 * core/hle/kernel/svc_ipc unit test: ConnectToNamedPort, SendSyncRequest,
 * CloseHandle driven through hle_on_svc the way svc_memory_test.c drives
 * the memory SVCs - registers set by hand, state asserted through the
 * CPU backend, vmm, and (white-box, like svc_memory_test's
 * emu.process.heap_size checks) emu.hle.sessions directly.
 *
 * Requests are libnx's own bytes (ipc_fixtures.h) and responses are read
 * back with libnx's reading logic, so neither side reuses ipc.c's
 * understanding of the wire format. Guest-visible Results are asserted
 * against literal values derived from libnx's result.h, not against
 * hle.h's constants.
 */
#define CHECK_NAME "svc_ipc_test"
#include "check.h"

#include "common/arena.h"
#include "emulator.h"
#include "hle/hle.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_ipc.h"
#include "hle/kernel/thread.h"
#include "hle/loader/nca_parse.h"
#include "ipc_fixtures.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define STACK_BYTES 0x80000u
#define PROGRAM_ID 0x0100000000044000ull
#define LOAD_CYCLES 40u /* > IPC_MAX_SESSIONS: catches sessions surviving unload */

/* SVC ids, libnx svc.s. */
#define SVC_CLOSE_HANDLE 0x16u
#define SVC_CONNECT_TO_NAMED_PORT 0x1Fu
#define SVC_SEND_SYNC_REQUEST 0x21u

/* (description << 9) | module, descriptions from libnx result.h. */
#define EXPECT_KERNEL_OUT_OF_SESSIONS 0x0E01u    /* (7 << 9) | 1 */
#define EXPECT_KERNEL_NOT_IMPLEMENTED 0x4201u    /* (33 << 9) | 1 */
#define EXPECT_KERNEL_INVALID_ADDRESS 0xCC01u    /* (102 << 9) | 1 */
#define EXPECT_KERNEL_OUT_OF_HANDLES 0xD201u     /* (105 << 9) | 1 */
#define EXPECT_KERNEL_INVALID_HANDLE 0xE401u     /* (114 << 9) | 1 */
#define EXPECT_KERNEL_OUT_OF_RANGE 0xEE01u       /* (119 << 9) | 1 */
#define EXPECT_KERNEL_NOT_FOUND 0xF201u          /* (121 << 9) | 1 */
#define EXPECT_KERNEL_CONNECTION_CLOSED 0xF601u  /* (123 << 9) | 1 */
#define EXPECT_SM_NOT_REGISTERED 0x0E15u         /* (7 << 9) | 21 */

static const uint32_t k_caps[] = {0x7u | (44u << 4) | (28u << 10) | (0u << 16) | (2u << 24),
                                  0xFu | (0xFFu << 5)};

/* A minimal single-module program wrapped in an NCA, so the test goes
 * through emulator_load_program/emulator_unload_program - the lifecycle
 * the session table has to follow. Not re-testing the loader. */
static Fixture_Buffer build_program_nca(void) {
  static uint8_t text[PAGE];
  memset(text, 0xC3, sizeof(text));
  Fixture_NSO_Params nso_params;
  memset(&nso_params, 0, sizeof(nso_params));
  nso_params.text = (Fixture_NSO_Segment){text, sizeof(text), 0, false, false};
  static const uint8_t empty_segment[1] = {0};
  nso_params.rodata = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  nso_params.data = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  uint8_t module_id[0x20];
  memset(module_id, 0xCD, sizeof(module_id));
  nso_params.module_id = module_id;
  Fixture_Buffer nso_image;
  fixture_buffer_init(&nso_image);
  fixture_build_nso(&nso_params, &nso_image);

  Fixture_NPDM_Params npdm_params;
  memset(&npdm_params, 0, sizeof(npdm_params));
  npdm_params.flags = (uint8_t)(0x01 | (3u << 1));
  npdm_params.main_thread_priority = 44;
  npdm_params.main_thread_stack_size = STACK_BYTES;
  npdm_params.name = "SvcIpcTest";
  npdm_params.program_id_min = PROGRAM_ID;
  npdm_params.program_id_max = PROGRAM_ID;
  npdm_params.acid_capabilities = k_caps;
  npdm_params.acid_capability_count = 2;
  npdm_params.program_id = PROGRAM_ID;
  npdm_params.aci0_capabilities = k_caps;
  npdm_params.aci0_capability_count = 2;
  Fixture_Buffer npdm_image;
  fixture_buffer_init(&npdm_image);
  fixture_build_npdm(&npdm_params, &npdm_image);

  Fixture_File files[2] = {
      {EXEFS_FILE_NPDM, npdm_image.bytes, npdm_image.size},
      {EXEFS_FILE_MAIN, nso_image.bytes, nso_image.size},
  };
  Fixture_Buffer exefs_image;
  fixture_buffer_init(&exefs_image);
  fixture_build_pfs0(files, 2, &exefs_image);

  Fixture_NCA_Section sections[4];
  memset(sections, 0, sizeof(sections));
  sections[0] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_PFS0, FIXTURE_NCA_HASH_SHA256, 3,
                                      &exefs_image, 0x200};
  Fixture_Buffer nca_image;
  fixture_buffer_init(&nca_image);
  fixture_build_nca(NCA_MAGIC_NCA3, 0, PROGRAM_ID, sections, &nca_image);

  fixture_buffer_free(&nso_image);
  fixture_buffer_free(&npdm_image);
  fixture_buffer_free(&exefs_image);
  return nca_image;
}

typedef struct Test_Env {
  Emulator emu;
  CPU_Register_File *regs;
  uint64_t scratch_gva; /* mapped RW, unused by the program */
} Test_Env;

static void load(Test_Env *env, const Byte_Source *nca) {
  CHECK_OK(emulator_load_program(&env->emu, nca, 0));
  env->scratch_gva = env->emu.process.main_thread_stack.base;
}

static uint32_t sessions_in_use(const Emulator *emu) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) count += emu->hle.sessions.in_use[i] ? 1u : 0u;
  return count;
}

static void svc(Test_Env *env, uint32_t id) { hle_on_svc(env->emu.cpu_state, id, &env->emu.hle); }

/* The session `handle` names; NULL if it names none (v3.49: the handle
 * table names a slot of the session storage). */
static IPC_Session *session_of(Test_Env *env, uint32_t handle) {
  uint32_t slot = 0;
  if (!handle_table_get(&env->emu.hle.handles, handle, KERNEL_OBJECT_SESSION, NULL, &slot)) {
    return NULL;
  }
  return ipc_session_at(&env->emu.hle.sessions, slot);
}

static uint32_t connect_port(Test_Env *env, const char *name) {
  CHECK_OK(vmm_write_block(env->emu.vmm, env->scratch_gva, name, strlen(name) + 1));
  env->regs->x[1] = env->scratch_gva;
  svc(env, SVC_CONNECT_TO_NAMED_PORT);
  return (uint32_t)env->regs->x[0];
}

static uint32_t connect_sm(Test_Env *env) {
  CHECK(connect_port(env, "sm:") == HLE_RESULT_SUCCESS);
  const uint32_t handle = (uint32_t)env->regs->x[1];
  CHECK(handle != HANDLE_INVALID && handle != PROCESS_MAIN_THREAD_HANDLE);
  return handle;
}

/* Puts `buf` in the caller's TLS command buffer and sends it. */
static uint32_t send_buffer(Test_Env *env, uint32_t handle, const uint8_t *buf) {
  CHECK_OK(vmm_write_block(env->emu.vmm, env->emu.process.main_thread_tls_gva, buf,
                           TLS_IPC_COMMAND_BUFFER_BYTES));
  env->regs->x[0] = handle;
  svc(env, SVC_SEND_SYNC_REQUEST);
  return (uint32_t)env->regs->x[0];
}

static uint32_t send_fixture(Test_Env *env, uint32_t handle, const Fixture_IPC_Message *message) {
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, message);
  return send_buffer(env, handle, buf);
}

static void read_tls(Test_Env *env, uint8_t *out) {
  CHECK_OK(vmm_read_block(env->emu.vmm, env->emu.process.main_thread_tls_gva, out,
                          TLS_IPC_COMMAND_BUFFER_BYTES));
}

static Fixture_Libnx_Response read_response(Test_Env *env) {
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  read_tls(env, buf);
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read_response(buf, &view));
  return view;
}

static uint32_t close_handle(Test_Env *env, uint32_t handle) {
  env->regs->x[0] = handle;
  svc(env, SVC_CLOSE_HANDLE);
  return (uint32_t)env->regs->x[0];
}

static const Service_Interface k_fake_fsp_interface = {
    .name = "fsp-srv", .commands = NULL, .command_count = 0};
static int g_fake_instance_marker;

/* --- ConnectToNamedPort --- */

static void test_connect_to_named_port(Test_Env *env) {
  const uint32_t sm_handle = connect_sm(env);
  CHECK(close_handle(env, sm_handle) == HLE_RESULT_SUCCESS);

  /* libnx's smInitialize retries exactly on the kernel's NotFound. */
  CHECK(connect_port(env, "xx:") == EXPECT_KERNEL_NOT_FOUND);

  /* No NUL within 11 characters + NUL. */
  CHECK(connect_port(env, "abcdefghijkl") == EXPECT_KERNEL_OUT_OF_RANGE);

  env->regs->x[1] = 0; /* unmapped */
  svc(env, SVC_CONNECT_TO_NAMED_PORT);
  CHECK(env->regs->x[0] == EXPECT_KERNEL_INVALID_ADDRESS);

  /* A valid name ending right before an unmapped page: the read stops at
   * the NUL instead of reading a fixed 11 bytes into the hole. The main
   * thread stack's top is the end of a mapping. */
  const uint64_t stack_end = env->emu.process.main_thread_stack.base + STACK_BYTES;
  uint8_t probe;
  CHECK(!error_is_ok(vmm_read_block(env->emu.vmm, stack_end, &probe, 1)));
  CHECK_OK(vmm_write_block(env->emu.vmm, stack_end - 4u, "sm:", 4));
  env->regs->x[1] = stack_end - 4u;
  svc(env, SVC_CONNECT_TO_NAMED_PORT);
  CHECK(env->regs->x[0] == HLE_RESULT_SUCCESS);
  CHECK(close_handle(env, (uint32_t)env->regs->x[1]) == HLE_RESULT_SUCCESS);

  /* A full table is OutOfSessions. */
  uint32_t handles[IPC_MAX_SESSIONS];
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) handles[i] = connect_sm(env);
  CHECK(connect_port(env, "sm:") == EXPECT_KERNEL_OUT_OF_SESSIONS);
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) CHECK(close_handle(env, handles[i]) == 0);
  CHECK(sessions_in_use(&env->emu) == 0);
}

/* --- SendSyncRequest with libnx's own messages --- */

static void test_libnx_sm_session(Test_Env *env) {
  const uint32_t sm_handle = connect_sm(env);

  /* RegisterClient (explicit stub, sm.h). */
  CHECK(send_fixture(env, sm_handle, &k_fixture_register_client) == HLE_RESULT_SUCCESS);
  Fixture_Libnx_Response view = read_response(env);
  CHECK(view.result == HLE_RESULT_SUCCESS);
  CHECK(view.num_move_handles == 0);

  /* GetServiceHandle, registered name: one move handle that resolves to
   * the registered interface/instance. */
  uint8_t fsp_name[SM_SERVICE_NAME_BYTES] = {'f', 's', 'p', '-', 's', 'r', 'v', 0};
  CHECK_OK(sm_register_service(&env->emu.sm, fsp_name, &k_fake_fsp_interface,
                               &g_fake_instance_marker));
  CHECK(send_fixture(env, sm_handle, &k_fixture_get_service_fsp) == HLE_RESULT_SUCCESS);
  view = read_response(env);
  CHECK(view.result == HLE_RESULT_SUCCESS);
  CHECK(view.num_move_handles == 1);
  const uint32_t fsp_handle = view.move_handles[0];
  IPC_Session *fsp_session = session_of(env, fsp_handle);
  CHECK(fsp_session != NULL);
  CHECK(fsp_session->object.interface == &k_fake_fsp_interface);
  CHECK(fsp_session->object.instance == &g_fake_instance_marker);

  /* A command the session's interface lacks: NotImplemented in the CMIF
   * Result; SendSyncRequest itself succeeded (the message was delivered). */
  CHECK(send_fixture(env, fsp_handle, &k_fixture_register_client) == HLE_RESULT_SUCCESS);
  CHECK(read_response(env).result == EXPECT_KERNEL_NOT_IMPLEMENTED);

  /* libnx's serviceClose: Close, then CloseHandle. Close writes nothing
   * back and leaves the handle open; later requests see the closed
   * server end. */
  uint8_t before[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(before, &k_fixture_close);
  CHECK(send_buffer(env, fsp_handle, before) == HLE_RESULT_SUCCESS);
  uint8_t after[TLS_IPC_COMMAND_BUFFER_BYTES];
  read_tls(env, after);
  CHECK(memcmp(before, after, sizeof(before)) == 0);
  CHECK(session_of(env, fsp_handle) != NULL);
  CHECK(send_fixture(env, fsp_handle, &k_fixture_get_service_fsp) ==
        EXPECT_KERNEL_CONNECTION_CLOSED);
  CHECK(close_handle(env, fsp_handle) == HLE_RESULT_SUCCESS);
  CHECK(session_of(env, fsp_handle) == NULL);
  CHECK(close_handle(env, fsp_handle) == EXPECT_KERNEL_INVALID_HANDLE);

  /* GetServiceHandle, unregistered name: the service's failure is in the
   * CMIF Result, not the SVC's. */
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  memcpy(buf + FIXTURE_GET_SERVICE_DATA_OFFSET, "nope-srv", SM_SERVICE_NAME_BYTES);
  CHECK(send_buffer(env, sm_handle, buf) == HLE_RESULT_SUCCESS);
  view = read_response(env);
  CHECK(view.result == EXPECT_SM_NOT_REGISTERED);
  CHECK(view.num_move_handles == 0);

  /* An sm: command Voland does not implement (RegisterService, sm.h). */
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  const uint32_t register_service = 2;
  memcpy(buf + FIXTURE_GET_SERVICE_DATA_OFFSET - IPC_CMIF_HEADER_BYTES + IPC_CMIF_COMMAND_ID_OFFSET,
         &register_service, sizeof(register_service));
  CHECK(send_buffer(env, sm_handle, buf) == HLE_RESULT_SUCCESS);
  CHECK(read_response(env).result == EXPECT_KERNEL_NOT_IMPLEMENTED);

  /* TIPC is deferred: rejected at the SVC, session still usable. */
  CHECK(send_fixture(env, sm_handle, &k_fixture_tipc_register_client) ==
        EXPECT_KERNEL_NOT_IMPLEMENTED);
  CHECK(send_fixture(env, sm_handle, &k_fixture_register_client) == HLE_RESULT_SUCCESS);

  /* Invalid handle. */
  CHECK(send_fixture(env, 0xFFFFu, &k_fixture_register_client) == EXPECT_KERNEL_INVALID_HANDLE);

  CHECK(close_handle(env, sm_handle) == HLE_RESULT_SUCCESS);
  CHECK(sessions_in_use(&env->emu) == 0);
}

/* --- No leaked sessions on failure paths --- */

static void test_out_object_without_free_slot(Test_Env *env) {
  /* Every slot taken, the last by the sm: session doing the lookup: the
   * out object cannot get a handle, and nothing stays allocated for it. */
  uint32_t handles[IPC_MAX_SESSIONS];
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) handles[i] = connect_sm(env);
  CHECK(send_fixture(env, handles[0], &k_fixture_get_service_fsp) ==
        EXPECT_KERNEL_OUT_OF_SESSIONS);
  CHECK(sessions_in_use(&env->emu) == IPC_MAX_SESSIONS);
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) CHECK(close_handle(env, handles[i]) == 0);
}

static void test_write_back_fault_closes_new_session(Test_Env *env) {
  /* The request is read from TLS, the lookup opens a session for the out
   * handle, and writing the response back faults: the guest never sees
   * that handle, so its session must be closed again. */
  const uint32_t sm_handle = connect_sm(env);
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  CHECK_OK(vmm_write_block(env->emu.vmm, env->emu.process.main_thread_tls_gva, buf, sizeof(buf)));

  const uint64_t tls_page = env->emu.process.main_thread_tls_gva & ~(uint64_t)(PAGE - 1u);
  CHECK_OK(vmm_reprotect(env->emu.vmm, tls_page, PAGE, VMM_PERM_R));
  env->regs->x[0] = sm_handle;
  svc(env, SVC_SEND_SYNC_REQUEST);
  CHECK(env->regs->x[0] == EXPECT_KERNEL_INVALID_ADDRESS);
  CHECK(sessions_in_use(&env->emu) == 1); /* only the sm: session */
  CHECK_OK(vmm_reprotect(env->emu.vmm, tls_page, PAGE, VMM_PERM_RW));

  CHECK(close_handle(env, sm_handle) == HLE_RESULT_SUCCESS);
}

/* v3.49: a full handle table is OutOfHandles, and the session the
 * handle was for does not stay allocated - for ConnectToNamedPort and for
 * a response's out object alike. Leaves the table full: reload after. */
static void test_full_handle_table(Test_Env *env) {
  const uint32_t sm_handle = connect_sm(env);
  uint32_t filler = 0;
  while (error_is_ok(handle_table_add(&env->emu.hle.handles, KERNEL_OBJECT_THREAD, 0, &filler))) {
  }
  CHECK(connect_port(env, "sm:") == EXPECT_KERNEL_OUT_OF_HANDLES);
  CHECK(sessions_in_use(&env->emu) == 1);
  CHECK(send_fixture(env, sm_handle, &k_fixture_get_service_fsp) == EXPECT_KERNEL_OUT_OF_HANDLES);
  CHECK(sessions_in_use(&env->emu) == 1);
}

/* v3.49: the command buffer is the calling thread's TLS block, not the
 * main thread's. */
static void test_request_from_another_thread(Test_Env *env) {
  const uint32_t sm_handle = connect_sm(env);
  env->regs->x[1] = 0x1000000; /* entry: never run here */
  env->regs->x[2] = 0;
  env->regs->x[3] = env->emu.process.main_thread_stack.base + STACK_BYTES;
  env->regs->x[4] = 40;
  env->regs->x[5] = 0;
  svc(env, 0x08u /* CreateThread */);
  CHECK(env->regs->x[0] == HLE_RESULT_SUCCESS);
  uint32_t slot = 0;
  CHECK(handle_table_get(&env->emu.hle.handles, (uint32_t)env->regs->x[1], KERNEL_OBJECT_THREAD,
                         NULL, &slot));
  Guest_Thread *worker = thread_pool_get(&env->emu.threads, slot);
  CHECK(worker != NULL && worker->tls_gva != env->emu.process.main_thread_tls_gva);

  uint8_t main_before[TLS_IPC_COMMAND_BUFFER_BYTES];
  memset(main_before, 0xEE, sizeof(main_before));
  CHECK_OK(vmm_write_block(env->emu.vmm, env->emu.process.main_thread_tls_gva, main_before,
                           sizeof(main_before)));
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  CHECK_OK(vmm_write_block(env->emu.vmm, worker->tls_gva, buf, sizeof(buf)));

  CPU_Register_File *worker_regs = env->emu.cpu_backend->get_register_file(worker->cpu_state);
  worker_regs->x[0] = sm_handle;
  env->emu.scheduler.current = worker;
  hle_on_svc(worker->cpu_state, SVC_SEND_SYNC_REQUEST, &env->emu.hle);
  env->emu.scheduler.current = NULL;
  CHECK(worker_regs->x[0] == HLE_RESULT_SUCCESS);

  CHECK_OK(vmm_read_block(env->emu.vmm, worker->tls_gva, buf, sizeof(buf)));
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read_response(buf, &view));
  CHECK(view.result == HLE_RESULT_SUCCESS && view.num_move_handles == 1);
  uint8_t main_after[TLS_IPC_COMMAND_BUFFER_BYTES];
  read_tls(env, main_after);
  CHECK(memcmp(main_before, main_after, sizeof(main_after)) == 0);
}

/* --- Routing (v3.54): control messages, domains, buffers, handles --- */

/* A service whose objects count their references. */
#define TEST_OBJECTS 4u
#define TEST_POINTER_BUFFER_SIZE 0x100u
#define TEST_FIXED_POINTER_BYTES 0x20u
typedef struct Test_Object {
  uint32_t id;
  uint32_t refs;
} Test_Object;
static Test_Object g_objects[TEST_OBJECTS];
extern const Service_Interface k_test_interface; /* defined with its commands */

static void test_object_retain(void *instance) { ((Test_Object *)instance)->refs++; }
static void test_object_release(void *instance) {
  Test_Object *object = (Test_Object *)instance;
  CHECK(object->refs > 0);
  object->refs--;
}

static Service_Object new_reference(uint32_t index) {
  const Service_Object object = {.interface = &k_test_interface, .instance = &g_objects[index]};
  ipc_object_retain(object);
  return object;
}

static uint32_t new_event_handle(HLE_Context *context) {
  const uint32_t slot = event_pool_create(&context->events);
  CHECK(slot != EVENT_NO_SLOT);
  uint32_t handle = 0;
  CHECK_OK(handle_table_add(&context->handles, KERNEL_OBJECT_READABLE_EVENT, slot, &handle));
  CHECK(event_pool_release_half(&context->events, slot, false));
  return handle;
}

/* 0: { u32 own id, u32 payload read back, u64 pid }. */
static HLE_Service_Result cmd_identify(Service_Object *self, const IPC_Request *req,
                                       IPC_Response *res) {
  uint8_t out[16] = {0};
  memcpy(out, &((Test_Object *)self->instance)->id, 4);
  if (req->data_size >= 4) memcpy(out + 4, req->data, 4);
  memcpy(out + 8, &req->pid, 8);
  CHECK(ipc_response_set_data(res, out, sizeof(out)));
  return HLE_RESULT_SUCCESS;
}

/* 1: two objects, a copy and a move handle, and a u32 0xC0DE. */
static HLE_Service_Result cmd_open(Service_Object *self, const IPC_Request *req,
                                   IPC_Response *res) {
  (void)self;
  const uint32_t payload = 0xC0DEu;
  CHECK(ipc_response_add_object(res, new_reference(1)));
  CHECK(ipc_response_add_object(res, new_reference(2)));
  CHECK(ipc_response_add_copy_handle(res, new_event_handle(req->context)));
  CHECK(ipc_response_add_move_handle(res, new_event_handle(req->context)));
  CHECK(ipc_response_set_data(res, &payload, sizeof(payload)));
  return HLE_RESULT_SUCCESS;
}

/* 2: does everything cmd_open does, then fails. */
static HLE_Service_Result cmd_open_then_fail(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)cmd_open(self, req, res);
  return 0x1234u;
}

/* 7: k_fixture_domain_full's command. Sends the in buffer back inverted
 * through the out auto buffer, fills the fixed-size pointer if there is
 * one, and returns
 * { u32 in object's id or ~0, u32 copy handle }. */
static HLE_Service_Result cmd_buffers(Service_Object *self, const IPC_Request *req,
                                      IPC_Response *res) {
  (void)self;
  IPC_Buffer in;
  if (!ipc_request_in_auto(req, 0, 0, &in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  uint8_t data[TEST_POINTER_BUFFER_SIZE * 2u];
  CHECK(in.size <= sizeof(data));
  HLE_Service_Result result = ipc_buffer_read(req, &in, 0, data, in.size);
  if (result != HLE_RESULT_SUCCESS) return result;
  /* Ranges are checked against the buffer, not just the guest's memory. */
  uint8_t last = 0;
  if (in.size > 0) {
    CHECK(ipc_buffer_read(req, &in, in.size - 1u, &last, 1) == HLE_RESULT_SUCCESS);
    CHECK(last == data[in.size - 1u]);
  }
  CHECK(ipc_buffer_read(req, &in, in.size, &last, 1) == 0x60Au);
  CHECK(ipc_buffer_read(req, &in, in.size + 1u, &last, 0) == 0x60Au);
  for (uint32_t i = 0; i < in.size; i++) data[i] = (uint8_t)~data[i];
  result = ipc_response_write_auto(req, res, 0, 0, data, (uint32_t)in.size);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (req->out_pointer_count > 1) {
    uint8_t fixed[TEST_FIXED_POINTER_BYTES];
    memset(fixed, 0x77, sizeof(fixed));
    result = ipc_response_write_pointer(req, res, 1, fixed, sizeof(fixed));
    if (result != HLE_RESULT_SUCCESS) return result;
  }
  uint32_t out[2] = {0xFFFFFFFFu, req->copy_handle_count == 1 ? req->copy_handles[0] : 0u};
  if (req->in_object_count == 1 && req->in_objects[0].interface == &k_test_interface) {
    out[0] = ((const Test_Object *)req->in_objects[0].instance)->id;
  }
  CHECK(ipc_response_set_data(res, out, sizeof(out)));
  return HLE_RESULT_SUCCESS;
}

static const Service_Command k_test_commands[] = {
    {0, cmd_identify, "Identify"},
    {1, cmd_open, "Open"},
    {2, cmd_open_then_fail, "OpenThenFail"},
    {7, cmd_buffers, "Buffers"},
};
const Service_Interface k_test_interface = {
    .name = "test:",
    .commands = k_test_commands,
    .command_count = sizeof(k_test_commands) / sizeof(k_test_commands[0]),
    .pointer_buffer_size = TEST_POINTER_BUFFER_SIZE,
    .retain = test_object_retain,
    .release = test_object_release,
};

/* Object 0 starts with sm's own reference; no other has any. */
static void check_only_registered(void) {
  CHECK(g_objects[0].refs == 1);
  for (uint32_t i = 1; i < TEST_OBJECTS; i++) CHECK(g_objects[i].refs == 0);
}

static uint32_t connect_test_service(Test_Env *env) {
  const uint32_t sm_handle = connect_sm(env);
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  memcpy(buf + FIXTURE_GET_SERVICE_DATA_OFFSET, "test:\0\0\0", SM_SERVICE_NAME_BYTES);
  CHECK(send_buffer(env, sm_handle, buf) == HLE_RESULT_SUCCESS);
  const Fixture_Libnx_Response view = read_response(env);
  CHECK(view.result == 0 && view.num_move_handles == 1);
  CHECK(close_handle(env, sm_handle) == 0);
  return view.move_handles[0];
}

static void put_u32(uint8_t *buf, uint32_t offset, uint32_t value) {
  memcpy(buf + offset, &value, sizeof(value));
}

/* cmifMakeControlRequest(command, 4). */
static Fixture_Libnx_Response control(Test_Env *env, uint32_t handle, uint32_t command,
                                      uint32_t argument) {
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_control);
  put_u32(buf, 0x04, 9u);
  put_u32(buf, FIXTURE_CONTROL_COMMAND_OFFSET, command);
  put_u32(buf, FIXTURE_CONTROL_ARGUMENT_OFFSET, argument);
  CHECK(send_buffer(env, handle, buf) == HLE_RESULT_SUCCESS);
  return read_response(env);
}

/* serviceDispatchIn(command, u32 payload), send_pid, on domain object
 * `object`, or outside a domain with object 0. Data at 0x14, headers from
 * 0x20. */
static uint32_t request(Test_Env *env, uint32_t handle, uint32_t object, uint32_t command,
                        uint32_t payload, Fixture_Libnx_Response *view) {
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  memset(buf, FIXTURE_FILL_BYTE, sizeof(buf));
  put_u32(buf, 0x00, 4u);
  put_u32(buf, 0x04, 0x80000000u | (object ? 13u : 9u));
  put_u32(buf, 0x08, 1u);
  uint32_t offset = 0x20;
  if (object) {
    put_u32(buf, offset, 0x00140001u); /* SendMessage, data_size 20 */
    put_u32(buf, offset + 4u, object);
    offset += 16u;
  }
  put_u32(buf, offset, 0x49434653u);
  put_u32(buf, offset + 4u, 0);
  put_u32(buf, offset + 8u, command);
  put_u32(buf, offset + 12u, 0);
  put_u32(buf, offset + 16u, payload);
  const uint32_t result = send_buffer(env, handle, buf);
  if (result != HLE_RESULT_SUCCESS) return result;
  uint8_t tls[TLS_IPC_COMMAND_BUFFER_BYTES];
  read_tls(env, tls);
  CHECK(fixture_libnx_read(tls, object != 0, view));
  return result;
}

static uint32_t response_u32(Test_Env *env, uint32_t offset) {
  uint8_t tls[TLS_IPC_COMMAND_BUFFER_BYTES];
  read_tls(env, tls);
  return fixture_read_u32(tls, offset);
}

/* Sends Identify and checks that object `id` answered. */
static void check_identity(Test_Env *env, uint32_t handle, uint32_t object, uint32_t id) {
  Fixture_Libnx_Response view;
  CHECK(request(env, handle, object, 0, 0xABCD1234u, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0);
  CHECK(response_u32(env, view.data_offset) == id);
  CHECK(response_u32(env, view.data_offset + 4u) == 0xABCD1234u);
  /* The process's own id, not the slot's 0xAA filler. */
  CHECK(response_u32(env, view.data_offset + 8u) == 0x51u);
  CHECK(response_u32(env, view.data_offset + 12u) == 0u);
}

static void close_domain_object(Test_Env *env, uint32_t handle, uint32_t object) {
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_domain_close);
  put_u32(buf, FIXTURE_DOMAIN_CLOSE_OBJECT_OFFSET, object);
  CHECK(send_buffer(env, handle, buf) == HLE_RESULT_SUCCESS);
}

static void test_control_outside_a_domain(Test_Env *env) {
  const uint32_t handle = connect_test_service(env);
  CHECK(g_objects[0].refs == 2);

  /* QueryPointerBufferSize, which libnx sends for every service. */
  Fixture_Libnx_Response view = control(env, handle, 3, 0);
  CHECK(view.result == 0);
  CHECK((response_u32(env, view.data_offset) & 0xFFFFu) == TEST_POINTER_BUFFER_SIZE);

  /* CloneCurrentObject, as libnx sends it, and CloneCurrentObjectEx. */
  CHECK(send_fixture(env, handle, &k_fixture_control) == HLE_RESULT_SUCCESS);
  view = read_response(env);
  CHECK(view.result == 0 && view.num_move_handles == 1);
  const uint32_t clone = view.move_handles[0];
  view = control(env, handle, 4, 0);
  CHECK(view.result == 0 && view.num_move_handles == 1);
  const uint32_t clone_ex = view.move_handles[0];
  CHECK(clone != handle && clone_ex != handle && clone_ex != clone);
  CHECK(g_objects[0].refs == 4);
  CHECK(close_handle(env, handle) == 0);
  check_identity(env, clone, 0, 0);
  check_identity(env, clone_ex, 0, 0);

  /* CopyFromCurrentDomain needs a domain; the argument needs its bytes. */
  CHECK(control(env, clone, 1, 1).result == 0x3D60Bu);
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  for (uint32_t command = 1; command <= 4; command += 3) {
    fixture_ipc_load(buf, &k_fixture_control);
    put_u32(buf, 0x04, 6u); /* up to the end of the CMIF header */
    put_u32(buf, FIXTURE_CONTROL_COMMAND_OFFSET, command);
    CHECK(send_buffer(env, clone, buf) == HLE_RESULT_SUCCESS);
    CHECK(read_response(env).result == 0x3480Bu);
  }
  CHECK(control(env, clone, 5, 0).result == EXPECT_KERNEL_NOT_IMPLEMENTED);

  CHECK(close_handle(env, clone) == 0 && close_handle(env, clone_ex) == 0);
  check_only_registered();
  CHECK(sessions_in_use(&env->emu) == 0);
}

static void test_out_objects_as_sessions(Test_Env *env) {
  const uint32_t handle = connect_test_service(env);
  const uint32_t handles_before = env->emu.hle.handles.count;
  Fixture_Libnx_Response view;
  CHECK(request(env, handle, 0, 1, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0 && view.num_move_handles == 3 && view.num_copy_handles == 1);
  CHECK(response_u32(env, view.data_offset) == 0xC0DEu);
  check_identity(env, view.move_handles[0], 0, 1);
  check_identity(env, view.move_handles[1], 0, 2);
  CHECK(handle_table_get(&env->emu.hle.handles, view.move_handles[2],
                         KERNEL_OBJECT_READABLE_EVENT, NULL, NULL));
  CHECK(handle_table_get(&env->emu.hle.handles, view.copy_handles[0],
                         KERNEL_OBJECT_READABLE_EVENT, NULL, NULL));
  for (uint32_t i = 0; i < 3; i++) CHECK(close_handle(env, view.move_handles[i]) == 0);
  CHECK(close_handle(env, view.copy_handles[0]) == 0);
  CHECK(env->emu.hle.handles.count == handles_before);

  /* A command that fails after preparing all that keeps none of it. */
  CHECK(request(env, handle, 0, 2, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0x1234u);
  CHECK(!view.has_special_header);
  CHECK(env->emu.hle.handles.count == handles_before);
  CHECK(g_objects[1].refs == 0 && g_objects[2].refs == 0);

  /* Room for one of its two sessions only: neither survives. */
  uint32_t filler[IPC_MAX_SESSIONS];
  uint32_t filled = 0;
  while (sessions_in_use(&env->emu) < IPC_MAX_SESSIONS - 1u) filler[filled++] = connect_sm(env);
  const uint32_t handles_filled = env->emu.hle.handles.count;
  CHECK(request(env, handle, 0, 1, 0, &view) == EXPECT_KERNEL_OUT_OF_SESSIONS);
  CHECK(sessions_in_use(&env->emu) == IPC_MAX_SESSIONS - 1u);
  CHECK(env->emu.hle.handles.count == handles_filled);
  CHECK(g_objects[1].refs == 0 && g_objects[2].refs == 0);
  while (filled > 0) CHECK(close_handle(env, filler[--filled]) == 0);

  CHECK(close_handle(env, handle) == 0);
  check_only_registered();
}

static void test_domain(Test_Env *env) {
  const uint32_t handle = connect_test_service(env);
  Fixture_Libnx_Response view = control(env, handle, 0, 0);
  CHECK(view.result == 0 && !view.has_special_header);
  const uint32_t root = response_u32(env, view.data_offset);
  CHECK(root == 1);
  check_identity(env, handle, root, 0);
  CHECK(control(env, handle, 0, 0).result == 0x20Au); /* already one */
  CHECK((response_u32(env, control(env, handle, 3, 0).data_offset) & 0xFFFFu) ==
        TEST_POINTER_BUFFER_SIZE);

  /* Out objects are ids on the same session; the other handles stay
   * handles. */
  const uint32_t sessions = sessions_in_use(&env->emu);
  CHECK(request(env, handle, root, 1, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0 && view.num_out_objects == 2);
  CHECK(view.num_move_handles == 1 && view.num_copy_handles == 1);
  CHECK(sessions_in_use(&env->emu) == sessions);
  const uint32_t first = response_u32(env, view.data_offset + 4u);
  const uint32_t second = response_u32(env, view.data_offset + 8u);
  CHECK(first == 2 && second == 3);
  CHECK(close_handle(env, view.move_handles[0]) == 0);
  CHECK(close_handle(env, view.copy_handles[0]) == 0);
  check_identity(env, handle, first, 1);
  check_identity(env, handle, second, 2);

  /* A clone sees the same objects (libnx's fs relies on it), a copy is a
   * plain session on one of them. */
  CHECK(send_fixture(env, handle, &k_fixture_control) == HLE_RESULT_SUCCESS);
  const uint32_t clone = read_response(env).move_handles[0];
  check_identity(env, clone, second, 2);
  view = control(env, handle, 1, first);
  CHECK(view.result == 0 && view.num_move_handles == 1);
  const uint32_t copy = view.move_handles[0];
  check_identity(env, copy, 0, 1);
  CHECK(g_objects[1].refs == 2);
  CHECK(control(env, handle, 1, 99).result == 0x3D80Bu);

  /* Closing an object, on either session, leaves the rest; closing it
   * again is harmless. */
  close_domain_object(env, clone, first);
  CHECK(g_objects[1].refs == 1);
  close_domain_object(env, clone, first);
  CHECK(g_objects[1].refs == 1);
  CHECK(request(env, handle, first, 0, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0x20A0Au && view.num_out_objects == 0);
  check_identity(env, handle, second, 2);

  /* An unknown command and an unknown domain message type are answered. */
  CHECK(request(env, handle, root, 99, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == EXPECT_KERNEL_NOT_IMPLEMENTED);
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_domain_close);
  put_u32(buf, 0x10, 3u);
  CHECK(send_buffer(env, handle, buf) == HLE_RESULT_SUCCESS);
  read_tls(env, buf);
  CHECK(fixture_libnx_read(buf, true, &view));
  CHECK(view.result == 0x1A60Au);

  /* A request that fails keeps no object it prepared. */
  CHECK(request(env, handle, root, 2, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0x1234u && view.num_out_objects == 0);
  CHECK(g_objects[1].refs == 1 && g_objects[2].refs == 1);

  /* Close ends the session, not the domain, while the clone is on it. */
  CHECK(send_fixture(env, handle, &k_fixture_close) == HLE_RESULT_SUCCESS);
  CHECK(close_handle(env, handle) == 0);
  check_identity(env, clone, second, 2);
  CHECK(close_handle(env, clone) == 0);
  CHECK(g_objects[2].refs == 0);
  CHECK(close_handle(env, copy) == 0);
  check_only_registered();
  CHECK(sessions_in_use(&env->emu) == 0);
}

static void test_domain_response_not_delivered(Test_Env *env) {
  const uint32_t handle = connect_test_service(env);
  CHECK(control(env, handle, 0, 0).result == 0);
  const uint32_t handles_before = env->emu.hle.handles.count;
  IPC_Session_Table *table = &env->emu.hle.sessions;

  /* One free domain entry for two objects: an in-band failure. */
  const uint32_t saved_first = table->first_free_entry;
  IPC_Domain_Entry *entry = &table->entries[saved_first - 1u];
  const uint32_t saved_next = entry->next_free;
  entry->next_free = IPC_NO_DOMAIN_OBJECT;
  Fixture_Libnx_Response view;
  CHECK(request(env, handle, 1, 1, 0, &view) == HLE_RESULT_SUCCESS);
  CHECK(view.result == 0x25A0Au && view.num_out_objects == 0 && !view.has_special_header);
  CHECK(table->first_free_entry == saved_first);
  entry->next_free = saved_next;
  CHECK(g_objects[1].refs == 0 && g_objects[2].refs == 0);
  CHECK(env->emu.hle.handles.count == handles_before);

  /* The write back to TLS faults. */
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_domain_close);
  put_u32(buf, 0x04, 12u);
  put_u32(buf, 0x10, 0x00100001u); /* SendMessage, data_size 16 */
  put_u32(buf, 0x14, 1u);
  put_u32(buf, 0x20, 0x49434653u);
  put_u32(buf, 0x28, 1u); /* Open */
  const uint64_t tls = env->emu.process.main_thread_tls_gva;
  CHECK_OK(vmm_write_block(env->emu.vmm, tls, buf, sizeof(buf)));
  CHECK_OK(vmm_reprotect(env->emu.vmm, tls & ~(uint64_t)(PAGE - 1u), PAGE, VMM_PERM_R));
  env->regs->x[0] = handle;
  svc(env, SVC_SEND_SYNC_REQUEST);
  CHECK(env->regs->x[0] == EXPECT_KERNEL_INVALID_ADDRESS);
  CHECK_OK(vmm_reprotect(env->emu.vmm, tls & ~(uint64_t)(PAGE - 1u), PAGE, VMM_PERM_RW));
  CHECK(g_objects[1].refs == 0 && g_objects[2].refs == 0);
  CHECK(env->emu.hle.handles.count == handles_before);

  CHECK(close_handle(env, handle) == 0);
  check_only_registered();
}

/* hipcMakeSendStatic, hipcMakeBuffer and hipcMakeRecvStatic. */
static void put_x(uint8_t *buf, uint32_t offset, uint64_t gva, uint32_t size) {
  put_u32(buf, offset,
          (uint32_t)(gva >> 36 & 0x3F) << 6 | (uint32_t)(gva >> 32 & 0xF) << 12 | size << 16);
  put_u32(buf, offset + 4u, (uint32_t)gva);
}
static void put_ab(uint8_t *buf, uint32_t offset, uint64_t gva, uint32_t size) {
  put_u32(buf, offset, size);
  put_u32(buf, offset + 4u, (uint32_t)gva);
  put_u32(buf, offset + 8u, (uint32_t)(gva >> 36) << 2 | (uint32_t)(gva >> 32 & 0xF) << 28);
}
static void put_c(uint8_t *buf, uint32_t offset, uint64_t gva, uint32_t size) {
  put_u32(buf, offset, (uint32_t)gva);
  put_u32(buf, offset + 4u, (uint32_t)(gva >> 32) | size << 16);
}

static Fixture_Libnx_Response send_domain(Test_Env *env, uint32_t handle, const uint8_t *buf,
                                          uint8_t *tls) {
  CHECK(send_buffer(env, handle, buf) == HLE_RESULT_SUCCESS);
  read_tls(env, tls);
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read(tls, true, &view));
  return view;
}

static void check_guest_bytes(Test_Env *env, uint64_t gva, uint8_t value, uint32_t size) {
  uint8_t data[TEST_POINTER_BUFFER_SIZE];
  CHECK(size <= sizeof(data));
  CHECK_OK(vmm_read_block(env->emu.vmm, gva, data, size));
  for (uint32_t i = 0; i < size; i++) CHECK(data[i] == value);
}

static void test_buffers_and_handles(Test_Env *env) {
  const uint32_t handle = connect_test_service(env);
  CHECK(control(env, handle, 0, 0).result == 0);
  Fixture_Libnx_Response view;
  CHECK(request(env, handle, 1, 1, 0, &view) == HLE_RESULT_SUCCESS); /* ids 2 and 3 */
  const uint32_t event = view.copy_handles[0];
  CHECK(close_handle(env, view.move_handles[0]) == 0);

  const uint64_t in = env->scratch_gva;
  const uint64_t out = env->scratch_gva + PAGE;
  const uint64_t fixed = env->scratch_gva + 2u * PAGE;
  uint8_t zeros[PAGE] = {0};
  uint8_t data[0x20];
  memset(data, 0x0F, sizeof(data));
  CHECK_OK(vmm_write_block(env->emu.vmm, in, data, sizeof(data)));
  CHECK_OK(vmm_write_block(env->emu.vmm, out, zeros, sizeof(zeros)));
  CHECK_OK(vmm_write_block(env->emu.vmm, fixed, zeros, sizeof(zeros)));

  /* The in buffer as a pointer, the out buffer mapped. */
  uint8_t mapped_out[TLS_IPC_COMMAND_BUFFER_BYTES];
  fixture_ipc_load(mapped_out, &k_fixture_domain_full);
  put_u32(mapped_out, 0x14, event);
  put_x(mapped_out, 0x18, in, sizeof(data));
  put_ab(mapped_out, 0x38, out, 0x800);
  put_c(mapped_out, 0x88, fixed, TEST_FIXED_POINTER_BYTES);
  uint8_t tls[TLS_IPC_COMMAND_BUFFER_BYTES];
  view = send_domain(env, handle, mapped_out, tls);
  CHECK(view.result == 0);
  CHECK(fixture_read_u32(tls, view.data_offset) == 1); /* in object 2 is g_objects[1] */
  CHECK(fixture_read_u32(tls, view.data_offset + 4u) == event);
  check_guest_bytes(env, out, 0xF0, sizeof(data));
  check_guest_bytes(env, out + sizeof(data), 0, 0x20);
  check_guest_bytes(env, fixed, 0x77, TEST_FIXED_POINTER_BYTES);
  uint8_t expected[8];
  CHECK(view.num_statics == 2);
  memset(expected, 0, sizeof(expected));
  CHECK(memcmp(tls + view.statics_offset, expected, 8) == 0);
  put_x(expected, 0, fixed, TEST_FIXED_POINTER_BYTES);
  expected[0] |= 1u; /* index */
  CHECK(memcmp(tls + view.statics_offset + 8u, expected, 8) == 0);

  /* A mapped out buffer still answers its null pointer, last or not. */
  uint8_t buf[TLS_IPC_COMMAND_BUFFER_BYTES];
  memcpy(buf, mapped_out, sizeof(buf));
  put_u32(buf, 0x04, 0x80000C0Fu); /* one receive-list entry */
  view = send_domain(env, handle, buf, tls);
  CHECK(view.result == 0 && view.num_statics == 1);
  CHECK(fixture_read_u32(tls, view.statics_offset) == 0);

  /* The other way round: the in buffer mapped, the out one a pointer. */
  uint8_t pointer_out[TLS_IPC_COMMAND_BUFFER_BYTES];
  memcpy(pointer_out, mapped_out, sizeof(pointer_out));
  put_x(pointer_out, 0x18, 0, 0);
  put_ab(pointer_out, 0x20, in, sizeof(data));
  put_ab(pointer_out, 0x38, 0, 0);
  put_c(pointer_out, 0x80, out, sizeof(data));
  CHECK_OK(vmm_write_block(env->emu.vmm, out, zeros, sizeof(zeros)));
  view = send_domain(env, handle, pointer_out, tls);
  CHECK(view.result == 0 && view.num_statics == 2);
  check_guest_bytes(env, out, 0xF0, sizeof(data));
  put_x(expected, 0, out, sizeof(data));
  CHECK(memcmp(tls + view.statics_offset, expected, 8) == 0);

  /* Out buffers one byte too small, either kind: nothing is written. */
  CHECK_OK(vmm_write_block(env->emu.vmm, out, zeros, sizeof(zeros)));
  put_c(pointer_out, 0x80, out, sizeof(data) - 1u);
  view = send_domain(env, handle, pointer_out, tls);
  CHECK(view.result == 0x11A0Bu && view.num_statics == 0);
  memcpy(buf, mapped_out, sizeof(buf));
  put_ab(buf, 0x38, out, sizeof(data) - 1u);
  CHECK(send_domain(env, handle, buf, tls).result == 0x60Au);
  check_guest_bytes(env, out, 0, sizeof(data));

  /* Unmapped and read-only guest memory. */
  memcpy(buf, mapped_out, sizeof(buf));
  put_x(buf, 0x18, PAGE, sizeof(data));
  CHECK(send_domain(env, handle, buf, tls).result == 0xD401u);
  CHECK_OK(vmm_reprotect(env->emu.vmm, out, PAGE, VMM_PERM_R));
  CHECK(send_domain(env, handle, mapped_out, tls).result == 0xD401u);
  CHECK_OK(vmm_reprotect(env->emu.vmm, out, PAGE, VMM_PERM_RW));

  /* An in object that names nothing reaches the handler unbound. */
  memcpy(buf, mapped_out, sizeof(buf));
  put_u32(buf, 0x74, 99u);
  view = send_domain(env, handle, buf, tls);
  CHECK(view.result == 0 && fixture_read_u32(tls, view.data_offset) == 0xFFFFFFFFu);

  /* Handles: 0 and the pseudo-handles pass; a stale one fails the SVC. */
  const uint32_t passing[] = {0u, 0xFFFF8000u, 0xFFFF8001u};
  for (uint32_t i = 0; i < 3; i++) {
    put_u32(mapped_out, 0x14, passing[i]);
    view = send_domain(env, handle, mapped_out, tls);
    CHECK(view.result == 0 && fixture_read_u32(tls, view.data_offset + 4u) == passing[i]);
  }
  CHECK(close_handle(env, event) == 0);
  put_u32(mapped_out, 0x14, event);
  CHECK(send_buffer(env, handle, mapped_out) == EXPECT_KERNEL_INVALID_HANDLE);

  /* A malformed message: a receive list past the command buffer. */
  put_u32(mapped_out, 0x04, 0x8F40100Fu);
  CHECK(send_buffer(env, handle, mapped_out) == 0xE801u /* (116 << 9) | 1 */);

  CHECK(close_handle(env, handle) == 0);
  check_only_registered();
}

/* --- Program lifecycle --- */

/* hle_context_init takes storage as it finds it: it must not release
 * sessions that only stray bytes describe. */
static void test_context_init_on_dirty_storage(const Test_Env *env) {
  static HLE_Context context;
  memset(&context, 1, sizeof(context)); /* 1: every slot reads as in use */
  hle_context_init(&context, env->emu.cpu_backend, env->emu.vmm, NULL, NULL);
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) {
    CHECK(ipc_session_at(&context.sessions, i) == NULL);
  }
}

static void test_sessions_do_not_survive_unload(Test_Env *env, const Byte_Source *nca) {
  /* Program A leaves a session open; program B must not be able to use
   * it, and repeated cycles must not fill the table. */
  for (uint32_t cycle = 0; cycle < LOAD_CYCLES; cycle++) {
    const uint32_t leaked = connect_sm(env);
    emulator_unload_program(&env->emu);
    CHECK(sessions_in_use(&env->emu) == 0);
    load(env, nca);
    CHECK(send_fixture(env, leaked, &k_fixture_register_client) == EXPECT_KERNEL_INVALID_HANDLE);
  }

  /* So do the objects its sessions and domains held. */
  const uint32_t plain = connect_test_service(env);
  const uint32_t domain = connect_test_service(env);
  CHECK(control(env, domain, 0, 0).result == 0);
  Fixture_Libnx_Response view;
  CHECK(request(env, domain, 1, 1, 0, &view) == HLE_RESULT_SUCCESS && view.result == 0);
  check_identity(env, plain, 0, 0);
  emulator_unload_program(&env->emu);
  check_only_registered();
  load(env, nca);
}

int main(void) {
  Fixture_Buffer nca_image = build_program_nca();
  const Byte_Source nca = byte_source_from_memory(nca_image.bytes, nca_image.size);

  Test_Env env;
  CHECK_OK(emulator_create(&env.emu));
  env.regs = env.emu.cpu_backend->get_register_file(env.emu.cpu_state);
  load(&env, &nca);

  uint8_t test_name[SM_SERVICE_NAME_BYTES] = {'t', 'e', 's', 't', ':'};
  for (uint32_t i = 0; i < TEST_OBJECTS; i++) g_objects[i].id = i;
  CHECK_OK(sm_register_service(&env.emu.sm, test_name, &k_test_interface, &g_objects[0]));
  g_objects[0].refs = 1;

  test_context_init_on_dirty_storage(&env);
  test_connect_to_named_port(&env);
  test_libnx_sm_session(&env);
  test_out_object_without_free_slot(&env);
  test_write_back_fault_closes_new_session(&env);
  test_control_outside_a_domain(&env);
  test_out_objects_as_sessions(&env);
  /* Freed domain ids are reused last-in first-out; a fresh program's
   * start at 1, which these tests and their fixtures rely on. */
  void (*const domain_tests[])(Test_Env *) = {test_domain, test_domain_response_not_delivered,
                                              test_buffers_and_handles};
  for (uint32_t i = 0; i < sizeof(domain_tests) / sizeof(domain_tests[0]); i++) {
    emulator_unload_program(&env.emu);
    load(&env, &nca);
    domain_tests[i](&env);
  }
  test_request_from_another_thread(&env);
  emulator_unload_program(&env.emu);
  load(&env, &nca);
  test_full_handle_table(&env);
  emulator_unload_program(&env.emu);
  load(&env, &nca);
  test_sessions_do_not_survive_unload(&env, &nca);

  emulator_destroy(&env.emu);
  fixture_buffer_free(&nca_image);
  printf("[" CHECK_NAME "] all checks passed\n");
  return 0;
}
