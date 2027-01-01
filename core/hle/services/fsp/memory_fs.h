/**
 * A filesystem in memory: the SD card that fsp-srv shows a program
 * (DESIGN.md §12, item 5). Knows nothing of IPC or guest memory; fsp_srv.h
 * puts the interfaces on top.
 *
 * It is empty when a program is loaded and gone when it is unloaded: nothing
 * is written to the host. Keeping files is save data's job (§25 Phase 6).
 *
 * All storage is the caller's, fixed in size: an entry table, and blocks that
 * files chain together. So the only thing that can run out is space, and the
 * same calls always give the same result.
 *
 * Paths are absolute, '/' between names, up to MEMORY_FS_PATH_BYTES with the
 * NUL. Empty names and "." are skipped and ".." goes up, but not out of the
 * root. Names keep the case they were made with and are found in any case
 * (ASCII only), as on the FAT and exFAT of a real card.
 *
 * A file can be open for reading many times, or once for writing. What is open
 * cannot be deleted or renamed, nor can a directory above it be renamed.
 *
 * Errors are Horizon's own results, since each has one to match.
 */
#ifndef SWITCH_HLE_SERVICES_FSP_MEMORY_FS_H
#define SWITCH_HLE_SERVICES_FSP_MEMORY_FS_H

#include <stdbool.h>
#include <stdint.h>

#include "hle/hle.h"

#define MEMORY_FS_CAPACITY_BYTES (32u * 1024u * 1024u)
#define MEMORY_FS_BLOCK_BYTES (16u * 1024u)
#define MEMORY_FS_BLOCK_COUNT (MEMORY_FS_CAPACITY_BYTES / MEMORY_FS_BLOCK_BYTES)
#define MEMORY_FS_MAX_ENTRIES 1024u /* files and directories, the root included */
#define MEMORY_FS_MAX_OPEN 64u      /* files and directories together */
#define MEMORY_FS_PATH_BYTES 0x301u /* Horizon's, with the NUL */
#define MEMORY_FS_NAME_BYTES 256u   /* one name, with the NUL */

/* Module 2. */
#define FS_RESULT_PATH_NOT_FOUND HLE_MAKE_RESULT(2, 1)
#define FS_RESULT_PATH_ALREADY_EXISTS HLE_MAKE_RESULT(2, 2)
#define FS_RESULT_TARGET_LOCKED HLE_MAKE_RESULT(2, 7)        /* it is open */
#define FS_RESULT_DIRECTORY_NOT_EMPTY HLE_MAKE_RESULT(2, 8)
#define FS_RESULT_NO_SPACE HLE_MAKE_RESULT(2, 39)            /* blocks or entries */
#define FS_RESULT_OFFSET_OUT_OF_RANGE HLE_MAKE_RESULT(2, 3005)
#define FS_RESULT_PATH_TOO_LONG HLE_MAKE_RESULT(2, 6003)
#define FS_RESULT_INVALID_CHARACTER HLE_MAKE_RESULT(2, 6004) /* control, or one of \:*?"<>| */
#define FS_RESULT_INVALID_PATH HLE_MAKE_RESULT(2, 6005)      /* not absolute, or no NUL */
#define FS_RESULT_ABOVE_ROOT HLE_MAKE_RESULT(2, 6006)
#define FS_RESULT_NOT_DELETABLE HLE_MAKE_RESULT(2, 6031)     /* the root */
#define FS_RESULT_INTO_ITSELF HLE_MAKE_RESULT(2, 6032)       /* a directory renamed */
#define FS_RESULT_NEGATIVE_OFFSET HLE_MAKE_RESULT(2, 6061)
#define FS_RESULT_NEGATIVE_SIZE HLE_MAKE_RESULT(2, 6062)
#define FS_RESULT_INVALID_OPEN_MODE HLE_MAKE_RESULT(2, 6072)
#define FS_RESULT_APPEND_NOT_PERMITTED HLE_MAKE_RESULT(2, 6201)
#define FS_RESULT_READ_NOT_PERMITTED HLE_MAKE_RESULT(2, 6202)
#define FS_RESULT_WRITE_NOT_PERMITTED HLE_MAKE_RESULT(2, 6203)
#define FS_RESULT_TOO_MANY_OPEN HLE_MAKE_RESULT(2, 6709)

/* Horizon's numbers, from here to Memory_Fs_Directory_Mode. */
typedef enum Memory_Fs_Type {
  MEMORY_FS_DIRECTORY = 0,
  MEMORY_FS_FILE = 1,
} Memory_Fs_Type;

typedef enum Memory_Fs_Open_Mode {
  MEMORY_FS_OPEN_READ = 1u << 0,
  MEMORY_FS_OPEN_WRITE = 1u << 1,
  MEMORY_FS_OPEN_APPEND = 1u << 2, /* a write may make the file longer */
} Memory_Fs_Open_Mode;

typedef enum Memory_Fs_Directory_Mode {
  MEMORY_FS_LIST_DIRECTORIES = 1u << 0,
  MEMORY_FS_LIST_FILES = 1u << 1,
} Memory_Fs_Directory_Mode;

/* `next` and `parent` are numbers of blocks and entries. */
typedef struct Memory_Fs_Entry {
  char name[MEMORY_FS_NAME_BYTES]; /* NUL-terminated; the root's is empty */
  uint32_t size;                   /* bytes; a file's */
  uint16_t parent;
  uint16_t first_block; /* MEMORY_FS_NO_BLOCK: none yet */
  uint16_t open_count;
  uint8_t type; /* Memory_Fs_Type */
  bool is_used;
  bool is_written; /* open for writing */
} Memory_Fs_Entry;
#define MEMORY_FS_NO_BLOCK UINT16_MAX

struct Memory_Fs;

/* Something that is open. Lives until nothing refers to it any more. */
typedef struct Memory_Fs_Open {
  struct Memory_Fs *fs;
  uint32_t references; /* 0: this slot is free */
  uint32_t mode;       /* Memory_Fs_Open_Mode or Memory_Fs_Directory_Mode */
  uint16_t entry;
  uint16_t next; /* a directory's: the entry to look at next */
} Memory_Fs_Open;

typedef struct Memory_Fs {
  Memory_Fs_Entry entries[MEMORY_FS_MAX_ENTRIES]; /* 0 is the root */
  Memory_Fs_Open open[MEMORY_FS_MAX_OPEN];
  uint16_t next_block[MEMORY_FS_BLOCK_COUNT]; /* a file's blocks, or the free ones */
  uint16_t first_free;
  uint32_t free_blocks;
  uint8_t *blocks; /* MEMORY_FS_CAPACITY_BYTES, borrowed */
} Memory_Fs;

/* One line of a directory. */
typedef struct Memory_Fs_Listing {
  char name[MEMORY_FS_NAME_BYTES];
  Memory_Fs_Type type;
  uint32_t size; /* 0 for a directory */
} Memory_Fs_Listing;

/* An empty root. `blocks` must outlive it and need not be zeroed. */
void memory_fs_init(Memory_Fs *fs, uint8_t *blocks);
/* Empty again, touching no block. Nothing may be open. */
void memory_fs_reset(Memory_Fs *fs);

/* A path is the guest's bytes: `path` has MEMORY_FS_PATH_BYTES, and no NUL in
 * them is an error, not an overrun. The directory a new entry goes into must
 * exist. What fails changes nothing. */
HLE_Service_Result memory_fs_create_file(Memory_Fs *fs, const char *path, int64_t size);
HLE_Service_Result memory_fs_create_directory(Memory_Fs *fs, const char *path);
/* PATH_NOT_FOUND also if it is of the other type. */
HLE_Service_Result memory_fs_delete_file(Memory_Fs *fs, const char *path);
HLE_Service_Result memory_fs_delete_directory(Memory_Fs *fs, const char *path);
/* With all that is in it; then also the directory itself unless `keep`. */
HLE_Service_Result memory_fs_delete_tree(Memory_Fs *fs, const char *path, bool keep);
/* `to` must not exist, and not be inside `from`. */
HLE_Service_Result memory_fs_rename(Memory_Fs *fs, Memory_Fs_Type type, const char *from,
                                    const char *to);
HLE_Service_Result memory_fs_type(const Memory_Fs *fs, const char *path, Memory_Fs_Type *out);
uint64_t memory_fs_free_bytes(const Memory_Fs *fs);

/* One reference to *out, which memory_fs_release gives back. */
HLE_Service_Result memory_fs_open_file(Memory_Fs *fs, const char *path, uint32_t mode,
                                       Memory_Fs_Open **out);
HLE_Service_Result memory_fs_open_directory(Memory_Fs *fs, const char *path, uint32_t mode,
                                            Memory_Fs_Open **out);
void memory_fs_retain(Memory_Fs_Open *open);
void memory_fs_release(Memory_Fs_Open *open);

/* Files are read and written where they are, a run of bytes at a time, so a
 * caller copies between them and the guest without a buffer between.
 * Checks the whole range first: *size becomes what there is to read, which is
 * less at the end of the file. */
HLE_Service_Result memory_fs_begin_read(const Memory_Fs_Open *file, int64_t offset,
                                        uint64_t *size);
/* Makes the file long enough, or fails and changes nothing. A gap reads as 0. */
HLE_Service_Result memory_fs_begin_write(Memory_Fs_Open *file, int64_t offset, uint64_t size);
/* The bytes from `offset` on, which must be inside the file, and how many of
 * them are in one piece: 1 to MEMORY_FS_BLOCK_BYTES. */
uint8_t *memory_fs_bytes(const Memory_Fs_Open *file, uint64_t offset, uint64_t *size);
uint64_t memory_fs_file_size(const Memory_Fs_Open *file);
HLE_Service_Result memory_fs_set_file_size(Memory_Fs_Open *file, int64_t size); /* new bytes are 0 */

/* The next line of what the directory's mode asks for; false at the end. What
 * is added or deleted in between may or may not appear. */
bool memory_fs_list_next(Memory_Fs_Open *directory, Memory_Fs_Listing *out);
/* All of them, whatever was listed already. */
uint32_t memory_fs_list_count(const Memory_Fs_Open *directory);

#endif /* SWITCH_HLE_SERVICES_FSP_MEMORY_FS_H */
