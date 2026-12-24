/**
 * core/hle/kernel/ipc unit test: HIPC+CMIF parse/write, ipc_dispatch's
 * bsearch, and the Phase 1 session table - all pure, no vmm/CPU backend
 * (ipc.h's design goal).
 *
 * Two independent sources of truth, so the tests cannot simply agree with
 * the implementation's own reading of the wire format:
 *   - ipc_fixtures.h: byte-exact libnx request buffers and libnx's
 *     response reader, written without ipc.h's constants.
 *   - build_request below: synthetic requests for the edge cases libnx
 *     never sends, built from ipc.h's named layout constants (the single
 *     definition of the layout, shared with ipc.c).
 */
#define CHECK_NAME "ipc_test"
#include "check.h"

#include "hle/hle.h"
#include "hle/kernel/ipc.h"
#include "ipc_fixtures.h"

#include <string.h>

#define BUF_BYTES TLS_IPC_COMMAND_BUFFER_BYTES

static void write_u32_at(uint8_t *buf, uint32_t offset, uint32_t v) { memcpy(buf + offset, &v, 4); }

static uint32_t align16(uint32_t value) { return (value + IPC_CMIF_ALIGN - 1u) & ~(IPC_CMIF_ALIGN - 1u); }

/* A Request with an optional pid, sized the way libnx sizes one: the raw
 * data section starts right after the pid and its word count includes
 * the IPC_CMIF_PADDING_BYTES reserve. `extra_data_words` grows the
 * declared section past the payload (to reach a near-full buffer). */
static void build_request(uint8_t *buf, bool send_pid, uint64_t pid, uint32_t command_id,
                          const void *payload, uint32_t payload_size, uint32_t extra_data_words) {
  memset(buf, FIXTURE_FILL_BYTE, BUF_BYTES);
  uint32_t offset = IPC_HIPC_HEADER_BYTES;
  uint32_t word1_flags = 0;
  if (send_pid) {
    write_u32_at(buf, offset, IPC_HIPC_SEND_PID_BIT);
    offset += IPC_HIPC_SPECIAL_HEADER_BYTES;
    memcpy(buf + offset, &pid, sizeof(pid));
    offset += IPC_HIPC_PID_BYTES;
    word1_flags = IPC_HIPC_HAS_SPECIAL_HEADER_BIT;
  }
  const uint32_t cmif_offset = align16(offset);
  write_u32_at(buf, cmif_offset + IPC_CMIF_MAGIC_OFFSET, IPC_CMIF_MAGIC_SFCI);
  write_u32_at(buf, cmif_offset + IPC_CMIF_VERSION_OFFSET, 0);
  write_u32_at(buf, cmif_offset + IPC_CMIF_COMMAND_ID_OFFSET, command_id);
  write_u32_at(buf, cmif_offset + IPC_CMIF_TOKEN_OFFSET, 0);
  if (payload_size > 0) memcpy(buf + cmif_offset + IPC_CMIF_HEADER_BYTES, payload, payload_size);

  const uint32_t data_bytes = IPC_CMIF_PADDING_BYTES + IPC_CMIF_HEADER_BYTES + payload_size;
  const uint32_t data_words =
      (data_bytes + IPC_HIPC_DATA_WORD_BYTES - 1u) / IPC_HIPC_DATA_WORD_BYTES + extra_data_words;
  write_u32_at(buf, 0, (uint32_t)IPC_MESSAGE_TYPE_REQUEST);
  write_u32_at(buf, 4, (data_words & IPC_HIPC_NUM_DATA_WORDS_MASK) | word1_flags);
}

static void set_word0(uint8_t *buf, uint32_t word0) { write_u32_at(buf, 0, word0); }

/* --- parse: libnx fixtures --- */

static void test_parse_libnx_register_client(void) {
  uint8_t buf[BUF_BYTES];
  fixture_ipc_load(buf, &k_fixture_register_client);

  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_REQUEST);
  CHECK(req.command_id == 0);
  CHECK(req.has_pid);
  /* libnx never writes the pid slot: whatever the guest left there comes
   * through, which is why ipc.h marks it untrusted. */
  CHECK(req.pid == ((uint64_t)FIXTURE_FILL_WORD << 32 | FIXTURE_FILL_WORD));
  CHECK(req.data == buf + FIXTURE_REGISTER_CLIENT_DATA_OFFSET);
  CHECK(req.data_size == FIXTURE_REGISTER_CLIENT_DATA_END - FIXTURE_REGISTER_CLIENT_DATA_OFFSET);
}

static void test_parse_libnx_get_service(void) {
  uint8_t buf[BUF_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);

  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_REQUEST);
  CHECK(req.command_id == 1);
  CHECK(!req.has_pid);
  CHECK(req.data == buf + FIXTURE_GET_SERVICE_DATA_OFFSET);
  CHECK(req.data_size == FIXTURE_GET_SERVICE_DATA_END - FIXTURE_GET_SERVICE_DATA_OFFSET);
  CHECK(memcmp(req.data, "fsp-srv", 8) == 0);
}

static void test_parse_libnx_close(void) {
  uint8_t buf[BUF_BYTES];
  fixture_ipc_load(buf, &k_fixture_close);

  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_CLOSE);
  CHECK(req.data == NULL);
  CHECK(req.data_size == 0);
}

static void test_parse_rejects_libnx_tipc(void) {
  uint8_t buf[BUF_BYTES];
  fixture_ipc_load(buf, &k_fixture_tipc_register_client);
  IPC_Request req;
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_NOT_IMPLEMENTED);

  set_word0(buf, (uint32_t)IPC_MESSAGE_TYPE_TIPC_CLOSE);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_NOT_IMPLEMENTED);
}

/* --- parse: synthetic edge cases --- */

static void test_parse_near_full_buffer(void) {
  /* No special header: the data section starts at 8, so 62 words end
   * exactly at the end of the 0x100-byte buffer. Measuring the section
   * from the aligned CMIF header instead would reject this. */
  uint8_t buf[BUF_BYTES];
  const uint32_t max_words = (BUF_BYTES - IPC_HIPC_HEADER_BYTES) / IPC_HIPC_DATA_WORD_BYTES;
  build_request(buf, false, 0, 7, NULL, 0, 0);
  write_u32_at(buf, 4, max_words);

  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.command_id == 7);
  CHECK(req.data == buf + align16(IPC_HIPC_HEADER_BYTES) + IPC_CMIF_HEADER_BYTES);
  CHECK(req.data + req.data_size == buf + BUF_BYTES);

  write_u32_at(buf, 4, max_words + 1u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_MEMORY_FAULT);
}

static void test_parse_rejects_section_too_short_for_header(void) {
  /* The smallest valid section runs from 8 to the end of the aligned
   * header at 16..32 (6 words); one word fewer cuts the header short. */
  uint8_t buf[BUF_BYTES];
  build_request(buf, false, 0, 0, NULL, 0, 0);
  const uint32_t words_to_header_end =
      (align16(IPC_HIPC_HEADER_BYTES) + IPC_CMIF_HEADER_BYTES - IPC_HIPC_HEADER_BYTES) /
      IPC_HIPC_DATA_WORD_BYTES;
  write_u32_at(buf, 4, words_to_header_end);
  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.data_size == 0);

  write_u32_at(buf, 4, words_to_header_end - 1u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_MEMORY_FAULT);
}

static void test_parse_with_pid(void) {
  uint8_t buf[BUF_BYTES];
  const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  build_request(buf, true, 0xDEADBEEFull, 3, payload, sizeof(payload), 0);

  IPC_Request req;
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.command_id == 3);
  CHECK(req.has_pid);
  CHECK(req.pid == 0xDEADBEEFull);
  CHECK(req.data_size >= sizeof(payload));
  CHECK(memcmp(req.data, payload, sizeof(payload)) == 0);
}

static void test_parse_rejects_bad_buffer_size(void) {
  uint8_t buf[BUF_BYTES];
  build_request(buf, false, 0, 0, NULL, 0, 0);
  IPC_Request req;
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES - 1, false, &req), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(ipc_request_parse(NULL, BUF_BYTES, false, &req), RESULT_INVALID_ARGUMENT);
}

static void test_parse_rejects_unsupported_cmif_types(void) {
  const IPC_Message_Type rejected[] = {IPC_MESSAGE_TYPE_INVALID, IPC_MESSAGE_TYPE_LEGACY_REQUEST,
                                       IPC_MESSAGE_TYPE_LEGACY_CONTROL};
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  for (uint32_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
    build_request(buf, false, 0, 0, NULL, 0, 0);
    set_word0(buf, (uint32_t)rejected[i]);
    CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_NOT_IMPLEMENTED);
  }
}

static void test_parse_context_types(void) {
  /* The WithContext forms are the plain ones plus a token nothing reads. */
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  build_request(buf, false, 0, 9, NULL, 0, 0);
  set_word0(buf, 6u /* CmifCommandType_RequestWithContext */);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_REQUEST && req.command_id == 9);
  set_word0(buf, 7u /* CmifCommandType_ControlWithContext */);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, false, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_CONTROL && req.command_id == 9);
}

static void test_parse_libnx_control(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  fixture_ipc_load(buf, &k_fixture_control);
  /* Control never carries a domain header, on a domain's session either. */
  for (uint32_t is_domain = 0; is_domain < 2; is_domain++) {
    CHECK_OK(ipc_request_parse(buf, BUF_BYTES, is_domain != 0, &req));
    CHECK(req.type == IPC_MESSAGE_TYPE_CONTROL);
    CHECK(req.command_id == 2);
    CHECK(req.domain_message == IPC_DOMAIN_MESSAGE_NONE);
  }
}

static void test_parse_libnx_domain_close(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  fixture_ipc_load(buf, &k_fixture_domain_close);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_REQUEST);
  CHECK(req.domain_message == IPC_DOMAIN_MESSAGE_CLOSE);
  CHECK(req.object_id == 3);
  CHECK(req.data == NULL && req.data_size == 0);
}

static void check_buffer(const IPC_Buffer *buffer, uint64_t gva, uint64_t size) {
  CHECK(buffer->gva == gva);
  CHECK(buffer->size == size);
}

static void test_parse_libnx_domain_full(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  fixture_ipc_load(buf, &k_fixture_domain_full);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  CHECK(req.type == IPC_MESSAGE_TYPE_REQUEST);
  CHECK(req.domain_message == IPC_DOMAIN_MESSAGE_SEND);
  CHECK(req.object_id == 1 && req.command_id == 7);
  CHECK(req.has_pid);
  CHECK(req.copy_handle_count == 1 && req.copy_handles[0] == 0x00018002u);
  CHECK(req.in_object_count == 1 && req.in_object_ids[0] == 2);
  /* The exact payload: neither the object ids nor the size table. */
  CHECK(req.data == buf + 0x70 && req.data_size == 4);

  IPC_Buffer buffer;
  CHECK(ipc_request_in_pointer(&req, 0, &buffer));
  check_buffer(&buffer, 0x7A12345678ull, 0x10);
  CHECK(!ipc_request_in_pointer(&req, 1, &buffer));
  CHECK(ipc_request_in_buffer(&req, 0, &buffer));
  check_buffer(&buffer, 0, 0);
  CHECK(ipc_request_in_buffer(&req, 1, &buffer));
  check_buffer(&buffer, 0x6589ABC000ull, 0x300001000ull);
  CHECK(!ipc_request_in_buffer(&req, 2, &buffer));
  CHECK(ipc_request_out_buffer(&req, 0, &buffer));
  check_buffer(&buffer, 0x2100002000ull, 0x800);
  CHECK(!ipc_request_out_buffer(&req, 1, &buffer));
  CHECK(ipc_request_out_pointer(&req, 0, &buffer));
  check_buffer(&buffer, 0, 0);
  CHECK(ipc_request_out_pointer(&req, 1, &buffer));
  check_buffer(&buffer, 0x4300003000ull, 0x20);
  CHECK(!ipc_request_out_pointer(&req, 2, &buffer));

  /* Auto-selected: whichever half is not null; both must be there. */
  CHECK(ipc_request_in_auto(&req, 0, 0, &buffer));
  check_buffer(&buffer, 0x7A12345678ull, 0x10);
  CHECK(ipc_request_in_auto(&req, 1, 0, &buffer));
  check_buffer(&buffer, 0x6589ABC000ull, 0x300001000ull);
  CHECK(!ipc_request_in_auto(&req, 2, 0, &buffer) && !ipc_request_in_auto(&req, 0, 1, &buffer));
  CHECK(ipc_request_out_auto(&req, 0, 0, &buffer));
  check_buffer(&buffer, 0x2100002000ull, 0x800);
  CHECK(!ipc_request_out_auto(&req, 1, 0, &buffer) && !ipc_request_out_auto(&req, 0, 2, &buffer));
}

static void test_parse_receive_list(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  IPC_Buffer buffer;
  fixture_ipc_load(buf, &k_fixture_domain_full);
  uint32_t word1;
  memcpy(&word1, buf + 4, 4);

  /* An explicit offset (in words) moves the list; the raw data ends at
   * 0x80, so the list may start there but not a word earlier. */
  write_u32_at(buf, 4, word1 | (0x88u / 4u) << 20);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  CHECK(ipc_request_out_pointer(&req, 0, &buffer));
  check_buffer(&buffer, 0x4300003000ull, 0x20);
  write_u32_at(buf, 4, word1 | (0x80u / 4u) << 20);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  write_u32_at(buf, 4, word1 | (0x7Cu / 4u) << 20);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_INVALID_ARGUMENT);

  /* Two entries fit up to the end of the buffer, not past it. */
  write_u32_at(buf, 4, word1 | (0xF0u / 4u) << 20);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  write_u32_at(buf, 4, word1 | (0xF4u / 4u) << 20);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_MEMORY_FAULT);

  /* The non-indexed modes. */
  for (uint32_t mode = 1; mode <= 2; mode++) {
    write_u32_at(buf, 4, (word1 & ~(0xFu << 10)) | mode << 10);
    CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_NOT_IMPLEMENTED);
  }
}

static void test_parse_domain_bounds(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;
  /* A message with no room for the domain header, then for the CMIF one. */
  fixture_ipc_load(buf, &k_fixture_domain_close);
  write_u32_at(buf, 4, 5u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_MEMORY_FAULT);
  fixture_ipc_load(buf, &k_fixture_domain_close);
  write_u32_at(buf, 0x10, 0x00000001u); /* SendMessage, data_size 0 */
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_MEMORY_FAULT);

  /* The data starts at 0x60 and the section ends at 0x80: 0x1C bytes and
   * one id fit exactly. */
  fixture_ipc_load(buf, &k_fixture_domain_full);
  write_u32_at(buf, 0x50, 0x001C0101u);
  CHECK_OK(ipc_request_parse(buf, BUF_BYTES, true, &req));
  CHECK(req.data_size == 0xC);
  write_u32_at(buf, 0x50, 0x00200101u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_MEMORY_FAULT);
  write_u32_at(buf, 0x50, 0xFFFF0101u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_MEMORY_FAULT);
  write_u32_at(buf, 0x50, 0x00100901u); /* 9 in objects */
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_INVALID_ARGUMENT);
}

static void test_parse_rejects_bad_descriptors(void) {
  uint8_t buf[BUF_BYTES];
  IPC_Request req;

  /* Exchange buffers. */
  build_request(buf, false, 0, 0, NULL, 0, 0);
  set_word0(buf, (uint32_t)IPC_MESSAGE_TYPE_REQUEST | (1u << IPC_HIPC_NUM_W_SHIFT));
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_NOT_IMPLEMENTED);

  /* Every count at its maximum runs far past the buffer. */
  set_word0(buf, (uint32_t)IPC_MESSAGE_TYPE_REQUEST | 0x0FFF0000u);
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_MEMORY_FAULT);

  /* Mode 2 is not one, in either direction. */
  const uint32_t mode_offsets[] = {0x28u, 0x34u, 0x40u};
  for (uint32_t i = 0; i < sizeof(mode_offsets) / sizeof(mode_offsets[0]); i++) {
    fixture_ipc_load(buf, &k_fixture_domain_full);
    uint32_t word2;
    memcpy(&word2, buf + mode_offsets[i], 4);
    write_u32_at(buf, mode_offsets[i], (word2 & ~3u) | 2u);
    CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, true, &req), RESULT_INVALID_ARGUMENT);
  }

  /* A move handle in a request. */
  build_request(buf, true, 0, 0, NULL, 0, 0);
  write_u32_at(buf, IPC_HIPC_HEADER_BYTES,
               IPC_HIPC_SEND_PID_BIT | (1u << IPC_HIPC_NUM_MOVE_HANDLES_SHIFT));
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_INVALID_ARGUMENT);
}

static void test_parse_rejects_bad_magic(void) {
  uint8_t buf[BUF_BYTES];
  fixture_ipc_load(buf, &k_fixture_get_service_fsp);
  write_u32_at(buf, align16(IPC_HIPC_HEADER_BYTES) + IPC_CMIF_MAGIC_OFFSET, 0xFFFFFFFFu);
  IPC_Request req;
  CHECK_CODE(ipc_request_parse(buf, BUF_BYTES, false, &req), RESULT_NOT_IMPLEMENTED);
}

/* --- ipc_dispatch --- */

static HLE_Service_Result fake_cmd_a(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result fake_cmd_b(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res) {
  (void)self;
  (void)req;
  ipc_response_add_object(res, *self);
  return HLE_RESULT_SUCCESS;
}

static const Service_Command fake_commands[] = {
    {0, fake_cmd_a, "A"},
    {5, fake_cmd_b, "B"},
};
static const Service_Interface fake_interface = {
    .name = "fake:", .commands = fake_commands, .command_count = 2};

static void test_dispatch_known_and_unknown_command(void) {
  Service_Object object = {.interface = &fake_interface, .instance = NULL};
  IPC_Request req;
  memset(&req, 0, sizeof(req));

  req.command_id = 5;
  IPC_Response res;
  ipc_dispatch(&object, &req, &res);
  CHECK((uint32_t)res.result == HLE_RESULT_SUCCESS);
  CHECK(res.out_object_count == 1);

  req.command_id = 3; /* not in fake_commands */
  ipc_dispatch(&object, &req, &res);
  CHECK((uint32_t)res.result == HLE_RESULT_NOT_IMPLEMENTED);
  CHECK(res.out_object_count == 0);
}

static void test_response_adders_stop_at_their_limits(void) {
  IPC_Response res;
  memset(&res, 0, sizeof(res));
  const Service_Object object = {.interface = &fake_interface, .instance = NULL};
  CHECK(!ipc_response_add_object(&res, (Service_Object){0})); /* nothing to open */
  for (uint32_t i = 0; i < 8; i++) CHECK(ipc_response_add_object(&res, object));
  CHECK(!ipc_response_add_object(&res, object));
  for (uint32_t i = 0; i < 15; i++) {
    CHECK(ipc_response_add_copy_handle(&res, i) && ipc_response_add_move_handle(&res, i));
  }
  CHECK(!ipc_response_add_copy_handle(&res, 0) && !ipc_response_add_move_handle(&res, 0));
  const uint8_t data[IPC_MAX_OUT_DATA_BYTES + 1] = {1};
  CHECK(ipc_response_set_data(&res, data, IPC_MAX_OUT_DATA_BYTES));
  CHECK(!ipc_response_set_data(&res, data, IPC_MAX_OUT_DATA_BYTES + 1));
  CHECK(res.data_size == IPC_MAX_OUT_DATA_BYTES);
}

/* --- ipc_response_write, read back the way libnx reads it --- */

static void test_response_write_no_handles(void) {
  uint8_t buf[BUF_BYTES];
  memset(buf, FIXTURE_FILL_BYTE, sizeof(buf));
  IPC_Response res;
  memset(&res, 0, sizeof(res));
  res.result = 0x0E15u; /* any non-success value: sm NotRegistered */

  CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, false, NULL));

  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read_response(buf, &view));
  CHECK(!view.has_special_header);
  CHECK(view.num_move_handles == 0);
  CHECK(view.cmif_offset == 0x10u);
  CHECK(view.result == 0x0E15u);
  /* The declared section starts where libnx's data_words does and covers
   * the whole header. */
  CHECK(view.data_words_offset + view.num_data_words * 4u >= view.cmif_offset + 16u);
}

static void test_response_write_one_handle(void) {
  uint8_t buf[BUF_BYTES];
  memset(buf, FIXTURE_FILL_BYTE, sizeof(buf));
  IPC_Response res;
  memset(&res, 0, sizeof(res));
  res.result = HLE_RESULT_SUCCESS;
  res.out_object_count = 1;
  const uint32_t handle = 7;

  CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, false, &handle));

  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read_response(buf, &view));
  CHECK(view.has_special_header);
  CHECK(view.num_copy_handles == 0);
  CHECK(view.num_move_handles == 1);
  CHECK(view.move_handles[0] == handle);
  CHECK(view.data_words_offset == 0x10u); /* after header, special header, one handle */
  CHECK(view.cmif_offset == 0x10u);
  CHECK(view.result == HLE_RESULT_SUCCESS);
  CHECK(view.data_words_offset + view.num_data_words * 4u >= view.cmif_offset + 16u);
}

/* A response with everything: 2 out objects, 1 copy and 1 move handle, a
 * null and a real out pointer, and a 6-byte payload. */
static IPC_Response full_response(void) {
  IPC_Response res;
  memset(&res, 0, sizeof(res));
  const Service_Object object = {.interface = &fake_interface, .instance = NULL};
  CHECK(ipc_response_add_object(&res, object) && ipc_response_add_object(&res, object));
  CHECK(ipc_response_add_copy_handle(&res, 0x111));
  CHECK(ipc_response_add_move_handle(&res, 0x222));
  CHECK(ipc_response_set_data(&res, "payld", 6));
  res.out_pointer_count = 2;
  res.out_pointers[1] = (IPC_Buffer){.gva = 0x7A12345678ull, .size = 0x10};
  return res;
}

static void test_response_write_everything(void) {
  const IPC_Response res = full_response();
  const uint32_t values[2] = {0x31, 0x32};
  for (uint32_t is_domain = 0; is_domain < 2; is_domain++) {
    uint8_t buf[BUF_BYTES];
    memset(buf, FIXTURE_FILL_BYTE, sizeof(buf));
    CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, is_domain != 0, values));
    Fixture_Libnx_Response view;
    CHECK(fixture_libnx_read(buf, is_domain != 0, &view));
    CHECK(view.result == 0);
    CHECK(view.num_copy_handles == 1 && view.copy_handles[0] == 0x111);
    uint32_t end = view.data_offset + 8u; /* the payload in whole words */
    if (is_domain) {
      /* Objects are ids behind the payload; no handles for them. */
      CHECK(view.num_move_handles == 1 && view.move_handles[0] == 0x222);
      CHECK(view.num_out_objects == 2);
      CHECK(fixture_read_u32(buf, end) == 0x31 && fixture_read_u32(buf, end + 4u) == 0x32);
      end += 8u;
    } else {
      /* Objects are the first move handles. */
      CHECK(view.num_move_handles == 3);
      CHECK(view.move_handles[0] == 0x31 && view.move_handles[1] == 0x32);
      CHECK(view.move_handles[2] == 0x222);
    }
    CHECK(memcmp(buf + view.data_offset, "payld", 6) == 0);
    CHECK(view.num_statics == 2);
    CHECK(fixture_read_u32(buf, view.statics_offset) == 0); /* index 0, null */
    CHECK(fixture_read_u32(buf, view.statics_offset + 4u) == 0);
    CHECK(fixture_read_u32(buf, view.statics_offset + 8u) == 0x0010A1C1u);
    CHECK(fixture_read_u32(buf, view.statics_offset + 12u) == 0x12345678u);
    CHECK(view.data_words_offset + view.num_data_words * 4u >= end);
  }
}

static void test_response_write_failure_carries_only_its_result(void) {
  IPC_Response res = full_response();
  res.result = 0x0E15u;
  uint8_t buf[BUF_BYTES];
  CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, true, NULL));
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read(buf, true, &view));
  CHECK(view.result == 0x0E15u);
  CHECK(!view.has_special_header && view.num_statics == 0 && view.num_out_objects == 0);
  for (uint32_t i = view.data_offset; i < BUF_BYTES; i++) CHECK(buf[i] == 0);
}

static void test_response_write_capacity(void) {
  IPC_Response res;
  memset(&res, 0, sizeof(res));
  uint8_t data[IPC_MAX_OUT_DATA_BYTES];
  memset(data, 0x5A, sizeof(data));
  uint8_t buf[BUF_BYTES];
  /* The largest payload fits a bare domain response exactly... */
  CHECK(ipc_response_set_data(&res, data, sizeof(data)));
  CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, true, NULL));
  Fixture_Libnx_Response view;
  CHECK(fixture_libnx_read(buf, true, &view));
  CHECK(memcmp(buf + view.data_offset, data, sizeof(data)) == 0);
  /* ...and one handle more is refused, not truncated. */
  memset(buf, FIXTURE_FILL_BYTE, sizeof(buf));
  CHECK(ipc_response_add_copy_handle(&res, 1));
  CHECK_CODE(ipc_response_write(buf, BUF_BYTES, &res, true, NULL), RESULT_INVALID_ARGUMENT);
  CHECK(buf[0] == FIXTURE_FILL_BYTE);

  /* The wire has 4 bits for the move handles, out objects included. */
  memset(&res, 0, sizeof(res));
  const uint32_t value = 1;
  for (uint32_t i = 0; i < 15; i++) CHECK(ipc_response_add_move_handle(&res, i + 2u));
  CHECK_OK(ipc_response_write(buf, BUF_BYTES, &res, false, &value));
  CHECK(ipc_response_add_object(&res, (Service_Object){.interface = &fake_interface}));
  CHECK_CODE(ipc_response_write(buf, BUF_BYTES, &res, false, &value), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(ipc_response_write(buf, BUF_BYTES, &res, true, NULL), RESULT_INVALID_ARGUMENT);
}

/* --- sessions and domains --- */

/* An interface whose instances count their references. */
static void counted_retain(void *instance) { (*(int *)instance)++; }
static void counted_release(void *instance) {
  CHECK(*(int *)instance > 0);
  (*(int *)instance)--;
}
static const Service_Interface counted_interface = {.name = "counted:",
                                                    .pointer_buffer_size = 0x500,
                                                    .retain = counted_retain,
                                                    .release = counted_release};

/* Large (the domain entries): static, not on the stack. */
static IPC_Session_Table g_table;

static void test_session_table_alloc_at_free(void) {
  IPC_Session_Table *table = &g_table;
  ipc_session_table_init(table);

  int refs = 1;
  const Service_Object object = {.interface = &counted_interface, .instance = &refs};
  const uint32_t slot = ipc_session_alloc(table, object);
  CHECK(slot == 0); /* lowest free slot first */

  IPC_Session *session = ipc_session_at(table, slot);
  CHECK(session != NULL);
  CHECK(session->object.interface == &counted_interface);
  CHECK(session->object.instance == &refs);
  CHECK(session->domain == NULL);
  CHECK(session->pointer_buffer_size == 0x500);
  CHECK(refs == 1); /* taken over, not added */

  CHECK(ipc_session_at(table, slot + 1) == NULL);         /* free */
  CHECK(ipc_session_at(table, IPC_MAX_SESSIONS) == NULL); /* out of range */
  CHECK(ipc_session_at(table, IPC_NO_SESSION) == NULL);

  /* Closing the server end drops the object; freeing after it, nothing
   * more. */
  ipc_session_close_server(table, session);
  CHECK(session->server_closed && refs == 0);
  CHECK(ipc_session_clone(table, session) == IPC_NO_SESSION);
  CHECK(ipc_session_free(table, slot));
  CHECK(ipc_session_at(table, slot) == NULL);
  CHECK(!ipc_session_free(table, slot)); /* already free */
  CHECK(!ipc_session_free(table, IPC_MAX_SESSIONS));

  /* The freed slot is reused by the next alloc, and starts clean. */
  refs = 1;
  CHECK(ipc_session_alloc(table, object) == slot);
  CHECK(!ipc_session_at(table, slot)->server_closed);
  CHECK(ipc_session_free(table, slot));
  CHECK(refs == 0);
}

static void test_session_table_exhaustion(void) {
  IPC_Session_Table *table = &g_table;
  ipc_session_table_init(table);
  const Service_Object object = {0};

  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) {
    CHECK(ipc_session_alloc(table, object) == i);
  }
  CHECK(ipc_session_alloc(table, object) == IPC_NO_SESSION);
  CHECK(ipc_session_clone(table, ipc_session_at(table, 0)) == IPC_NO_SESSION);
}

static void test_clone_shares_an_object(void) {
  IPC_Session_Table *table = &g_table;
  ipc_session_table_init(table);
  int refs = 1;
  const uint32_t slot =
      ipc_session_alloc(table, (Service_Object){.interface = &counted_interface, .instance = &refs});
  const uint32_t clone = ipc_session_clone(table, ipc_session_at(table, slot));
  CHECK(clone != IPC_NO_SESSION && clone != slot);
  CHECK(refs == 2);
  CHECK(ipc_session_at(table, clone)->object.instance == &refs);
  CHECK(ipc_session_at(table, clone)->pointer_buffer_size == 0x500);
  CHECK(ipc_session_free(table, slot));
  CHECK(refs == 1);
  CHECK(ipc_session_free(table, clone));
  CHECK(refs == 0);
}

static void test_domain_objects(void) {
  IPC_Session_Table *table = &g_table;
  ipc_session_table_init(table);
  int root = 1;
  int child = 0;
  const Service_Object root_object = {.interface = &counted_interface, .instance = &root};
  const Service_Object child_object = {.interface = &counted_interface, .instance = &child};
  IPC_Session *session = ipc_session_at(table, ipc_session_alloc(table, root_object));

  uint32_t root_id = 0;
  CHECK_OK(ipc_session_convert_to_domain(table, session, &root_id));
  CHECK(root_id == 1);
  CHECK(root == 1);
  CHECK(ipc_domain_get(table, session->domain, root_id)->instance == &root);
  uint32_t again = 0;
  CHECK_CODE(ipc_session_convert_to_domain(table, session, &again), RESULT_INVALID_ARGUMENT);

  /* Ids: in order, and a freed one comes back first. */
  child = 2;
  CHECK(ipc_domain_add(table, session->domain, child_object) == 2);
  CHECK(ipc_domain_add(table, session->domain, child_object) == 3);
  CHECK(ipc_domain_remove(table, session->domain, 2));
  CHECK(child == 1);
  CHECK(ipc_domain_get(table, session->domain, 2) == NULL);
  CHECK(!ipc_domain_remove(table, session->domain, 2));
  child = 2;
  CHECK(ipc_domain_add(table, session->domain, child_object) == 2);

  CHECK(ipc_domain_get(table, session->domain, IPC_NO_DOMAIN_OBJECT) == NULL);
  CHECK(ipc_domain_get(table, session->domain, IPC_DOMAIN_ENTRY_CAPACITY + 1u) == NULL);

  /* Another domain cannot see, or close, this one's objects. */
  int other = 1;
  IPC_Session *stranger = ipc_session_at(
      table,
      ipc_session_alloc(table, (Service_Object){.interface = &counted_interface, .instance = &other}));
  uint32_t other_id = 0;
  CHECK_OK(ipc_session_convert_to_domain(table, stranger, &other_id));
  CHECK(stranger->domain != session->domain && other_id == 4);
  CHECK(ipc_domain_get(table, stranger->domain, root_id) == NULL);
  CHECK(!ipc_domain_remove(table, stranger->domain, root_id));

  /* A clone is on the same domain, which lives until its last session. */
  const uint32_t clone = ipc_session_clone(table, session);
  CHECK(ipc_session_at(table, clone)->domain == session->domain);
  CHECK(root == 1); /* the domain holds the object, once */
  ipc_session_close_server(table, session);
  CHECK(root == 1 && child == 2);
  CHECK(ipc_domain_get(table, ipc_session_at(table, clone)->domain, root_id) != NULL);
  CHECK(ipc_session_free(table, clone));
  CHECK(root == 0 && child == 0);
  CHECK(other == 1);

  /* The unload path releases what is left. */
  ipc_session_table_reset(table);
  CHECK(other == 0);
  CHECK(ipc_session_at(table, 0) == NULL);
}

static void test_domain_entries_run_out(void) {
  IPC_Session_Table *table = &g_table;
  ipc_session_table_init(table);
  int refs = 1;
  const Service_Object object = {.interface = &counted_interface, .instance = &refs};
  IPC_Session *session = ipc_session_at(table, ipc_session_alloc(table, object));
  uint32_t id = 0;
  CHECK_OK(ipc_session_convert_to_domain(table, session, &id));
  for (uint32_t i = 1; i < IPC_DOMAIN_ENTRY_CAPACITY; i++) {
    refs++;
    CHECK(ipc_domain_add(table, session->domain, object) == i + 1u);
  }
  CHECK(ipc_domain_add(table, session->domain, object) == IPC_NO_DOMAIN_OBJECT);

  /* Converting then fails and leaves the session as it was. */
  int plain = 1;
  IPC_Session *other = ipc_session_at(
      table,
      ipc_session_alloc(table, (Service_Object){.interface = &counted_interface, .instance = &plain}));
  CHECK_CODE(ipc_session_convert_to_domain(table, other, &id), RESULT_OUT_OF_MEMORY);
  CHECK(other->domain == NULL && other->object.instance == &plain);
  ipc_session_table_reset(table);
  CHECK(refs == 0 && plain == 0);
}

int main(void) {
  test_parse_libnx_register_client();
  test_parse_libnx_get_service();
  test_parse_libnx_close();
  test_parse_rejects_libnx_tipc();
  test_parse_near_full_buffer();
  test_parse_rejects_section_too_short_for_header();
  test_parse_with_pid();
  test_parse_rejects_bad_buffer_size();
  test_parse_rejects_unsupported_cmif_types();
  test_parse_context_types();
  test_parse_libnx_control();
  test_parse_libnx_domain_close();
  test_parse_libnx_domain_full();
  test_parse_receive_list();
  test_parse_domain_bounds();
  test_parse_rejects_bad_descriptors();
  test_parse_rejects_bad_magic();
  test_dispatch_known_and_unknown_command();
  test_response_adders_stop_at_their_limits();
  test_response_write_no_handles();
  test_response_write_one_handle();
  test_response_write_everything();
  test_response_write_failure_carries_only_its_result();
  test_response_write_capacity();
  test_session_table_alloc_at_free();
  test_session_table_exhaustion();
  test_clone_shares_an_object();
  test_domain_objects();
  test_domain_entries_run_out();
  printf("[" CHECK_NAME "] all checks passed\n");
  return 0;
}
