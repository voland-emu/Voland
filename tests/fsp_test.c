/**
 * core/hle/services/fsp through SendSyncRequest: the program's own RomFS
 * from an NRO and from an NCA, reads, the SD card, and everything that is absent.
 */
#define CHECK_NAME "fsp_test"
#include "check.h"

#include "vi_client.h"

#define PAGE 0x1000u
#define TARGET_NOT_FOUND 0x7D402u
#define PATH_NOT_FOUND 0x202u
#define PATH_ALREADY_EXISTS 0x402u
#define TARGET_LOCKED 0xE02u
#define APPEND_NOT_PERMITTED 0x307202u
#define PATH_BYTES 0x301u
#define PATH_GVA (g_scratch + 0x1C000u)
#define ENTRY_BYTES 0x310u
#define SD_CARD_BYTES 0x2000000
#define OUT_OF_RANGE 0x177A02u
#define INVALID_OFFSET 0x2F5A02u
#define INVALID_SIZE 0x2F5C02u
#define UNSUPPORTED_WRITE 0x317402u
#define HOST_READ_FAILED 0x3FFE02u
#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u
#define INVALID_MEMORY_STATE 0xD401u

#define FILE_BYTES 0x25001u /* over two staging buffers */
#define OUT_GVA (g_scratch + 0x20000u)
#define PROGRAM_ID 0x0100000000044000ull

static uint8_t g_file[FILE_BYTES];
static Fixture_Buffer g_romfs; /* the image a program should read back */
static uint32_t g_fsp;

/* A file that fails from some byte on, once told to. */
typedef struct Host_File {
  const Fixture_Buffer *image;
  uint64_t fail_from;
} Host_File;

static Error host_read(void *user, uint64_t offset, void *out, uint64_t size) {
  const Host_File *file = user;
  if (offset + size > file->fail_from) return ERR(RESULT_IO_ERROR, "gone");
  memcpy(out, file->image->bytes + offset, (size_t)size);
  return OK;
}

static Host_File g_host;

static void start(const Fixture_Buffer *image) {
  emulator_unload_program(&emu);
  g_host = (Host_File){image, UINT64_MAX};
  Byte_Source source = {.user = &g_host, .size = image->size, .read = host_read};
  load_source(&source);
  memset(&source, 0, sizeof source); /* the emulator has its own copy */
  g_fsp = get_service("fsp-srv");
  const uint64_t placeholder = 0;
  const Message m = {.command = 1, .data = &placeholder, .data_size = 8, .send_pid = true};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_fsp, &m, NULL, 0, &view) == 0);
}

static uint32_t read_storage(uint32_t storage, int64_t offset, int64_t size, uint64_t gva,
                             uint64_t buffer_size) {
  const int64_t in[2] = {offset, size};
  const Message m = {.command = 0, .data = in, .data_size = 16, .out_count = 1,
                     .out = {{gva, buffer_size}}};
  Fixture_Libnx_Response view;
  return vi_command(storage, &m, NULL, 0, &view);
}

static int64_t storage_size(uint32_t storage) {
  const Message m = {.command = 4};
  int64_t size = 0;
  Fixture_Libnx_Response view;
  CHECK(vi_command(storage, &m, &size, 2, &view) == 0);
  return size;
}

static void check_read(uint32_t storage, uint64_t offset, uint64_t size) {
  static uint8_t got[FILE_BYTES + PAGE];
  CHECK(size + 1 <= sizeof got);
  memset(got, 0x77, sizeof got);
  write_guest(OUT_GVA, got, size + 1);
  CHECK(read_storage(storage, (int64_t)offset, (int64_t)size, OUT_GVA, size) == 0);
  read_guest(OUT_GVA, got, size + 1);
  CHECK(memcmp(got, g_romfs.bytes + offset, size) == 0 && got[size] == 0x77);
}

static uint32_t open_own_storage(void) {
  uint32_t storage = 0;
  CHECK(get_session(g_fsp, 200, NULL, 0, &storage) == 0);
  CHECK(storage_size(storage) == (int64_t)g_romfs.size);
  return storage;
}

static void build_nro_image(bool with_romfs, Fixture_Buffer *out) {
  static const uint32_t k_loop[] = {0x14000000u};
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof params);
  params.text = k_loop;
  params.text_size = sizeof k_loop;
  params.append_assets = with_romfs;
  params.romfs = g_romfs.bytes;
  params.romfs_size = g_romfs.size;
  fixture_build_nro(&params, out);
}

static void build_nca_image(const Fixture_Buffer *romfs, uint8_t encryption, Fixture_Buffer *out) {
  static const uint32_t k_caps[] = {0x7u | (44u << 4) | (28u << 10) | (0u << 16) | (2u << 24),
                                    0xFu | (0xFFu << 5)};
  static const uint8_t k_text[PAGE] = {0};
  Fixture_NSO_Params nso;
  memset(&nso, 0, sizeof nso);
  nso.text = (Fixture_NSO_Segment){k_text, PAGE, 0, false, false};
  nso.rodata = (Fixture_NSO_Segment){"", 0, PAGE, false, false};
  nso.data = (Fixture_NSO_Segment){"", 0, PAGE, false, false};
  Fixture_Buffer main_image;
  fixture_build_nso(&nso, &main_image);
  Fixture_NPDM_Params npdm;
  memset(&npdm, 0, sizeof npdm);
  npdm.flags = 0x01 | 3u << 1;
  npdm.main_thread_priority = 44;
  npdm.main_thread_stack_size = 0x80000;
  npdm.name = "FspTest";
  npdm.program_id_min = npdm.program_id_max = npdm.program_id = PROGRAM_ID;
  npdm.acid_capabilities = npdm.aci0_capabilities = k_caps;
  npdm.acid_capability_count = npdm.aci0_capability_count = 2;
  Fixture_Buffer npdm_image;
  fixture_build_npdm(&npdm, &npdm_image);
  const Fixture_File files[2] = {{"main.npdm", npdm_image.bytes, npdm_image.size},
                                 {"main", main_image.bytes, main_image.size}};
  Fixture_Buffer exefs;
  fixture_build_pfs0(files, 2, &exefs);
  Fixture_NCA_Section sections[4];
  memset(sections, 0, sizeof sections);
  sections[0] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_PFS0, FIXTURE_NCA_HASH_SHA256, 3,
                                      &exefs, 0x200};
  if (romfs) {
    sections[1] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_ROMFS, FIXTURE_NCA_HASH_IVFC,
                                        encryption, romfs, 0x200};
  }
  fixture_build_nca(0x3341434Eu, 0, PROGRAM_ID, sections, out);
  fixture_buffer_free(&main_image);
  fixture_buffer_free(&npdm_image);
  fixture_buffer_free(&exefs);
}

static void test_reads(uint32_t storage) {
  const uint64_t size = g_romfs.size;
  check_read(storage, 0, 0x50);          /* the header, which libnx reads first */
  check_read(storage, size - 1, 1);
  check_read(storage, 0, size);          /* three staging buffers */
  check_read(storage, 0xFFFF, 2);        /* staging is by step, not by offset */
  check_read(storage, 3, 0x10000);
  check_read(storage, 3, 0x10001);

  CHECK(read_storage(storage, 0, 0, OUT_GVA, 0) == 0);
  CHECK(read_storage(storage, (int64_t)size, 0, OUT_GVA, 0x10) == 0); /* the very end */
  CHECK(read_storage(storage, (int64_t)size, 1, OUT_GVA, 0x10) == OUT_OF_RANGE);
  CHECK(read_storage(storage, (int64_t)size - 1, 2, OUT_GVA, 0x10) == OUT_OF_RANGE);
  CHECK(read_storage(storage, (int64_t)size + 1, 0, OUT_GVA, 0x10) == OUT_OF_RANGE);
  CHECK(read_storage(storage, INT64_MAX, 0x10, OUT_GVA, 0x10) == OUT_OF_RANGE);
  CHECK(read_storage(storage, -1, 1, OUT_GVA, 0x10) == INVALID_OFFSET);
  CHECK(read_storage(storage, 0, -1, OUT_GVA, 0x10) == INVALID_SIZE);
  CHECK(read_storage(storage, 0, 0x11, OUT_GVA, 0x10) == INVALID_SIZE);
  CHECK(read_storage(storage, 0, 0x10, 0x1000, 0x10) == INVALID_MEMORY_STATE);

  const int64_t in[2] = {0, 0x10};
  Fixture_Libnx_Response view;
  const Message no_buffer = {.command = 0, .data = in, .data_size = 16};
  CHECK(vi_command(storage, &no_buffer, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  const Message no_size = {.command = 0, .data = in, .data_size = 8, .no_slack = true,
                           .out_count = 1, .out = {{OUT_GVA, 0x10}}};
  CHECK(vi_command(storage, &no_size, NULL, 0, &view) == CMIF_INVALID_REQUEST);

  CHECK(vi_simple(storage, 1, in, 16) == UNSUPPORTED_WRITE);
  CHECK(vi_simple(storage, 2, NULL, 0) == 0);
  CHECK(vi_simple(storage, 3, in, 8) == UNSUPPORTED_WRITE);
  CHECK(vi_simple(storage, 5, NULL, 0) == NOT_IMPLEMENTED);
}

/* Guest pages that are not next to each other in physical memory. */
static void test_scattered(uint32_t storage) {
  VMM_Region_Info info;
  const uint64_t top = emu.process.main_thread_stack.base + emu.process.main_thread_stack.size;
  const uint64_t gva = top + 0x100000;
  CHECK_OK(vmm_query(emu.vmm, gva, &info));
  CHECK(!info.is_mapped);
  uint64_t pa[3];
  for (uint32_t i = 0; i < 3; i++) {
    CHECK_OK(page_allocator_allocate(&emu.pages, 1, &pa[i]));
  }
  for (uint32_t i = 0; i < 3; i++) {
    CHECK_OK(vmm_map(emu.vmm, gva + i * PAGE, pa[2 - i], PAGE, VMM_PERM_RW));
  }
  CHECK(read_storage(storage, 7, 2 * PAGE, gva + 0x800, 2 * PAGE) == 0);
  uint8_t got[2 * PAGE];
  read_guest(gva + 0x800, got, sizeof got);
  CHECK(memcmp(got, g_romfs.bytes + 7, sizeof got) == 0);
  CHECK_OK(vmm_unmap(emu.vmm, gva, 3 * PAGE));
}

static void test_absent(void) {
  static const uint8_t k_arguments[0x50];
  CHECK(vi_simple(g_fsp, 51, k_arguments, 0x48) == TARGET_NOT_FOUND);
  CHECK(vi_simple(g_fsp, 202, k_arguments, 0x10) == TARGET_NOT_FOUND);
  CHECK(vi_simple(g_fsp, 203, NULL, 0) == TARGET_NOT_FOUND);
  CHECK(vi_simple(g_fsp, 9999, NULL, 0) == NOT_IMPLEMENTED);
}

/* CloneCurrentObject, which libnx sends three times. */
static uint32_t clone_session(uint32_t session) {
  uint8_t buf[FIXTURE_IPC_BUFFER_BYTES];
  memset(buf, 0, sizeof buf);
  uint32_t offset = 0;
  put32(buf, &offset, 5u); /* Control */
  put32(buf, &offset, 8u);
  offset = 16;
  put32(buf, &offset, 0x49434653u);
  put32(buf, &offset, 0);
  put32(buf, &offset, 2);
  write_guest(g_thread->tls_gva, buf, sizeof buf);
  regs()->x[0] = session;
  CHECK(svc(SVC_SEND_SYNC_REQUEST) == 0);
  read_guest(g_thread->tls_gva, buf, sizeof buf);
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read(buf, false, &view) && view.result == 0 && view.num_move_handles == 1);
  return view.move_handles[0];
}

/* ------------------------------------------------------------------ */
/* The SD card.                                                         */
/* ------------------------------------------------------------------ */

/* A command with a path or two, and up to 16 bytes each way. */
typedef struct Card_Call {
  uint32_t command;
  const char *path, *second;
  const void *data;
  uint32_t data_size;
  void *out;
  uint32_t out_words;
  uint32_t *session; /* the command opens something */
} Card_Call;

static uint32_t call_card(uint32_t card, Card_Call call) {
  Message m = {.command = call.command, .data = call.data, .data_size = call.data_size,
               .in_statics = true};
  const char *const paths[2] = {call.path, call.second};
  for (uint32_t i = 0; i < 2 && paths[i]; i++) {
    char text[PATH_BYTES] = {0};
    memcpy(text, paths[i], strlen(paths[i]));
    m.in[m.in_count] = (Buffer){PATH_GVA + i * 0x400, PATH_BYTES};
    write_guest(m.in[m.in_count++].gva, text, sizeof text);
  }
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(card, &m, call.out, call.out_words, &view);
  CHECK(view.num_move_handles == (result == 0 && call.session ? 1u : 0u));
  if (result == 0 && call.session) *call.session = view.move_handles[0];
  return result;
}

static uint32_t create_file(uint32_t card, const char *path, int64_t size) {
  const int64_t in[2] = {0, size};
  return call_card(card, (Card_Call){.command = 0, .path = path, .data = in, .data_size = 16});
}
static uint32_t on_path(uint32_t card, uint32_t command, const char *path) {
  return call_card(card, (Card_Call){.command = command, .path = path});
}
static uint32_t open_path(uint32_t card, uint32_t command, const char *path, uint32_t mode,
                          uint32_t *session) {
  return call_card(card, (Card_Call){.command = command, .path = path, .data = &mode,
                                     .data_size = 4, .session = session});
}
static int64_t ask(uint32_t card, uint32_t command, const char *path) {
  int64_t out = -1;
  CHECK(call_card(card, (Card_Call){.command = command, .path = path, .out = &out,
                                    .out_words = 2}) == 0);
  return out;
}

static uint32_t read_file(uint32_t file, int64_t offset, uint64_t size, Buffer to, uint64_t *out) {
  const uint64_t in[3] = {0, (uint64_t)offset, size};
  const Message m = {.command = 0, .data = in, .data_size = 24, .out_count = 1, .out = {to}};
  Fixture_Libnx_Response view;
  return vi_command(file, &m, out, 2, &view);
}
static uint32_t write_file(uint32_t file, int64_t offset, uint64_t size, Buffer from) {
  const uint64_t in[3] = {1, (uint64_t)offset, size};
  const Message m = {.command = 1, .data = in, .data_size = 24, .plain_in = 1, .in_count = 1,
                     .in = {from}};
  Fixture_Libnx_Response view;
  return vi_command(file, &m, NULL, 0, &view);
}

static uint32_t open_card(void) {
  uint32_t card = 0;
  CHECK(get_session(g_fsp, 18, NULL, 0, &card) == 0);
  return card;
}

static void test_card_files(uint32_t card) {
  CHECK(on_path(card, 2, "/config") == 0);
  CHECK(on_path(card, 2, "/Config") == PATH_ALREADY_EXISTS);
  CHECK(create_file(card, "/config/a", 0) == 0 && create_file(card, "/x/a", 0) == PATH_NOT_FOUND);
  CHECK((uint32_t)ask(card, 11, "/") == SD_CARD_BYTES && ask(card, 12, "/config") == SD_CARD_BYTES);
  CHECK(on_path(card, 11, "/x") == PATH_NOT_FOUND);
  uint32_t type = 9;
  CHECK(call_card(card, (Card_Call){.command = 7, .path = "/config", .out = &type, .out_words = 1}) == 0);
  CHECK(type == 0);
  CHECK(call_card(card, (Card_Call){.command = 7, .path = "/config/a", .out = &type, .out_words = 1}) == 0);
  CHECK(type == 1 && on_path(card, 7, "/config/b") == PATH_NOT_FOUND);

  /* Written through guest memory that is over two blocks long, and read back. */
  uint32_t file = 0, second = 0;
  CHECK(open_path(card, 8, "/config/a", 7, &file) == 0);
  CHECK(open_path(card, 8, "/config/a", 1, &second) == TARGET_LOCKED);
  const uint64_t size = 0x9003;
  write_guest(OUT_GVA, g_file, size);
  CHECK(write_file(file, 0, size, (Buffer){OUT_GVA, size}) == 0);
  CHECK(ask(file, 4, NULL) == (int64_t)size && ask(card, 11, "/") == SD_CARD_BYTES - 0xC000);
  static uint8_t got[0x9010];
  memset(got, 0x77, sizeof got);
  write_guest(OUT_GVA, got, sizeof got);
  uint64_t count = 0;
  CHECK(read_file(file, 1, sizeof got, (Buffer){OUT_GVA, sizeof got}, &count) == 0);
  CHECK(count == size - 1);
  read_guest(OUT_GVA, got, sizeof got);
  CHECK(memcmp(got, g_file + 1, size - 1) == 0 && got[size - 1] == 0x77);
  CHECK(read_file(file, (int64_t)size, 1, (Buffer){OUT_GVA, 1}, &count) == 0 && count == 0);
  CHECK(read_file(file, (int64_t)size + 1, 1, (Buffer){OUT_GVA, 1}, &count) == OUT_OF_RANGE);
  CHECK(read_file(file, -1, 1, (Buffer){OUT_GVA, 1}, &count) == INVALID_OFFSET);
  CHECK(read_file(file, 0, 2, (Buffer){OUT_GVA, 1}, &count) == INVALID_SIZE);
  CHECK(read_file(file, 0, 1, (Buffer){0x1000, 1}, &count) == INVALID_MEMORY_STATE);
  CHECK(write_file(file, 0, 2, (Buffer){OUT_GVA, 1}) == INVALID_SIZE);
  CHECK(write_file(file, (int64_t)size, 16, (Buffer){0x1000, 16}) == INVALID_MEMORY_STATE);
  CHECK(ask(file, 4, NULL) == (int64_t)size); /* it did not get longer */
  const int64_t ten = 10;
  CHECK(vi_simple(file, 3, &ten, 8) == 0 && ask(file, 4, NULL) == 10);
  CHECK(vi_simple(file, 2, NULL, 0) == 0);
  CHECK(vi_simple(file, 5, got, 24) == NOT_IMPLEMENTED);
  const Message no_buffer = {.command = 0, .data = got, .data_size = 24};
  Fixture_Libnx_Response view;
  CHECK(vi_command(file, &no_buffer, NULL, 0, &view) == CMIF_INVALID_REQUEST);

  /* It stays open until its last session is closed. */
  const uint32_t clone = clone_session(file);
  CHECK(close_handle(file) == 0 && on_path(card, 1, "/config/a") == TARGET_LOCKED);
  CHECK(ask(clone, 4, NULL) == 10 && close_handle(clone) == 0);
  CHECK(open_path(card, 8, "/config/a", 2, &file) == 0);
  CHECK(write_file(file, 5, 6, (Buffer){OUT_GVA, 6}) == APPEND_NOT_PERMITTED);
  CHECK(close_handle(file) == 0);

  uint64_t stamp[4] = {1, 1, 1, 1};
  CHECK(call_card(card, (Card_Call){.command = 14, .path = "/config/a", .out = stamp, .out_words = 8}) == 0);
  CHECK((stamp[0] | stamp[1] | stamp[2] | stamp[3]) == 0); /* not valid */
  CHECK(on_path(card, 14, "/config") == PATH_NOT_FOUND);
}

static void test_card_directories(uint32_t card) {
  CHECK(create_file(card, "/config/b.txt", 0x12345) == 0 && on_path(card, 2, "/config/c") == 0);
  uint32_t directory = 0;
  CHECK(open_path(card, 9, "/config", 3u | 1u << 31, &directory) == 0);
  CHECK(ask(directory, 1, NULL) == 3);
  uint8_t entries[2 * ENTRY_BYTES];
  const Message read = {.command = 0, .out_count = 1, .out = {{OUT_GVA, 2 * ENTRY_BYTES + 5}}};
  Fixture_Libnx_Response view;
  int64_t count = 0, size = 0;
  CHECK(vi_command(directory, &read, &count, 2, &view) == 0 && count == 2);
  read_guest(OUT_GVA, entries, sizeof entries);
  CHECK(strcmp((char *)entries, "a") == 0 && entries[0x304] == 1);
  CHECK(strcmp((char *)entries + ENTRY_BYTES, "b.txt") == 0 && entries[ENTRY_BYTES + 0x304] == 1);
  memcpy(&size, entries + ENTRY_BYTES + 0x308, 8);
  CHECK(size == 0x12345);
  CHECK(vi_command(directory, &read, &count, 2, &view) == 0 && count == 1);
  read_guest(OUT_GVA, entries, sizeof entries);
  CHECK(strcmp((char *)entries, "c") == 0 && entries[0x304] == 0);
  CHECK(vi_command(directory, &read, &count, 2, &view) == 0 && count == 0);
  const Message no_buffer = {.command = 0};
  CHECK(vi_command(directory, &no_buffer, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  CHECK(on_path(card, 4, "/config") == TARGET_LOCKED && close_handle(directory) == 0);

  CHECK(call_card(card, (Card_Call){.command = 5, .path = "/config/b.txt", .second = "/b"}) == 0);
  CHECK(call_card(card, (Card_Call){.command = 6, .path = "/config", .second = "/moved"}) == 0);
  CHECK(call_card(card, (Card_Call){.command = 6, .path = "/b", .second = "/x"}) == PATH_NOT_FOUND);
  CHECK(on_path(card, 5, "/b") == CMIF_INVALID_REQUEST); /* the second path is missing */
  CHECK(on_path(card, 3, "/moved") == 0x1002 && on_path(card, 3, "/moved/c") == 0);
  CHECK(on_path(card, 1, "/b") == 0 && on_path(card, 1, "/b") == PATH_NOT_FOUND);
  CHECK(on_path(card, 13, "/moved") == 0 && on_path(card, 7, "/moved") == 0);
  CHECK(on_path(card, 7, "/moved/a") == PATH_NOT_FOUND);
  CHECK(on_path(card, 2, "/moved/d") == 0 && on_path(card, 4, "/moved") == 0);
  CHECK(on_path(card, 7, "/moved") == PATH_NOT_FOUND);
  CHECK(ask(card, 11, "/") == SD_CARD_BYTES);
  CHECK(vi_simple(card, 10, NULL, 0) == 0);

  /* Arguments and paths that are not there. */
  CHECK(vi_simple(card, 2, NULL, 0) == CMIF_INVALID_REQUEST);
  const Message unmapped = {.command = 2, .in_count = 1, .in = {{0x1000, PATH_BYTES}},
                            .in_statics = true};
  CHECK(vi_command(card, &unmapped, NULL, 0, &view) == INVALID_MEMORY_STATE);
  const Message no_arguments = {.command = 0, .no_slack = true, .in_count = 1,
                                .in = {{PATH_GVA, PATH_BYTES}}, .in_statics = true};
  CHECK(vi_command(card, &no_arguments, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  CHECK(vi_simple(card, 15, NULL, 0) == NOT_IMPLEMENTED);
}

static void test_sd_card(const Fixture_Buffer *image) {
  start(image);
  const uint32_t card = open_card();
  test_card_files(card);
  test_card_directories(card);
  /* Two sessions, one card; and the next program gets an empty one, with a
   * file still open in the last. */
  const uint32_t other = open_card();
  uint32_t file = 0;
  CHECK(create_file(card, "/left", 5) == 0 && open_path(other, 8, "/LEFT", 3, &file) == 0);
  start(image);
  CHECK(on_path(open_card(), 7, "/left") == PATH_NOT_FOUND);
}

static void test_no_romfs(const Fixture_Buffer *image) {
  start(image);
  uint32_t storage = 0;
  CHECK(get_session(g_fsp, 200, NULL, 0, &storage) == TARGET_NOT_FOUND);
  CHECK(emu.content.romfs == NULL);
}

static void test_nro(void) {
  Fixture_Buffer with, without;
  build_nro_image(true, &with);
  build_nro_image(false, &without);
  start(&with);
  const uint32_t storage = open_own_storage();
  test_reads(storage);
  test_scattered(storage);
  test_absent();

  const uint32_t clone = clone_session(g_fsp);
  CHECK(close_handle(g_fsp) == 0);
  g_fsp = clone;
  check_read(open_own_storage(), 0x1234, 0x10);
  check_read(storage, 0x1234, 0x10);

  /* The host's file goes away in the middle of a read, and comes back. */
  g_host.fail_from = with.size - g_romfs.size + 0x18000;
  CHECK(read_storage(storage, 0, 0x20000, OUT_GVA, 0x20000) == HOST_READ_FAILED);
  check_read(storage, 0, 0x10000);
  g_host.fail_from = UINT64_MAX;
  check_read(storage, 0, 0x20000);

  /* The next program has its own file, or none. */
  test_no_romfs(&without);

  test_sd_card(&without);

  /* A broken asset section costs the RomFS, not the program. */
  uint8_t *section = with.bytes + with.size - g_romfs.size - FIXTURE_NRO_ROMFS_OFFSET;
  CHECK(memcmp(section, "ASET", 4) == 0);
  section[FIXTURE_NRO_ASSET_OFFSET_VERSION] = 1;
  test_no_romfs(&with);

  /* A file that fails while loading leaves nothing behind. */
  emulator_unload_program(&emu);
  g_host = (Host_File){&with, with.size - g_romfs.size - FIXTURE_NRO_ROMFS_OFFSET + 8};
  const Byte_Source source = {.user = &g_host, .size = with.size, .read = host_read};
  CHECK_CODE(emulator_load_program(&emu, &source, 0), RESULT_IO_ERROR);
  CHECK(!emu.program_loaded && emu.content.source.read == NULL);
  fixture_buffer_free(&with);
  fixture_buffer_free(&without);
}

static void test_nca(void) {
  Fixture_Buffer image;
  build_nca_image(&g_romfs, 3, &image);
  start(&image);
  const uint32_t storage = open_own_storage();
  check_read(storage, 0, g_romfs.size);
  emulator_unload_program(&emu);
  CHECK(emu.content.source.read == NULL && emu.content.romfs == NULL && emu.fsp->romfs == NULL);
  fixture_buffer_free(&image);

  Fixture_Buffer without;
  build_nca_image(NULL, 0, &without);
  test_no_romfs(&without);
  emulator_unload_program(&emu);
  fixture_buffer_free(&without);

  /* A dump whose RomFS is still encrypted is refused, and says why (§1.6). */
  Fixture_Buffer noise;
  fixture_buffer_init(&noise);
  fixture_append(&noise, g_file, 0x1000);
  build_nca_image(&noise, 3, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  const Error err = emulator_load_program(&emu, &source, 0);
  CHECK(err.code == RESULT_ENCRYPTED_INPUT && strstr(err.message, "docs/DUMP.md"));
  CHECK(!emu.program_loaded && emu.content.source.read == NULL);
  fixture_buffer_free(&image);
  fixture_buffer_free(&noise);
}

int main(void) {
  for (uint32_t i = 0; i < FILE_BYTES; i++) g_file[i] = (uint8_t)(i * 7 + (i >> 8) * 13 + 1);
  const Fixture_RomFS_Entry entries[] = {{"/data.bin", false, g_file, sizeof g_file}};
  fixture_build_romfs(entries, 1, 0, &g_romfs);
  CHECK_OK(emulator_create(&emu));
  test_nro();
  test_nca();
  emulator_destroy(&emu);
  fixture_buffer_free(&g_romfs);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
