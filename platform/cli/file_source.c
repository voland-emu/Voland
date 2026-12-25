/* 64-bit file offsets and fstat, which C11 alone does not have. */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "file_source.h"

#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <io.h>
typedef struct _stat64 File_Status;
static int file_status(FILE *file, File_Status *out) { return _fstat64(_fileno(file), out); }
static bool is_regular(const File_Status *status) { return (status->st_mode & _S_IFMT) == _S_IFREG; }
static int seek_to(FILE *file, uint64_t offset) { return _fseeki64(file, (int64_t)offset, SEEK_SET); }
#else
typedef struct stat File_Status;
static int file_status(FILE *file, File_Status *out) { return fstat(fileno(file), out); }
static bool is_regular(const File_Status *status) { return S_ISREG(status->st_mode); }
static int seek_to(FILE *file, uint64_t offset) { return fseeko(file, (off_t)offset, SEEK_SET); }
#endif

static Error file_read(void *user, uint64_t offset, void *out, uint64_t size) {
  const File_Source *source = user;
  if (seek_to(source->file, offset) != 0) return ERR(RESULT_IO_ERROR, "seeking in the file failed");
  if (fread(out, 1, (size_t)size, source->file) != size) {
    return ERR(RESULT_IO_ERROR, "reading the file failed");
  }
  return OK;
}

Error file_source_open(File_Source *out, const char *path) {
  memset(out, 0, sizeof *out);
  FILE *file = fopen(path, "rb");
  if (!file) return ERR(RESULT_NOT_FOUND, "the file cannot be opened");
  File_Status status;
  Error error = OK;
  if (file_status(file, &status) != 0) {
    error = ERR(RESULT_IO_ERROR, "the file's size cannot be read");
  } else if (!is_regular(&status)) {
    error = ERR(RESULT_INVALID_ARGUMENT, "not a regular file");
  } else if (status.st_size == 0) {
    error = ERR(RESULT_INVALID_ARGUMENT, "the file is empty");
  }
  if (!error_is_ok(error)) {
    (void)fclose(file);
    return error;
  }
  out->file = file;
  out->source = (Byte_Source){.user = out, .size = (uint64_t)status.st_size, .read = file_read};
  return OK;
}

void file_source_close(File_Source *source) {
  if (!source || !source->file) return;
  (void)fclose(source->file);
  memset(source, 0, sizeof *source);
}
