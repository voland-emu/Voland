/* Small A64 programs for the voland-cli tests, as NRO code. The first
 * instruction lands at the module base + FIXTURE_NRO_HEADER_SIZE. */
#ifndef VOLAND_TESTS_CLI_PROGRAMS_H
#define VOLAND_TESTS_CLI_PROGRAMS_H

#include "loader_fixtures.h"

#include <string.h>

static const uint32_t k_program_exit[] = {
    0xD4000141u, /* svc #0xA   ExitThread */
};
static const uint32_t k_program_break[] = {
    0xD503201Fu, /* nop */
    0xD4200000u, /* brk #0 */
};
static const uint32_t k_program_fault[] = {
    0xD2800001u, /* mov x1, #0 */
    0xF9400020u, /* ldr x0, [x1] */
};
static const uint32_t k_program_loop[] = {
    0x14000000u, /* b . */
};
static const uint32_t k_program_wait_forever[] = {
    0xD2800001u, /* mov x1, #0 */
    0xD2800002u, /* mov x2, #0   no handles */
    0x92800003u, /* mov x3, #-1  no timeout */
    0xD4000301u, /* svc #0x18    WaitSynchronization */
    0xD4200000u, /* brk #0 */
};
static const uint32_t k_program_sleep_then_exit[] = {
    0xD29C2000u, /* mov  x0, #0xE100 */
    0xF2A0BEA0u, /* movk x0, #0x5F5, lsl #16   100,000,000 ns */
    0xD4000161u, /* svc  #0xB   SleepThread */
    0xD4000141u, /* svc  #0xA   ExitThread */
};
#define PROGRAM_SLEEP_MS 100u

static inline void build_program(const uint32_t *code, size_t size, Fixture_Buffer *out) {
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof params);
  params.text = code;
  params.text_size = size;
  fixture_build_nro(&params, out);
}
#define BUILD_PROGRAM(code, out) build_program(code, sizeof(code), out)

#endif /* VOLAND_TESTS_CLI_PROGRAMS_H */
