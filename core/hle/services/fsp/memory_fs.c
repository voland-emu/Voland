#include "hle/services/fsp/memory_fs.h"

#include <string.h>

#include "common/assert.h"

#define ROOT 0u
#define NO_ENTRY UINT16_MAX

_Static_assert(MEMORY_FS_BLOCK_COUNT < MEMORY_FS_NO_BLOCK, "a block's number is 16 bits");
_Static_assert(MEMORY_FS_MAX_ENTRIES < NO_ENTRY, "an entry's number is 16 bits");

/* ------------------------------------------------------------------ */
/* Paths.                                                               */
/* ------------------------------------------------------------------ */

typedef struct Name {
  const char *at; /* in the path, without a NUL */
  uint32_t length;
} Name;

/* Every name has a '/' in front. */
#define PATH_MAX_NAMES (MEMORY_FS_PATH_BYTES / 2u)
typedef struct Names {
  uint32_t count;
  Name names[PATH_MAX_NAMES];
} Names;

static bool is_allowed(char character) {
  const unsigned char byte = (unsigned char)character;
  return byte >= ' ' && strchr("\\:*?\"<>|", character) == NULL;
}

static HLE_Service_Result add_name(Names *out, const char *at, uint32_t length) {
  if (length == 0 || (length == 1 && at[0] == '.')) return HLE_RESULT_SUCCESS;
  if (length == 2 && at[0] == '.' && at[1] == '.') {
    if (out->count == 0) return FS_RESULT_ABOVE_ROOT;
    out->count--;
    return HLE_RESULT_SUCCESS;
  }
  if (length >= MEMORY_FS_NAME_BYTES) return FS_RESULT_PATH_TOO_LONG;
  for (uint32_t i = 0; i < length; i++) {
    if (!is_allowed(at[i])) return FS_RESULT_INVALID_CHARACTER;
  }
  out->names[out->count++] = (Name){at, length};
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result split_path(const char *path, Names *out) {
  const char *end = memchr(path, '\0', MEMORY_FS_PATH_BYTES);
  out->count = 0;
  if (!end || path[0] != '/') return FS_RESULT_INVALID_PATH;
  for (const char *at = path; at < end;) {
    const char *name = at + 1; /* behind the '/' */
    const char *slash = memchr(name, '/', (size_t)(end - name));
    at = slash ? slash : end;
    const HLE_Service_Result result = add_name(out, name, (uint32_t)(at - name));
    if (result != HLE_RESULT_SUCCESS) return result;
  }
  return HLE_RESULT_SUCCESS;
}

static char fold_case(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

static bool is_named(const Memory_Fs_Entry *entry, Name name) {
  for (uint32_t i = 0; i < name.length; i++) {
    /* The entry's NUL is in no name, so this stops before its end. */
    if (fold_case(entry->name[i]) != fold_case(name.at[i])) return false;
  }
  return entry->name[name.length] == '\0';
}

static uint16_t find_child(const Memory_Fs *fs, uint16_t parent, Name name) {
  for (uint16_t i = ROOT + 1; i < MEMORY_FS_MAX_ENTRIES; i++) {
    const Memory_Fs_Entry *entry = &fs->entries[i];
    if (entry->is_used && entry->parent == parent && is_named(entry, name)) return i;
  }
  return NO_ENTRY;
}

typedef struct Place {
  uint16_t parent;
  uint16_t entry; /* NO_ENTRY: nothing is there, but its directory is */
  Name name;      /* none for the root */
} Place;

static HLE_Service_Result find_place(const Memory_Fs *fs, const char *path, Place *out) {
  Names names;
  const HLE_Service_Result result = split_path(path, &names);
  if (result != HLE_RESULT_SUCCESS) return result;
  *out = (Place){.parent = ROOT, .entry = ROOT};
  for (uint32_t i = 0; i < names.count; i++) {
    if (out->entry == NO_ENTRY || fs->entries[out->entry].type != MEMORY_FS_DIRECTORY) {
      return FS_RESULT_PATH_NOT_FOUND;
    }
    out->parent = out->entry;
    out->name = names.names[i];
    out->entry = find_child(fs, out->parent, out->name);
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result find_entry(const Memory_Fs *fs, const char *path, Memory_Fs_Type type,
                                     uint16_t *out) {
  Place place;
  const HLE_Service_Result result = find_place(fs, path, &place);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (place.entry == NO_ENTRY || fs->entries[place.entry].type != type) {
    return FS_RESULT_PATH_NOT_FOUND;
  }
  *out = place.entry;
  return HLE_RESULT_SUCCESS;
}

/* Whether an entry is `directory` or somewhere below it. */
static bool is_inside(const Memory_Fs *fs, uint16_t entry, uint16_t directory) {
  while (entry != directory && entry != ROOT) entry = fs->entries[entry].parent;
  return entry == directory;
}

static bool is_open_below(const Memory_Fs *fs, uint16_t directory) {
  for (uint16_t i = ROOT + 1; i < MEMORY_FS_MAX_ENTRIES; i++) {
    if (fs->entries[i].is_used && fs->entries[i].open_count > 0 && i != directory &&
        is_inside(fs, i, directory)) {
      return true;
    }
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Blocks.                                                              */
/* ------------------------------------------------------------------ */

static uint32_t blocks_for(uint64_t bytes) {
  return (uint32_t)((bytes + MEMORY_FS_BLOCK_BYTES - 1u) / MEMORY_FS_BLOCK_BYTES);
}

/* Where the number of a file's n-th block is, or would go if it has n. */
static uint16_t *block_link(Memory_Fs *fs, Memory_Fs_Entry *file, uint32_t n) {
  uint16_t *link = &file->first_block;
  while (n-- > 0) link = &fs->next_block[*link];
  return link;
}

static uint8_t *find_bytes(const Memory_Fs *fs, const Memory_Fs_Entry *file, uint64_t offset,
                           uint64_t *size) {
  uint16_t block = file->first_block;
  for (uint64_t n = offset / MEMORY_FS_BLOCK_BYTES; n > 0; n--) block = fs->next_block[block];
  const uint64_t inside = offset % MEMORY_FS_BLOCK_BYTES;
  const uint64_t in_block = MEMORY_FS_BLOCK_BYTES - inside, in_file = file->size - offset;
  *size = in_block < in_file ? in_block : in_file;
  return fs->blocks + (size_t)block * MEMORY_FS_BLOCK_BYTES + inside;
}

static void shrink(Memory_Fs *fs, Memory_Fs_Entry *file, uint32_t size) {
  uint16_t *link = block_link(fs, file, blocks_for(size));
  const uint16_t first = *link;
  *link = MEMORY_FS_NO_BLOCK;
  file->size = size;
  if (first == MEMORY_FS_NO_BLOCK) return;
  uint16_t last = first;
  fs->free_blocks++;
  while (fs->next_block[last] != MEMORY_FS_NO_BLOCK) {
    last = fs->next_block[last];
    fs->free_blocks++;
  }
  fs->next_block[last] = fs->first_free;
  fs->first_free = first;
}

/* False, and nothing changes, if there are not enough blocks. */
static bool grow(Memory_Fs *fs, Memory_Fs_Entry *file, uint64_t size) {
  if (size > MEMORY_FS_CAPACITY_BYTES) return false;
  const uint32_t has = blocks_for(file->size), needs = blocks_for(size) - has;
  if (needs > fs->free_blocks) return false;
  uint16_t *link = block_link(fs, file, has);
  for (uint32_t i = 0; i < needs; i++) {
    *link = fs->first_free;
    fs->first_free = fs->next_block[*link];
    link = &fs->next_block[*link];
  }
  *link = MEMORY_FS_NO_BLOCK;
  fs->free_blocks -= needs;
  uint64_t at = file->size;
  file->size = (uint32_t)size;
  while (at < size) {
    uint64_t run;
    uint8_t *bytes = find_bytes(fs, file, at, &run);
    memset(bytes, 0, (size_t)run);
    at += run;
  }
  return true;
}

/* ------------------------------------------------------------------ */
/* The whole card.                                                      */
/* ------------------------------------------------------------------ */

void memory_fs_init(Memory_Fs *fs, uint8_t *blocks) {
  memset(fs, 0, sizeof *fs);
  fs->blocks = blocks;
  memory_fs_reset(fs);
}

void memory_fs_reset(Memory_Fs *fs) {
  for (uint32_t i = 0; i < MEMORY_FS_MAX_OPEN; i++) {
    SWITCH_ASSERT_ALWAYS(fs->open[i].references == 0, "memory_fs_reset: something is open");
  }
  memset(fs->entries, 0, sizeof fs->entries);
  fs->entries[ROOT] = (Memory_Fs_Entry){
      .type = MEMORY_FS_DIRECTORY, .first_block = MEMORY_FS_NO_BLOCK, .is_used = true};
  for (uint16_t i = 0; i < MEMORY_FS_BLOCK_COUNT; i++) {
    fs->next_block[i] = (uint16_t)(i + 1u < MEMORY_FS_BLOCK_COUNT ? i + 1u : MEMORY_FS_NO_BLOCK);
  }
  fs->first_free = 0;
  fs->free_blocks = MEMORY_FS_BLOCK_COUNT;
}

uint64_t memory_fs_free_bytes(const Memory_Fs *fs) {
  return (uint64_t)fs->free_blocks * MEMORY_FS_BLOCK_BYTES;
}

/* ------------------------------------------------------------------ */
/* Entries.                                                             */
/* ------------------------------------------------------------------ */

static void set_name(Memory_Fs_Entry *entry, Name name) {
  memset(entry->name, 0, sizeof entry->name);
  memcpy(entry->name, name.at, name.length);
}

static HLE_Service_Result create(Memory_Fs *fs, const char *path, Memory_Fs_Type type,
                                 uint64_t size) {
  Place place;
  const HLE_Service_Result result = find_place(fs, path, &place);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (place.entry != NO_ENTRY) return FS_RESULT_PATH_ALREADY_EXISTS;
  for (uint16_t i = ROOT + 1; i < MEMORY_FS_MAX_ENTRIES; i++) {
    Memory_Fs_Entry *entry = &fs->entries[i];
    if (entry->is_used) continue;
    *entry = (Memory_Fs_Entry){
        .parent = place.parent, .first_block = MEMORY_FS_NO_BLOCK, .type = (uint8_t)type};
    if (!grow(fs, entry, size)) return FS_RESULT_NO_SPACE;
    set_name(entry, place.name);
    entry->is_used = true;
    return HLE_RESULT_SUCCESS;
  }
  return FS_RESULT_NO_SPACE;
}

HLE_Service_Result memory_fs_create_file(Memory_Fs *fs, const char *path, int64_t size) {
  if (size < 0) return FS_RESULT_NEGATIVE_SIZE;
  return create(fs, path, MEMORY_FS_FILE, (uint64_t)size);
}

HLE_Service_Result memory_fs_create_directory(Memory_Fs *fs, const char *path) {
  return create(fs, path, MEMORY_FS_DIRECTORY, 0);
}

static void remove_entry(Memory_Fs *fs, uint16_t entry) {
  shrink(fs, &fs->entries[entry], 0);
  fs->entries[entry].is_used = false;
}

HLE_Service_Result memory_fs_delete_file(Memory_Fs *fs, const char *path) {
  uint16_t entry;
  const HLE_Service_Result result = find_entry(fs, path, MEMORY_FS_FILE, &entry);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (fs->entries[entry].open_count > 0) return FS_RESULT_TARGET_LOCKED;
  remove_entry(fs, entry);
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result memory_fs_delete_directory(Memory_Fs *fs, const char *path) {
  uint16_t directory;
  const HLE_Service_Result result = find_entry(fs, path, MEMORY_FS_DIRECTORY, &directory);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (directory == ROOT) return FS_RESULT_NOT_DELETABLE;
  if (fs->entries[directory].open_count > 0) return FS_RESULT_TARGET_LOCKED;
  for (uint16_t i = ROOT + 1; i < MEMORY_FS_MAX_ENTRIES; i++) {
    if (fs->entries[i].is_used && fs->entries[i].parent == directory) {
      return FS_RESULT_DIRECTORY_NOT_EMPTY;
    }
  }
  remove_entry(fs, directory);
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result memory_fs_delete_tree(Memory_Fs *fs, const char *path, bool keep) {
  uint16_t directory;
  const HLE_Service_Result result = find_entry(fs, path, MEMORY_FS_DIRECTORY, &directory);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (directory == ROOT && !keep) return FS_RESULT_NOT_DELETABLE;
  if ((!keep && fs->entries[directory].open_count > 0) || is_open_below(fs, directory)) {
    return FS_RESULT_TARGET_LOCKED;
  }
  /* All are found before the first goes: the way up leads through them. */
  bool goes[MEMORY_FS_MAX_ENTRIES];
  for (uint16_t i = 0; i < MEMORY_FS_MAX_ENTRIES; i++) {
    goes[i] = fs->entries[i].is_used && is_inside(fs, i, directory);
  }
  if (keep) goes[directory] = false;
  for (uint16_t i = 0; i < MEMORY_FS_MAX_ENTRIES; i++) {
    if (goes[i]) remove_entry(fs, i);
  }
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result memory_fs_rename(Memory_Fs *fs, Memory_Fs_Type type, const char *from,
                                    const char *to) {
  uint16_t moved;
  HLE_Service_Result result = find_entry(fs, from, type, &moved);
  if (result != HLE_RESULT_SUCCESS) return result;
  Place place;
  result = find_place(fs, to, &place);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (is_inside(fs, place.parent, moved)) return FS_RESULT_INTO_ITSELF;
  Memory_Fs_Entry *entry = &fs->entries[moved];
  /* It may be in its own way, if only the case of its name changes. */
  if (place.entry != NO_ENTRY &&
      (place.entry != moved || memcmp(entry->name, place.name.at, place.name.length) == 0)) {
    return FS_RESULT_PATH_ALREADY_EXISTS;
  }
  if (entry->open_count > 0 || is_open_below(fs, moved)) return FS_RESULT_TARGET_LOCKED;
  entry->parent = place.parent;
  set_name(entry, place.name);
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result memory_fs_type(const Memory_Fs *fs, const char *path, Memory_Fs_Type *out) {
  Place place;
  const HLE_Service_Result result = find_place(fs, path, &place);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (place.entry == NO_ENTRY) return FS_RESULT_PATH_NOT_FOUND;
  *out = (Memory_Fs_Type)fs->entries[place.entry].type;
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* What is open.                                                        */
/* ------------------------------------------------------------------ */

static HLE_Service_Result add_open(Memory_Fs *fs, uint16_t entry, uint32_t mode,
                                   Memory_Fs_Open **out) {
  for (uint32_t i = 0; i < MEMORY_FS_MAX_OPEN; i++) {
    if (fs->open[i].references > 0) continue;
    fs->open[i] = (Memory_Fs_Open){
        .fs = fs, .references = 1, .mode = mode, .entry = entry, .next = ROOT + 1};
    fs->entries[entry].open_count++;
    *out = &fs->open[i];
    return HLE_RESULT_SUCCESS;
  }
  return FS_RESULT_TOO_MANY_OPEN;
}

HLE_Service_Result memory_fs_open_file(Memory_Fs *fs, const char *path, uint32_t mode,
                                       Memory_Fs_Open **out) {
  const uint32_t access = MEMORY_FS_OPEN_READ | MEMORY_FS_OPEN_WRITE;
  if ((mode & access) == 0 || (mode & ~(access | MEMORY_FS_OPEN_APPEND)) != 0) {
    return FS_RESULT_INVALID_OPEN_MODE;
  }
  uint16_t file;
  HLE_Service_Result result = find_entry(fs, path, MEMORY_FS_FILE, &file);
  if (result != HLE_RESULT_SUCCESS) return result;
  Memory_Fs_Entry *entry = &fs->entries[file];
  const bool writes = (mode & MEMORY_FS_OPEN_WRITE) != 0;
  if (entry->is_written || (writes && entry->open_count > 0)) return FS_RESULT_TARGET_LOCKED;
  result = add_open(fs, file, mode, out);
  if (result == HLE_RESULT_SUCCESS) entry->is_written = writes;
  return result;
}

HLE_Service_Result memory_fs_open_directory(Memory_Fs *fs, const char *path, uint32_t mode,
                                            Memory_Fs_Open **out) {
  const uint32_t both = MEMORY_FS_LIST_DIRECTORIES | MEMORY_FS_LIST_FILES;
  if (mode == 0 || (mode & ~both) != 0) return FS_RESULT_INVALID_OPEN_MODE;
  uint16_t directory;
  const HLE_Service_Result result = find_entry(fs, path, MEMORY_FS_DIRECTORY, &directory);
  return result == HLE_RESULT_SUCCESS ? add_open(fs, directory, mode, out) : result;
}

void memory_fs_retain(Memory_Fs_Open *open) { open->references++; }

void memory_fs_release(Memory_Fs_Open *open) {
  SWITCH_ASSERT_ALWAYS(open->references > 0, "memory_fs_release: it is not open");
  if (--open->references > 0) return;
  Memory_Fs_Entry *entry = &open->fs->entries[open->entry];
  entry->open_count--;
  entry->is_written = false; /* if it was, nobody else has it open */
}

static Memory_Fs_Entry *entry_of(const Memory_Fs_Open *open) {
  return &open->fs->entries[open->entry];
}

HLE_Service_Result memory_fs_begin_read(const Memory_Fs_Open *file, int64_t offset,
                                        uint64_t *size) {
  if ((file->mode & MEMORY_FS_OPEN_READ) == 0) return FS_RESULT_READ_NOT_PERMITTED;
  if (offset < 0) return FS_RESULT_NEGATIVE_OFFSET;
  const uint64_t end = entry_of(file)->size;
  if ((uint64_t)offset > end) return FS_RESULT_OFFSET_OUT_OF_RANGE;
  const uint64_t left = end - (uint64_t)offset;
  if (*size > left) *size = left;
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result memory_fs_begin_write(Memory_Fs_Open *file, int64_t offset, uint64_t size) {
  if ((file->mode & MEMORY_FS_OPEN_WRITE) == 0) return FS_RESULT_WRITE_NOT_PERMITTED;
  if (offset < 0) return FS_RESULT_NEGATIVE_OFFSET;
  Memory_Fs_Entry *entry = entry_of(file);
  const uint64_t from = (uint64_t)offset;
  if (size == 0 || (from <= entry->size && size <= entry->size - from)) return HLE_RESULT_SUCCESS;
  if ((file->mode & MEMORY_FS_OPEN_APPEND) == 0) return FS_RESULT_APPEND_NOT_PERMITTED;
  if (size > MEMORY_FS_CAPACITY_BYTES || from > MEMORY_FS_CAPACITY_BYTES - size) {
    return FS_RESULT_NO_SPACE;
  }
  return grow(file->fs, entry, from + size) ? HLE_RESULT_SUCCESS : FS_RESULT_NO_SPACE;
}

uint8_t *memory_fs_bytes(const Memory_Fs_Open *file, uint64_t offset, uint64_t *size) {
  SWITCH_ASSERT_ALWAYS(offset < entry_of(file)->size, "memory_fs_bytes: behind the file's end");
  return find_bytes(file->fs, entry_of(file), offset, size);
}

uint64_t memory_fs_file_size(const Memory_Fs_Open *file) { return entry_of(file)->size; }

HLE_Service_Result memory_fs_set_file_size(Memory_Fs_Open *file, int64_t size) {
  if ((file->mode & MEMORY_FS_OPEN_WRITE) == 0) return FS_RESULT_WRITE_NOT_PERMITTED;
  if (size < 0) return FS_RESULT_NEGATIVE_SIZE;
  Memory_Fs_Entry *entry = entry_of(file);
  if ((uint64_t)size > entry->size) {
    return grow(file->fs, entry, (uint64_t)size) ? HLE_RESULT_SUCCESS : FS_RESULT_NO_SPACE;
  }
  shrink(file->fs, entry, (uint32_t)size);
  return HLE_RESULT_SUCCESS;
}

static bool is_listed(const Memory_Fs_Open *directory, uint16_t entry) {
  const Memory_Fs_Entry *at = &directory->fs->entries[entry];
  const uint32_t wanted =
      at->type == MEMORY_FS_FILE ? MEMORY_FS_LIST_FILES : MEMORY_FS_LIST_DIRECTORIES;
  return at->is_used && at->parent == directory->entry && (directory->mode & wanted) != 0;
}

bool memory_fs_list_next(Memory_Fs_Open *directory, Memory_Fs_Listing *out) {
  while (directory->next < MEMORY_FS_MAX_ENTRIES) {
    const uint16_t at = directory->next++;
    if (!is_listed(directory, at)) continue;
    const Memory_Fs_Entry *entry = &directory->fs->entries[at];
    memcpy(out->name, entry->name, sizeof out->name);
    out->type = (Memory_Fs_Type)entry->type;
    out->size = entry->size;
    return true;
  }
  return false;
}

uint32_t memory_fs_list_count(const Memory_Fs_Open *directory) {
  uint32_t count = 0;
  for (uint16_t i = ROOT + 1; i < MEMORY_FS_MAX_ENTRIES; i++) count += is_listed(directory, i);
  return count;
}
