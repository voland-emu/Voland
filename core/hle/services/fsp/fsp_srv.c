#include "hle/services/fsp/fsp_srv.h"

#include <string.h>

#include "common/assert.h"
#include "common/log.h"

void fsp_init(FSP_Context *fsp, HLE_Context *hle, uint8_t *sd_card_blocks) {
  fsp->hle = hle;
  fsp->romfs = NULL;
  memory_fs_init(&fsp->sd_card, sd_card_blocks);
}

void fsp_set_romfs(FSP_Context *fsp, const Byte_Source *romfs) { fsp->romfs = romfs; }

void fsp_reset(FSP_Context *fsp) {
  fsp->romfs = NULL;
  memory_fs_reset(&fsp->sd_card);
}

Error fsp_register(FSP_Context *fsp, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "fsp-srv";
  return sm_register_service(sm, k_name, &fsp_srv_interface, fsp);
}

static void set_data(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "fsp-srv: a response payload did not fit");
}

static void add_object(IPC_Response *res, const Service_Interface *interface, void *instance) {
  const bool added = ipc_response_add_object(res, (Service_Object){interface, instance});
  SWITCH_ASSERT_ALWAYS(added, "fsp-srv: one object did not fit a response");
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
  (void)req;
  add_object(res, &fsp_file_system_interface, self->instance);
  return HLE_RESULT_SUCCESS;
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
  add_object(res, &fsp_storage_interface, fsp);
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

/* Flush and Commit: nothing is ever pending. */
static HLE_Service_Result cmd_flush(Service_Object *self, const IPC_Request *req,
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
  set_data(res, &size, sizeof size);
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* IFileSystem: the SD card.                                            */
/* ------------------------------------------------------------------ */

static HLE_Service_Result read_path(const IPC_Request *req, uint32_t index,
                                    char out[MEMORY_FS_PATH_BYTES]) {
  IPC_Buffer buffer;
  if (!ipc_request_in_pointer(req, index, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memset(out, 0, MEMORY_FS_PATH_BYTES);
  const uint64_t size = buffer.size < MEMORY_FS_PATH_BYTES ? buffer.size : MEMORY_FS_PATH_BYTES;
  return ipc_buffer_read(req, &buffer, 0, out, size);
}

typedef HLE_Service_Result (*Path_Function)(Memory_Fs *fs, const char *path);

static HLE_Service_Result with_path(Service_Object *self, const IPC_Request *req,
                                    Path_Function function) {
  FSP_Context *fsp = self->instance;
  char path[MEMORY_FS_PATH_BYTES];
  const HLE_Service_Result result = read_path(req, 0, path);
  return result == HLE_RESULT_SUCCESS ? function(&fsp->sd_card, path) : result;
}

static HLE_Service_Result cmd_create_file(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  FSP_Context *fsp = self->instance;
  struct {
    uint32_t option; /* 1: may exceed FAT's 4 GiB, which the card does not have */
    uint32_t padding;
    int64_t size;
  } in;
  if (req->data_size < sizeof in) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&in, req->data, sizeof in);
  char path[MEMORY_FS_PATH_BYTES];
  const HLE_Service_Result result = read_path(req, 0, path);
  return result == HLE_RESULT_SUCCESS ? memory_fs_create_file(&fsp->sd_card, path, in.size)
                                      : result;
}

static HLE_Service_Result cmd_delete_file(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  return with_path(self, req, memory_fs_delete_file);
}

static HLE_Service_Result cmd_create_directory(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)res;
  return with_path(self, req, memory_fs_create_directory);
}

static HLE_Service_Result cmd_delete_directory(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)res;
  return with_path(self, req, memory_fs_delete_directory);
}

static HLE_Service_Result delete_tree(Memory_Fs *fs, const char *path) {
  return memory_fs_delete_tree(fs, path, false);
}
static HLE_Service_Result clean_tree(Memory_Fs *fs, const char *path) {
  return memory_fs_delete_tree(fs, path, true);
}

static HLE_Service_Result cmd_delete_directory_recursively(Service_Object *self,
                                                           const IPC_Request *req,
                                                           IPC_Response *res) {
  (void)res;
  return with_path(self, req, delete_tree);
}

static HLE_Service_Result cmd_clean_directory_recursively(Service_Object *self,
                                                          const IPC_Request *req,
                                                          IPC_Response *res) {
  (void)res;
  return with_path(self, req, clean_tree);
}

static HLE_Service_Result rename_entry(Service_Object *self, const IPC_Request *req,
                                       Memory_Fs_Type type) {
  FSP_Context *fsp = self->instance;
  char from[MEMORY_FS_PATH_BYTES], to[MEMORY_FS_PATH_BYTES];
  HLE_Service_Result result = read_path(req, 0, from);
  if (result == HLE_RESULT_SUCCESS) result = read_path(req, 1, to);
  return result == HLE_RESULT_SUCCESS ? memory_fs_rename(&fsp->sd_card, type, from, to) : result;
}

static HLE_Service_Result cmd_rename_file(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  return rename_entry(self, req, MEMORY_FS_FILE);
}

static HLE_Service_Result cmd_rename_directory(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)res;
  return rename_entry(self, req, MEMORY_FS_DIRECTORY);
}

static HLE_Service_Result read_type(Service_Object *self, const IPC_Request *req,
                                    Memory_Fs_Type *out) {
  const FSP_Context *fsp = self->instance;
  char path[MEMORY_FS_PATH_BYTES];
  const HLE_Service_Result result = read_path(req, 0, path);
  return result == HLE_RESULT_SUCCESS ? memory_fs_type(&fsp->sd_card, path, out) : result;
}

static HLE_Service_Result cmd_get_entry_type(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  Memory_Fs_Type type;
  const HLE_Service_Result result = read_type(self, req, &type);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint32_t out = type;
  set_data(res, &out, sizeof out);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_file_time_stamp_raw(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  Memory_Fs_Type type;
  const HLE_Service_Result result = read_type(self, req, &type);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (type != MEMORY_FS_FILE) return FS_RESULT_PATH_NOT_FOUND;
  const FSP_Time_Stamp none = {0};
  set_data(res, &none, sizeof none);
  return HLE_RESULT_SUCCESS;
}

typedef HLE_Service_Result (*Open_Function)(Memory_Fs *fs, const char *path, uint32_t mode,
                                            Memory_Fs_Open **out);

static HLE_Service_Result open_entry(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res, uint32_t ignored_mode,
                                     Open_Function function, const Service_Interface *interface) {
  FSP_Context *fsp = self->instance;
  uint32_t mode;
  if (req->data_size < sizeof mode) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&mode, req->data, sizeof mode);
  char path[MEMORY_FS_PATH_BYTES];
  HLE_Service_Result result = read_path(req, 0, path);
  if (result != HLE_RESULT_SUCCESS) return result;
  Memory_Fs_Open *open;
  result = function(&fsp->sd_card, path, mode & ~ignored_mode, &open);
  if (result == HLE_RESULT_SUCCESS) add_object(res, interface, open);
  return result;
}

static HLE_Service_Result cmd_open_file(Service_Object *self, const IPC_Request *req,
                                        IPC_Response *res) {
  return open_entry(self, req, res, 0, memory_fs_open_file, &fsp_file_interface);
}

static HLE_Service_Result cmd_open_directory(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  return open_entry(self, req, res, FSP_DIRECTORY_NO_FILE_SIZE, memory_fs_open_directory,
                    &fsp_directory_interface);
}

/* Free and total space: the path only has to be there. */
static HLE_Service_Result answer_space(Service_Object *self, const IPC_Request *req,
                                       IPC_Response *res, uint64_t space) {
  Memory_Fs_Type type;
  const HLE_Service_Result result = read_type(self, req, &type);
  if (result != HLE_RESULT_SUCCESS) return result;
  const int64_t out = (int64_t)space;
  set_data(res, &out, sizeof out);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_free_space(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  const FSP_Context *fsp = self->instance;
  return answer_space(self, req, res, memory_fs_free_bytes(&fsp->sd_card));
}

static HLE_Service_Result cmd_get_total_space(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  return answer_space(self, req, res, MEMORY_FS_CAPACITY_BYTES);
}

/* ------------------------------------------------------------------ */
/* IFile and IDirectory.                                                */
/* ------------------------------------------------------------------ */

static void retain_open(void *instance) { memory_fs_retain(instance); }
static void release_open(void *instance) { memory_fs_release(instance); }

typedef struct File_Range {
  uint32_t option; /* write: 1 flushes, which there is nothing to do for */
  uint32_t padding;
  int64_t offset;
  uint64_t size;
} File_Range;

static HLE_Service_Result cmd_file_read(Service_Object *self, const IPC_Request *req,
                                        IPC_Response *res) {
  const Memory_Fs_Open *file = self->instance;
  File_Range in;
  IPC_Buffer buffer;
  if (req->data_size < sizeof in || !ipc_request_out_buffer(req, 0, &buffer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  memcpy(&in, req->data, sizeof in);
  if (in.size > buffer.size) return FSP_RESULT_INVALID_SIZE;
  uint64_t size = in.size;
  HLE_Service_Result result = memory_fs_begin_read(file, in.offset, &size);
  for (uint64_t done = 0; result == HLE_RESULT_SUCCESS && done < size;) {
    uint64_t run;
    const uint8_t *bytes = memory_fs_bytes(file, (uint64_t)in.offset + done, &run);
    if (run > size - done) run = size - done;
    result = ipc_buffer_write(req, &buffer, done, bytes, run);
    done += run;
  }
  if (result == HLE_RESULT_SUCCESS) set_data(res, &size, sizeof size);
  return result;
}

static HLE_Service_Result cmd_file_write(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  (void)res;
  Memory_Fs_Open *file = self->instance;
  File_Range in;
  IPC_Buffer buffer;
  if (req->data_size < sizeof in || !ipc_request_in_buffer(req, 0, &buffer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  memcpy(&in, req->data, sizeof in);
  if (in.size > buffer.size) return FSP_RESULT_INVALID_SIZE;
  const uint64_t old_size = memory_fs_file_size(file);
  HLE_Service_Result result = memory_fs_begin_write(file, in.offset, in.size);
  if (result != HLE_RESULT_SUCCESS) return result;
  for (uint64_t done = 0; result == HLE_RESULT_SUCCESS && done < in.size;) {
    uint64_t run;
    uint8_t *bytes = memory_fs_bytes(file, (uint64_t)in.offset + done, &run);
    if (run > in.size - done) run = in.size - done;
    result = ipc_buffer_read(req, &buffer, done, bytes, run);
    done += run;
  }
  /* The guest's memory was not all there: the file does not get longer. */
  if (result != HLE_RESULT_SUCCESS) (void)memory_fs_set_file_size(file, (int64_t)old_size);
  return result;
}

static HLE_Service_Result cmd_file_set_size(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)res;
  int64_t size;
  if (req->data_size < sizeof size) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&size, req->data, sizeof size);
  return memory_fs_set_file_size(self->instance, size);
}

static HLE_Service_Result cmd_file_get_size(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)req;
  const int64_t size = (int64_t)memory_fs_file_size(self->instance);
  set_data(res, &size, sizeof size);
  return HLE_RESULT_SUCCESS;
}

/* As many entries as fit the buffer; the next Read goes on behind them. */
static HLE_Service_Result cmd_directory_read(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  Memory_Fs_Open *directory = self->instance;
  IPC_Buffer buffer;
  if (!ipc_request_out_buffer(req, 0, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  const uint64_t room = buffer.size / sizeof(FSP_Directory_Entry);
  int64_t count = 0;
  Memory_Fs_Listing line;
  while ((uint64_t)count < room && memory_fs_list_next(directory, &line)) {
    FSP_Directory_Entry entry = {.type = (uint8_t)line.type, .size = line.size};
    memcpy(entry.name, line.name, sizeof line.name);
    const HLE_Service_Result result =
        ipc_buffer_write(req, &buffer, (uint64_t)count * sizeof entry, &entry, sizeof entry);
    if (result != HLE_RESULT_SUCCESS) return result;
    count++;
  }
  set_data(res, &count, sizeof count);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_directory_get_entry_count(Service_Object *self,
                                                        const IPC_Request *req,
                                                        IPC_Response *res) {
  (void)req;
  const int64_t count = memory_fs_list_count(self->instance);
  set_data(res, &count, sizeof count);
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
    {FSP_CMD_STORAGE_FLUSH, cmd_flush, "Flush"},
    {FSP_CMD_STORAGE_SET_SIZE, cmd_storage_unsupported_write, "SetSize"},
    {FSP_CMD_STORAGE_GET_SIZE, cmd_storage_get_size, "GetSize"},
};

static const Service_Command k_file_system_commands[] = {
    {FSP_CMD_FS_CREATE_FILE, cmd_create_file, "CreateFile"},
    {FSP_CMD_FS_DELETE_FILE, cmd_delete_file, "DeleteFile"},
    {FSP_CMD_FS_CREATE_DIRECTORY, cmd_create_directory, "CreateDirectory"},
    {FSP_CMD_FS_DELETE_DIRECTORY, cmd_delete_directory, "DeleteDirectory"},
    {FSP_CMD_FS_DELETE_DIRECTORY_RECURSIVELY, cmd_delete_directory_recursively,
     "DeleteDirectoryRecursively"},
    {FSP_CMD_FS_RENAME_FILE, cmd_rename_file, "RenameFile"},
    {FSP_CMD_FS_RENAME_DIRECTORY, cmd_rename_directory, "RenameDirectory"},
    {FSP_CMD_FS_GET_ENTRY_TYPE, cmd_get_entry_type, "GetEntryType"},
    {FSP_CMD_FS_OPEN_FILE, cmd_open_file, "OpenFile"},
    {FSP_CMD_FS_OPEN_DIRECTORY, cmd_open_directory, "OpenDirectory"},
    {FSP_CMD_FS_COMMIT, cmd_flush, "Commit"},
    {FSP_CMD_FS_GET_FREE_SPACE, cmd_get_free_space, "GetFreeSpaceSize"},
    {FSP_CMD_FS_GET_TOTAL_SPACE, cmd_get_total_space, "GetTotalSpaceSize"},
    {FSP_CMD_FS_CLEAN_DIRECTORY_RECURSIVELY, cmd_clean_directory_recursively,
     "CleanDirectoryRecursively"},
    {FSP_CMD_FS_GET_FILE_TIME_STAMP_RAW, cmd_get_file_time_stamp_raw, "GetFileTimeStampRaw"},
};

static const Service_Command k_file_commands[] = {
    {FSP_CMD_FILE_READ, cmd_file_read, "Read"},
    {FSP_CMD_FILE_WRITE, cmd_file_write, "Write"},
    {FSP_CMD_FILE_FLUSH, cmd_flush, "Flush"},
    {FSP_CMD_FILE_SET_SIZE, cmd_file_set_size, "SetSize"},
    {FSP_CMD_FILE_GET_SIZE, cmd_file_get_size, "GetSize"},
};

static const Service_Command k_directory_commands[] = {
    {FSP_CMD_DIRECTORY_READ, cmd_directory_read, "Read"},
    {FSP_CMD_DIRECTORY_GET_ENTRY_COUNT, cmd_directory_get_entry_count, "GetEntryCount"},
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

const Service_Interface fsp_file_system_interface = {
    .name = "IFileSystem",
    .commands = k_file_system_commands,
    .command_count = sizeof(k_file_system_commands) / sizeof(k_file_system_commands[0]),
    .pointer_buffer_size = FSP_POINTER_BUFFER_BYTES,
};

const Service_Interface fsp_file_interface = {
    .name = "IFile",
    .commands = k_file_commands,
    .command_count = sizeof(k_file_commands) / sizeof(k_file_commands[0]),
    .pointer_buffer_size = FSP_POINTER_BUFFER_BYTES,
    .retain = retain_open,
    .release = release_open,
};

const Service_Interface fsp_directory_interface = {
    .name = "IDirectory",
    .commands = k_directory_commands,
    .command_count = sizeof(k_directory_commands) / sizeof(k_directory_commands[0]),
    .pointer_buffer_size = FSP_POINTER_BUFFER_BYTES,
    .retain = retain_open,
    .release = release_open,
};
