/**
 * A Byte_Source (hle/loader/byte_source.h) over a file on disk: the native
 * counterpart of the web build's File.slice() reader (docs/DESIGN.md §15).
 * Read-only, 64-bit offsets on every host, nothing cached and the file
 * never loaded whole.
 *
 * The path is opened as given, with fopen: on Windows that means the ANSI
 * code page. The CLI does not look inside the file: an
 * encrypted dump is refused by the core's loader (§1.6).
 */
#ifndef VOLAND_CLI_FILE_SOURCE_H
#define VOLAND_CLI_FILE_SOURCE_H

#include <stdio.h>

#include "common/result.h"
#include "hle/loader/byte_source.h"

typedef struct File_Source {
  Byte_Source source; /* valid between open and close; its `user` is this struct */
  FILE *file;
} File_Source;

/* RESULT_NOT_FOUND if the file cannot be opened, RESULT_INVALID_ARGUMENT if
 * it is empty or not a regular file, RESULT_IO_ERROR if its size cannot be
 * read. *out must not move while open, and needs no close after a failure. */
Error file_source_open(File_Source *out, const char *path);

/* Safe on a zeroed or already closed source. */
void file_source_close(File_Source *source);

#endif /* VOLAND_CLI_FILE_SOURCE_H */
