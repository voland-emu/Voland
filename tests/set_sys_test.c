/** set:sys through SendSyncRequest, as libnx's setsysGetFirmwareVersion asks. */
#define CHECK_NAME "set_sys_test"
#include "check.h"

#include "vi_client.h"

#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u

static uint32_t get_version(uint32_t session, uint32_t command, uint64_t size) {
  const Message m = {.command = command, .out_count = 1, .out = {{WINDOW_GVA, size}},
                     .as_pointers = true};
  Fixture_Libnx_Response view;
  return vi_command(session, &m, NULL, 0, &view);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load_program();
  const uint32_t session = get_service("set:sys");
  for (uint32_t command = 3; command <= 4; command++) {
    uint8_t version[0x101];
    memset(version, 0x77, sizeof version);
    write_guest(WINDOW_GVA, version, sizeof version);
    CHECK(get_version(session, command, 0x100) == 0);
    read_guest(WINDOW_GVA, version, sizeof version);
    static const uint8_t k_numbers[8] = {18, 1, 0, 0, 0, 0, 0, 0};
    CHECK(memcmp(version, k_numbers, 8) == 0);
    CHECK(strcmp((const char *)version + 0x08, "NX") == 0);
    CHECK(strspn((const char *)version + 0x28, "0") == 63 && version[0x28 + 63] == 0);
    CHECK(strcmp((const char *)version + 0x68, "18.1.0") == 0);
    CHECK(strstr((const char *)version + 0x80, "18.1.0") != NULL && version[0xFF] == 0);
    CHECK(version[0x100] == 0x77); /* nothing past the end */

    CHECK(get_version(session, command, 0xFF) != 0);
    const Message none = {.command = command};
    Fixture_Libnx_Response view;
    CHECK(vi_command(session, &none, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  }
  CHECK(vi_simple(session, 0, NULL, 0) == NOT_IMPLEMENTED);
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
