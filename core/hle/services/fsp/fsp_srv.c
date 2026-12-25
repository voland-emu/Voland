#include "hle/services/fsp/fsp_srv.h"

#include <string.h>

#include "common/assert.h"
#include "common/log.h"

void fsp_init(FSP_Context *fsp, HLE_Context *hle) {
  fsp->hle = hle;
  fsp->romfs = NULL;
}

void fsp_set_romfs(FSP_Context *fsp, const Byte_Source *romfs) { fsp->romfs = romfs; }

void fsp_reset(FSP_Context *fsp) { fsp->romfs = NULL; }

Error fsp_register(FSP_Context *fsp, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "fsp-srv";
  return sm_register_service(sm, k_name, &fsp_srv_interface, fsp);
}

/* ------------------------------------------------------------------ */
/* fsp-srv.                                                            */
/* ------------------------------------------------------------------ */

/* Accepted: there is one process, and it is the caller. */
static HLE_Service_Result cmd_set_current_process(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_open_sd_card(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return FSP_RESULT_SD_CARD_ABSENT;
}

static HLE_Service_Result cmd_target_not_found(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return FSP_RESULT_TARGET_NOT_FOUND;
}

static HLE_Service_Result cmd_open_own_storage(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  FSP_Context *fsp = self->instance;
  if (!fsp->romfs) return FSP_RESULT_TARGET_NOT_FOUND;
  const bool added = ipc_response_add_object(res, (Service_Object){&fsp_storage_interface, fsp});
  SWITCH_ASSERT_ALWAYS(added, "fsp-srv: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* IStorage.                                                           */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_storage_read(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res) {
  (void)res;
  FSP_Context *fsp = self->instance;
  struct {
    int64_t offset;
    int64_t size;
  } in;
  IPC_Buffer buffer;
  if (req->data_size < sizeof in || !ipc_request_out_buffer(req, 0, &buffer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  memcpy(&in, req->data, sizeof in);
  if (in.offset < 0) return FSP_RESULT_INVALID_OFFSET;
  if (in.size < 0 || (uint64_t)in.size > buffer.size) return FSP_RESULT_INVALID_SIZE;
  const uint64_t offset = (uint64_t)in.offset;
  const uint64_t size = (uint64_t)in.size;
  if (offset > fsp->romfs->size || size > fsp->romfs->size - offset) return FSP_RESULT_OUT_OF_RANGE;

  for (uint64_t done = 0; done < size;) {
    const uint64_t left = size - done;
    const uint64_t step = left < FSP_STAGING_BYTES ? left : FSP_STAGING_BYTES;
    const Error err = byte_source_read(fsp->romfs, offset + done, fsp->staging, step);
    if (!error_is_ok(err)) {
      log_error("[fsp-srv] reading the program's file failed: %s", err.message);
      return FSP_RESULT_HOST_READ_FAILED;
    }
    const HLE_Service_Result result = ipc_buffer_write(req, &buffer, done, fsp->staging, step);
    if (result != HLE_RESULT_SUCCESS) return result;
    done += step;
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_storage_unsupported_write(Service_Object *self,
                                                        const IPC_Request *req,
                                                        IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return FSP_RESULT_UNSUPPORTED_WRITE;
}

/* Nothing is ever pending. */
static HLE_Service_Result cmd_storage_flush(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_storage_get_size(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  const FSP_Context *fsp = self->instance;
  const int64_t size = (int64_t)fsp->romfs->size;
  const bool set = ipc_response_set_data(res, &size, sizeof size);
  SWITCH_ASSERT_ALWAYS(set, "fsp-srv: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_commands[] = {
    {FSP_CMD_SET_CURRENT_PROCESS, cmd_set_current_process, "SetCurrentProcess"},
    {FSP_CMD_OPEN_SD_CARD_FILE_SYSTEM, cmd_open_sd_card, "OpenSdCardFileSystem"},
    {FSP_CMD_OPEN_SAVE_DATA_FILE_SYSTEM, cmd_target_not_found, "OpenSaveDataFileSystem"},
    {FSP_CMD_OPEN_DATA_STORAGE_BY_CURRENT_PROCESS, cmd_open_own_storage,
     "OpenDataStorageByCurrentProcess"},
    {FSP_CMD_OPEN_DATA_STORAGE_BY_DATA_ID, cmd_target_not_found, "OpenDataStorageByDataId"},
    {FSP_CMD_OPEN_PATCH_DATA_STORAGE_BY_CURRENT_PROCESS, cmd_target_not_found,
     "OpenPatchDataStorageByCurrentProcess"},
};

static const Service_Command k_storage_commands[] = {
    {FSP_CMD_STORAGE_READ, cmd_storage_read, "Read"},
    {FSP_CMD_STORAGE_WRITE, cmd_storage_unsupported_write, "Write"},
    {FSP_CMD_STORAGE_FLUSH, cmd_storage_flush, "Flush"},
    {FSP_CMD_STORAGE_SET_SIZE, cmd_storage_unsupported_write, "SetSize"},
    {FSP_CMD_STORAGE_GET_SIZE, cmd_storage_get_size, "GetSize"},
};

const Service_Interface fsp_srv_interface = {
    .name = "fsp-srv",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
    .pointer_buffer_size = FSP_POINTER_BUFFER_BYTES,
};

const Service_Interface fsp_storage_interface = {
    .name = "IStorage",
    .commands = k_storage_commands,
    .command_count = sizeof(k_storage_commands) / sizeof(k_storage_commands[0]),
    .pointer_buffer_size = FSP_POINTER_BUFFER_BYTES,
};
