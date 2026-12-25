/**
 * set:sys: system settings (DESIGN.md §12, item 8). So far only the firmware
 * version, which libnx reads before anything else: it picks its code paths,
 * and the size and commands of later requests, by it.
 *
 * The version is one constant for every program, and synthesized: no
 * Nintendo data is needed or shipped. Raising it changes what programs ask
 * of every service, so it changes only together with those services:
 *   6.0   time's shared memory
 *   16.0  fsp-srv OpenFileSystemWithId becomes command 10
 *   18.0  hid ActivateNpadWithRevision, revision 5
 * The version hash is all '0' characters, which no real firmware has.
 *
 * Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_SET_SET_SYS_H
#define SWITCH_HLE_SERVICES_SET_SET_SYS_H

#include <stdint.h>

#include "common/result.h"
#include "hle/kernel/ipc.h"
#include "hle/services/sm/sm.h"

#define SET_SYS_CMD_GET_FIRMWARE_VERSION ((uint32_t)3)
#define SET_SYS_CMD_GET_FIRMWARE_VERSION2 ((uint32_t)4) /* 3.0.0+; same answer here */

#define SET_SYS_FIRMWARE_MAJOR 18u
#define SET_SYS_FIRMWARE_MINOR 1u
#define SET_SYS_FIRMWARE_MICRO 0u
#define SET_SYS_FIRMWARE_DISPLAY_VERSION "18.1.0"
#define SET_SYS_FIRMWARE_PLATFORM "NX"
#define SET_SYS_FIRMWARE_DISPLAY_TITLE "Voland, compatible with 18.1.0"
#define SET_SYS_POINTER_BUFFER_BYTES ((uint16_t)0x1000)

/* What both commands write to their out pointer buffer. */
typedef struct Set_Sys_Firmware_Version {
  uint8_t major;
  uint8_t minor;
  uint8_t micro;
  uint8_t padding1;
  uint8_t revision_major;
  uint8_t revision_minor;
  uint8_t padding2[2];
  char platform[0x20];
  char version_hash[0x40];
  char display_version[0x18];
  char display_title[0x80];
} Set_Sys_Firmware_Version;
_Static_assert(sizeof(Set_Sys_Firmware_Version) == 0x100, "the firmware version is wire format");

/* Registers set:sys. It has no state. sm_register_service's errors. */
Error set_sys_register(SM_Context *sm);

extern const Service_Interface set_sys_interface;

#endif /* SWITCH_HLE_SERVICES_SET_SET_SYS_H */
