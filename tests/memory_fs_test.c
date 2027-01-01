/**
 * core/hle/services/fsp/memory_fs: every function and result, and random
 * calls next to a model that keeps whole paths and plain buffers.
 */
#define CHECK_NAME "memory_fs_test"
#include "check.h"

#include <string.h>

#include "hle/services/fsp/memory_fs.h"

#define BLOCK MEMORY_FS_BLOCK_BYTES
#define R MEMORY_FS_OPEN_READ
#define W MEMORY_FS_OPEN_WRITE
#define A MEMORY_FS_OPEN_APPEND
#define ALL (MEMORY_FS_LIST_DIRECTORIES | MEMORY_FS_LIST_FILES)
#define OPERATIONS 100000u

static Memory_Fs g_fs;
static uint8_t *g_blocks;

static void start(void) {
  memset(g_blocks, 0xEE, MEMORY_FS_CAPACITY_BYTES); /* need not be zeroed */
  memory_fs_init(&g_fs, g_blocks);
}

/* A path in a buffer of Horizon's size, without a second NUL behind it. */
static const char *p(const char *text) {
  static char buffers[2][MEMORY_FS_PATH_BYTES];
  static uint32_t turn;
  char *out = buffers[turn++ % 2];
  memset(out, 'x', MEMORY_FS_PATH_BYTES);
  memcpy(out, text, strlen(text) + 1);
  return out;
}

static uint32_t make_file(const char *path, int64_t size) {
  return memory_fs_create_file(&g_fs, p(path), size);
}
static uint32_t make_directory(const char *path) { return memory_fs_create_directory(&g_fs, p(path)); }
static uint32_t rename_it(Memory_Fs_Type type, const char *from, const char *to) {
  const char *first = p(from);
  return memory_fs_rename(&g_fs, type, first, p(to));
}
static uint32_t type_of(const char *path) {
  Memory_Fs_Type type = MEMORY_FS_DIRECTORY;
  const uint32_t result = memory_fs_type(&g_fs, p(path), &type);
  return result == 0 ? (uint32_t)type : result;
}
static uint32_t open_result(const char *path, uint32_t mode) {
  Memory_Fs_Open *open = NULL;
  const uint32_t result = memory_fs_open_file(&g_fs, p(path), mode, &open);
  if (result == 0) memory_fs_release(open);
  return result;
}
static Memory_Fs_Open *open_it(const char *path, uint32_t mode) {
  Memory_Fs_Open *open = NULL;
  CHECK(memory_fs_open_file(&g_fs, p(path), mode, &open) == 0 && open);
  return open;
}
static Memory_Fs_Open *list_it(const char *path, uint32_t mode) {
  Memory_Fs_Open *open = NULL;
  CHECK(memory_fs_open_directory(&g_fs, p(path), mode, &open) == 0 && open);
  return open;
}

static uint32_t write_it(Memory_Fs_Open *file, int64_t offset, const uint8_t *data, uint64_t size) {
  const uint32_t result = memory_fs_begin_write(file, offset, size);
  for (uint64_t done = 0; result == 0 && done < size;) {
    uint64_t run;
    uint8_t *bytes = memory_fs_bytes(file, (uint64_t)offset + done, &run);
    CHECK(run >= 1 && run <= BLOCK);
    if (run > size - done) run = size - done;
    memcpy(bytes, data + done, (size_t)run);
    done += run;
  }
  return result;
}
static uint32_t read_it(const Memory_Fs_Open *file, int64_t offset, uint8_t *out, uint64_t *size) {
  const uint32_t result = memory_fs_begin_read(file, offset, size);
  for (uint64_t done = 0; result == 0 && done < *size;) {
    uint64_t run;
    const uint8_t *bytes = memory_fs_bytes(file, (uint64_t)offset + done, &run);
    if (run > *size - done) run = *size - done;
    memcpy(out + done, bytes, (size_t)run);
    done += run;
  }
  return result;
}

static void test_paths(void) {
  start();
  CHECK(type_of("/") == MEMORY_FS_DIRECTORY);
  CHECK(type_of("//.//") == MEMORY_FS_DIRECTORY);
  CHECK(make_directory("/Config") == 0);
  CHECK(make_directory("/config/brickGame/") == 0);
  CHECK(make_file("/CONFIG/brickgame/settings.json", 3) == 0);
  CHECK(type_of("/config/BRICKGAME/Settings.JSON") == MEMORY_FS_FILE);
  CHECK(type_of("/config/./brickgame//../brickgame/settings.json") == MEMORY_FS_FILE);
  CHECK(type_of("/config/brickgame/settings.jso") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(type_of("/config/brickgame/settings.json2") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(type_of("/nothing/../config") == MEMORY_FS_DIRECTORY); /* ".." is about names */
  CHECK(type_of("/nothing/settings.json") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(type_of("/config/brickgame/settings.json/x") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(type_of("/..") == FS_RESULT_ABOVE_ROOT && type_of("/a/../../a") == FS_RESULT_ABOVE_ROOT);
  CHECK(type_of("/...") == FS_RESULT_PATH_NOT_FOUND); /* a name like any other */
  CHECK(type_of("") == FS_RESULT_INVALID_PATH && type_of("config") == FS_RESULT_INVALID_PATH);
  static const char k_forbidden[] = "\\:*?\"<>|\x01\x1F";
  for (const char *c = k_forbidden; *c != '\0'; c++) {
    const char path[] = {'/', 'a', *c, '\0'};
    CHECK(make_file(path, 0) == FS_RESULT_INVALID_CHARACTER);
  }
  CHECK(make_file("/\xC3\xA9 (1).txt", 0) == 0); /* UTF-8 */

  char full[MEMORY_FS_PATH_BYTES];
  memset(full, 'a', sizeof full);
  full[0] = '/';
  Memory_Fs_Type type;
  CHECK(memory_fs_type(&g_fs, full, &type) == FS_RESULT_INVALID_PATH); /* no NUL */
  full[MEMORY_FS_PATH_BYTES - 1] = '\0';
  CHECK(memory_fs_type(&g_fs, full, &type) == FS_RESULT_PATH_TOO_LONG);
  full[MEMORY_FS_NAME_BYTES + 1] = '\0'; /* one too many */
  CHECK(memory_fs_create_file(&g_fs, full, 0) == FS_RESULT_PATH_TOO_LONG);
  full[MEMORY_FS_NAME_BYTES] = '\0';
  CHECK(memory_fs_create_file(&g_fs, full, 0) == 0);
  CHECK(memory_fs_type(&g_fs, full, &type) == 0 && type == MEMORY_FS_FILE);
  /* As many names as a path can have. */
  for (uint32_t i = 0; i < MEMORY_FS_PATH_BYTES - 1; i++) full[i] = i % 2 == 0 ? '/' : 'b';
  full[MEMORY_FS_PATH_BYTES - 1] = '\0';
  CHECK(memory_fs_type(&g_fs, full, &type) == FS_RESULT_PATH_NOT_FOUND);
}

static void test_entries(void) {
  start();
  const uint64_t empty = memory_fs_free_bytes(&g_fs);
  CHECK(empty == MEMORY_FS_CAPACITY_BYTES);
  CHECK(make_directory("/") == FS_RESULT_PATH_ALREADY_EXISTS);
  CHECK(make_directory("/a/b") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(make_directory("/a") == 0 && make_directory("/A") == FS_RESULT_PATH_ALREADY_EXISTS);
  CHECK(make_directory("/a/b") == 0 && make_file("/a/b/c", BLOCK + 1) == 0);
  CHECK(make_file("/a/b/c", 0) == FS_RESULT_PATH_ALREADY_EXISTS);
  CHECK(make_file("/a/b/d", -1) == FS_RESULT_NEGATIVE_SIZE);
  CHECK(make_file("/a/b/c/d", 0) == FS_RESULT_PATH_NOT_FOUND);
  CHECK(memory_fs_free_bytes(&g_fs) == empty - 2 * BLOCK);

  CHECK(memory_fs_delete_file(&g_fs, p("/a/b")) == FS_RESULT_PATH_NOT_FOUND);
  CHECK(memory_fs_delete_file(&g_fs, p("/a/x")) == FS_RESULT_PATH_NOT_FOUND);
  CHECK(memory_fs_delete_directory(&g_fs, p("/a/b/c")) == FS_RESULT_PATH_NOT_FOUND);
  CHECK(memory_fs_delete_directory(&g_fs, p("/a/b")) == FS_RESULT_DIRECTORY_NOT_EMPTY);
  CHECK(memory_fs_delete_directory(&g_fs, p("/")) == FS_RESULT_NOT_DELETABLE);
  CHECK(memory_fs_delete_tree(&g_fs, p("/"), false) == FS_RESULT_NOT_DELETABLE);

  /* Moving, and changing only the case. */
  CHECK(rename_it(MEMORY_FS_FILE, "/a/b/c", "/c") == 0);
  CHECK(type_of("/c") == MEMORY_FS_FILE && type_of("/a/b/c") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(rename_it(MEMORY_FS_FILE, "/c", "/a") == FS_RESULT_PATH_ALREADY_EXISTS);
  CHECK(rename_it(MEMORY_FS_FILE, "/c", "/c") == FS_RESULT_PATH_ALREADY_EXISTS);
  CHECK(rename_it(MEMORY_FS_FILE, "/c", "/C") == 0);
  CHECK(rename_it(MEMORY_FS_FILE, "/c", "/x/c") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(rename_it(MEMORY_FS_FILE, "/a", "/x") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/c", "/x") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/a", "/a/b/a") == FS_RESULT_INTO_ITSELF);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/a", "/a/z") == FS_RESULT_INTO_ITSELF);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/", "/z") == FS_RESULT_INTO_ITSELF);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/a/b", "/b") == 0 && type_of("/b") == MEMORY_FS_DIRECTORY);
  Memory_Fs_Open *root = list_it("/", MEMORY_FS_LIST_FILES);
  Memory_Fs_Listing line;
  CHECK(memory_fs_list_next(root, &line) && strcmp(line.name, "C") == 0);
  CHECK(line.type == MEMORY_FS_FILE && line.size == BLOCK + 1);
  CHECK(!memory_fs_list_next(root, &line) && memory_fs_list_count(root) == 1);
  memory_fs_release(root);

  /* A whole tree, with and without its top. */
  CHECK(make_directory("/b/c") == 0 && make_file("/b/c/d", 5) == 0 && make_file("/b/e", 5) == 0);
  CHECK(memory_fs_delete_tree(&g_fs, p("/c"), true) == FS_RESULT_PATH_NOT_FOUND); /* a file */
  Memory_Fs_Open *deep = open_it("/b/c/d", R);
  CHECK(memory_fs_delete_tree(&g_fs, p("/b"), true) == FS_RESULT_TARGET_LOCKED);
  CHECK(type_of("/b/e") == MEMORY_FS_FILE); /* nothing went */
  memory_fs_release(deep);
  CHECK(memory_fs_delete_tree(&g_fs, p("/b"), true) == 0);
  CHECK(type_of("/b") == MEMORY_FS_DIRECTORY && type_of("/b/e") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(make_file("/b/e", 5) == 0 && memory_fs_delete_tree(&g_fs, p("/b"), false) == 0);
  CHECK(type_of("/b") == FS_RESULT_PATH_NOT_FOUND && type_of("/a") == MEMORY_FS_DIRECTORY);
  CHECK(memory_fs_delete_tree(&g_fs, p("/"), true) == 0);
  CHECK(memory_fs_free_bytes(&g_fs) == empty && type_of("/a") == FS_RESULT_PATH_NOT_FOUND);
}

static void test_listing(void) {
  start();
  CHECK(make_directory("/d") == 0 && make_file("/f", 7) == 0 && make_file("/d/inside", 1) == 0);
  Memory_Fs_Open *all = list_it("/", ALL), *directories = list_it("/", MEMORY_FS_LIST_DIRECTORIES);
  CHECK(memory_fs_list_count(all) == 2 && memory_fs_list_count(directories) == 1);
  Memory_Fs_Listing line;
  CHECK(memory_fs_list_next(all, &line) && strcmp(line.name, "d") == 0);
  CHECK(line.type == MEMORY_FS_DIRECTORY && line.size == 0);
  CHECK(memory_fs_list_next(all, &line) && strcmp(line.name, "f") == 0 && line.size == 7);
  CHECK(!memory_fs_list_next(all, &line) && memory_fs_list_count(all) == 2);
  CHECK(memory_fs_list_next(directories, &line) && !memory_fs_list_next(directories, &line));
  memory_fs_release(all);
  memory_fs_release(directories);
  Memory_Fs_Open *out = NULL;
  CHECK(memory_fs_open_directory(&g_fs, p("/"), 0, &out) == FS_RESULT_INVALID_OPEN_MODE);
  CHECK(memory_fs_open_directory(&g_fs, p("/"), 4, &out) == FS_RESULT_INVALID_OPEN_MODE);
  CHECK(memory_fs_open_directory(&g_fs, p("/f"), ALL, &out) == FS_RESULT_PATH_NOT_FOUND && !out);
}

static void test_open(void) {
  start();
  CHECK(make_directory("/d") == 0 && make_file("/d/f", 4) == 0);
  CHECK(open_result("/d/f", 0) == FS_RESULT_INVALID_OPEN_MODE);
  CHECK(open_result("/d/f", A) == FS_RESULT_INVALID_OPEN_MODE);
  CHECK(open_result("/d/f", R | 8) == FS_RESULT_INVALID_OPEN_MODE);
  CHECK(open_result("/d", R) == FS_RESULT_PATH_NOT_FOUND);
  CHECK(open_result("/d/g", R) == FS_RESULT_PATH_NOT_FOUND);

  Memory_Fs_Open *first = open_it("/d/f", R), *second = open_it("/D/F", R);
  CHECK(first != second && open_result("/d/f", W) == FS_RESULT_TARGET_LOCKED);
  CHECK(memory_fs_delete_file(&g_fs, p("/d/f")) == FS_RESULT_TARGET_LOCKED);
  CHECK(rename_it(MEMORY_FS_FILE, "/d/f", "/f") == FS_RESULT_TARGET_LOCKED);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/d", "/e") == FS_RESULT_TARGET_LOCKED);
  memory_fs_release(first);
  memory_fs_retain(second); /* a second session has it */
  memory_fs_release(second);
  CHECK(open_result("/d/f", W) == FS_RESULT_TARGET_LOCKED);
  memory_fs_release(second);
  Memory_Fs_Open *writer = open_it("/d/f", W);
  CHECK(open_result("/d/f", R) == FS_RESULT_TARGET_LOCKED);
  memory_fs_release(writer);
  CHECK(open_result("/d/f", R | W | A) == 0);

  Memory_Fs_Open *directory = list_it("/d", ALL);
  CHECK(memory_fs_delete_tree(&g_fs, p("/d"), false) == FS_RESULT_TARGET_LOCKED);
  CHECK(rename_it(MEMORY_FS_DIRECTORY, "/d", "/e") == FS_RESULT_TARGET_LOCKED);
  CHECK(memory_fs_delete_tree(&g_fs, p("/d"), true) == 0);
  CHECK(memory_fs_delete_directory(&g_fs, p("/d")) == FS_RESULT_TARGET_LOCKED);
  memory_fs_release(directory);
  CHECK(memory_fs_delete_directory(&g_fs, p("/d")) == 0);

  Memory_Fs_Open *many[MEMORY_FS_MAX_OPEN];
  CHECK(make_file("/f", 0) == 0);
  for (uint32_t i = 0; i < MEMORY_FS_MAX_OPEN; i++) {
    many[i] = i % 2 == 0 ? open_it("/f", R) : list_it("/", ALL);
  }
  CHECK(open_result("/f", R) == FS_RESULT_TOO_MANY_OPEN);
  for (uint32_t i = 0; i < MEMORY_FS_MAX_OPEN; i++) memory_fs_release(many[i]);
  CHECK(open_result("/f", W) == 0); /* the failed one left no trace */
}

static void test_data(void) {
  start();
  static uint8_t data[3 * BLOCK], got[3 * BLOCK];
  for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 31 + (i >> 9) + 1);
  CHECK(make_file("/f", 0) == 0);
  Memory_Fs_Open *file = open_it("/f", W);
  uint64_t size = 1;
  CHECK(memory_fs_begin_read(file, 0, &size) == FS_RESULT_READ_NOT_PERMITTED && size == 1);
  CHECK(write_it(file, 0, data, 1) == FS_RESULT_APPEND_NOT_PERMITTED);
  CHECK(write_it(file, 0, data, 0) == 0);
  CHECK(memory_fs_set_file_size(file, 2 * BLOCK) == 0); /* that needs no append */
  CHECK(write_it(file, 1, data, 2 * BLOCK - 1) == 0);
  CHECK(write_it(file, 1, data, 2 * BLOCK) == FS_RESULT_APPEND_NOT_PERMITTED);
  CHECK(write_it(file, -1, data, 1) == FS_RESULT_NEGATIVE_OFFSET);
  CHECK(memory_fs_set_file_size(file, -1) == FS_RESULT_NEGATIVE_SIZE);
  memory_fs_release(file);

  file = open_it("/f", R);
  CHECK(write_it(file, 0, data, 0) == FS_RESULT_WRITE_NOT_PERMITTED);
  CHECK(memory_fs_set_file_size(file, 0) == FS_RESULT_WRITE_NOT_PERMITTED);
  size = sizeof got;
  CHECK(read_it(file, 0, got, &size) == 0 && size == 2 * BLOCK);
  CHECK(got[0] == 0 && memcmp(got + 1, data, 2 * BLOCK - 1) == 0);
  size = 10;
  CHECK(read_it(file, 2 * BLOCK - 3, got, &size) == 0 && size == 3);
  size = 10;
  CHECK(read_it(file, 2 * BLOCK, got, &size) == 0 && size == 0);
  CHECK(read_it(file, 2 * BLOCK + 1, got, &size) == FS_RESULT_OFFSET_OUT_OF_RANGE);
  CHECK(read_it(file, -1, got, &size) == FS_RESULT_NEGATIVE_OFFSET);
  CHECK(read_it(file, INT64_MIN, got, &size) == FS_RESULT_NEGATIVE_OFFSET);
  memory_fs_release(file);

  /* What is cut off does not come back, and a gap is 0. */
  file = open_it("/f", R | W | A);
  CHECK(memory_fs_set_file_size(file, 10) == 0);
  CHECK(write_it(file, 2 * BLOCK + 5, data, 7) == 0);
  CHECK(memory_fs_file_size(file) == 2 * BLOCK + 12);
  size = sizeof got;
  CHECK(read_it(file, 0, got, &size) == 0 && size == 2 * BLOCK + 12);
  CHECK(memcmp(got + 1, data, 9) == 0 && memcmp(got + 2 * BLOCK + 5, data, 7) == 0);
  for (uint32_t i = 10; i < 2 * BLOCK + 5; i++) CHECK(got[i] == 0);

  /* Full, to the last block. */
  const uint64_t left = memory_fs_free_bytes(&g_fs);
  CHECK(left == MEMORY_FS_CAPACITY_BYTES - 3 * BLOCK);
  CHECK(make_file("/big", (int64_t)left + 1) == FS_RESULT_NO_SPACE);
  CHECK(make_file("/big", INT64_MAX) == FS_RESULT_NO_SPACE);
  CHECK(type_of("/big") == FS_RESULT_PATH_NOT_FOUND);
  CHECK(make_file("/big", (int64_t)left) == 0 && memory_fs_free_bytes(&g_fs) == 0);
  CHECK(write_it(file, 3 * BLOCK - 1, data, 2) == FS_RESULT_NO_SPACE);
  CHECK(write_it(file, INT64_MAX, data, 2) == FS_RESULT_NO_SPACE);
  CHECK(memory_fs_begin_write(file, 1, UINT64_MAX) == FS_RESULT_NO_SPACE);
  CHECK(memory_fs_set_file_size(file, INT64_MAX) == FS_RESULT_NO_SPACE);
  CHECK(memory_fs_file_size(file) == 2 * BLOCK + 12);
  CHECK(write_it(file, 3 * BLOCK - 1, data, 1) == 0); /* still fits its last block */
  memory_fs_release(file);
  CHECK(memory_fs_delete_file(&g_fs, p("/big")) == 0);
  CHECK(memory_fs_free_bytes(&g_fs) == left);

  /* As many entries as there may be. */
  char name[16];
  for (uint32_t i = 2; i < MEMORY_FS_MAX_ENTRIES; i++) { /* the root, "/f" */
    (void)snprintf(name, sizeof name, "/n%u", i);
    CHECK(make_file(name, 0) == 0);
  }
  CHECK(make_directory("/more") == FS_RESULT_NO_SPACE);
  CHECK(memory_fs_delete_file(&g_fs, p("/n500")) == 0 && make_directory("/more") == 0);
  memory_fs_reset(&g_fs);
  CHECK(memory_fs_free_bytes(&g_fs) == MEMORY_FS_CAPACITY_BYTES);
  CHECK(type_of("/more") == FS_RESULT_PATH_NOT_FOUND && type_of("/") == MEMORY_FS_DIRECTORY);
}

/* ------------------------------------------------------------------ */
/* The model: paths as text, in lower case, each with its own buffer.   */
/* ------------------------------------------------------------------ */

#define MODEL_ENTRIES 86u /* four names, three deep, and the root: 85 */
#define MODEL_BYTES (5u * BLOCK)
#define MODEL_BLOCKS 12u /* what the ballast file leaves free */
#define MODEL_PATH 64u

typedef struct Model_Entry {
  bool is_used, is_file;
  char path[MODEL_PATH]; /* "" for the root */
  uint8_t *data;
  uint32_t size;
  Memory_Fs_Open *open; /* one at a time here */
  uint32_t mode;
} Model_Entry;

static Model_Entry g_model[MODEL_ENTRIES];

static uint32_t pick(uint64_t *state, uint32_t below) {
  *state ^= *state << 13;
  *state ^= *state >> 7;
  *state ^= *state << 17;
  return (uint32_t)(*state >> 16) % below;
}

/* Up to three names of four, the way the guest and the model write them. */
static void random_path(uint64_t *state, char guest[MODEL_PATH], char model[MODEL_PATH]) {
  static const char *const k_names[4] = {"a", "bB", "C", "d.txt"};
  const uint32_t depth = pick(state, 16) == 0 ? 0 : 1 + pick(state, 3) % (1 + pick(state, 3));
  guest[0] = model[0] = '\0';
  for (uint32_t i = 0; i < depth; i++) {
    const char *name = k_names[pick(state, 4)];
    const bool upper = pick(state, 2) == 0;
    size_t g = strlen(guest), m = strlen(model);
    guest[g++] = model[m++] = '/';
    if (pick(state, 8) == 0) guest[g++] = '/';
    for (; *name != '\0'; name++) {
      const bool letter = (*name | 32) >= 'a' && (*name | 32) <= 'z';
      model[m++] = (char)(letter ? *name | 32 : *name);
      guest[g++] = (char)(!letter ? *name : upper ? *name & ~32 : *name | 32);
    }
    guest[g] = model[m] = '\0';
  }
  if (depth == 0) memcpy(guest, "/", 2);
}

static Model_Entry *model_find(const char *path) {
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (g_model[i].is_used && strcmp(g_model[i].path, path) == 0) return &g_model[i];
  }
  return NULL;
}
static bool model_below(const Model_Entry *entry, const char *directory) {
  const size_t length = strlen(directory);
  return entry->is_used && strncmp(entry->path, directory, length) == 0 &&
         entry->path[length] == '/';
}
/* Whether the directory a path is in exists. */
static bool model_has_parent(const char *path) {
  char parent[MODEL_PATH];
  (void)snprintf(parent, sizeof parent, "%s", path);
  char *slash = strrchr(parent, '/');
  if (slash) *slash = '\0';
  const Model_Entry *at = model_find(parent);
  return at && !at->is_file;
}
static uint32_t model_blocks(uint32_t size) { return (size + BLOCK - 1) / BLOCK; }
static uint32_t model_free(void) {
  uint32_t used = 0;
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (g_model[i].is_used) used += model_blocks(g_model[i].size);
  }
  return MODEL_BLOCKS - used;
}
static uint32_t model_resize(Model_Entry *entry, uint32_t size) {
  if (model_blocks(size) > model_blocks(entry->size) + model_free()) return FS_RESULT_NO_SPACE;
  if (size > entry->size) memset(entry->data + entry->size, 0, size - entry->size);
  entry->size = size;
  return 0;
}
static uint32_t model_delete_tree(const char *path, bool keep) {
  Model_Entry *top = model_find(path);
  if (!top || top->is_file) return FS_RESULT_PATH_NOT_FOUND;
  if (path[0] == '\0' && !keep) return FS_RESULT_NOT_DELETABLE;
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (g_model[i].open && model_below(&g_model[i], path)) return FS_RESULT_TARGET_LOCKED;
  }
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (model_below(&g_model[i], path)) g_model[i].is_used = false;
  }
  if (!keep) top->is_used = false;
  return 0;
}
static uint32_t model_rename(bool is_file, const char *from, const char *to) {
  Model_Entry *moved = model_find(from);
  if (!moved || moved->is_file != is_file) return FS_RESULT_PATH_NOT_FOUND;
  if (to[0] != '\0' && !model_has_parent(to)) return FS_RESULT_PATH_NOT_FOUND;
  const size_t length = strlen(from);
  if (length == 0 || (strncmp(to, from, length) == 0 && to[length] == '/')) {
    return FS_RESULT_INTO_ITSELF;
  }
  const Model_Entry *there = model_find(to);
  if (there && there != moved) return FS_RESULT_PATH_ALREADY_EXISTS;
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (g_model[i].is_used && g_model[i].open &&
        (&g_model[i] == moved || model_below(&g_model[i], from))) {
      return FS_RESULT_TARGET_LOCKED;
    }
  }
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (&g_model[i] != moved && !model_below(&g_model[i], from)) continue;
    char path[2 * MODEL_PATH];
    (void)snprintf(path, sizeof path, "%s%s", to, g_model[i].path + length);
    if (strlen(path) >= MODEL_PATH) exit(1);
    memcpy(g_model[i].path, path, strlen(path) + 1);
  }
  return 0;
}

static uint32_t depth_of(const char *path) {
  uint32_t depth = 0;
  for (; *path != '\0'; path++) depth += *path == '/';
  return depth;
}

static uint32_t model_create(const char *path, bool is_file, uint32_t size) {
  if (path[0] != '\0' && !model_has_parent(path)) return FS_RESULT_PATH_NOT_FOUND;
  if (model_find(path)) return FS_RESULT_PATH_ALREADY_EXISTS;
  if (model_blocks(size) > model_free()) return FS_RESULT_NO_SPACE;
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    Model_Entry *entry = &g_model[i];
    if (entry->is_used) continue;
    uint8_t *data = entry->data;
    *entry = (Model_Entry){.is_used = true, .is_file = is_file, .data = data, .size = size};
    memcpy(entry->path, path, strlen(path) + 1);
    memset(data, 0, size);
    return 0;
  }
  CHECK(false); /* the model is too small */
  return 0;
}

static void compare_all(void) {
  static uint8_t got[MODEL_BYTES];
  uint32_t children = 0, listed = 0;
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    const Model_Entry *entry = &g_model[i];
    if (!entry->is_used) continue;
    const char *path = entry->path[0] == '\0' ? "/" : entry->path;
    children += entry->path[0] != '\0';
    CHECK(type_of(path) == (entry->is_file ? MEMORY_FS_FILE : MEMORY_FS_DIRECTORY));
    if (!entry->is_file) {
      Memory_Fs_Open *directory = list_it(path, ALL);
      listed += memory_fs_list_count(directory);
      memory_fs_release(directory);
    } else if (!entry->open) {
      Memory_Fs_Open *file = open_it(path, R);
      uint64_t size = sizeof got;
      CHECK(read_it(file, 0, got, &size) == 0 && size == entry->size);
      CHECK(memcmp(got, entry->data, (size_t)size) == 0);
      memory_fs_release(file);
    }
  }
  CHECK(listed == children + 1); /* and the ballast */
  CHECK(memory_fs_free_bytes(&g_fs) == (uint64_t)model_free() * BLOCK);
}

static uint32_t use_file(uint64_t *state, Model_Entry *entry, uint32_t *expected) {
  static uint8_t data[2 * BLOCK], got[2 * BLOCK];
  const uint32_t offset = pick(state, entry->size + 2 * BLOCK), size = pick(state, 2 * BLOCK);
  if (entry->mode == R || ((entry->mode & R) && pick(state, 2) == 0)) {
    uint64_t left = size;
    const uint32_t result = read_it(entry->open, offset, got, &left);
    *expected = offset > entry->size ? FS_RESULT_OFFSET_OUT_OF_RANGE : 0;
    if (result == 0) {
      CHECK(left == (size < entry->size - offset ? size : entry->size - offset));
      CHECK(memcmp(got, entry->data + offset, (size_t)left) == 0);
    }
    return result;
  }
  if (pick(state, 3) == 0) {
    const uint32_t to = pick(state, MODEL_BYTES);
    *expected = model_resize(entry, to);
    return memory_fs_set_file_size(entry->open, to);
  }
  if (offset + size > MODEL_BYTES) return *expected = 0;
  for (uint32_t i = 0; i < size; i += 1 + pick(state, 64)) data[i] = (uint8_t)*state;
  const bool grows = size > 0 && offset + size > entry->size;
  *expected = !grows ? 0
              : !(entry->mode & A) ? FS_RESULT_APPEND_NOT_PERMITTED
                                   : model_resize(entry, offset + size);
  if (*expected == 0 && size > 0) memcpy(entry->data + offset, data, size);
  return write_it(entry->open, offset, data, size);
}

static void test_random(void) {
  start();
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) CHECK((g_model[i].data = malloc(MODEL_BYTES)) != NULL);
  g_model[0].is_used = true; /* the root */
  CHECK(make_file("/ballast", MEMORY_FS_CAPACITY_BYTES - MODEL_BLOCKS * BLOCK) == 0);
  Memory_Fs_Open *ballast = open_it("/ballast", R);
  uint64_t state = 0x9E3779B97F4A7C15ull;
  uint32_t succeeded = 0, full = 0, locked = 0;
  for (uint32_t i = 0; i < OPERATIONS; i++) {
    char guest[MODEL_PATH], path[MODEL_PATH], guest_to[MODEL_PATH], to[MODEL_PATH];
    random_path(&state, guest, path);
    random_path(&state, guest_to, to);
    uint32_t result = 0, expected = 0;
    Model_Entry *entry = model_find(path);
    const uint32_t size = pick(&state, MODEL_BYTES), choice = pick(&state, 32);
    if (choice < 5) {
      result = make_file(guest, size);
      expected = model_create(path, true, size);
    } else if (choice < 9) {
      result = make_directory(guest);
      expected = model_create(path, false, 0);
    } else if (choice == 9) {
      result = memory_fs_delete_file(&g_fs, p(guest));
      expected = !entry || !entry->is_file ? FS_RESULT_PATH_NOT_FOUND
                 : entry->open            ? FS_RESULT_TARGET_LOCKED
                                          : 0;
      if (expected == 0) entry->is_used = false;
    } else if (choice == 10) {
      result = memory_fs_delete_directory(&g_fs, p(guest));
      bool empty = true;
      for (uint32_t k = 0; k < MODEL_ENTRIES; k++) empty &= !model_below(&g_model[k], path);
      expected = !entry || entry->is_file ? FS_RESULT_PATH_NOT_FOUND
                 : path[0] == '\0'        ? FS_RESULT_NOT_DELETABLE
                 : !empty                 ? FS_RESULT_DIRECTORY_NOT_EMPTY
                                          : 0;
      if (expected == 0) entry->is_used = false;
    } else if (choice == 11) {
      const bool keep = pick(&state, 2) == 0;
      if (path[0] == '\0' && keep) continue; /* the ballast is in there */
      result = memory_fs_delete_tree(&g_fs, p(guest), keep);
      expected = model_delete_tree(path, keep);
    } else if (choice < 15) {
      /* Names as they are, so that this never only changes the case; and no
       * deeper than the model's paths are long. */
      const bool is_file = pick(&state, 2) == 0;
      if (strcmp(path, to) == 0 || (!is_file && depth_of(to) > 1)) continue;
      result = rename_it(is_file ? MEMORY_FS_FILE : MEMORY_FS_DIRECTORY, guest, guest_to);
      expected = model_rename(is_file, path, to);
    } else if (choice < 20) {
      static const uint32_t k_modes[5] = {R, W, W | A, R | W, R | W | A};
      const uint32_t mode = k_modes[pick(&state, 5)];
      Memory_Fs_Open *open = NULL;
      if (entry && entry->open && mode == R) continue; /* the model has one each */
      result = memory_fs_open_file(&g_fs, p(guest), mode, &open);
      expected = !entry || !entry->is_file ? FS_RESULT_PATH_NOT_FOUND
                 : entry->open            ? FS_RESULT_TARGET_LOCKED
                                          : 0;
      if (expected == 0 && result == 0) {
        entry->open = open;
        entry->mode = mode;
      }
    } else {
      const uint32_t from = pick(&state, MODEL_ENTRIES);
      for (uint32_t k = 0; k < MODEL_ENTRIES; k++) {
        entry = &g_model[(from + k) % MODEL_ENTRIES];
        if (entry->is_used && entry->open) break;
      }
      if (!entry->is_used || !entry->open) continue;
      if (choice < 23) {
        memory_fs_release(entry->open);
        entry->open = NULL;
      } else {
        result = use_file(&state, entry, &expected);
      }
    }
    if (result != expected) {
      fprintf(stderr, "operation %u (%u) on \"%s\", \"%s\": 0x%x, not 0x%x\n", i, choice, guest,
              guest_to, result, expected);
      CHECK(false);
    }
    succeeded += result == 0;
    full += result == FS_RESULT_NO_SPACE;
    locked += result == FS_RESULT_TARGET_LOCKED;
    if (i % 64 == 0) compare_all();
  }
  printf("[" CHECK_NAME "] %u calls: %u succeeded, %u found the card full, %u something open\n",
         OPERATIONS, succeeded, full, locked);
  CHECK(succeeded > OPERATIONS / 8 && full > OPERATIONS / 200 && locked > OPERATIONS / 200);
  for (uint32_t i = 0; i < MODEL_ENTRIES; i++) {
    if (g_model[i].is_used && g_model[i].open) memory_fs_release(g_model[i].open);
    free(g_model[i].data);
  }
  memory_fs_release(ballast);
}

int main(void) {
  CHECK((g_blocks = malloc(MEMORY_FS_CAPACITY_BYTES)) != NULL);
  test_paths();
  test_entries();
  test_listing();
  test_open();
  test_data();
  test_random();
  free(g_blocks);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
