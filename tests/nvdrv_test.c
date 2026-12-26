/**
 * core/hle/services/nvdrv SVC-path test (docs/DESIGN.md §12 item 6, §13):
 * every request goes in as bytes in the thread's TLS block and through
 * hle_on_svc, and every answer is read back from guest memory.
 *
 * Messages are built the way libnx builds them (serviceDispatch with
 * auto-selected buffers, sf/cmif.h), with literal offsets rather than
 * ipc.h's constants. Request words, structure layouts and expected values
 * are literals from libnx 846b36e and switchbrew, not from nvdrv's headers.
 * White-box looks at the emulator are limited to counting what is held.
 */
#define CHECK_NAME "nvdrv_test"
#include "check.h"

#include "emulator.h"
#include "gpu/completion.h"
#include "gpu/decoder.h"
#include "gpu/executor.h"
#include "hle/kernel/svc_sync.h"
#include "ipc_fixtures.h"
#include "libnx_client.h"
#include "loader_fixtures.h"

#include <stdatomic.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#endif

#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_CREATE_THREAD 0x08u
#define SVC_CREATE_TRANSFER_MEMORY 0x15u
#define SVC_START_THREAD 0x09u
#define SVC_RESET_SIGNAL 0x17u
#define SVC_WAIT_SYNCHRONIZATION 0x18u
#define SVC_CREATE_EVENT 0x45u

#define KERNEL_TIMED_OUT 0xEA01u
#define KERNEL_OUT_OF_HANDLES 0xD201u
#define KERNEL_INVALID_MEMORY_STATE 0xD401u
#define CMIF_PRECONDITION 0x60Au
#define CMIF_INVALID_REQUEST 0x3480Bu

/* Driver errors (switchbrew). */
enum {
  NV_OK = 0,
  NV_NOT_IMPLEMENTED = 1,
  NV_NOT_SUPPORTED = 2,
  NV_NOT_INITIALIZED = 3,
  NV_BAD_PARAMETER = 4,
  NV_TIMEOUT = 5,
  NV_NO_MEMORY = 6,
  NV_INVALID_STATE = 8,
  NV_INVALID_ADDRESS = 9,
  NV_INVALID_SIZE = 0xA,
  NV_ALREADY_ALLOCATED = 0xD,
  NV_BUSY = 0xE,
  NV_NO_DEVICE = 0x30011,
};

/* Linux's _IOWR / _IOW / _IOR as libnx defines them. */
#define IOWR(type, nr, size) (0xC0000000u | (uint32_t)(size) << 16 | (type) << 8 | (nr))
#define IOW(type, nr, size) (0x40000000u | (uint32_t)(size) << 16 | (type) << 8 | (nr))
#define IOR(type, nr, size) (0x80000000u | (uint32_t)(size) << 16 | (type) << 8 | (nr))

#define NEW_EVENT 0x10000000u
#define UNMAPPED ((uint64_t)0x1000) /* never mapped */

static uint32_t g_nvdrv;       /* the session under test */

#define ARG_GVA (g_scratch + 0x0000u)
#define INLINE_GVA (g_scratch + 0x5000u)
#define PATH_GVA (g_scratch + 0xA000u)
#define MEMORY_GVA (g_scratch + 0x10000u) /* what nvmap objects point at */

/* ------------------------------------------------------------------ */
/* Harness.                                                             */
/* ------------------------------------------------------------------ */

/* The CMIF Result; the first `out_words` payload words go to `out`. */
static uint32_t command(const Message *m, uint32_t *out, uint32_t out_words,
                        Fixture_Libnx_Response *view) {
  uint8_t tls[FIXTURE_IPC_BUFFER_BYTES];
  CHECK(send_message(g_nvdrv, m, view, tls) == 0);
  if (view->result == 0 && out_words) memcpy(out, tls + view->data_offset, out_words * 4u);
  return view->result;
}

/* A command that answers with a driver error alone. */
static uint32_t nv_command(const Message *m) {
  Fixture_Libnx_Response view;
  uint32_t error = 0xFFFFFFFFu;
  CHECK(command(m, &error, 1, &view) == 0);
  return error;
}

static uint32_t new_event_handle(void) {
  CHECK(svc(SVC_CREATE_EVENT) == 0);
  CHECK(close_handle((uint32_t)regs()->x[1]) == 0);
  return (uint32_t)regs()->x[2];
}

/* As nvInitialize makes it: heap memory the guest gives up (Perm_None). */
static uint32_t new_transfer_memory(void) {
  regs()->x[1] = 0x200000;
  CHECK(svc(SVC_SET_HEAP_SIZE) == 0);
  regs()->x[2] = 0x200000; /* x1 is the heap's address */
  regs()->x[3] = 0;
  CHECK(svc(SVC_CREATE_TRANSFER_MEMORY) == 0);
  return (uint32_t)regs()->x[1];
}

/* nvInitialize's third command. */
static uint32_t initialize(uint32_t transfer_memory) {
  const uint32_t size = 0x800000;
  const Message m = {.command = 3, .data = &size, .data_size = 4, .handle_count = 2,
                     .handles = {0xFFFF8001u, transfer_memory}};
  return nv_command(&m);
}

static uint32_t open_path(const void *path, uint32_t size, uint32_t *out_error) {
  write_guest(PATH_GVA, path, size);
  const Message m = {.command = 0, .plain_in = 1, .in_count = 1, .in = {{PATH_GVA, size}}};
  Fixture_Libnx_Response view;
  uint32_t out[2] = {0, 0};
  CHECK(command(&m, out, 2, &view) == 0);
  *out_error = out[1];
  return out[0];
}

static uint32_t open_device(const char *path) {
  uint32_t error = 0;
  const uint32_t file = open_path(path, (uint32_t)strlen(path), &error);
  CHECK(error == NV_OK && file != 0);
  return file;
}

static uint32_t close_file(uint32_t file) {
  const Message m = {.command = 2, .data = &file, .data_size = 4};
  return nv_command(&m);
}

static uint32_t g_ioctl_result; /* the CMIF Result of the last ioctl */

/* nvIoctl / nvIoctl2 / nvIoctl3 (`command_id` 1, 11, 12). */
static uint32_t ioctl_ex(uint32_t command_id, uint32_t file, uint32_t request, void *arg,
                         Buffer extra, bool as_pointers) {
  const uint32_t size = (request >> 16) & 0x3FFFu;
  const uint32_t data[2] = {file, request};
  const Buffer whole = {ARG_GVA, size};
  Message m = {.command = command_id, .data = data, .data_size = 8, .in_count = 1, .out_count = 1,
               .as_pointers = as_pointers};
  if (request & 0x40000000u) m.in[0] = whole;
  if (request & 0x80000000u) m.out[0] = whole;
  if (command_id == 11) m.in[m.in_count++] = extra;
  if (command_id == 12) m.out[m.out_count++] = extra;
  if (size) write_guest(ARG_GVA, arg, size);
  Fixture_Libnx_Response view;
  uint32_t error = 0xFFFFFFFFu;
  g_ioctl_result = command(&m, &error, 1, &view);
  if (size) read_guest(ARG_GVA, arg, size);
  return error;
}

static uint32_t nv_ioctl(uint32_t file, uint32_t request, void *arg) {
  const Buffer none = {0, 0};
  const uint32_t error = ioctl_ex(1, file, request, arg, none, false);
  CHECK(g_ioctl_result == 0);
  return error;
}

static uint32_t query_event(uint32_t file, uint32_t event_id, uint32_t *out_handle) {
  const uint32_t data[2] = {file, event_id};
  const Message m = {.command = 4, .data = data, .data_size = 8};
  Fixture_Libnx_Response view;
  uint32_t error = 0xFFFFFFFFu;
  CHECK(command(&m, &error, 1, &view) == 0);
  CHECK(view.num_copy_handles == (error == NV_OK ? 1u : 0u));
  if (error == NV_OK) *out_handle = view.copy_handles[0];
  return error;
}

static uint32_t wait_handle(uint32_t handle, uint64_t timeout_ns) {
  const uint64_t list = g_scratch + 0xB000u;
  write_guest(list, &handle, 4);
  regs()->x[1] = list;
  regs()->x[2] = 1;
  regs()->x[3] = timeout_ns;
  return svc(SVC_WAIT_SYNCHRONIZATION);
}

static bool signaled(uint32_t handle) {
  const uint32_t result = wait_handle(handle, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}

/* One scheduler round: what completes is seen by the guest. */
static void round_(void) { scheduler_tick(&emu.scheduler); }

static uint32_t events_in_use(void) {
  svc_sync_sweep_events(&emu.hle);
  uint32_t count = 0;
  for (uint32_t i = 0; i < EVENT_POOL_CAPACITY; i++) {
    count += emu.hle.events.slots[i].state != EVENT_SLOT_FREE ? 1u : 0u;
  }
  return count;
}

/* A fresh program with an initialized nvdrv session. */
static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  g_nvdrv = get_service("nvdrv");
  const uint32_t handle = new_transfer_memory();
  CHECK(initialize(handle) == NV_OK);
  CHECK(close_handle(handle) == 0); /* still the guest's to close */
  CHECK(events_in_use() == 0);
}

/* ------------------------------------------------------------------ */
/* The service.                                                         */
/* ------------------------------------------------------------------ */

#define NVMAP_CREATE IOWR(0x01, 0x01, 8)

static void test_names_and_initialize(void) {
  load_program();
  uint32_t sessions[4];
  const char *names[4] = {"nvdrv", "nvdrv:a", "nvdrv:s", "nvdrv:t"};
  for (int i = 0; i < 4; i++) sessions[i] = get_service(names[i]);

  /* Nothing works before Initialize, whatever the arguments. */
  g_nvdrv = sessions[0];
  uint32_t error = 0;
  CHECK(open_path("/dev/nvmap", 10, &error) == 0 && error == NV_NOT_INITIALIZED);
  uint32_t create[2] = {0x1000, 0};
  CHECK(nv_ioctl(1, NVMAP_CREATE, create) == NV_NOT_INITIALIZED);
  CHECK(close_file(1) == NV_NOT_INITIALIZED);
  uint32_t handle = 0;
  CHECK(query_event(1, 0, &handle) == NV_NOT_INITIALIZED);
  CHECK(initialize(0) == NV_BAD_PARAMETER);
  CHECK(open_path("/dev/nvmap", 10, &error) == 0 && error == NV_NOT_INITIALIZED);
  const uint32_t size = 0x1000;
  const Message no_handles = {.command = 3, .data = &size, .data_size = 4};
  Fixture_Libnx_Response view;
  CHECK(command(&no_handles, NULL, 0, &view) == CMIF_INVALID_REQUEST);

  /* The four names share one state. */
  CHECK(initialize(new_event_handle()) == NV_OK); /* only checked to be open */
  g_nvdrv = sessions[3];
  CHECK(open_device("/dev/nvmap") == 1);
  g_nvdrv = sessions[1];
  CHECK(nv_ioctl(1, NVMAP_CREATE, create) == NV_OK && create[1] == 1);

  /* The rest of nvInitialize, and what the SDK sends after it. */
  const uint64_t aruid = 0;
  const Message set_aruid = {.command = 8, .data = &aruid, .data_size = 8, .send_pid = true};
  CHECK(nv_command(&set_aruid) == NV_OK);
  const Message without_check = {.command = 7, .data = &aruid, .data_size = 8};
  CHECK(nv_command(&without_check) == NV_OK);
  const uint64_t one = 1;
  const Message margin = {.command = 13, .data = &one, .data_size = 8};
  CHECK(command(&margin, NULL, 0, &view) == 0);
  /* Unimplemented commands say so. */
  for (uint32_t id = 5; id <= 10; id++) {
    if (id == 7 || id == 8) continue;
    const Message m = {.command = id, .data = &one, .data_size = 8};
    CHECK(command(&m, NULL, 0, &view) == 0x4201u);
  }

  /* CloneCurrentObjectEx, as nvInitialize uses it. */
  uint8_t buf[FIXTURE_IPC_BUFFER_BYTES];
  fixture_ipc_load(buf, &k_fixture_control);
  const uint32_t words = 9, clone_ex = 4, tag = 0;
  memcpy(buf + 4, &words, 4);
  memcpy(buf + FIXTURE_CONTROL_COMMAND_OFFSET, &clone_ex, 4);
  memcpy(buf + FIXTURE_CONTROL_ARGUMENT_OFFSET, &tag, 4);
  write_guest(g_thread->tls_gva, buf, sizeof(buf));
  regs()->x[0] = sessions[0];
  CHECK(svc(SVC_SEND_SYNC_REQUEST) == 0);
  read_guest(g_thread->tls_gva, buf, sizeof(buf));
  CHECK(fixture_libnx_read_response(buf, &view) && view.num_move_handles == 1);
  g_nvdrv = view.move_handles[0];
  uint32_t param[3] = {1, 1, 0};
  CHECK(nv_ioctl(1, IOWR(0x01, 0x09, 12), param) == NV_OK && param[2] == 0x1000);
}

static void test_files(void) {
  restart();
  uint32_t error = 0;
  CHECK(open_path("/dev/nvhost-nvjpg", 17, &error) == 0 && error == NV_NO_DEVICE);
  CHECK(open_path("/dev/nvma", 9, &error) == 0 && error == NV_NO_DEVICE);
  char longest[65];
  memset(longest, 'x', sizeof(longest));
  CHECK(open_path(longest, 64, &error) == 0 && error == NV_NO_DEVICE);
  CHECK(open_path(longest, 65, &error) == 0 && error == NV_NO_DEVICE);
  /* With a terminator, as some clients send it. */
  CHECK(open_path("/dev/nvmap", 11, &error) == 1 && error == NV_OK);
  const Message no_buffer = {.command = 0};
  Fixture_Libnx_Response view;
  CHECK(command(&no_buffer, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  const Message bad_buffer = {.command = 0, .plain_in = 1, .in_count = 1, .in = {{UNMAPPED, 10}}};
  CHECK(command(&bad_buffer, NULL, 0, &view) == KERNEL_INVALID_MEMORY_STATE);

  for (uint32_t file = 2; file <= 64; file++) CHECK(open_device("/dev/nvmap") == file);
  CHECK(open_path("/dev/nvmap", 10, &error) == 0 && error == NV_NO_MEMORY);
  CHECK(close_file(7) == NV_OK && close_file(7) == NV_BAD_PARAMETER);
  CHECK(close_file(0) == NV_BAD_PARAMETER && close_file(65) == NV_BAD_PARAMETER);
  uint32_t create[2] = {0x1000, 0};
  CHECK(nv_ioctl(7, NVMAP_CREATE, create) == NV_BAD_PARAMETER);
  CHECK(open_device("/dev/nvmap") == 7); /* lowest free */
  uint32_t handle = 0;
  CHECK(query_event(7, 0, &handle) == NV_BAD_PARAMETER); /* nvmap has no events */
  CHECK(query_event(65, 0, &handle) == NV_BAD_PARAMETER);
}

static void test_ioctl_plumbing(void) {
  restart();
  const Buffer none = {0, 0};
  const uint32_t file = open_device("/dev/nvmap");
  uint32_t args[16] = {0x1000, 0xFFFFFFFFu};
  /* Unknown, and known only on another device. */
  CHECK(nv_ioctl(file, IOWR(0x01, 0x7F, 8), args) == NV_NOT_IMPLEMENTED);
  CHECK(nv_ioctl(file, IOWR(0x00, 0x14, 8), args) == NV_NOT_IMPLEMENTED);
  CHECK(args[0] == 0x1000 && args[1] == 0xFFFFFFFFu);
  /* Too small, exact, and larger than needed. */
  CHECK(nv_ioctl(file, IOWR(0x01, 0x01, 4), args) == NV_INVALID_SIZE);
  CHECK(nv_ioctl(file, IOWR(0x01, 0x01, 8), args) == NV_OK && args[1] == 1);
  args[15] = 0x1234;
  CHECK(nv_ioctl(file, IOWR(0x01, 0x01, 64), args) == NV_OK && args[1] == 2 && args[15] == 0x1234);
  static uint8_t largest[0x3FFF];
  largest[0] = 1;
  largest[0x3FFE] = 0x77;
  CHECK(nv_ioctl(file, IOWR(0x01, 0x01, 0x3FFF), largest) == NV_OK);
  CHECK(largest[4] == 3 && largest[0x3FFE] == 0x77);

  /* The direction decides the copies: in only leaves the guest's argument
   * alone, out only hides what it held. */
  uint32_t in_only[2] = {0x1000, 0x5555};
  CHECK(nv_ioctl(file, IOW(0x01, 0x01, 8), in_only) == NV_OK && in_only[1] == 0x5555);
  uint32_t out_only[2] = {0x1000, 0};
  CHECK(nv_ioctl(file, IOR(0x01, 0x01, 8), out_only) == NV_BAD_PARAMETER && out_only[0] == 0);

  /* Pointer descriptors. */
  uint32_t pointers[2] = {0x1000, 0};
  CHECK(ioctl_ex(1, file, NVMAP_CREATE, pointers, none, true) == NV_OK);
  CHECK(g_ioctl_result == 0 && pointers[1] == 5);

  /* Buffers the driver cannot use fail the command itself. */
  const uint32_t data[2] = {file, NVMAP_CREATE};
  Message m = {.command = 1, .data = data, .data_size = 8, .in_count = 1, .out_count = 1,
               .in = {{UNMAPPED, 8}}, .out = {{ARG_GVA, 8}}};
  Fixture_Libnx_Response view;
  CHECK(command(&m, NULL, 0, &view) == KERNEL_INVALID_MEMORY_STATE);
  m.in[0] = (Buffer){ARG_GVA, 4}; /* shorter than the request word says */
  CHECK(command(&m, NULL, 0, &view) == CMIF_PRECONDITION);
  m.in[0] = (Buffer){ARG_GVA, 8};
  m.out[0] = (Buffer){UNMAPPED, 8};
  CHECK(command(&m, NULL, 0, &view) == KERNEL_INVALID_MEMORY_STATE);
  const Message short_data = {.command = 1, .data = data, .data_size = 4, .no_slack = true};
  CHECK(command(&short_data, NULL, 0, &view) == CMIF_INVALID_REQUEST);
}

/* ------------------------------------------------------------------ */
/* nvmap.                                                               */
/* ------------------------------------------------------------------ */

typedef struct Alloc_Args {
  uint32_t handle, heap_mask, flags, align;
  uint8_t kind, pad[7];
  uint64_t address;
} Alloc_Args;
typedef struct Free_Args {
  uint32_t handle, pad;
  uint64_t address;
  uint32_t size, flags;
} Free_Args;
#define NVMAP_ALLOC IOWR(0x01, 0x04, 32)
#define NVMAP_FREE IOWR(0x01, 0x05, 24)
#define NVMAP_PARAM IOWR(0x01, 0x09, 12)

static uint32_t create_object(uint32_t file, uint32_t size, uint32_t align, uint8_t kind) {
  uint32_t create[2] = {size, 0};
  CHECK(nv_ioctl(file, NVMAP_CREATE, create) == NV_OK);
  Alloc_Args alloc = {.handle = create[1], .flags = 1, .align = align, .kind = kind,
                      .address = MEMORY_GVA};
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &alloc) == NV_OK);
  return create[1];
}

static uint32_t nvmap_param(uint32_t file, uint32_t handle, uint32_t param, uint32_t *out) {
  uint32_t args[3] = {handle, param, 0};
  const uint32_t error = nv_ioctl(file, NVMAP_PARAM, args);
  *out = args[2];
  return error;
}

static void test_nvmap(void) {
  restart();
  const uint32_t file = open_device("/dev/nvmap");
  uint32_t create[2] = {0, 0};
  CHECK(nv_ioctl(file, NVMAP_CREATE, create) == NV_BAD_PARAMETER);
  create[0] = 0x2345;
  CHECK(nv_ioctl(file, NVMAP_CREATE, create) == NV_OK && create[1] == 1);

  /* nvMapCreate: ALLOC with the caller's memory, then GET_ID. */
  Alloc_Args alloc = {.handle = 1, .flags = 3, .align = 0x20, .kind = 0xFE, .address = MEMORY_GVA};
  Alloc_Args bad = alloc;
  bad.handle = 2;
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &bad) == NV_BAD_PARAMETER);
  bad = alloc;
  bad.align = 0x3000;
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &bad) == NV_BAD_PARAMETER);
  bad = alloc;
  bad.address += 8;
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &bad) == NV_BAD_PARAMETER);
  bad.address = 0;
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &bad) == NV_BAD_PARAMETER);
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &alloc) == NV_OK && alloc.align == 0x1000);
  CHECK(nv_ioctl(file, NVMAP_ALLOC, &alloc) == NV_ALREADY_ALLOCATED);
  uint32_t get_id[2] = {0, 1};
  CHECK(nv_ioctl(file, IOWR(0x01, 0x0E, 8), get_id) == NV_OK && get_id[0] == 1);
  get_id[1] = 9;
  CHECK(nv_ioctl(file, IOWR(0x01, 0x0E, 8), get_id) == NV_BAD_PARAMETER);
  CHECK(get_id[0] == 0xFFFFFFFFu); /* copied back though it failed */

  uint32_t value = 0;
  CHECK(nvmap_param(file, 1, 1, &value) == NV_OK && value == 0x2345);
  CHECK(nvmap_param(file, 1, 2, &value) == NV_OK && value == 0x1000);
  CHECK(nvmap_param(file, 1, 3, &value) == NV_BAD_PARAMETER);
  CHECK(nvmap_param(file, 1, 4, &value) == NV_OK && value == 0x40000000u);
  CHECK(nvmap_param(file, 1, 5, &value) == NV_OK && value == 0xFE);
  CHECK(nvmap_param(file, 1, 6, &value) == NV_BAD_PARAMETER);
  CHECK(nvmap_param(file, 0, 1, &value) == NV_BAD_PARAMETER);
  CHECK(nvmap_param(file, 4097, 1, &value) == NV_BAD_PARAMETER);

  /* A second reference; the memory comes back with the last. */
  uint32_t from_id[2] = {1, 0};
  CHECK(nv_ioctl(file, IOWR(0x01, 0x03, 8), from_id) == NV_OK && from_id[1] == 1);
  from_id[0] = 2;
  CHECK(nv_ioctl(file, IOWR(0x01, 0x03, 8), from_id) == NV_BAD_PARAMETER);
  Free_Args release = {.handle = 1, .address = 0x5555};
  CHECK(nv_ioctl(file, NVMAP_FREE, &release) == NV_OK);
  CHECK(release.address == 0 && release.size == 0x2345 && release.flags == 1);
  CHECK(nv_ioctl(file, NVMAP_FREE, &release) == NV_OK && release.address == MEMORY_GVA);
  CHECK(nv_ioctl(file, NVMAP_FREE, &release) == NV_BAD_PARAMETER);

  /* What hardware refuses. */
  static const uint32_t refused[] = {0x02, 0x06, 0x07, 0x08, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F, 0x10, 0x11};
  for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
    CHECK(nv_ioctl(file, 0x100u | refused[i], NULL) == NV_NOT_SUPPORTED);
  }

  /* Objects outlive the file; 4096 of them fit. */
  create[0] = 0x1000;
  for (uint32_t i = 1; i <= 4096; i++) {
    CHECK(nv_ioctl(file, NVMAP_CREATE, create) == NV_OK && create[1] == i);
  }
  CHECK(nv_ioctl(file, NVMAP_CREATE, create) == NV_NO_MEMORY);
  CHECK(close_file(file) == NV_OK);
  CHECK(nvmap_param(open_device("/dev/nvmap"), 4096, 1, &value) == NV_OK && value == 0x1000);
}

/* ------------------------------------------------------------------ */
/* nvhost-ctrl.                                                         */
/* ------------------------------------------------------------------ */

typedef struct Wait_Args {
  uint32_t id, threshold;
  int32_t timeout;
  uint32_t value;
} Wait_Args;
#define SYNCPT_READ IOWR(0x00, 0x14, 8)
#define SYNCPT_INCR IOWR(0x00, 0x15, 4)
#define SYNCPT_WAIT IOWR(0x00, 0x16, 12)
#define SYNCPT_WAITEX IOWR(0x00, 0x19, 16)
#define SYNCPT_READ_MAX IOWR(0x00, 0x1A, 8)
#define CLEAR_EVENT_WAIT IOWR(0x00, 0x1C, 4)
#define WAIT_EVENT IOWR(0x00, 0x1D, 16)
#define WAIT_EVENT_EX IOWR(0x00, 0x1E, 16)
#define ALLOC_EVENT IOWR(0x00, 0x1F, 4)
#define FREE_EVENT IOWR(0x00, 0x20, 4)

static uint32_t ioctl_u32(uint32_t file, uint32_t request, uint32_t value) {
  return nv_ioctl(file, request, &value);
}

static uint32_t syncpoint(uint32_t file, uint32_t request, uint32_t id) {
  uint32_t args[2] = {id, 0};
  CHECK(nv_ioctl(file, request, args) == NV_OK);
  return args[1];
}

static uint32_t wait_event(uint32_t file, uint32_t request, Wait_Args *args, uint32_t id,
                           uint32_t threshold, int32_t timeout, uint32_t value) {
  *args = (Wait_Args){id, threshold, timeout, value};
  return nv_ioctl(file, request, args);
}

static void test_ctrl_syncpoints(void) {
  restart();
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  CHECK(syncpoint(ctrl, SYNCPT_READ, 20) == 0);
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 20) == NV_OK);
  CHECK(ioctl_u32(ctrl, 0x40040015u, 20) == NV_OK); /* switchbrew's request word */
  CHECK(syncpoint(ctrl, SYNCPT_READ, 20) == 2 && syncpoint(ctrl, SYNCPT_READ_MAX, 20) == 2);
  uint32_t bad[2] = {192, 0};
  CHECK(nv_ioctl(ctrl, SYNCPT_READ, bad) == NV_BAD_PARAMETER);
  CHECK(nv_ioctl(ctrl, SYNCPT_READ_MAX, bad) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 192) == NV_BAD_PARAMETER);

  /* The blocking waits: reached, or a timeout at once. */
  Wait_Args w;
  CHECK(wait_event(ctrl, SYNCPT_WAIT, &w, 20, 2, -1, 0) == NV_OK);
  CHECK(wait_event(ctrl, SYNCPT_WAIT, &w, 20, 3, -1, 0) == NV_TIMEOUT);
  CHECK(wait_event(ctrl, SYNCPT_WAITEX, &w, 20, 1, -1, 0) == NV_OK && w.value == 2);
  CHECK(wait_event(ctrl, SYNCPT_WAITEX, &w, 20, 3, 500, 0) == NV_TIMEOUT && w.value == 2);
  CHECK(wait_event(ctrl, SYNCPT_WAITEX, &w, 192, 3, 500, 7) == NV_BAD_PARAMETER);
  CHECK(wait_event(ctrl, SYNCPT_WAIT, &w, 192, 3, 500, 0) == NV_BAD_PARAMETER);
  CHECK(g_thread->run_state == THREAD_RUNNABLE);

  static uint8_t config[0x183];
  CHECK(nv_ioctl(ctrl, IOWR(0x00, 0x1B, 0x183), config) == NV_NOT_SUPPORTED);
}

/* libnx's nvFenceWait: ALLOC_EVENT, QueryEvent, WAIT_EVENT_EX. */
static void test_ctrl_wait_event_ex(void) {
  restart();
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  uint32_t handle = 0;
  Wait_Args w;
  CHECK(query_event(ctrl, NEW_EVENT | 5, &handle) == NV_BAD_PARAMETER);
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 1, -1, 5) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 5) == NV_OK);
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 5) == NV_BUSY);
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 64) == NV_BAD_PARAMETER);
  CHECK(query_event(ctrl, NEW_EVENT | 64, &handle) == NV_BAD_PARAMETER);
  CHECK(query_event(ctrl, NEW_EVENT | 5, &handle) == NV_OK && !signaled(handle));

  /* Reached: success, the value, and the slot stays idle. */
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 0, -1, 5) == NV_OK && w.value == 0);
  /* A poll arms nothing. */
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 1, 0, 5) == NV_TIMEOUT && w.value == 0);
  /* Not reached: armed, and busy until it is over. */
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 2, -1, 5) == NV_TIMEOUT);
  CHECK(w.value == (5u | 20u << 4));
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 2, -1, 5) == NV_BUSY);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 5) == NV_BUSY);
  for (int i = 0; i < 3; i++) CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 21) == NV_OK);
  CHECK(!signaled(handle)); /* another syncpoint, though past the threshold */
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 20) == NV_OK);
  CHECK(!signaled(handle));
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 20) == NV_OK);
  CHECK(signaled(handle));

  /* Arming again drops the old signal. */
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 3, -1, 5) == NV_TIMEOUT);
  CHECK(!signaled(handle));
  /* Giving up: libnx passes the new-style id. Later work signals nothing. */
  CHECK(ioctl_u32(ctrl, CLEAR_EVENT_WAIT, NEW_EVENT | 5) == NV_OK);
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 20) == NV_OK && !signaled(handle));
  /* Clearing also drops a signal that came just before. */
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, 20, 4, -1, 5) == NV_TIMEOUT);
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 20) == NV_OK && signaled(handle));
  CHECK(ioctl_u32(ctrl, CLEAR_EVENT_WAIT, 5) == NV_OK && !signaled(handle));
  CHECK(ioctl_u32(ctrl, CLEAR_EVENT_WAIT, 6) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(ctrl, CLEAR_EVENT_WAIT, 64) == NV_BAD_PARAMETER);

  /* Freed: the handle stays valid and silent, then the slot is reusable. */
  CHECK(events_in_use() == 1);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 5) == NV_OK);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 5) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 64) == NV_BAD_PARAMETER);
  CHECK(!signaled(handle) && events_in_use() == 1);
  CHECK(close_handle(handle) == 0 && events_in_use() == 0);
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 5) == NV_OK);
  uint32_t other = 0;
  CHECK(query_event(ctrl, NEW_EVENT | 5, &handle) == NV_OK);
  CHECK(query_event(ctrl, 5, &other) == NV_OK && other != handle); /* old-style id */
  CHECK(close_handle(handle) == 0 && !signaled(other) && close_handle(other) == 0);
  for (int i = 0; i < 1000; i++) { /* more than there are event slots */
    CHECK(query_event(ctrl, NEW_EVENT | 5, &handle) == NV_OK && close_handle(handle) == 0);
  }
  CHECK(events_in_use() == 1);
}

static void test_ctrl_wait_event(void) {
  restart();
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  Wait_Args w;
  uint32_t handle = 0;
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, 192, 1, -1, 0) == NV_BAD_PARAMETER);
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, 30, 0, -1, 0) == NV_OK && w.value == 0);
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, 30, 1, 0, 0) == NV_TIMEOUT && w.value == 0);
  CHECK(events_in_use() == 0);
  /* The driver picks a slot and names it in the id. */
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 1) == NV_OK);
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, 30, 1, -1, 0) == NV_TIMEOUT);
  CHECK(w.value == (NEW_EVENT | 30u << 16 | 1u)); /* the idle one first */
  CHECK(query_event(ctrl, w.value, &handle) == NV_OK);
  for (uint32_t i = 0; i < 63; i++) {
    CHECK(wait_event(ctrl, WAIT_EVENT, &w, 31, i + 1u, -1, 0) == NV_TIMEOUT);
    CHECK((w.value & 0xFFFFu) == (i == 0 ? 0u : i + 1u));
  }
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, 31, 9, -1, 0) == NV_NO_MEMORY);
  CHECK(ioctl_u32(ctrl, SYNCPT_INCR, 30) == NV_OK && signaled(handle));

  /* FREE_EVENT_BATCH: frees what it can, reports the first problem. */
  uint64_t mask = 1u << 1 | 1u << 2; /* idle, armed */
  CHECK(nv_ioctl(ctrl, IOWR(0x00, 0x21, 8), &mask) == NV_BUSY);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 1) == NV_BAD_PARAMETER); /* it was freed */
  mask = (uint64_t)1 << 63;
  CHECK(ioctl_u32(ctrl, CLEAR_EVENT_WAIT, 63) == NV_OK);
  CHECK(nv_ioctl(ctrl, IOWR(0x00, 0x21, 8), &mask) == NV_OK);
  CHECK(nv_ioctl(ctrl, IOWR(0x00, 0x21, 8), &mask) == NV_BAD_PARAMETER);

  /* Slots go with the last nvhost-ctrl file. */
  const uint32_t second = open_device("/dev/nvhost-ctrl");
  CHECK(close_file(ctrl) == NV_OK && events_in_use() == 63); /* 62 slots, 1 guest handle */
  CHECK(close_file(second) == NV_OK && events_in_use() == 1);
  CHECK(close_handle(handle) == 0 && events_in_use() == 0);

  /* No kernel event left. */
  const uint32_t third = open_device("/dev/nvhost-ctrl");
  while (event_pool_create(&emu.hle.events) != EVENT_NO_SLOT) {
  }
  CHECK(ioctl_u32(third, ALLOC_EVENT, 0) == NV_NO_MEMORY);
  CHECK(wait_event(third, WAIT_EVENT, &w, 31, 9, -1, 0) == NV_NO_MEMORY);
}

/* A full handle table fails QueryEvent and leaks nothing. */
static void test_query_event_without_handles(void) {
  restart();
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 0) == NV_OK);
  uint32_t filler = 0;
  while (error_is_ok(handle_table_add(&emu.hle.handles, KERNEL_OBJECT_THREAD, 0, &filler))) {
  }
  const uint32_t data[2] = {ctrl, NEW_EVENT};
  const Message m = {.command = 4, .data = data, .data_size = 8};
  Fixture_Libnx_Response view;
  CHECK(command(&m, NULL, 0, &view) == KERNEL_OUT_OF_HANDLES);
  CHECK(ioctl_u32(ctrl, FREE_EVENT, 0) == NV_OK && events_in_use() == 0);
}

/* ------------------------------------------------------------------ */
/* nvhost-ctrl-gpu.                                                     */
/* ------------------------------------------------------------------ */

static void test_ctrl_gpu(void) {
  restart();
  const uint32_t gpu = open_device("/dev/nvhost-ctrl-gpu");
  uint32_t value = 0;
  CHECK(nv_ioctl(gpu, IOR(0x47, 0x01, 4), &value) == NV_OK && value != 0);

  static const uint32_t zcull_expected[10] = {0x20, 0x20, 0x400, 0x800, 0x20,
                                              0x20, 0xC0, 0x20,  0x40,  0x10};
  uint32_t zcull[10];
  CHECK(nv_ioctl(gpu, IOR(0x47, 0x02, 40), zcull) == NV_OK);
  CHECK(memcmp(zcull, zcull_expected, sizeof(zcull)) == 0);

  /* The structure word by word, u64 fields as low and high. */
  static const uint32_t expected[40] = {
      0x120, 0xB, 0xA1, 1, 0x40000, 0, 0, 0, 2, 0x20, 0x20000, 0x20000, 0x1B, 0x30000, 1, 0x503,
      0x503, 0x80, 0x28, 0, 0x55, 0, 0x902D, 0xB197, 0xB1C0, 0xB06F, 0xA140, 0xB0B5, 1, 0, 2, 1, 0,
      1, 0x21D70, 0, 0x30326D67, 0x62, 0, 0};
  uint32_t args[44] = {0xA0, 0, 1, 0};
  CHECK(nv_ioctl(gpu, IOWR(0x47, 0x05, 176), args) == NV_OK);
  CHECK(args[0] == 160 && args[1] == 0 && args[2] == 1);
  CHECK(memcmp(args + 4, expected, sizeof(expected)) == 0);
  /* Ioctl3 answers in the second buffer as well, as far as it goes. */
  uint32_t copy[40];
  memset(copy, 0, sizeof(copy));
  write_guest(INLINE_GVA, copy, sizeof(copy));
  CHECK(ioctl_ex(12, gpu, IOWR(0x47, 0x05, 176), args, (Buffer){INLINE_GVA, 160}, false) == NV_OK);
  read_guest(INLINE_GVA, copy, sizeof(copy));
  CHECK(memcmp(copy, expected, sizeof(expected)) == 0);
  memset(copy, 0, sizeof(copy));
  write_guest(INLINE_GVA, copy, sizeof(copy));
  CHECK(ioctl_ex(12, gpu, IOWR(0x47, 0x05, 176), args, (Buffer){INLINE_GVA, 8}, false) == NV_OK);
  read_guest(INLINE_GVA, copy, sizeof(copy));
  CHECK(copy[1] == 0xB && copy[2] == 0);
  CHECK(ioctl_ex(12, gpu, IOWR(0x47, 0x05, 176), args, (Buffer){UNMAPPED, 160}, false) ==
        NV_INVALID_ADDRESS);

  uint32_t masks[6] = {8, 0, 0, 0, 0xFF, 0xFF};
  CHECK(ioctl_ex(12, gpu, IOWR(0x47, 0x06, 24), masks, (Buffer){INLINE_GVA, 8}, false) == NV_OK);
  CHECK(masks[4] == 3 && masks[5] == 0);
  read_guest(INLINE_GVA, copy, 8);
  CHECK(copy[0] == 3 && copy[1] == 0);

  uint32_t slot[2] = {0, 0};
  CHECK(nv_ioctl(gpu, IOR(0x47, 0x14, 8), slot) == NV_OK && slot[0] == 7 && slot[1] == 1);
  uint32_t zbc[11] = {0};
  CHECK(nv_ioctl(gpu, IOW(0x47, 0x03, 44), zbc) == NV_OK);
  uint32_t table[13] = {0};
  CHECK(nv_ioctl(gpu, IOWR(0x47, 0x04, 52), table) == NV_NOT_IMPLEMENTED);

  /* 1.02 GHz of virtual time in 1.625 ns ticks: a second is 615384615. */
  uint64_t time[2] = {0, 0};
  emu.scheduler.vt = 1020000000u;
  g_thread->clock_vt = 0;
  emu.scheduler.current_base = emu.scheduler.vt;
  CHECK(nv_ioctl(gpu, IOR(0x47, 0x1C, 16), time) == NV_OK);
  CHECK(time[0] >= 615384615u && time[0] < 615384615u + 100000u && time[1] == 0);
}

/* ------------------------------------------------------------------ */
/* nvhost-as-gpu.                                                       */
/* ------------------------------------------------------------------ */

typedef struct Space_Args {
  uint32_t pages, page_size, flags, pad;
  uint64_t offset;
} Space_Args;
typedef struct Map_Args {
  uint32_t flags, kind, handle, page_size;
  uint64_t buffer_offset, size, offset;
} Map_Args;
typedef struct Region {
  uint64_t offset;
  uint32_t page_size, pad;
  uint64_t pages;
} Region;
typedef struct Regions_Args {
  uint64_t buffer;
  uint32_t size, pad;
  Region regions[2];
} Regions_Args;
typedef struct As_Ex_Args {
  uint32_t first, as_fd, third, reserved;
  uint64_t start, end, split;
} As_Ex_Args;
#define AS_ALLOC_SPACE IOWR(0x41, 0x02, 24)
#define AS_FREE_SPACE IOWR(0x41, 0x03, 16)
#define AS_MAP IOWR(0x41, 0x06, 40)
#define AS_UNMAP IOWR(0x41, 0x05, 8)
#define AS_REGIONS IOWR(0x41, 0x08, 64)
#define AS_ALLOC_EX IOW(0x41, 0x09, 40)

/* nvAddressSpaceCreate. */
static uint32_t create_space(uint32_t big_page_size) {
  const uint32_t file = open_device("/dev/nvhost-as-gpu");
  As_Ex_Args init = {.first = 1, .third = big_page_size};
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &init) == NV_OK);
  return file;
}

static uint32_t map(uint32_t file, Map_Args args, uint64_t *out_offset) {
  const uint32_t error = nv_ioctl(file, AS_MAP, &args);
  *out_offset = args.offset;
  return error;
}

static uint32_t unmap(uint32_t file, uint64_t offset) { return nv_ioctl(file, AS_UNMAP, &offset); }

static uint32_t free_space(uint32_t file, uint64_t offset, uint32_t pages, uint32_t page_size) {
  struct {
    uint64_t offset;
    uint32_t pages, page_size;
  } args = {offset, pages, page_size};
  return nv_ioctl(file, AS_FREE_SPACE, &args);
}

static void test_as_setup(void) {
  restart();
  uint32_t file = open_device("/dev/nvhost-as-gpu");
  /* Nothing before ALLOC_AS. */
  Regions_Args r = {0};
  Space_Args s = {.pages = 1, .page_size = 0x1000};
  uint64_t offset = 0;
  uint32_t channel = open_device("/dev/nvhost-gpu");
  CHECK(nv_ioctl(file, AS_REGIONS, &r) == NV_INVALID_STATE);
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_INVALID_STATE);
  CHECK(free_space(file, 0x1000, 1, 0x1000) == NV_INVALID_STATE);
  CHECK(map(file, (Map_Args){.handle = 1}, &offset) == NV_INVALID_STATE);
  CHECK(unmap(file, 0x1000) == NV_INVALID_STATE);
  CHECK(nv_ioctl(file, IOW(0x41, 0x01, 4), &channel) == NV_INVALID_STATE);

  /* Both descriptions of ALLOC_AS_EX, and neither. */
  static const struct {
    uint32_t first, third, expected;
  } cases[] = {{1, 0x10000, 0x10000}, {0x10000, 1, 0x10000}, {0x20000, 0, 0x20000}, {0, 0, 0x20000}};
  for (uint32_t i = 0; i < 4; i++) {
    CHECK(close_file(file) == NV_OK);
    file = open_device("/dev/nvhost-as-gpu");
    As_Ex_Args init = {.first = cases[i].first, .third = cases[i].third};
    CHECK(nv_ioctl(file, AS_ALLOC_EX, &init) == NV_OK);
    CHECK(nv_ioctl(file, AS_ALLOC_EX, &init) == NV_INVALID_STATE);
    CHECK(nv_ioctl(file, AS_REGIONS, &r) == NV_OK);
    CHECK(r.size == 48 && r.regions[0].page_size == 0x1000);
    CHECK(r.regions[1].page_size == cases[i].expected);
    CHECK(r.regions[0].offset != 0);
    CHECK(r.regions[0].offset + r.regions[0].pages * 0x1000 == r.regions[1].offset);
  }
  /* The older ALLOC_AS. */
  CHECK(close_file(file) == NV_OK);
  file = open_device("/dev/nvhost-as-gpu");
  uint32_t alloc[4] = {0x30000, 0, 0, 0};
  CHECK(nv_ioctl(file, IOWR(0x41, 0x07, 16), alloc) == NV_BAD_PARAMETER);
  alloc[0] = 0;
  CHECK(nv_ioctl(file, IOWR(0x41, 0x07, 16), alloc) == NV_OK);
  CHECK(nv_ioctl(file, AS_REGIONS, &r) == NV_OK && r.regions[1].page_size == 0x20000);

  /* The guest's own range, also through Ioctl3. */
  CHECK(close_file(file) == NV_OK);
  file = open_device("/dev/nvhost-as-gpu");
  As_Ex_Args own = {.first = 0x10000, .start = 0x100000, .split = 0x100000, .end = 0x400000};
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &own) == NV_BAD_PARAMETER); /* start == split */
  own.split = 0x200800;
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &own) == NV_BAD_PARAMETER);
  own.split = 0x400000;
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &own) == NV_BAD_PARAMETER);
  own.split = 0x200000;
  own.end = ((uint64_t)1 << 40) + 0x1000;
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &own) == NV_BAD_PARAMETER);
  own.end = 0x400000;
  CHECK(nv_ioctl(file, AS_ALLOC_EX, &own) == NV_OK);
  Region regions[2];
  CHECK(ioctl_ex(12, file, AS_REGIONS, &r, (Buffer){INLINE_GVA, 48}, false) == NV_OK);
  read_guest(INLINE_GVA, regions, sizeof(regions));
  CHECK(memcmp(regions, r.regions, sizeof(regions)) == 0);
  CHECK(regions[0].offset == 0x100000 && regions[0].pages == 0x100);
  CHECK(regions[1].offset == 0x200000 && regions[1].pages == 0x20);
  CHECK(ioctl_ex(12, file, AS_REGIONS, &r, (Buffer){UNMAPPED, 48}, false) == NV_INVALID_ADDRESS);

  /* Exactly what was reported can be allocated, then nothing more. */
  s = (Space_Args){.pages = 0x100, .page_size = 0x1000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == 0x100000);
  s = (Space_Args){.pages = 1, .page_size = 0x1000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_NO_MEMORY);
  s = (Space_Args){.pages = 0x21, .page_size = 0x10000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_NO_MEMORY);
  s = (Space_Args){.pages = 0x20, .page_size = 0x10000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == 0x200000);

  /* Eight address spaces. */
  for (int i = 0; i < 7; i++) (void)open_device("/dev/nvhost-as-gpu");
  uint32_t error = 0;
  CHECK(open_path("/dev/nvhost-as-gpu", 18, &error) == 0 && error == NV_NO_MEMORY);
}

static void test_as_ranges(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  const uint32_t file = create_space(0x10000);
  const uint32_t other = create_space(0x10000);
  Regions_Args r = {0};
  CHECK(nv_ioctl(file, AS_REGIONS, &r) == NV_OK);
  const uint64_t small = r.regions[0].offset;
  const uint64_t big = r.regions[1].offset;

  /* Reservations. */
  Space_Args s = {.pages = 0, .page_size = 0x1000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s = (Space_Args){.pages = 1, .page_size = 0x20000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s = (Space_Args){.pages = 1, .page_size = 0x1000, .offset = 0x3000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s = (Space_Args){.pages = 3, .page_size = 0x1000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == small);
  s = (Space_Args){.pages = 1, .page_size = 0x1000, .offset = 0x10000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == small + 0x10000);
  s = (Space_Args){.pages = 4, .page_size = 0x1000}; /* fits the gap between them */
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == small + 0x3000);
  s = (Space_Args){.pages = 2, .page_size = 0x10000, .flags = 1, .offset = big + 0x40000};
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_OK && s.offset == big + 0x40000);
  s.offset += 0x10000;
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_NO_MEMORY); /* overlaps */
  s.offset = big + 0x800;
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s.offset = 0;
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s.offset = 0xFFFFFFFFFFFF0000u;
  CHECK(nv_ioctl(file, AS_ALLOC_SPACE, &s) == NV_BAD_PARAMETER);
  s.offset = big + 0x40000; /* free in the other space */
  CHECK(nv_ioctl(other, AS_ALLOC_SPACE, &s) == NV_OK);

  /* Automatic mappings: by page size, lowest first, around reservations. */
  const uint32_t object = create_object(nvmap, 0x18000, 0x10000, 0x10);
  const uint32_t fine = create_object(nvmap, 0x2800, 0x1000, 0);
  uint64_t a = 0, b = 0, c = 0, d = 0;
  CHECK(map(file, (Map_Args){.kind = 0xFFFFFFFFu, .handle = object}, &a) == NV_OK && a == big);
  CHECK(map(file, (Map_Args){.kind = 0xFE, .handle = object, .page_size = 0x10000}, &b) == NV_OK);
  CHECK(b == big + 0x20000); /* the first is 1.5 big pages long */
  CHECK(map(file, (Map_Args){.kind = 0, .handle = fine}, &c) == NV_OK);
  CHECK(c == small + 0x7000); /* after [0, 3) and [3, 7) pages */
  CHECK(map(file, (Map_Args){.kind = 0, .handle = fine, .offset = 0x100000}, &d) == NV_OK);
  CHECK((d & 0xFFFFF) == 0 && d > c);

  /* What a mapping records, for Phase 4. */
  const Nvhost_As_Table *table = &emu.nvdrv->address_spaces;
  const Nvhost_As_Range *found = nvhost_as_find_mapping(table, 0, a + 0x17FFF);
  CHECK(found && found->offset == a && found->size == 0x18000 && found->nvmap_handle == object);
  CHECK(found->page_size == 0x10000);
  CHECK(nvhost_as_find_mapping(table, 0, a + 0x18000) == NULL);
  CHECK(nvhost_as_find_mapping(table, 1, a) == NULL);
  CHECK(nvhost_as_find_mapping(table, 0, b)->offset == b);
  CHECK(nvhost_as_find_mapping(table, 0, c + 0x2FFF) != NULL); /* rounded to a page */
  CHECK(nvhost_as_find_mapping(table, 0, small) == NULL);      /* only reserved */

  /* Bad mappings. */
  uint64_t x = 0;
  CHECK(map(file, (Map_Args){.handle = 99}, &x) == NV_BAD_PARAMETER);
  uint32_t bare[2] = {0x1000, 0};
  CHECK(nv_ioctl(nvmap, NVMAP_CREATE, bare) == NV_OK);
  CHECK(map(file, (Map_Args){.handle = bare[1]}, &x) == NV_BAD_PARAMETER); /* no memory yet */
  CHECK(map(file, (Map_Args){.handle = object, .page_size = 0x20000}, &x) == NV_BAD_PARAMETER);
  CHECK(map(file, (Map_Args){.handle = object, .buffer_offset = 0x800}, &x) == NV_BAD_PARAMETER);
  CHECK(map(file, (Map_Args){.handle = object, .buffer_offset = 0x18000}, &x) == NV_BAD_PARAMETER);
  CHECK(map(file, (Map_Args){.handle = object, .buffer_offset = 0x10000, .size = 0x9000}, &x) ==
        NV_BAD_PARAMETER);
  CHECK(map(file, (Map_Args){.handle = object, .size = 0xFFFFFFFFFFFFF000u}, &x) ==
        NV_BAD_PARAMETER);

  /* Fixed mappings live inside a reservation and do not overlap. */
  const uint64_t hole = big + 0x40000;
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = big + 0x80000}, &x) ==
        NV_BAD_PARAMETER);
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = hole + 0x10000}, &x) ==
        NV_BAD_PARAMETER); /* runs out of it */
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = hole + 0x1000}, &x) ==
        NV_BAD_PARAMETER); /* unaligned */
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = hole + 0x10000,
                             .buffer_offset = 0x10000}, &x) == NV_OK && x == hole + 0x10000);
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = hole}, &x) ==
        NV_BAD_PARAMETER); /* overlaps */
  CHECK(map(file, (Map_Args){.flags = 1, .handle = object, .offset = hole, .size = 0x10000}, &x) ==
        NV_OK);

  /* MODIFY: a kind for all of a mapping or any part, any number of times. As
   * deko3d does for the images of one memory block. The mapping stays one. */
  static const struct {
    uint64_t start, size;
    uint32_t expected;
  } k_parts[] = {
      {0, 0x18000, NV_OK},       {0, 0x10000, NV_OK},      {0x8000, 0x8000, NV_OK},
      {0x8000, 0x8000, NV_OK},   {0x10000, 0x8000, NV_OK}, {0, 0, NV_OK},
      {0x10000, 0, NV_OK}, /* to the end */
      {0x10000, 0x9000, NV_BAD_PARAMETER},
      {0x18000, 0, NV_BAD_PARAMETER},
      {0x18000, 0x1000, NV_BAD_PARAMETER},
      {0x20000, 0x1000, NV_BAD_PARAMETER}, /* in the next mapping, b */
      {0x1000, 0xFFFFFFFFFFFFF000u, NV_BAD_PARAMETER},
      {0xFFFFFFFFFFFFF000u, 0x1000, NV_BAD_PARAMETER},
  };
  for (uint32_t i = 0; i < sizeof k_parts / sizeof k_parts[0]; i++) {
    const Map_Args part = {.flags = 0x100, .kind = 0xDB, .page_size = 0x10000,
                           .buffer_offset = k_parts[i].start, .size = k_parts[i].size,
                           .offset = a};
    CHECK(map(file, part, &x) == k_parts[i].expected);
  }
  CHECK(map(file, (Map_Args){.flags = 0x100, .kind = 0xDB, .size = 0x1000,
                             .offset = big + 0x900000}, &x) == NV_BAD_PARAMETER);
  found = nvhost_as_find_mapping(table, 0, a + 0x17FFF);
  CHECK(found && found->offset == a && found->size == 0x18000);

  /* Unmapping needs the start; the hole is used again. */
  CHECK(unmap(file, a + 0x1000) == NV_BAD_PARAMETER);
  CHECK(unmap(other, a) == NV_BAD_PARAMETER);
  CHECK(unmap(file, a) == NV_OK && unmap(file, a) == NV_BAD_PARAMETER);
  uint64_t legacy[3] = {0, object, 0}; /* MAP_BUFFER: flags, handle, offset */
  CHECK(nv_ioctl(file, IOWR(0x41, 0x04, 24), legacy) == NV_OK && legacy[2] == a);

  /* References: CREATE, `legacy`, b and the two in the hole. */
  Free_Args release = {.handle = object};
  CHECK(nv_ioctl(nvmap, NVMAP_FREE, &release) == NV_OK && release.address == 0);
  CHECK(unmap(file, a) == NV_OK && unmap(file, b) == NV_OK);
  uint32_t value = 0;
  CHECK(nvmap_param(nvmap, object, 1, &value) == NV_OK);
  /* Freeing the reservation drops both, and with them the object. */
  CHECK(free_space(file, hole, 1, 0x10000) == NV_BAD_PARAMETER);
  CHECK(free_space(file, hole + 0x10000, 2, 0x10000) == NV_BAD_PARAMETER);
  CHECK(free_space(file, hole, 32, 0x1000) == NV_BAD_PARAMETER);
  CHECK(free_space(file, hole, 2, 0x10000) == NV_OK);
  CHECK(free_space(file, hole, 2, 0x10000) == NV_BAD_PARAMETER);
  CHECK(nvmap_param(nvmap, object, 1, &value) == NV_BAD_PARAMETER);

  /* Closing the file drops the rest. */
  CHECK(nv_ioctl(nvmap, NVMAP_FREE, &(Free_Args){.handle = fine}) == NV_OK);
  CHECK(nvmap_param(nvmap, fine, 1, &value) == NV_OK);
  CHECK(close_file(file) == NV_OK);
  CHECK(nvmap_param(nvmap, fine, 1, &value) == NV_BAD_PARAMETER);

  /* A full table. */
  const uint32_t last = create_object(nvmap, 0x1000, 0x1000, 0);
  for (uint32_t i = 1; i < 8192; i++) { /* `other` holds one */
    Nvhost_As_Range *range = &emu.nvdrv->address_spaces.ranges[i];
    if (range->kind == NVHOST_AS_RANGE_FREE) {
      *range = (Nvhost_As_Range){.kind = NVHOST_AS_RANGE_RESERVATION, .address_space = 7, .size = 1};
    }
  }
  if (emu.nvdrv->address_spaces.ranges[0].kind == NVHOST_AS_RANGE_FREE) {
    CHECK(map(other, (Map_Args){.handle = last}, &x) == NV_OK);
  }
  CHECK(map(other, (Map_Args){.handle = last}, &x) == NV_NO_MEMORY);
  s = (Space_Args){.pages = 1, .page_size = 0x1000};
  CHECK(nv_ioctl(other, AS_ALLOC_SPACE, &s) == NV_NO_MEMORY);
}

/* ------------------------------------------------------------------ */
/* nvhost-gpu.                                                          */
/* ------------------------------------------------------------------ */

typedef struct Fence {
  uint32_t id, value;
} Fence;
typedef struct Gpfifo_Args {
  uint32_t entries, jobs, flags;
  Fence fence;
  uint32_t reserved[3];
} Gpfifo_Args;
typedef struct Submit_Args {
  uint64_t address;
  uint32_t entries, flags;
  Fence fence;
  uint64_t entry[4];
} Submit_Args;
#define GPU_ALLOC_GPFIFO IOWR(0x48, 0x1A, 32)
#define GPU_ALLOC_OBJ IOWR(0x48, 0x09, 16)
#define GPU_KICKOFF IOWR(0x48, 0x1B, 24)
#define SUBMIT_HW 4u           /* hw_format, which libnx always sets */
#define SUBMIT_COUNT 0x100u    /* fence.value increments */

typedef struct Channel {
  uint32_t nvmap, ctrl, as, file;
  uint32_t syncpoint;
} Channel;

/* nvGpuChannelCreate's order. */
static Channel create_channel(void) {
  Channel c;
  c.nvmap = open_device("/dev/nvmap");
  c.ctrl = open_device("/dev/nvhost-ctrl");
  c.as = create_space(0x10000);
  c.file = open_device("/dev/nvhost-gpu");
  CHECK(ioctl_u32(c.file, IOW(0x48, 0x01, 4), c.nvmap) == NV_OK);
  CHECK(ioctl_u32(c.as, IOW(0x41, 0x01, 4), c.file) == NV_OK);
  Gpfifo_Args gpfifo = {.entries = 0x800, .jobs = 1};
  CHECK(nv_ioctl(c.file, GPU_ALLOC_GPFIFO, &gpfifo) == NV_OK);
  c.syncpoint = gpfifo.fence.id;
  CHECK(c.syncpoint != 0);
  uint64_t object[2] = {0xB197, 0xFF};
  CHECK(nv_ioctl(c.file, GPU_ALLOC_OBJ, object) == NV_OK && object[1] == 0);
  uint64_t notifier[3] = {0, 0, 1};
  CHECK(nv_ioctl(c.file, IOWR(0x48, 0x0C, 24), notifier) == NV_OK);
  CHECK(ioctl_u32(c.file, IOW(0x48, 0x0D, 4), 100) == NV_OK);
  return c;
}

/* nvGpuChannelKickoff: `entries` GPFIFO entries through Ioctl2. */
static uint32_t kickoff(const Channel *c, uint32_t entries, uint32_t flags, Fence *fence) {
  uint64_t list[4] = {0x0000100000000000u, 0, 0, 0};
  write_guest(INLINE_GVA, list, sizeof(list));
  Submit_Args args = {.entries = entries, .flags = flags, .fence = *fence};
  const uint32_t error =
      ioctl_ex(11, c->file, GPU_KICKOFF, &args, (Buffer){INLINE_GVA, 8u * entries}, false);
  CHECK(g_ioctl_result == 0);
  *fence = args.fence;
  if (error == NV_OK) CHECK(args.flags == 0);
  return error;
}

static void test_channel_setup(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  const uint32_t as = create_space(0x10000);
  const uint32_t file = open_device("/dev/nvhost-gpu");
  Gpfifo_Args gpfifo = {.entries = 0x800};
  uint64_t object[2] = {0xB197, 0};
  CHECK(nv_ioctl(file, GPU_ALLOC_GPFIFO, &gpfifo) == NV_INVALID_STATE);
  CHECK(nv_ioctl(file, GPU_ALLOC_OBJ, object) == NV_INVALID_STATE);
  Submit_Args submit = {0};
  CHECK(nv_ioctl(file, IOWR(0x48, 0x08, 24), &submit) == NV_INVALID_STATE);
  CHECK(ioctl_u32(file, IOW(0x48, 0x01, 4), as) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(file, IOW(0x48, 0x01, 4), 60) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(as, IOW(0x41, 0x01, 4), nvmap) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(as, IOW(0x41, 0x01, 4), file) == NV_OK);
  CHECK(ioctl_u32(as, IOW(0x41, 0x01, 4), file) == NV_INVALID_STATE);
  gpfifo.entries = 0;
  CHECK(nv_ioctl(file, GPU_ALLOC_GPFIFO, &gpfifo) == NV_BAD_PARAMETER);
  gpfifo.entries = 0x800;
  CHECK(nv_ioctl(file, IOWR(0x48, 0x18, 32), &gpfifo) == NV_OK); /* the older EX */
  CHECK(gpfifo.fence.id == 1 && gpfifo.fence.value == 0);
  CHECK(nv_ioctl(file, GPU_ALLOC_GPFIFO, &gpfifo) == NV_ALREADY_ALLOCATED);
  static const uint32_t classes[] = {0x902D, 0xB197, 0xB1C0, 0xB06F, 0xA140, 0xB0B5};
  for (int i = 0; i < 6; i++) {
    object[0] = classes[i];
    CHECK(nv_ioctl(file, GPU_ALLOC_OBJ, object) == NV_OK);
  }
  object[0] = 0xB198;
  CHECK(nv_ioctl(file, GPU_ALLOC_OBJ, object) == NV_BAD_PARAMETER);

  /* Settings, user data, and no error to report. */
  CHECK(ioctl_u32(file, IOW(0x48, 0x03, 4), 5000) == NV_OK);
  CHECK(ioctl_u32(file, IOW(0x48, 0x1D, 4), 10) == NV_OK);
  uint64_t zcull[2] = {0x1000, 0};
  CHECK(nv_ioctl(file, IOWR(0x48, 0x0B, 16), zcull) == NV_OK);
  uint64_t user = 0x1122334455667788u;
  CHECK(nv_ioctl(file, IOW(0x47, 0x14, 8), &user) == NV_OK);
  user = 0;
  CHECK(nv_ioctl(file, IOR(0x47, 0x15, 8), &user) == NV_OK && user == 0x1122334455667788u);
  uint32_t info[32];
  memset(info, FILL, sizeof(info));
  CHECK(nv_ioctl(file, IOR(0x48, 0x16, 128), info) == NV_OK);
  for (int i = 0; i < 32; i++) CHECK(info[i] == 0);
  uint64_t notification[2] = {1, 1};
  CHECK(nv_ioctl(file, IOWR(0x48, 0x17, 16), notification) == NV_OK);
  CHECK(notification[0] == 0 && notification[1] == 0);

  /* The error notifier exists and stays quiet; the breakpoints do not. */
  uint32_t event = 0, again = 0;
  CHECK(query_event(file, 1, &event) == NV_BAD_PARAMETER);
  CHECK(query_event(file, 2, &event) == NV_BAD_PARAMETER);
  CHECK(query_event(file, 3, &event) == NV_OK && query_event(file, 3, &again) == NV_OK);
  CHECK(!signaled(event) && events_in_use() == 1);

  /* The channel keeps its address space; closing it lets go of it all. */
  const uint32_t mapped = create_object(nvmap, 0x1000, 0x1000, 0);
  uint64_t offset = 0;
  CHECK(map(as, (Map_Args){.handle = mapped}, &offset) == NV_OK);
  CHECK(nv_ioctl(nvmap, NVMAP_FREE, &(Free_Args){.handle = mapped}) == NV_OK);
  uint32_t value = 0;
  CHECK(close_file(as) == NV_OK && nvmap_param(nvmap, mapped, 1, &value) == NV_OK);
  CHECK(close_file(file) == NV_OK && nvmap_param(nvmap, mapped, 1, &value) == NV_BAD_PARAMETER);
  CHECK(close_handle(event) == 0 && close_handle(again) == 0 && events_in_use() == 0);
  uint32_t error = 0;
  for (int i = 0; i < 32; i++) (void)open_device("/dev/nvhost-gpu");
  CHECK(open_path("/dev/nvhost-gpu", 15, &error) == 0 && error == NV_NO_MEMORY);
}

static void test_submit(void) {
  restart();
  const Channel c = create_channel();
  /* libnx: the commands increment twice, and say so. */
  Fence fence = {0, 2};
  CHECK(kickoff(&c, 1, SUBMIT_HW | SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(fence.id == c.syncpoint && fence.value == 2);
  /* Submitted, not finished, until the scheduler's next round. */
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, c.syncpoint) == 0);
  CHECK(syncpoint(c.ctrl, SYNCPT_READ_MAX, c.syncpoint) == 2);
  round_();
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, c.syncpoint) == 2);

  /* FENCE_GET adds the driver's own; with neither, nothing is counted. */
  fence = (Fence){0, 77};
  CHECK(kickoff(&c, 1, 2, &fence) == NV_OK && fence.value == 3);
  fence = (Fence){0, 4};
  CHECK(kickoff(&c, 1, 2 | SUBMIT_COUNT, &fence) == NV_OK && fence.value == 8);
  fence = (Fence){0, 9};
  CHECK(kickoff(&c, 0, 0, &fence) == NV_OK && fence.id == c.syncpoint && fence.value == 8);
  round_();
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, c.syncpoint) == 8);

  /* SUBMIT_GPFIFO, entries behind the argument: the same fence. */
  Submit_Args submit = {.entries = 2, .flags = SUBMIT_COUNT, .fence = {0, 1}, .entry = {1, 2}};
  CHECK(nv_ioctl(c.file, IOWR(0x48, 0x08, 24 + 16), &submit) == NV_OK);
  CHECK(submit.fence.id == c.syncpoint && submit.fence.value == 9 && submit.entry[1] == 2);
  submit.entries = 3; /* only two were passed */
  CHECK(nv_ioctl(c.file, IOWR(0x48, 0x08, 24 + 16), &submit) == NV_INVALID_SIZE);
  submit.entries = 0x801; /* more than the GPFIFO holds */
  CHECK(ioctl_ex(11, c.file, GPU_KICKOFF, &submit, (Buffer){INLINE_GVA, 0x8000}, false) ==
        NV_INVALID_SIZE);
  submit.entries = 2;
  CHECK(ioctl_ex(11, c.file, GPU_KICKOFF, &submit, (Buffer){INLINE_GVA, 8}, false) ==
        NV_INVALID_SIZE);

  /* Input fences are checked. */
  fence = (Fence){c.syncpoint, 1};
  CHECK(kickoff(&c, 1, 1, &fence) == NV_OK && fence.value == 9);
  fence = (Fence){192, 1};
  CHECK(kickoff(&c, 1, 1, &fence) == NV_BAD_PARAMETER);
  fence = (Fence){c.syncpoint, 1};
  CHECK(kickoff(&c, 1, 1 | SUBMIT_COUNT, &fence) == NV_BAD_PARAMETER);
  fence = (Fence){0, 0x7FFFFFFF};
  CHECK(kickoff(&c, 1, 2 | SUBMIT_COUNT, &fence) == NV_BAD_PARAMETER);
  CHECK(syncpoint(c.ctrl, SYNCPT_READ_MAX, c.syncpoint) == 9);

  /* The largest step still completes. */
  fence = (Fence){0, 0x7FFFFFFF};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK && fence.value == 0x80000008u);
  fence = (Fence){0, 0x7FFFFFFF};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK && fence.value == 7);
  round_();
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, c.syncpoint) == 7);
}

typedef struct Pushbuffer {
  Channel c;
  uint32_t object;
  uint64_t gpu_va;
} Pushbuffer;

static uint64_t segment(const Pushbuffer *p, uint32_t offset, uint32_t words) {
  return (p->gpu_va + offset) | (uint64_t)words << 42;
}

/* An object of 64 KiB at MEMORY_GVA, mapped for a new channel. */
static Pushbuffer create_pushbuffer(void) {
  Pushbuffer p = {.c = create_channel()};
  p.object = create_object(p.c.nvmap, 0x10000, 0x1000, 0);
  CHECK(map(p.c.as, (Map_Args){.handle = p.object}, &p.gpu_va) == NV_OK);
  return p;
}

static uint32_t kickoff_segment(const Channel *c, uint64_t entry, uint32_t flags, Fence *fence) {
  write_guest(INLINE_GVA, &entry, 8);
  Submit_Args args = {.entries = 1, .flags = flags, .fence = *fence};
  const uint32_t error = ioctl_ex(11, c->file, GPU_KICKOFF, &args, (Buffer){INLINE_GVA, 8}, false);
  *fence = args.fence;
  return error;
}

static uint32_t guest_u32(uint64_t gva) {
  uint32_t value = 0;
  read_guest(gva, &value, 4);
  return value;
}

/* At `at`: commands that write `payload` to the object's `target`. */
static void put_release(const Pushbuffer *p, uint32_t at, uint32_t target, uint32_t payload) {
  const uint64_t va = p->gpu_va + target;
  const uint32_t words[5] = {0x20040004, (uint32_t)(va >> 32), (uint32_t)va, payload,
                             2 | 1u << 24};
  write_guest(MEMORY_GVA + at, words, sizeof words);
}

static void test_commands(void) {
  restart();
  const Pushbuffer p = create_pushbuffer();
  const Channel *c = &p.c;
  const uint32_t zero = 0;
  write_guest(MEMORY_GVA + 0x8000, &zero, 4);

  /* What the commands write is there when the fence is reached, and nothing
   * has happened before the scheduler's next round. */
  put_release(&p, 0, 0x8000, 0x1234);
  Fence fence = {0, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0);
  round_();
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x1234);
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 1);

  /* Entries behind the argument are read as well. */
  put_release(&p, 0, 0x8000, 0x2345);
  Submit_Args submit = {.entries = 1, .flags = SUBMIT_COUNT, .fence = {0, 1},
                        .entry = {segment(&p, 0, 5)}};
  CHECK(nv_ioctl(c->file, IOWR(0x48, 0x08, 24 + 8), &submit) == NV_OK);
  round_();
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x2345);

  /* An input fence holds the commands back, not the program. */
  put_release(&p, 0, 0x8000, 0x3456);
  fence = (Fence){60, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), 1 | 2, &fence) == NV_OK && fence.value == 3);
  for (int i = 0; i < 3; i++) round_();
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x2345);
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 2);
  CHECK(ioctl_u32(c->ctrl, SYNCPT_INCR, 60) == NV_OK);
  round_();
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x3456);
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 3);

  /* Commands that count for themselves are not counted twice. */
  const uint32_t twice[4] = {0x2001001D, 1 | c->syncpoint << 8, 0x2001001D, 1 | c->syncpoint << 8};
  write_guest(MEMORY_GVA, twice, sizeof twice);
  fence = (Fence){0, 2};
  CHECK(kickoff_segment(c, segment(&p, 0, 4), SUBMIT_COUNT, &fence) == NV_OK && fence.value == 5);
  round_();
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 5);

  /* An entry list the guest does not have: nothing is queued or promised. */
  submit = (Submit_Args){.entries = 1, .flags = 1 | 2, .fence = {60, 1}};
  const uint32_t error = ioctl_ex(11, c->file, GPU_KICKOFF, &submit, (Buffer){UNMAPPED, 8}, false);
  CHECK(error != NV_OK || g_ioctl_result != 0);
  CHECK(syncpoint(c->ctrl, SYNCPT_READ_MAX, c->syncpoint) == 5);
  uint32_t queued = 0;
  for (uint32_t i = 0; i < GPU_CHANNEL_COUNT; i++) {
    queued += 4096 - gpu_channel_room(&emu.nvdrv->gpu, i);
  }
  CHECK(queued == 0);

  /* Timestamps are GPU time, 614.4 MHz against the CPU's 1020. */
  const uint64_t stamped = p.gpu_va + 0x8010;
  const uint32_t timed[5] = {0x20040004, (uint32_t)(stamped >> 32), (uint32_t)stamped, 5, 2};
  write_guest(MEMORY_GVA, timed, sizeof timed);
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK && fence.value == 6);
  const uint64_t time_before = emu.scheduler.vt * 400 / 663;
  round_();
  uint64_t semaphore[2] = {0, 0};
  read_guest(MEMORY_GVA + 0x8010, semaphore, 16);
  CHECK(semaphore[0] == 5);
  CHECK(semaphore[1] >= time_before && semaphore[1] <= emu.scheduler.vt * 400 / 663);

  /* A mapping at an offset of its object; unmapped, the GPU no longer writes. */
  uint64_t part = 0;
  CHECK(map(c->as, (Map_Args){.handle = p.object, .buffer_offset = 0x9000, .size = 0x1000},
            &part) == NV_OK);
  const uint32_t release[5] = {0x20040004, (uint32_t)(part >> 32), (uint32_t)part, 77,
                               2 | 1u << 24};
  write_guest(MEMORY_GVA, release, sizeof release);
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
  round_();
  CHECK(guest_u32(MEMORY_GVA + 0x9000) == 77);
  CHECK(unmap(c->as, part) == NV_OK);
  write_guest(MEMORY_GVA + 0x9000, &zero, 4);
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK && fence.value == 8);
  round_();
  CHECK(guest_u32(MEMORY_GVA + 0x9000) == 0);
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 8);

  /* A channel closed while it waits: its fence is still reached. */
  put_release(&p, 0, 0x8000, 0x9999);
  fence = (Fence){61, 1};
  CHECK(kickoff_segment(c, segment(&p, 0, 5), 1 | 2, &fence) == NV_OK && fence.value == 9);
  round_();
  CHECK(close_file(c->file) == NV_OK);
  round_();
  CHECK(syncpoint(c->ctrl, SYNCPT_READ, c->syncpoint) == 9);
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x3456);

  /* Closing the address space takes its mappings along. */
  CHECK(close_file(c->as) == NV_OK);
  Gpu_Range range;
  uint32_t count = 0;
  for (uint32_t space = 0; space < 8; space++) {
    CHECK(gmmu_translate(&emu.nvdrv->gpu.gmmu, emu.vmm, space, p.gpu_va, 4, VMM_PERM_R, &range, 1,
                         &count)
              .code != RESULT_OK);
  }
}

static void test_full_ring_and_late_completions(void) {
  restart();
  const Channel c = create_channel();
  Fence fence;
  /* A submission takes a segment and a finish in the channel's queue of 4096,
   * and needs room for a wait too. */
  for (uint32_t i = 1; i <= 2047; i++) {
    fence = (Fence){0, 1};
    CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK && fence.value == i);
  }
  fence = (Fence){0, 1};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_BUSY);
  CHECK(syncpoint(c.ctrl, SYNCPT_READ_MAX, c.syncpoint) == 2047); /* nothing was submitted */
  round_(); /* libnx sleeps and tries again */
  fence = (Fence){0, 1};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK && fence.value == 2048);

  /* Closed with that in flight: its fence is still reached, and the
   * syncpoint's next owner carries on from there. */
  CHECK(close_file(c.file) == NV_OK);
  round_();
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, c.syncpoint) == 2048);
  const uint32_t file = open_device("/dev/nvhost-gpu");
  CHECK(ioctl_u32(c.as, IOW(0x41, 0x01, 4), file) == NV_OK);
  Gpfifo_Args gpfifo = {.entries = 1};
  CHECK(nv_ioctl(file, GPU_ALLOC_GPFIFO, &gpfifo) == NV_OK);
  CHECK(gpfifo.fence.id == c.syncpoint && gpfifo.fence.value == 2048);

  /* A record that names no syncpoint is dropped, the next one is not. */
  CHECK(completion_push((Completion_Record){.syncpoint_id = 192, .value = 1}));
  CHECK(completion_push((Completion_Record){.syncpoint_id = 50, .value = 6}));
  round_();
  CHECK(syncpoint(c.ctrl, SYNCPT_READ, 50) == 6);
}

/* ------------------------------------------------------------------ */
/* nvhost-nvdec and nvhost-vic.                                         */
/* ------------------------------------------------------------------ */

#define NVDEC "/dev/nvhost-nvdec"
#define VIC "/dev/nvhost-vic"
#define HOST1X_GET_SYNCPT IOWR(0x00, 0x02, 8)
#define HOST1X_SET_NVMAP IOW(0x48, 0x01, 4)
#define HOST1X_MAP 0x09u
#define HOST1X_UNMAP 0x0Au
#define FIRST_ADDRESS 0x10000000u /* Voland's own */

/* libnx's nvioctlChannel_Submit: counts, then five packed lists. */
typedef struct Video_Submit {
  uint32_t buffers, relocs, increments, fences;
  uint32_t buffer[2][3];    /* handle, offset, words */
  uint32_t increment[3][5]; /* syncpoint, count, waitbase, next, prev */
} Video_Submit;

/* `slack` is added to the size the lists need. */
static uint32_t video_submit_nr(uint32_t file, uint32_t nr, const Video_Submit *s, int32_t slack,
                                uint32_t *thresholds) {
  uint32_t words[128];
  memset(words, FILL, sizeof(words));
  uint32_t n = 0;
  words[n++] = s->buffers;
  words[n++] = s->relocs;
  words[n++] = s->increments;
  words[n++] = s->fences;
  for (uint32_t i = 0; i < s->buffers && i < 2; i++, n += 3) memcpy(words + n, s->buffer[i], 12);
  n += 5u * (s->relocs < 4 ? s->relocs : 0); /* relocations and shifts: junk */
  for (uint32_t i = 0; i < s->increments && i < 3; i++, n += 5) {
    memcpy(words + n, s->increment[i], 20);
  }
  const uint32_t fences_at = n;
  n += s->fences < 4 ? s->fences : 0;
  uint32_t before[128];
  memcpy(before, words, sizeof(before));
  const uint32_t error =
      nv_ioctl(file, IOWR(0x00, nr, (uint32_t)((int32_t)(n * 4u) + slack)), words);
  CHECK(memcmp(words, before, fences_at * 4u) == 0); /* only thresholds are written */
  if (error != NV_OK) CHECK(memcmp(words, before, sizeof(before)) == 0);
  CHECK(memcmp(words + n, before + n, sizeof(before) - n * 4u) == 0);
  if (thresholds) memcpy(thresholds, words + fences_at, 4u * (s->fences < 4 ? s->fences : 0));
  return error;
}

static uint32_t video_submit(uint32_t file, const Video_Submit *s, uint32_t *thresholds) {
  return video_submit_nr(file, 0x01, s, 0, thresholds);
}

/* What a frame looks like: one command buffer, one increment, one fence. */
static Video_Submit frame_submit(uint32_t handle, uint32_t id) {
  return (Video_Submit){.buffers = 1, .increments = 1, .fences = 1, .buffer = {{handle, 0x100, 64}},
                        .increment = {{id, 1, ~0u, ~0u, ~0u}}};
}

/* nvChannelCreate, then GetSyncpt(0) as clients do. */
static uint32_t open_video(const char *path, uint32_t nvmap, uint32_t *out_syncpoint) {
  const uint32_t file = open_device(path);
  CHECK(ioctl_u32(file, HOST1X_SET_NVMAP, nvmap) == NV_OK);
  uint32_t args[2] = {0, FILL};
  CHECK(nv_ioctl(file, HOST1X_GET_SYNCPT, args) == NV_OK && args[0] == 0);
  CHECK(args[1] != 0 && args[1] < 192);
  *out_syncpoint = args[1];
  return file;
}

/* MapCommandBuffer / UnmapCommandBuffer over `count` handles. */
static uint32_t video_map_nr(uint32_t file, uint32_t nr, uint32_t count, const uint32_t *handles,
                             uint32_t *addresses) {
  uint32_t words[3 + 2 * 4] = {count, 0, 0};
  for (uint32_t i = 0; i < count; i++) words[3 + 2 * i] = handles[i];
  const uint32_t error = nv_ioctl(file, IOWR(0x00, nr, 12 + 8 * count), words);
  for (uint32_t i = 0; i < count; i++) {
    CHECK(words[3 + 2 * i] == handles[i]);
    if (addresses) addresses[i] = words[4 + 2 * i];
  }
  return error;
}

static uint32_t video_map(uint32_t file, uint32_t handle, uint32_t *address) {
  return video_map_nr(file, HOST1X_MAP, 1, &handle, address);
}
static uint32_t video_unmap(uint32_t file, uint32_t handle) {
  return video_map_nr(file, HOST1X_UNMAP, 1, &handle, NULL);
}

static void test_video_open(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  uint32_t nvdec_id = 0, vic_id = 0, id = 0, error = 0;
  const uint32_t nvdec = open_video(NVDEC, nvmap, &nvdec_id);
  const uint32_t vic = open_video(VIC, nvmap, &vic_id);
  CHECK(nvdec_id != vic_id);
  const uint32_t second = open_video(NVDEC, nvmap, &id);
  CHECK(second != nvdec && id == nvdec_id);
  uint32_t args[2] = {1, 0}; /* there is only one */
  CHECK(nv_ioctl(vic, HOST1X_GET_SYNCPT, args) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(vic, HOST1X_SET_NVMAP, vic) == NV_BAD_PARAMETER);
  CHECK(ioctl_u32(vic, HOST1X_SET_NVMAP, 60) == NV_BAD_PARAMETER);
  uint32_t event = 0;
  CHECK(query_event(nvdec, 0, &event) == NV_BAD_PARAMETER);
  /* Kept over a close, and not handed to anyone else. */
  CHECK(close_file(nvdec) == NV_OK && close_file(second) == NV_OK);
  const Channel c = create_channel();
  CHECK(c.syncpoint != nvdec_id && c.syncpoint != vic_id);
  (void)open_video(NVDEC, nvmap, &id);
  CHECK(id == nvdec_id);
  /* The engines there is no stub for. */
  static const char *const others[] = {"/dev/nvhost-nvjpg", "/dev/nvhost-msenc", "/dev/nvhost-tsec"};
  for (uint32_t i = 0; i < 3; i++) {
    CHECK(open_path(others[i], (uint32_t)strlen(others[i]), &error) == 0 && error == NV_NO_DEVICE);
  }

  /* No syncpoint left: no file either. */
  restart();
  for (uint32_t i = 1; i < 192; i++) CHECK(syncpoint_allocate(&emu.nvdrv->syncpoints) == i);
  CHECK(open_path(VIC, (uint32_t)strlen(VIC), &error) == 0 && error == NV_NO_MEMORY);
  syncpoint_release(&emu.nvdrv->syncpoints, 9);
  CHECK(open_path(VIC, (uint32_t)strlen(VIC), &error) == 1 && error == NV_OK);
}

static void test_video_submit(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  uint32_t a = 0, b = 0;
  const uint32_t nvdec = open_video(NVDEC, nvmap, &a);
  const uint32_t vic = open_video(VIC, nvmap, &b);
  const uint32_t object = create_object(nvmap, 0x1000, 0x1000, 0);
  uint32_t t[3] = {0};

  Video_Submit s = frame_submit(object, a);
  CHECK(video_submit(nvdec, &s, t) == NV_OK && t[0] == 1);
  /* Submitted, not finished, until the scheduler's next round. */
  CHECK(syncpoint(ctrl, SYNCPT_READ, a) == 0 && syncpoint(ctrl, SYNCPT_READ_MAX, a) == 1);
  round_();
  CHECK(syncpoint(ctrl, SYNCPT_READ, a) == 1 && syncpoint(ctrl, SYNCPT_READ, b) == 0);
  CHECK(video_submit_nr(nvdec, 0x24, &s, 0, t) == NV_OK && t[0] == 2); /* SUBMIT_EX */

  /* Every list in use, one syncpoint twice, fewer fences than increments. */
  s = (Video_Submit){.buffers = 2, .relocs = 2, .increments = 3, .fences = 2,
                     .buffer = {{object, 0, 1}, {object, 4, 1}},
                     .increment = {{b, 3, 0, 0, 0}, {b, 2, 0, 0, 0}, {a, 5, 0, 0, 0}}};
  /* `slack`: the third increment has no threshold to write there. */
  CHECK(video_submit_nr(vic, 0x01, &s, 8, t) == NV_OK && t[0] == 3 && t[1] == 5);
  round_();
  CHECK(syncpoint(ctrl, SYNCPT_READ, b) == 5 && syncpoint(ctrl, SYNCPT_READ, a) == 7);

  /* Nothing to do, or nothing to count, is fine. */
  s = (Video_Submit){0};
  CHECK(video_submit(vic, &s, NULL) == NV_OK);
  s = frame_submit(object, b);
  s.increment[0][1] = 0;
  CHECK(video_submit(vic, &s, t) == NV_OK && t[0] == 5);

  /* Refused in full. */
  s = frame_submit(object, a);
  CHECK(video_submit_nr(nvdec, 0x01, &s, -4, NULL) == NV_INVALID_SIZE);
  s.fences = 2;
  CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  static const uint32_t huge[] = {0x80000000u, 0xFFFFFFFFu, 0x15555556u, 0x0CCCCCCDu, 0x40000000u};
  for (uint32_t i = 0; i < sizeof(huge) / sizeof(huge[0]); i++) {
    for (uint32_t field = 0; field < 4; field++) {
      s = frame_submit(object, a);
      uint32_t *const counts[] = {&s.buffers, &s.relocs, &s.increments, &s.fences};
      *counts[field] = huge[i];
      CHECK(video_submit(nvdec, &s, NULL) == NV_INVALID_SIZE);
    }
  }
  s = frame_submit(object + 1, a);
  CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  s = (Video_Submit){.buffers = 2, .increments = 1, .buffer = {{object}, {0}}, .increment = {{a, 1}}};
  CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  static const uint32_t bad_ids[] = {0, 100, 192, 0xFFFFFFFFu};
  for (uint32_t i = 0; i < 4; i++) { /* the good one before it is not counted */
    s = (Video_Submit){.increments = 2, .increment = {{a, 1}, {bad_ids[i], 1}}};
    CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  }
  s = (Video_Submit){.increments = 2, .increment = {{a, 0x7FFFFFFF}, {b, 1}}};
  CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  s = (Video_Submit){.increments = 2, .increment = {{a, 0xFFFFFFFF}, {b, 1}}};
  CHECK(video_submit(nvdec, &s, NULL) == NV_BAD_PARAMETER);
  round_();
  CHECK(syncpoint(ctrl, SYNCPT_READ_MAX, a) == 7 && syncpoint(ctrl, SYNCPT_READ, a) == 7);
  CHECK(syncpoint(ctrl, SYNCPT_READ_MAX, b) == 5 && syncpoint(ctrl, SYNCPT_READ, b) == 5);
  s = (Video_Submit){.increments = 1, .fences = 1, .increment = {{a, 0x7FFFFFFF}}};
  CHECK(video_submit(nvdec, &s, t) == NV_OK && t[0] == 0x80000006u);
  round_();
  CHECK(syncpoint(ctrl, SYNCPT_READ, a) == 0x80000006u);
}

static void test_video_full_ring(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  uint32_t a = 0, b = 0, t[2] = {0};
  const uint32_t nvdec = open_video(NVDEC, nvmap, &a);
  (void)open_video(VIC, nvmap, &b);
  const Video_Submit one = {.increments = 1, .increment = {{a, 1}}};
  const Video_Submit two = {.increments = 2, .fences = 2, .increment = {{a, 1}, {b, 1}}};
  /* The command ring holds 2^18 records of 16 bytes. */
  for (uint32_t i = 0; i < 262143; i++) CHECK(video_submit(nvdec, &one, NULL) == NV_OK);
  CHECK(video_submit(nvdec, &two, NULL) == NV_BUSY); /* room for one record */
  CHECK(syncpoint(ctrl, SYNCPT_READ_MAX, a) == 262143 && syncpoint(ctrl, SYNCPT_READ_MAX, b) == 0);
  CHECK(video_submit(nvdec, &one, NULL) == NV_OK && video_submit(nvdec, &one, NULL) == NV_BUSY);
  round_();
  CHECK(syncpoint(ctrl, SYNCPT_READ, a) == 262144);
  CHECK(video_submit(nvdec, &two, t) == NV_OK && t[0] == 262145 && t[1] == 1);
}

static void test_video_map(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  uint32_t id = 0, value = 0;
  const uint32_t nvdec = open_video(NVDEC, nvmap, &id);
  uint32_t vic = open_video(VIC, nvmap, &id);
  /* A page and a bit; a big alignment; small. */
  uint32_t h[3] = {create_object(nvmap, 0x1001, 0x1000, 0), create_object(nvmap, 0x1000, 0x20000, 0),
                   create_object(nvmap, 0x10, 0x1000, 0)};
  uint32_t at[3] = {0};
  CHECK(video_map_nr(nvdec, HOST1X_MAP, 3, h, at) == NV_OK);
  CHECK(at[0] == FIRST_ADDRESS && at[1] == FIRST_ADDRESS + 0x20000);
  CHECK(at[2] == FIRST_ADDRESS + 0x2000); /* the gap the alignment left */

  /* Again, and by the other engine: the same address, counted. */
  uint32_t address = 0;
  CHECK(video_map(nvdec, h[0], &address) == NV_OK && address == at[0]);
  CHECK(video_map_nr(vic, 0x25, 1, h, &address) == NV_OK && address == at[0]); /* _EX */
  CHECK(video_unmap(nvdec, h[0]) == NV_OK && video_unmap(nvdec, h[0]) == NV_OK);
  CHECK(video_unmap(nvdec, h[0]) == NV_BAD_PARAMETER); /* what is left is the compositor's */
  /* Freed by the guest while mapped: it lives until the last unmap. */
  Free_Args release = {.handle = h[0]};
  CHECK(nv_ioctl(nvmap, NVMAP_FREE, &release) == NV_OK && release.address == 0);
  CHECK(nvmap_param(nvmap, h[0], 1, &value) == NV_OK);
  CHECK(video_map_nr(vic, 0x26, 1, h, NULL) == NV_OK); /* _EX */
  CHECK(nvmap_param(nvmap, h[0], 1, &value) == NV_BAD_PARAMETER);
  CHECK(video_unmap(vic, h[0]) == NV_BAD_PARAMETER);
  const uint32_t reuse = create_object(nvmap, 0x2000, 0x1000, 0);
  CHECK(video_map(vic, reuse, &address) == NV_OK && address == FIRST_ADDRESS);
  CHECK(video_unmap(vic, reuse) == NV_OK);

  /* A list that fails part way maps nothing. */
  uint32_t create[2] = {0x1000, 0};
  CHECK(nv_ioctl(nvmap, NVMAP_CREATE, create) == NV_OK); /* no memory yet */
  uint32_t list[3] = {reuse, h[1], create[1]};
  CHECK(video_map_nr(vic, HOST1X_MAP, 3, list, NULL) == NV_INVALID_STATE);
  CHECK(video_unmap(vic, reuse) == NV_BAD_PARAMETER && video_unmap(vic, h[1]) == NV_BAD_PARAMETER);
  list[2] = 4097;
  CHECK(video_map_nr(vic, HOST1X_MAP, 3, list, NULL) == NV_BAD_PARAMETER);
  CHECK(video_unmap(vic, reuse) == NV_BAD_PARAMETER);
  CHECK(video_map(vic, 0, NULL) == NV_BAD_PARAMETER);
  /* Unmapping goes on past what it cannot unmap. */
  CHECK(video_map(vic, reuse, &address) == NV_OK);
  const uint32_t mixed[4] = {0, 4097, h[1], reuse};
  CHECK(video_map_nr(vic, HOST1X_UNMAP, 4, mixed, NULL) == NV_BAD_PARAMETER);
  CHECK(video_unmap(vic, reuse) == NV_BAD_PARAMETER);
  /* More than was passed. */
  uint32_t lying[5] = {2, 0, 0, h[1], 0};
  CHECK(nv_ioctl(vic, IOWR(0x00, 0x09, 20), lying) == NV_INVALID_SIZE);
  CHECK(nv_ioctl(vic, IOWR(0x00, 0x0A, 20), lying) == NV_INVALID_SIZE);
  lying[0] = 0x20000001u;
  CHECK(nv_ioctl(vic, IOWR(0x00, 0x09, 20), lying) == NV_INVALID_SIZE);

  /* Closing the last file of an engine unmaps for it, and only for it. */
  const uint32_t other = open_video(NVDEC, nvmap, &id);
  CHECK(video_map(vic, h[1], &address) == NV_OK);
  for (uint32_t i = 1; i < 3; i++) {
    release = (Free_Args){.handle = h[i]};
    CHECK(nv_ioctl(nvmap, NVMAP_FREE, &release) == NV_OK && release.address == 0);
  }
  CHECK(close_file(nvdec) == NV_OK);
  CHECK(nvmap_param(nvmap, h[2], 1, &value) == NV_OK);
  CHECK(close_file(other) == NV_OK);
  CHECK(nvmap_param(nvmap, h[2], 1, &value) == NV_BAD_PARAMETER);
  CHECK(nvmap_param(nvmap, h[1], 1, &value) == NV_OK);
  CHECK(video_unmap(vic, h[1]) == NV_OK);
  CHECK(nvmap_param(nvmap, h[1], 1, &value) == NV_BAD_PARAMETER);
  CHECK(video_map(vic, reuse, &address) == NV_OK);
  CHECK(close_file(vic) == NV_OK);
  vic = open_video(VIC, nvmap, &id);
  CHECK(video_unmap(vic, reuse) == NV_BAD_PARAMETER);

  /* The whole address range, to the last byte. */
  const uint32_t big = create_object(nvmap, 0x80000000u, 0x1000, 0);
  const uint32_t rest = create_object(nvmap, 0x70000000u, 0x1000, 0);
  const uint32_t page = create_object(nvmap, 1, 0x1000, 0);
  const uint32_t whole = create_object(nvmap, 0xFFFFFFFFu, 0x1000, 0);
  CHECK(video_map(vic, whole, NULL) == NV_NO_MEMORY);
  CHECK(video_map(vic, big, &address) == NV_OK && address == FIRST_ADDRESS);
  CHECK(video_map(vic, rest, &address) == NV_OK && address == 0x90000000u);
  CHECK(video_map(vic, page, NULL) == NV_NO_MEMORY);
  CHECK(video_unmap(vic, big) == NV_OK);
  CHECK(video_map(vic, page, &address) == NV_OK && address == FIRST_ADDRESS);
}

static void test_video_settings(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  uint32_t id = 0;
  const uint32_t nvdec = open_video(NVDEC, nvmap, &id);
  const uint32_t vic = open_video(VIC, nvmap, &id);
  static const uint32_t get[] = {IOWR(0x00, 0x23, 8), IOWR(0x00, 0x14, 8)};
  for (uint32_t i = 0; i < 2; i++) {
    uint32_t clock[2] = {0, 0x75}; /* rate in kHz, module */
    CHECK(nv_ioctl(nvdec, get[i], clock) == NV_OK && clock[0] == 408000 && clock[1] == 0x75);
  }
  uint32_t clock[2] = {716800, 0x75};
  CHECK(nv_ioctl(nvdec, IOW(0x00, 0x08, 8), clock) == NV_OK);
  for (uint32_t i = 0; i < 2; i++) {
    clock[0] = 0;
    CHECK(nv_ioctl(nvdec, get[i], clock) == NV_OK && clock[0] == 716800);
    CHECK(nv_ioctl(vic, get[i], clock) == NV_OK && clock[0] == 408000);
  }
  CHECK(ioctl_u32(vic, IOW(0x00, 0x07, 4), 1000) == NV_OK);
  uint32_t waitbase[2] = {5, FILL};
  CHECK(nv_ioctl(vic, IOWR(0x00, 0x03, 8), waitbase) == NV_OK && waitbase[1] == 0);
  CHECK(ioctl_u32(vic, IOWR(0x00, 0x04, 4), 0) == NV_NOT_IMPLEMENTED);
}

/* A cutscene: one thread submits the decode and the conversion, another
 * sleeps on the conversion's fence. */
static void test_video_two_threads(void) {
  restart();
  const uint32_t nvmap = open_device("/dev/nvmap");
  const uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  uint32_t a = 0, b = 0, t = 0, address = 0, event = 0;
  const uint32_t nvdec = open_video(NVDEC, nvmap, &a);
  const uint32_t vic = open_video(VIC, nvmap, &b);
  const uint32_t object = create_object(nvmap, 0x1000, 0x1000, 0);
  CHECK(video_map(nvdec, object, &address) == NV_OK && video_map(vic, object, &address) == NV_OK);

  CPU_Register_File *r = regs();
  r->x[1] = emu.process.entry_point;
  r->x[2] = 0;
  r->x[3] = g_scratch + 0x80000;
  r->x[4] = 40;
  r->x[5] = 0;
  CHECK(svc(SVC_CREATE_THREAD) == 0);
  const uint32_t handle = (uint32_t)r->x[1];
  uint32_t slot = 0;
  CHECK(handle_table_get(&emu.hle.handles, handle, KERNEL_OBJECT_THREAD, NULL, &slot));
  Guest_Thread *worker = thread_pool_get(&emu.threads, slot);
  r->x[0] = handle;
  CHECK(svc(SVC_START_THREAD) == 0);

  g_thread = worker;
  Wait_Args w;
  CHECK(ioctl_u32(ctrl, ALLOC_EVENT, 0) == NV_OK);
  CHECK(query_event(ctrl, NEW_EVENT, &event) == NV_OK);
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, b, 1, -1, 0) == NV_TIMEOUT);
  (void)wait_handle(event, 1000000000u);
  CHECK(worker->run_state == THREAD_WAITING);

  g_thread = &emu.main_thread;
  Video_Submit s = frame_submit(object, a);
  CHECK(video_submit(nvdec, &s, &t) == NV_OK && t == 1);
  round_();
  CHECK(worker->run_state == THREAD_WAITING); /* that was the decoder's */
  s = frame_submit(object, b);
  CHECK(video_submit(vic, &s, &t) == NV_OK && t == 1);
  CHECK(worker->run_state == THREAD_WAITING);
  round_();
  CHECK(worker->run_state == THREAD_RUNNABLE);
  g_thread = worker;
  CHECK(regs()->x[0] == 0 && regs()->x[1] == 0);
  regs()->x[0] = event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0);
  CHECK(wait_event(ctrl, WAIT_EVENT_EX, &w, b, 1, -1, 0) == NV_OK);
  g_thread = &emu.main_thread;
}

/* The only thread submits and waits, then the program is unloaded with work
 * and mappings outstanding. */
static void test_video_idle_and_unload(void) {
  emu.deterministic_time = true;
  restart();
  uint32_t nvmap = open_device("/dev/nvmap");
  uint32_t ctrl = open_device("/dev/nvhost-ctrl");
  uint32_t a = 0, t = 0, address = 0, event = 0;
  uint32_t nvdec = open_video(NVDEC, nvmap, &a);
  uint32_t object = create_object(nvmap, 0x1000, 0x1000, 0);
  Video_Submit s = frame_submit(object, a);
  CHECK(video_submit(nvdec, &s, &t) == NV_OK);
  Wait_Args w;
  CHECK(wait_event(ctrl, WAIT_EVENT, &w, a, t, -1, 0) == NV_TIMEOUT);
  CHECK(query_event(ctrl, w.value, &event) == NV_OK);
  const uint64_t before = emu.scheduler.vt;
  (void)wait_handle(event, 1000000000u);
  CHECK(g_thread->run_state == THREAD_WAITING);
  (void)emulator_run_slice(&emu, 1, 0);
  CHECK(g_thread->wait_status == THREAD_WAIT_SIGNALED);
  CHECK(emu.scheduler.vt - before < 100000000u);
  emu.deterministic_time = false;

  restart();
  nvmap = open_device("/dev/nvmap");
  nvdec = open_video(NVDEC, nvmap, &a);
  object = create_object(nvmap, 0x1000, 0x1000, 0);
  uint32_t clock[2] = {1, 0};
  CHECK(nv_ioctl(nvdec, IOW(0x00, 0x08, 8), clock) == NV_OK);
  CHECK(video_map(nvdec, object, &address) == NV_OK);
  s = frame_submit(object, a);
  CHECK(video_submit(nvdec, &s, &t) == NV_OK);
  restart(); /* unloads first */
  nvmap = open_device("/dev/nvmap");
  ctrl = open_device("/dev/nvhost-ctrl");
  nvdec = open_video(NVDEC, nvmap, &a);
  round_();
  CHECK(a == 1 && syncpoint(ctrl, SYNCPT_READ, a) == 0 && syncpoint(ctrl, SYNCPT_READ_MAX, a) == 0);
  CHECK(nv_ioctl(nvdec, IOWR(0x00, 0x23, 8), clock) == NV_OK && clock[0] == 408000);
  object = create_object(nvmap, 0x1000, 0x1000, 0);
  CHECK(object == 1 && video_unmap(nvdec, object) == NV_BAD_PARAMETER);
}

/* ------------------------------------------------------------------ */
/* The whole path.                                                      */
/* ------------------------------------------------------------------ */

static void test_two_threads(void) {
  restart();
  const Channel c = create_channel();
  CPU_Register_File *r = regs();
  r->x[1] = emu.process.entry_point;
  r->x[2] = 0;
  r->x[3] = g_scratch + 0x80000;
  r->x[4] = 40;
  r->x[5] = 0;
  CHECK(svc(SVC_CREATE_THREAD) == 0);
  const uint32_t handle = (uint32_t)r->x[1];
  uint32_t slot = 0;
  CHECK(handle_table_get(&emu.hle.handles, handle, KERNEL_OBJECT_THREAD, NULL, &slot));
  Guest_Thread *worker = thread_pool_get(&emu.threads, slot);
  r->x[0] = handle;
  CHECK(svc(SVC_START_THREAD) == 0);

  /* The worker waits for work that is not submitted yet. */
  g_thread = worker;
  uint32_t event = 0;
  Wait_Args w;
  CHECK(ioctl_u32(c.ctrl, ALLOC_EVENT, 0) == NV_OK);
  CHECK(query_event(c.ctrl, NEW_EVENT, &event) == NV_OK);
  CHECK(wait_event(c.ctrl, WAIT_EVENT_EX, &w, c.syncpoint, 1, 1000000, 0) == NV_TIMEOUT);
  (void)wait_handle(event, 1000000000u);
  CHECK(worker->run_state == THREAD_WAITING);
  for (int i = 0; i < 3; i++) round_();
  CHECK(worker->run_state == THREAD_WAITING);

  /* The main thread submits; the next round wakes the worker. */
  g_thread = &emu.main_thread;
  Fence fence = {0, 1};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK && fence.value == 1);
  CHECK(worker->run_state == THREAD_WAITING);
  round_();
  CHECK(worker->run_state == THREAD_RUNNABLE);
  g_thread = worker;
  CHECK(regs()->x[0] == 0 && regs()->x[1] == 0);
  /* Autoclear, as libnx's event does it, then the wait is satisfied. */
  regs()->x[0] = event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0 && !signaled(event));
  CHECK(wait_event(c.ctrl, WAIT_EVENT_EX, &w, c.syncpoint, 1, 1000000, 0) == NV_OK);
}

/* The only thread submits and waits: the slice must drain the ring before
 * it skips idle time to the thread's timeout. */
static void test_idle_program(void) {
  emu.deterministic_time = true;
  restart();
  const Channel c = create_channel();
  uint32_t event = 0;
  Wait_Args w;
  CHECK(ioctl_u32(c.ctrl, ALLOC_EVENT, 0) == NV_OK);
  CHECK(query_event(c.ctrl, NEW_EVENT, &event) == NV_OK);
  Fence fence = {0, 1};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(wait_event(c.ctrl, WAIT_EVENT_EX, &w, fence.id, fence.value, -1, 0) == NV_TIMEOUT);
  const uint64_t before = emu.scheduler.vt;
  (void)wait_handle(event, 1000000000u);
  CHECK(g_thread->run_state == THREAD_WAITING);
  /* The noop backend runs nothing, so look before the thread does more. */
  nvdrv_update(emu.nvdrv, 0);
  CHECK(g_thread->run_state == THREAD_RUNNABLE && regs()->x[0] == 0);

  /* Again, through the driver's entry point. */
  regs()->x[0] = event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0);
  fence = (Fence){0, 1};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(wait_event(c.ctrl, WAIT_EVENT_EX, &w, fence.id, fence.value, -1, 0) == NV_TIMEOUT);
  (void)wait_handle(event, 1000000000u);
  (void)emulator_run_slice(&emu, 1, 0);
  CHECK(g_thread->wait_status == THREAD_WAIT_SIGNALED);
  CHECK(emu.scheduler.vt - before < 100000000u); /* nowhere near the second it allowed */

  /* Commands that take several rounds to decode: idle time is not skipped
   * past them either. The macro is a branch to itself, stopped after 2^20. */
  const Pushbuffer p = create_pushbuffer();
  const uint32_t words[] = {0x20010000, 0xB197,                 /* the 3D engine */
                            0x20010046, 0x27, 0x20020047, 0, 0, /* macro 0 */
                            0x20010E00, 0};
  write_guest(MEMORY_GVA, words, sizeof words);
  regs()->x[0] = event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0);
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(&p.c, segment(&p, 0, 9), SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(wait_event(c.ctrl, WAIT_EVENT_EX, &w, fence.id, fence.value, -1, 0) == NV_TIMEOUT);
  (void)wait_handle(event, 1000000000u);
  const uint64_t submitted = emu.scheduler.vt;
  for (int i = 0; i < 10 && g_thread->run_state == THREAD_WAITING; i++) {
    (void)emulator_run_slice(&emu, 1, 0);
  }
  CHECK(g_thread->wait_status == THREAD_WAIT_SIGNALED);
  CHECK(emu.scheduler.vt - submitted >= 3u * 1020000u);
  CHECK(emu.scheduler.vt - submitted < 100000000u);
  emu.deterministic_time = false;
}

/* ------------------------------------------------------------------ */
/* Another thread as the command ring's consumer.                       */
/* ------------------------------------------------------------------ */

static void use_external_gpu(bool external) {
  emulator_unload_program(&emu);
  CHECK_OK(emulator_set_external_gpu(&emu, external));
}

static void test_external_consumer(void) {
  use_external_gpu(true);
  restart();
  CHECK_CODE(emulator_set_external_gpu(&emu, false), RESULT_INVALID_ARGUMENT); /* loaded */
  CHECK(emu.nvdrv->ring_consumer_is_external);
  CHECK_CODE(emulator_set_external_gpu(NULL, true), RESULT_INVALID_ARGUMENT);
  const Pushbuffer p = create_pushbuffer();
  const uint32_t zero = 0;
  write_guest(MEMORY_GVA + 0x8000, &zero, 4);

  /* The core leaves the ring alone; the fence waits for the other side. */
  put_release(&p, 0, 0x8000, 0x1234);
  Fence fence = {0, 1};
  CHECK(kickoff_segment(&p.c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
  CHECK(emulator_is_gpu_idle(&emu)); /* nothing decoded yet */
  for (int i = 0; i < 3; i++) round_();
  CHECK(!emulator_is_gpu_idle(&emu));
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0);
  CHECK(syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) == 0);
  CHECK(gpu_executor_run(1) == 1 && !emulator_is_gpu_idle(&emu));
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x1234);
  CHECK(gpu_executor_run(UINT32_MAX) == 1);
  CHECK(syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) == 0);
  round_();
  CHECK(syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) == 1);

  /* A busy GPU keeps the program where it is. */
  put_release(&p, 0, 0x8000, 0x2345);
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(&p.c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
  round_();
  emulator_unload_program(&emu);
  CHECK(emu.program_loaded);
  const Byte_Source none = {0};
  CHECK_CODE(emulator_load_nro(&emu, &none, 0), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(emulator_load_program(&emu, &none, 0), RESULT_INVALID_ARGUMENT);
  CHECK(gpu_executor_run(UINT32_MAX) == 2);
  CHECK(guest_u32(MEMORY_GVA + 0x8000) == 0x2345);

  /* A full completion ring: asking whether it is idle lets it go on. */
  while (completion_push((Completion_Record){.syncpoint_id = 50, .value = 1})) {
  }
  fence = (Fence){0, 1};
  CHECK(kickoff_segment(&p.c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
  /* As if decoded while the ring was full: nvdrv_update would empty it. */
  uint32_t steps = GPU_DECODER_STEPS_PER_UPDATE;
  CHECK(gpu_decoder_update(&emu.nvdrv->gpu, 0, &steps));
  CHECK(gpu_executor_run(UINT32_MAX) == 1 && gpu_executor_run(UINT32_MAX) == 0);
  CHECK(!emulator_is_gpu_idle(&emu));
  CHECK(gpu_executor_run(UINT32_MAX) == 1 && emulator_is_gpu_idle(&emu));
  CHECK(syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) == 3);

  /* Something drawn with no fence behind it: a barrier first, and only one. */
  emu.nvdrv->gpu.unsettled = true;
  emulator_unload_program(&emu);
  CHECK(emu.program_loaded && !emulator_is_gpu_idle(&emu));
  const Gpu_Command_Header *barrier = gpu_ring_peek();
  CHECK(barrier && barrier->type == 7 && barrier->size == 8);
  CHECK(gpu_executor_run(UINT32_MAX) == 1 && emulator_is_gpu_idle(&emu));

  /* Virtual time does not run away from the GPU if there is no host clock to
   * keep them together. */
  CHECK(nvdrv_next_deadline(emu.nvdrv, 1000) == UINT64_MAX);
  emu.nvdrv->gpu.unsettled = true;
  CHECK(!emulator_is_gpu_idle(&emu));
  const bool deterministic = emu.scheduler.config.deterministic;
  emu.scheduler.config.deterministic = false;
  CHECK(nvdrv_next_deadline(emu.nvdrv, 1000) == UINT64_MAX);
  emu.scheduler.config.deterministic = true;
  CHECK(nvdrv_next_deadline(emu.nvdrv, 1000) == 1000 + VT_QUANTUM_CYCLES);
  emu.nvdrv->ring_consumer_is_external = false; /* done within the round */
  CHECK(nvdrv_next_deadline(emu.nvdrv, 1000) == UINT64_MAX);
  emu.nvdrv->ring_consumer_is_external = true;
  emu.scheduler.config.deterministic = deterministic;
  CHECK(gpu_executor_run(UINT32_MAX) == 1);
  CHECK(nvdrv_next_deadline(emu.nvdrv, 1000) == UINT64_MAX);

  /* The next program: still external, and the ring's indices go on, since the
   * consumer has its own idea of them. */
  emulator_unload_program(&emu);
  CHECK(!emu.program_loaded && emu.nvdrv->ring_consumer_is_external);
  const _Atomic uint32_t *indices = (const void *)(uintptr_t)layout_get()->gpu_ring_base;
  CHECK(atomic_load(&indices[0]) != 0 && atomic_load(&indices[0]) == atomic_load(&indices[1]));
  use_external_gpu(false);
}

#if !defined(_WIN32)
static atomic_bool g_stop_consumer;

static void *consumer(void *unused) {
  (void)unused;
  while (!atomic_load(&g_stop_consumer)) {
    if (gpu_executor_run(3) == 0) sched_yield();
  }
  return NULL;
}

/* A fence is reached a moment before the ring is empty. */
static void wait_for_gpu(void) {
  while (!emulator_is_gpu_idle(&emu)) sched_yield();
}
#endif

#define STRESS_FRAMES 200u
#define STRESS_WORDS 64u

/* Many small submissions; each is checked once its fence is reached. The
 * object's bytes at the end go to `out`. */
static void run_submissions(uint8_t out[0x1000]) {
  restart();
  const Pushbuffer p = create_pushbuffer();
  static const uint8_t k_zero[0x1000];
  write_guest(MEMORY_GVA + 0x8000, k_zero, sizeof k_zero);
  for (uint32_t i = 1; i <= STRESS_FRAMES; i++) {
    const uint32_t target = 0x8000 + i % STRESS_WORDS * 16;
    put_release(&p, 0, target, i);
    put_release(&p, 20, 0x8000 + STRESS_WORDS * 16, i * 3);
    Fence fence = {0, 1};
    CHECK(kickoff_segment(&p.c, segment(&p, 0, 10), SUBMIT_COUNT, &fence) == NV_OK);
    CHECK(fence.value == i);
    /* What a round does for nvdrv, without a millisecond of guest code. */
    while (syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) != i) nvdrv_update(emu.nvdrv, 0);
    CHECK(guest_u32(MEMORY_GVA + target) == i);
    CHECK(guest_u32(MEMORY_GVA + 0x8000 + STRESS_WORDS * 16) == i * 3);
  }
  read_guest(MEMORY_GVA + 0x8000, out, 0x1000);
}

static void test_one_round(void) {
  /* Done by the core, one round takes a submission from start to end. */
  restart();
  const Pushbuffer p = create_pushbuffer();
  for (uint32_t i = 0; i < 5; i++) put_release(&p, 20 * i, 0x8000 + 16 * i, 70 + i);
  Fence fence = {0, 1};
  CHECK(kickoff_segment(&p.c, segment(&p, 0, 25), SUBMIT_COUNT, &fence) == NV_OK);
  nvdrv_update(emu.nvdrv, 0);
  CHECK(guest_u32(MEMORY_GVA + 0x8040) == 74);
  CHECK(syncpoint(p.c.ctrl, SYNCPT_READ, p.c.syncpoint) == 1);
}

static void test_consumer_thread(void) {
#if !defined(_WIN32)
  static uint8_t inline_result[0x1000], thread_result[0x1000];
  run_submissions(inline_result);

  use_external_gpu(true);
  atomic_store(&g_stop_consumer, false);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, consumer, NULL) == 0);
  run_submissions(thread_result);
  CHECK(memcmp(inline_result, thread_result, sizeof inline_result) == 0);

  /* Programs come and go, each as soon as the GPU is done with the last. */
  for (uint32_t i = 0; i < 20; i++) {
    wait_for_gpu();
    restart();
    const Pushbuffer p = create_pushbuffer();
    put_release(&p, 0, 0x8000, i);
    for (uint32_t k = 0; k < 50; k++) {
      Fence fence = {0, 1};
      CHECK(kickoff_segment(&p.c, segment(&p, 0, 5), SUBMIT_COUNT, &fence) == NV_OK);
    }
    nvdrv_update(emu.nvdrv, 0);
    wait_for_gpu();
    CHECK(guest_u32(MEMORY_GVA + 0x8000) == i);
  }
  atomic_store(&g_stop_consumer, true);
  CHECK(pthread_join(thread, NULL) == 0);
  use_external_gpu(false);
#endif
}

static void test_unload(void) {
  restart();
  const Channel c = create_channel();
  Wait_Args w;
  uint32_t event = 0;
  CHECK(wait_event(c.ctrl, WAIT_EVENT, &w, c.syncpoint, 5, -1, 0) == NV_TIMEOUT);
  CHECK(query_event(c.ctrl, w.value, &event) == NV_OK);
  CHECK(query_event(c.file, 3, &event) == NV_OK);
  uint64_t offset = 0;
  const uint32_t object = create_object(c.nvmap, 0x1000, 0x1000, 0);
  CHECK(map(c.as, (Map_Args){.handle = object}, &offset) == NV_OK);
  Fence fence = {0, 3};
  CHECK(kickoff(&c, 1, SUBMIT_COUNT, &fence) == NV_OK);
  emulator_unload_program(&emu);
  Completion_Record record;
  CHECK(!completion_pop(&record));

  /* The next program starts from nothing, not even initialized. */
  load_program();
  g_nvdrv = get_service("nvdrv:a");
  uint32_t error = 0;
  CHECK(open_path("/dev/nvmap", 10, &error) == 0 && error == NV_NOT_INITIALIZED);
  restart();
  const Channel again = create_channel();
  CHECK(again.nvmap == 1 && again.syncpoint == 1);
  round_();
  CHECK(syncpoint(again.ctrl, SYNCPT_READ, 1) == 0 && syncpoint(again.ctrl, SYNCPT_READ_MAX, 1) == 0);
  CHECK(create_object(again.nvmap, 0x1000, 0x1000, 0) == 1);
  CHECK(events_in_use() == 0);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  test_names_and_initialize();
  test_files();
  test_ioctl_plumbing();
  test_nvmap();
  test_ctrl_syncpoints();
  test_ctrl_wait_event_ex();
  test_ctrl_wait_event();
  test_query_event_without_handles();
  test_ctrl_gpu();
  test_as_setup();
  test_as_ranges();
  test_channel_setup();
  test_submit();
  test_commands();
  test_full_ring_and_late_completions();
  test_video_open();
  test_video_submit();
  test_video_full_ring();
  test_video_map();
  test_video_settings();
  test_video_two_threads();
  test_video_idle_and_unload();
  test_two_threads();
  test_idle_program();
  test_external_consumer();
  test_one_round();
  test_consumer_thread();
  test_unload();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
