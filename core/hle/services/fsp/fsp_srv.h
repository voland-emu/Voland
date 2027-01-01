/**
 * fsp-srv: storage and filesystems (DESIGN.md §12, item 5; §15): the
 * program's own RomFS, read-only, and an SD card.
 *
 * Interfaces: fsp-srv, IStorage, IFileSystem, IFile and IDirectory. libnx
 * makes the session a domain and clones it three times; ipc.h does both.
 *
 * RomFS is served as raw bytes: the guest reads the image and parses it
 * itself, so romfs.h is not involved. The bytes come from the Byte_Source
 * the program was loaded from (emulator.h, Program_Content), so that source
 * must stay readable until the program is unloaded. A read copies through a
 * staging buffer in FSP_STAGING_BYTES steps, straight into guest memory
 * through the vmm. It takes no virtual time: Horizon's would, and nothing
 * measured depends on it yet.
 *
 * The SD card is memory_fs.h's, empty for every program and forgotten with
 * it. Its files are copied between guest and card without a buffer between,
 * and take no virtual time either. They have no time stamps: the answer says
 * that it is not valid.
 *
 * What is absent answers as an empty console does:
 *   save data, data ids, patches
 *                    FSP_RESULT_TARGET_NOT_FOUND. Save data is Phase 6.
 * Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_FSP_FSP_SRV_H
#define SWITCH_HLE_SERVICES_FSP_FSP_SRV_H

#include <stdint.h>

#include "common/result.h"
#include "hle/hle.h"
#include "hle/loader/byte_source.h"
#include "hle/services/fsp/memory_fs.h"
#include "hle/services/sm/sm.h"

/* fsp-srv */
#define FSP_CMD_SET_CURRENT_PROCESS ((uint32_t)1)
#define FSP_CMD_OPEN_SD_CARD_FILE_SYSTEM ((uint32_t)18)
#define FSP_CMD_OPEN_SAVE_DATA_FILE_SYSTEM ((uint32_t)51)
#define FSP_CMD_OPEN_DATA_STORAGE_BY_CURRENT_PROCESS ((uint32_t)200)
#define FSP_CMD_OPEN_DATA_STORAGE_BY_DATA_ID ((uint32_t)202)
#define FSP_CMD_OPEN_PATCH_DATA_STORAGE_BY_CURRENT_PROCESS ((uint32_t)203)

/* IStorage. Write and SetSize are FSP_RESULT_UNSUPPORTED_WRITE. */
#define FSP_CMD_STORAGE_READ ((uint32_t)0)
#define FSP_CMD_STORAGE_WRITE ((uint32_t)1)
#define FSP_CMD_STORAGE_FLUSH ((uint32_t)2)
#define FSP_CMD_STORAGE_SET_SIZE ((uint32_t)3)
#define FSP_CMD_STORAGE_GET_SIZE ((uint32_t)4)

/* IFileSystem. QueryEntry (15) is not implemented. */
#define FSP_CMD_FS_CREATE_FILE ((uint32_t)0)
#define FSP_CMD_FS_DELETE_FILE ((uint32_t)1)
#define FSP_CMD_FS_CREATE_DIRECTORY ((uint32_t)2)
#define FSP_CMD_FS_DELETE_DIRECTORY ((uint32_t)3)
#define FSP_CMD_FS_DELETE_DIRECTORY_RECURSIVELY ((uint32_t)4)
#define FSP_CMD_FS_RENAME_FILE ((uint32_t)5)
#define FSP_CMD_FS_RENAME_DIRECTORY ((uint32_t)6)
#define FSP_CMD_FS_GET_ENTRY_TYPE ((uint32_t)7)
#define FSP_CMD_FS_OPEN_FILE ((uint32_t)8)
#define FSP_CMD_FS_OPEN_DIRECTORY ((uint32_t)9)
#define FSP_CMD_FS_COMMIT ((uint32_t)10)
#define FSP_CMD_FS_GET_FREE_SPACE ((uint32_t)11)
#define FSP_CMD_FS_GET_TOTAL_SPACE ((uint32_t)12)
#define FSP_CMD_FS_CLEAN_DIRECTORY_RECURSIVELY ((uint32_t)13)
#define FSP_CMD_FS_GET_FILE_TIME_STAMP_RAW ((uint32_t)14)

/* IFile. OperateRange (5) is not implemented. */
#define FSP_CMD_FILE_READ ((uint32_t)0)
#define FSP_CMD_FILE_WRITE ((uint32_t)1)
#define FSP_CMD_FILE_FLUSH ((uint32_t)2)
#define FSP_CMD_FILE_SET_SIZE ((uint32_t)3)
#define FSP_CMD_FILE_GET_SIZE ((uint32_t)4)

/* IDirectory */
#define FSP_CMD_DIRECTORY_READ ((uint32_t)0)
#define FSP_CMD_DIRECTORY_GET_ENTRY_COUNT ((uint32_t)1)

/* OpenDirectory's flag for a caller that does not want sizes. */
#define FSP_DIRECTORY_NO_FILE_SIZE (1u << 31)

/* What IDirectory's Read fills the guest's buffer with. */
typedef struct FSP_Directory_Entry {
  char name[MEMORY_FS_PATH_BYTES];
  uint8_t padding[3];
  uint8_t type; /* Memory_Fs_Type */
  uint8_t padding2[3];
  int64_t size;
} FSP_Directory_Entry;
_Static_assert(sizeof(FSP_Directory_Entry) == 0x310, "Horizon's layout");

typedef struct FSP_Time_Stamp {
  uint64_t created, modified, accessed;
  uint8_t is_valid;
  uint8_t padding[7];
} FSP_Time_Stamp;
_Static_assert(sizeof(FSP_Time_Stamp) == 0x20, "Horizon's layout");

/* Module 2; the filesystem's are in memory_fs.h. */
#define FSP_RESULT_TARGET_NOT_FOUND HLE_MAKE_RESULT(2, 1002)   /* 0x7D402 */
#define FSP_RESULT_OUT_OF_RANGE HLE_MAKE_RESULT(2, 3005)       /* 0x177A02 */
#define FSP_RESULT_INVALID_OFFSET HLE_MAKE_RESULT(2, 6061)     /* 0x2F5A02: negative */
#define FSP_RESULT_INVALID_SIZE HLE_MAKE_RESULT(2, 6062)       /* 0x2F5C02: over the buffer */
/* Horizon has one "unsupported write" per kind of storage; this is the one
 * for read-only block cache storage, the nearest to RomFS. */
#define FSP_RESULT_UNSUPPORTED_WRITE HLE_MAKE_RESULT(2, 6330)  /* 0x317402 */
/* The host failed to read the file (moved, or its disk is gone). Voland's
 * own: the last value of the fs module, which Horizon does not define. */
#define FSP_RESULT_HOST_READ_FAILED HLE_MAKE_RESULT(2, 8191)

#define FSP_STAGING_BYTES 0x10000u
#define FSP_POINTER_BUFFER_BYTES ((uint16_t)0)

typedef struct FSP_Context {
  HLE_Context *hle;
  const Byte_Source *romfs; /* NULL: the program has none */
  uint8_t staging[FSP_STAGING_BYTES];
  Memory_Fs sd_card;
} FSP_Context;

/* `hle` and `sd_card_blocks`, MEMORY_FS_CAPACITY_BYTES, must outlive the
 * context. */
void fsp_init(FSP_Context *fsp, HLE_Context *hle, uint8_t *sd_card_blocks);
/* The program being loaded has this RomFS image, or none (NULL). Borrowed
 * until fsp_reset. */
void fsp_set_romfs(FSP_Context *fsp, const Byte_Source *romfs);
/* Back to its state after fsp_init: open storages and files must be gone, so on
 * program unload AFTER hle_reset_process_state. */
void fsp_reset(FSP_Context *fsp);
/* Registers fsp-srv. sm_register_service's errors. */
Error fsp_register(FSP_Context *fsp, SM_Context *sm);

extern const Service_Interface fsp_srv_interface;
/* instance: the FSP_Context */
extern const Service_Interface fsp_storage_interface;
extern const Service_Interface fsp_file_system_interface;
/* instance: a Memory_Fs_Open, closed with the last session that has it */
extern const Service_Interface fsp_file_interface;
extern const Service_Interface fsp_directory_interface;

#endif /* SWITCH_HLE_SERVICES_FSP_FSP_SRV_H */
