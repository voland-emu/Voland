#include "hle/services/set/set_sys.h"

#include <string.h>

_Static_assert(sizeof(SET_SYS_FIRMWARE_DISPLAY_VERSION) <= 0x18 &&
                   sizeof(SET_SYS_FIRMWARE_DISPLAY_TITLE) <= 0x80,
               "the version's texts must fit their fields");

static HLE_Service_Result cmd_get_firmware_version(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)self;
  Set_Sys_Firmware_Version version = {
      .major = SET_SYS_FIRMWARE_MAJOR,
      .minor = SET_SYS_FIRMWARE_MINOR,
      .micro = SET_SYS_FIRMWARE_MICRO,
      .platform = SET_SYS_FIRMWARE_PLATFORM,
      .display_version = SET_SYS_FIRMWARE_DISPLAY_VERSION,
      .display_title = SET_SYS_FIRMWARE_DISPLAY_TITLE,
  };
  /* Fills the field but for its terminator. */
  memset(version.version_hash, '0', sizeof version.version_hash - 1);
  return ipc_response_write_pointer(req, res, 0, &version, sizeof version);
}

static const Service_Command k_commands[] = {
    {SET_SYS_CMD_GET_FIRMWARE_VERSION, cmd_get_firmware_version, "GetFirmwareVersion"},
    {SET_SYS_CMD_GET_FIRMWARE_VERSION2, cmd_get_firmware_version, "GetFirmwareVersion2"},
};

const Service_Interface set_sys_interface = {
    .name = "set:sys",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
    .pointer_buffer_size = SET_SYS_POINTER_BUFFER_BYTES,
};

Error set_sys_register(SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "set:sys";
  return sm_register_service(sm, k_name, &set_sys_interface, NULL);
}
