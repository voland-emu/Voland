/**
 * CreateTransferMemory and closing its handle (svc_memory.h), driven
 * through hle_on_svc over a loaded NRO: the register ABI, the kernel's
 * order of checks, which ranges qualify, what QueryMemory reports, how the
 * other memory SVCs treat a locked range, and libnx's nvInitialize
 * sequence. Results are literals from libnx's result.h, not hle.h's.
 */
#define CHECK_NAME "svc_transfer_memory_test"
#include "check.h"

#include "emulator.h"
#include "hle/kernel/svc_memory.h"
#include "hle/kernel/thread.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define HEAP_BYTES ((uint64_t)8 * PROCESS_HEAP_SIZE_GRANULE)
#define BSS_BYTES (4u * (uint32_t)PAGE)
#define LIMIT 32u /* Horizon's TransferMemoryCountMax for an application */
#define LOAD_CYCLES 3u

/* SVC ids, libnx svc.s. */
#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_MAP_MEMORY 0x04u
#define SVC_UNMAP_MEMORY 0x05u
#define SVC_QUERY_MEMORY 0x06u
#define SVC_GET_THREAD_PRIORITY 0x0Cu
#define SVC_SIGNAL_EVENT 0x11u
#define SVC_CREATE_TRANSFER_MEMORY 0x15u
#define SVC_CLOSE_HANDLE 0x16u
#define SVC_SEND_SYNC_REQUEST 0x21u
#define SVC_MAP_TRANSFER_MEMORY 0x51u
#define SVC_UNMAP_TRANSFER_MEMORY 0x52u

/* (description << 9) | 1, descriptions from libnx result.h. */
#define EXPECT_NOT_IMPLEMENTED 0x4201u     /* 33 */
#define EXPECT_INVALID_SIZE 0xCA01u        /* 101 */
#define EXPECT_INVALID_ADDRESS 0xCC01u     /* 102 */
#define EXPECT_OUT_OF_HANDLES 0xD201u      /* 105 */
#define EXPECT_INVALID_STATE 0xD401u       /* 106 */
#define EXPECT_INVALID_PERMISSION 0xD801u  /* 108 */
#define EXPECT_INVALID_HANDLE 0xE401u      /* 114 */
#define EXPECT_LIMIT_REACHED 0x10801u      /* 132 */

/* libnx Permission and MemoryAttribute. */
#define PERM_NONE 0u
#define PERM_R 1u
#define PERM_W 2u
#define PERM_RW 3u
#define PERM_RX 5u
#define ATTR_BORROWED 1u

#define JUNK 0xDEAD000000000000ull

static Emulator emu;

static void load(void) {
  static const uint8_t k_text[PAGE] = {0};
  static const uint8_t k_rodata[PAGE] = {1};
  static const uint8_t k_data[PAGE] = {2};
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof(params));
  params.text = k_text;
  params.text_size = sizeof(k_text);
  params.rodata = k_rodata;
  params.rodata_size = sizeof(k_rodata);
  params.data = k_data;
  params.data_size = sizeof(k_data);
  params.bss_size = BSS_BYTES;
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  CHECK_OK(emulator_load_nro(&emu, &source, 0));
  fixture_buffer_free(&image);
}

static uint32_t svc(uint32_t id, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
  CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
  regs->x[0] = x0;
  regs->x[1] = x1;
  regs->x[2] = x2;
  regs->x[3] = x3;
  hle_on_svc(emu.cpu_state, id, &emu.hle);
  return (uint32_t)regs->x[0];
}

static uint64_t x1(void) { return emu.cpu_backend->get_register_file(emu.cpu_state)->x[1]; }

static uint32_t set_heap(uint64_t size) { return svc(SVC_SET_HEAP_SIZE, 0, size, 0, 0); }

/* X0 and the high half of X3 carry junk: the kernel reads neither. */
static uint32_t create(uint64_t addr, uint64_t size, uint32_t perm) {
  return svc(SVC_CREATE_TRANSFER_MEMORY, JUNK, addr, size, JUNK | perm);
}

static uint32_t create_ok(uint64_t addr, uint64_t size, uint32_t perm) {
  CHECK(create(addr, size, perm) == 0);
  CHECK(x1() != 0 && x1() <= UINT32_MAX);
  return (uint32_t)x1();
}

static uint32_t close_handle(uint32_t handle) { return svc(SVC_CLOSE_HANDLE, handle, 0, 0, 0); }

static HLE_Memory_Info query(uint64_t addr) {
  const uint64_t out = emu.process.main_thread_stack.base; /* mapped RW, unused */
  HLE_Memory_Info info;
  CHECK(svc(SVC_QUERY_MEMORY, out, 0, addr, 0) == 0);
  CHECK_OK(vmm_read_block(emu.vmm, out, &info, sizeof(info)));
  return info;
}

static uint32_t live_objects(void) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < LIMIT; i++) {
    count += transfer_memory_pool_get(&emu.hle.transfer_memory, i) ? 1u : 0u;
  }
  return count;
}

static void check_access(uint64_t addr, uint32_t perm) {
  uint8_t byte = 0;
  CHECK(error_is_ok(vmm_read8(emu.vmm, addr, &byte)) == ((perm & PERM_R) != 0));
  if ((perm & PERM_W) != 0) {
    CHECK_OK(vmm_write8(emu.vmm, addr, byte));
  } else {
    CHECK_CODE(vmm_write8(emu.vmm, addr, byte), RESULT_MEMORY_FAULT);
  }
}

/* A refused call: the Result, X1 left alone, nothing else changed. */
static void check_refused(uint64_t addr, uint64_t size, uint32_t perm, uint32_t expected) {
  const uint32_t handles = emu.hle.handles.count;
  const uint32_t objects = live_objects();
  VMM_Region_Info before;
  VMM_Region_Info after;
  const bool known = error_is_ok(vmm_query(emu.vmm, addr, &before));
  CHECK(create(addr, size, perm) == expected);
  CHECK(x1() == addr);
  CHECK(emu.hle.handles.count == handles && live_objects() == objects);
  if (!known) return;
  CHECK_OK(vmm_query(emu.vmm, addr, &after));
  CHECK(before.perms == after.perms && before.base_gva == after.base_gva &&
        before.size == after.size && before.is_mapped == after.is_mapped);
}

static void test_permissions(uint64_t heap) {
  static const uint32_t k_perms[] = {PERM_NONE, PERM_R, PERM_RW};
  const uint64_t size = 2 * PAGE;
  for (size_t i = 0; i < sizeof(k_perms) / sizeof(k_perms[0]); i++) {
    CHECK_OK(vmm_write8(emu.vmm, heap + PAGE, 0x42));
    const uint32_t handle = create_ok(heap, size, k_perms[i]);
    check_access(heap, k_perms[i]);
    check_access(heap + size - 1, k_perms[i]);
    check_access(heap + size, PERM_RW);
    CHECK(close_handle(handle) == 0);
    check_access(heap, PERM_RW);
    check_access(heap + size - 1, PERM_RW);
    uint8_t byte = 0;
    CHECK_OK(vmm_read8(emu.vmm, heap + PAGE, &byte));
    CHECK(byte == 0x42);
  }
}

/* Each check alone, then together with the one after it, which pins the
 * order. The two that need a full table are in test_limits. */
static void test_argument_checks(uint64_t heap) {
  const uint64_t last_page = UINT64_MAX - PAGE + 1;
  check_refused(heap + 1, PAGE, PERM_NONE, EXPECT_INVALID_ADDRESS);
  check_refused(heap + 1, 0, PERM_NONE, EXPECT_INVALID_ADDRESS);
  check_refused(heap, 0, PERM_NONE, EXPECT_INVALID_SIZE);
  check_refused(heap, PAGE + 1, PERM_NONE, EXPECT_INVALID_SIZE);
  check_refused(last_page, 2 * PAGE + 1, PERM_NONE, EXPECT_INVALID_SIZE);
  check_refused(last_page, PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  check_refused(last_page, 2 * PAGE, PERM_W, EXPECT_INVALID_STATE);
  static const uint32_t k_bad_perms[] = {PERM_W, 4u, PERM_RX, 7u, 8u, 1u << 28, UINT32_MAX};
  for (size_t i = 0; i < sizeof(k_bad_perms) / sizeof(k_bad_perms[0]); i++) {
    check_refused(heap, PAGE, k_bad_perms[i], EXPECT_INVALID_PERMISSION);
  }
  check_refused(0, PAGE, PERM_W, EXPECT_INVALID_PERMISSION);
}

static void test_eligible_ranges(uint64_t heap) {
  const Process_Module *module = &emu.process.modules[0];
  CHECK(module->data.size >= BSS_BYTES);

  /* The whole heap, and .data through .bss. */
  CHECK(close_handle(create_ok(heap, HEAP_BYTES, PERM_NONE)) == 0);
  const uint32_t data = create_ok(module->data.base, module->data.size, PERM_NONE);
  check_access(module->data.base, PERM_NONE);
  check_access(module->data.base + module->data.size - 1, PERM_NONE);
  CHECK(close_handle(data) == 0);
  check_access(module->data.base, PERM_RW);

  const uint64_t refused[][2] = {
      {0, PAGE},
      {VMM_ADDRESS_SPACE_SIZE, PAGE},
      {heap + HEAP_BYTES, PAGE},            /* not committed */
      {heap + HEAP_BYTES - PAGE, 2 * PAGE}, /* half committed */
      {module->text.base, PAGE},
      {module->rodata.base, PAGE},
      {module->data.base - PAGE, 2 * PAGE},
      {module->data.base, module->data.size + PAGE},
      {emu.process.main_thread_stack.base, PAGE},
      {emu.process.main_thread_tls_gva & ~(uint64_t)VMM_PAGE_OFFSET_MASK, PAGE},
  };
  for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
    check_refused(refused[i][0], refused[i][1], PERM_NONE, EXPECT_INVALID_STATE);
  }

  /* Neither half of a MapMemory pair. */
  const uint64_t alias = emu.process.main_thread_stack.base + emu.process.main_thread_stack.size + PAGE;
  CHECK(svc(SVC_MAP_MEMORY, alias, heap, PAGE, 0) == 0);
  check_refused(heap, PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  check_refused(heap, 2 * PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  check_refused(alias, PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  CHECK(svc(SVC_UNMAP_MEMORY, alias, heap, PAGE, 0) == 0);

  /* Nor anything already transferred, even where it is still RW. */
  const uint32_t live = create_ok(heap + PAGE, 2 * PAGE, PERM_RW);
  check_refused(heap + PAGE, 2 * PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  check_refused(heap, 2 * PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  check_refused(heap + 2 * PAGE, 2 * PAGE, PERM_NONE, EXPECT_INVALID_STATE);
  const uint32_t before = create_ok(heap, PAGE, PERM_NONE);
  const uint32_t after = create_ok(heap + 3 * PAGE, PAGE, PERM_NONE);
  CHECK(close_handle(live) == 0 && close_handle(before) == 0 && close_handle(after) == 0);
}

static void check_info(uint64_t at, uint64_t addr, uint64_t size, uint32_t type, uint32_t attr,
                       uint32_t perm) {
  const HLE_Memory_Info info = query(at);
  CHECK(info.addr == addr && info.size == size);
  CHECK(info.type == type && info.attr == attr && info.perm == perm);
  CHECK(info.ipc_refcount == 0 && info.device_refcount == 0);
}

static void test_query(uint64_t heap) {
  static const uint32_t k_perms[] = {PERM_NONE, PERM_R, PERM_RW};
  const uint64_t base = heap + 4 * PAGE;
  const uint64_t size = 2 * PAGE;
  const uint64_t end = heap + HEAP_BYTES;
  check_info(base, heap, HEAP_BYTES, HLE_MEMTYPE_HEAP, 0, PERM_RW);
  for (size_t i = 0; i < sizeof(k_perms) / sizeof(k_perms[0]); i++) {
    /* Two neighbors: one run by permission, two by object. */
    const uint32_t a = create_ok(base, size, k_perms[i]);
    const uint32_t b = create_ok(base + size, size, k_perms[i]);
    check_info(base, base, size, HLE_MEMTYPE_HEAP, ATTR_BORROWED, k_perms[i]);
    check_info(base + size - 1, base, size, HLE_MEMTYPE_HEAP, ATTR_BORROWED, k_perms[i]);
    check_info(base + size, base + size, size, HLE_MEMTYPE_HEAP, ATTR_BORROWED, k_perms[i]);
    check_info(heap, heap, base - heap, HLE_MEMTYPE_HEAP, 0, PERM_RW);
    check_info(base + 2 * size, base + 2 * size, end - (base + 2 * size), HLE_MEMTYPE_HEAP, 0,
               PERM_RW);
    CHECK(close_handle(a) == 0);
    check_info(base, heap, base + size - heap, HLE_MEMTYPE_HEAP, 0, PERM_RW);
    CHECK(close_handle(b) == 0);
    check_info(base, heap, HEAP_BYTES, HLE_MEMTYPE_HEAP, 0, PERM_RW);
  }

  const Address_Region data = emu.process.modules[0].data;
  const uint32_t handle = create_ok(data.base, PAGE, PERM_R);
  check_info(data.base, data.base, PAGE, HLE_MEMTYPE_CODE_MUTABLE, ATTR_BORROWED, PERM_R);
  CHECK(close_handle(handle) == 0);
}

static void test_handle(uint64_t heap) {
  const uint32_t handle = create_ok(heap, PAGE, PERM_NONE);
  CHECK(live_objects() == 1);

  /* Not a thread, an event or a session, and never mapped by the guest. */
  CHECK(svc(SVC_GET_THREAD_PRIORITY, 0, handle, 0, 0) == EXPECT_INVALID_HANDLE);
  CHECK(svc(SVC_SIGNAL_EVENT, handle, 0, 0, 0) == EXPECT_INVALID_HANDLE);
  CHECK(svc(SVC_SEND_SYNC_REQUEST, handle, 0, 0, 0) == EXPECT_INVALID_HANDLE);
  CHECK(svc(SVC_MAP_TRANSFER_MEMORY, handle, heap + PAGE, PAGE, 0) == EXPECT_NOT_IMPLEMENTED);
  CHECK(svc(SVC_UNMAP_TRANSFER_MEMORY, handle, heap + PAGE, PAGE, 0) == EXPECT_NOT_IMPLEMENTED);
  check_access(heap, PERM_NONE);

  CHECK(close_handle(handle) == 0 && live_objects() == 0);
  CHECK(close_handle(handle) == EXPECT_INVALID_HANDLE);

  /* The stale handle does not reach the object now in its slot. */
  const uint32_t next = create_ok(heap, PAGE, PERM_NONE);
  CHECK(next != handle);
  CHECK(close_handle(handle) == EXPECT_INVALID_HANDLE);
  check_access(heap, PERM_NONE);
  CHECK(close_handle(next) == 0);
}

static void test_other_memory_svcs(uint64_t heap) {
  static const uint32_t k_perms[] = {PERM_NONE, PERM_R, PERM_RW};
  const uint64_t alias = emu.process.main_thread_stack.base + emu.process.main_thread_stack.size + PAGE;
  const uint64_t last = heap + HEAP_BYTES - PAGE;
  for (size_t i = 0; i < sizeof(k_perms) / sizeof(k_perms[0]); i++) {
    const uint32_t handle = create_ok(last, PAGE, k_perms[i]);
    CHECK(set_heap(HEAP_BYTES - PROCESS_HEAP_SIZE_GRANULE) == EXPECT_INVALID_STATE);
    CHECK(emu.process.heap_size == HEAP_BYTES);
    CHECK(svc(SVC_MAP_MEMORY, alias, last, PAGE, 0) == EXPECT_INVALID_STATE);
    CHECK(svc(SVC_MAP_MEMORY, alias, last - PAGE, 2 * PAGE, 0) == EXPECT_INVALID_STATE);
    CHECK(emu.process.heap_borrow_count == 0);
    check_access(last, k_perms[i]);
    CHECK(set_heap(HEAP_BYTES + PROCESS_HEAP_SIZE_GRANULE) == 0); /* growing is fine */
    CHECK(set_heap(HEAP_BYTES) == 0); /* and so is a shrink that stops above it */
    CHECK(close_handle(handle) == 0);
    CHECK(svc(SVC_MAP_MEMORY, alias, last, PAGE, 0) == 0);
    CHECK(svc(SVC_UNMAP_MEMORY, alias, last, PAGE, 0) == 0);
    CHECK(set_heap(HEAP_BYTES - PROCESS_HEAP_SIZE_GRANULE) == 0);
    CHECK(set_heap(HEAP_BYTES) == 0);
  }
}

static void test_limits(uint64_t heap) {
  uint32_t handles[LIMIT];
  for (uint32_t i = 0; i < LIMIT; i++) {
    handles[i] = create_ok(heap + (uint64_t)i * PAGE, PAGE, PERM_NONE);
  }
  const uint64_t next = heap + (uint64_t)LIMIT * PAGE;
  check_refused(next, PAGE, PERM_NONE, EXPECT_LIMIT_REACHED);
  check_refused(next, PAGE, PERM_W, EXPECT_INVALID_PERMISSION); /* before the limit */
  check_refused(0, PAGE, PERM_NONE, EXPECT_LIMIT_REACHED);      /* before the range */
  for (uint32_t i = 0; i < LIMIT; i++) CHECK(close_handle(handles[i]) == 0);
  CHECK(live_objects() == 0);

  static uint32_t filler[HANDLE_TABLE_CAPACITY];
  uint32_t filled = 0;
  while (error_is_ok(handle_table_add(&emu.hle.handles, KERNEL_OBJECT_THREAD, 0, &filler[filled]))) {
    filled++;
  }
  check_refused(heap, PAGE, PERM_NONE, EXPECT_OUT_OF_HANDLES);
  check_refused(0, PAGE, PERM_NONE, EXPECT_INVALID_STATE); /* before the handle */
  for (uint32_t i = 0; i < filled; i++) {
    CHECK(handle_table_remove(&emu.hle.handles, filler[i], NULL, NULL));
  }
}

/* nvdrv's Initialize as a service sees it: the handle, open, and the size. */
typedef struct Fake_Nvdrv {
  uint32_t handle;
  uint32_t size;
} Fake_Nvdrv;

static HLE_Service_Result fake_initialize(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  Fake_Nvdrv *nvdrv = self->instance;
  CHECK(req->copy_handle_count == 2 && req->copy_handles[0] == HANDLE_PSEUDO_CURRENT_PROCESS);
  nvdrv->handle = req->copy_handles[1];
  CHECK(req->data_size >= sizeof(nvdrv->size));
  memcpy(&nvdrv->size, req->data, sizeof(nvdrv->size));
  return 0;
}

static const Service_Command k_fake_commands[] = {{3, fake_initialize, "Initialize"}};
static const Service_Interface k_fake_nvdrv = {
    .name = "nvdrv", .commands = k_fake_commands, .command_count = 1};

/* libnx nv.c: nvInitialize, then nvExit's tmemWaitForPermission. */
static void test_nv_initialize_sequence(uint64_t heap) {
  const uint32_t size = 0x800000u; /* __nx_nv_transfermem_size */
  const uint32_t handle = create_ok(heap, size, PERM_NONE);

  Fake_Nvdrv nvdrv = {0, 0};
  const uint32_t slot = ipc_session_alloc(
      &emu.hle.sessions, (Service_Object){.interface = &k_fake_nvdrv, .instance = &nvdrv});
  uint32_t session = 0;
  CHECK_OK(handle_table_add(&emu.hle.handles, KERNEL_OBJECT_SESSION, slot, &session));

  /* serviceDispatchIn(cmd 3, u32, 2 copy handles): the data section is
   * 16 (padding) + 16 (header) + 4 bytes = 9 words. */
  const uint32_t message[][2] = {
      {0x00, 0x00000004u}, {0x04, 0x80000009u}, {0x08, 2u << 1}, {0x0C, 0xFFFF8001u},
      {0x10, handle},      {0x20, 0x49434653u}, {0x24, 0},       {0x28, 3},
      {0x2C, 0},           {0x30, size},
  };
  for (size_t i = 0; i < sizeof(message) / sizeof(message[0]); i++) {
    CHECK_OK(vmm_write32(emu.vmm, emu.process.main_thread_tls_gva + message[i][0], message[i][1]));
  }
  CHECK(svc(SVC_SEND_SYNC_REQUEST, session, 0, 0, 0) == 0);
  CHECK(nvdrv.handle == handle && nvdrv.size == size);
  CHECK((query(heap).perm & PERM_RW) == 0); /* still the service's */

  CHECK(close_handle(handle) == 0);
  CHECK(close_handle(session) == 0);
  CHECK((query(heap).perm & PERM_RW) == PERM_RW); /* the wait ends at once */
}

static void test_lifecycle(uint64_t heap) {
  /* The reset gives the range back while the process is still mapped. */
  create_ok(heap, PAGE, PERM_NONE);
  create_ok(heap + PAGE, PAGE, PERM_R);
  hle_reset_process_state(&emu.hle);
  CHECK(live_objects() == 0);
  check_access(heap, PERM_RW);
  check_access(heap + PAGE, PERM_RW);
  emulator_unload_program(&emu);

  /* A program that ends holding transfer memory leaves none to the next. */
  for (uint32_t i = 0; i < LOAD_CYCLES; i++) {
    load();
    CHECK(live_objects() == 0);
    CHECK(set_heap(HEAP_BYTES) == 0);
    check_info(heap, heap, HEAP_BYTES, HLE_MEMTYPE_HEAP, 0, PERM_RW);
    create_ok(heap, HEAP_BYTES, PERM_NONE);
    create_ok(emu.process.modules[0].data.base, PAGE, PERM_NONE);
    emulator_unload_program(&emu);
  }

  /* Storage as found: no object that only stray bytes describe is
   * released, which would need the vmm. */
  static HLE_Context context;
  memset(&context, 1, sizeof(context));
  hle_context_init(&context, emu.cpu_backend, NULL, NULL, NULL);
  CHECK(transfer_memory_pool_find(&context.transfer_memory, 0, UINT64_MAX) == NULL);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load();
  CHECK(set_heap(HEAP_BYTES) == 0);
  const uint64_t heap = emu.process.address_space.heap.base;
  const uint32_t handles = emu.hle.handles.count;
  test_permissions(heap);
  test_argument_checks(heap);
  test_eligible_ranges(heap);
  test_query(heap);
  test_handle(heap);
  test_other_memory_svcs(heap);
  test_limits(heap);
  test_nv_initialize_sequence(heap);
  CHECK(emu.hle.handles.count == handles && live_objects() == 0);
  test_lifecycle(heap);
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
