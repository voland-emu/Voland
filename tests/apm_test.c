/** apm through SendSyncRequest, as libnx's apmInitialize and its users ask. */
#define CHECK_NAME "apm_test"
#include "check.h"

#include "vi_client.h"

#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u
#define INVALID_ENUM 0xF001u
#define DEFAULT_CONFIGURATION 0x00020003u

static uint32_t get_configuration(uint32_t session, uint32_t mode, uint32_t *out) {
  const Message m = {.command = 1, .data = &mode, .data_size = 4};
  Fixture_Libnx_Response view;
  return vi_command(session, &m, out, 1, &view);
}

static uint32_t set_configuration(uint32_t session, uint32_t mode, uint32_t value) {
  const uint32_t in[2] = {mode, value};
  return vi_simple(session, 0, in, sizeof in);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  for (uint32_t cycle = 0; cycle < 2; cycle++) { /* what one program sets, the next does not see */
    load_program();
    const uint32_t apm = get_service("apm");
    uint32_t value = 99;
    const Message mode = {.command = 1};
    Fixture_Libnx_Response view;
    CHECK(vi_command(apm, &mode, &value, 1, &view) == 0 && value == 0);
    uint32_t session = 0, other = 0;
    CHECK(get_session(apm, 0, NULL, 0, &session) == 0 && get_session(apm, 0, NULL, 0, &other) == 0);
    for (uint32_t i = 0; i < 2; i++) {
      CHECK(get_configuration(session, i, &value) == 0 && value == DEFAULT_CONFIGURATION);
    }
    CHECK(set_configuration(session, 1, 0x92220007u) == 0);
    CHECK(get_configuration(other, 1, &value) == 0 && value == 0x92220007u);
    CHECK(get_configuration(other, 0, &value) == 0 && value == DEFAULT_CONFIGURATION);
    CHECK(set_configuration(session, 0, 0x00010000u) == 0);
    CHECK(get_configuration(session, 0, &value) == 0 && value == 0x00010000u);

    CHECK(get_configuration(session, 2, &value) == INVALID_ENUM);
    CHECK(get_configuration(session, UINT32_MAX, &value) == INVALID_ENUM);
    CHECK(set_configuration(session, 2, 1) == INVALID_ENUM);
    const uint32_t normal = 0;
    const Message short_set = {.command = 0, .data = &normal, .data_size = 4, .no_slack = true};
    CHECK(vi_command(session, &short_set, NULL, 0, &view) == CMIF_INVALID_REQUEST);
    const Message empty = {.command = 1, .no_slack = true};
    CHECK(vi_command(session, &empty, NULL, 0, &view) == CMIF_INVALID_REQUEST);
    CHECK(vi_simple(session, 2, NULL, 0) == NOT_IMPLEMENTED);
    CHECK(vi_simple(apm, 6, NULL, 0) == NOT_IMPLEMENTED);
    emulator_unload_program(&emu);
  }
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
