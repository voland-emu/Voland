/**
 * Android parcels, as the Switch's binder driver uses them. See
 * docs/DESIGN.md section 12, item 7.
 *
 * On the wire: a 16-byte header, then the payload, a run of values each
 * padded to 4 bytes. A flattened object is its length, a file descriptor
 * count (always 0 here) and its bytes. Voland never sends or reads the
 * objects section, except the one word a native window carries.
 *
 * Works on host copies only: vi.c moves them through ipc_buffer_read and
 * ipc_buffer_write.
 */
#ifndef SWITCH_HLE_SERVICES_VI_PARCEL_H
#define SWITCH_HLE_SERVICES_VI_PARCEL_H

#include <stdbool.h>
#include <stdint.h>

/* libnx's own buffers are 0x400 bytes. */
#define PARCEL_MAX_BYTES 0x800u

typedef struct Parcel_Header {
  uint32_t payload_size;
  uint32_t payload_offset; /* from the start of the header */
  uint32_t objects_size;
  uint32_t objects_offset;
} Parcel_Header;

_Static_assert(sizeof(Parcel_Header) == 16, "the parcel header is wire format");

/* Reads the payload in order. The first read that does not fit sets
 * `failed`, and every read after it gives 0 or NULL: a handler reads
 * everything it needs, then checks once. */
typedef struct Parcel_Reader {
  const uint8_t *payload; /* borrowed */
  uint32_t size;
  uint32_t position;
  bool failed;
} Parcel_Reader;

/* `failed` from the start if the header does not describe a payload inside
 * `size` bytes. */
Parcel_Reader parcel_reader_open(const uint8_t *data, uint32_t size);
uint32_t parcel_read_u32(Parcel_Reader *reader);
/* Exactly `size` raw bytes, or NULL. */
const uint8_t *parcel_read_bytes(Parcel_Reader *reader, uint32_t size);
/* A flattened object; NULL if it carries file descriptors. */
const uint8_t *parcel_read_object(Parcel_Reader *reader, uint32_t *out_size);
/* The token in front of every transaction: a policy word, then the
 * interface's name in UTF-16. True if it names `interface`. */
bool parcel_read_interface_token(Parcel_Reader *reader, const char *interface);

/* Builds a parcel in place, zero-filled. A write that does not fit sets
 * `failed` and changes nothing else. */
typedef struct Parcel_Writer {
  uint8_t data[PARCEL_MAX_BYTES];
  uint32_t payload_size;
  bool failed;
} Parcel_Writer;

void parcel_writer_init(Parcel_Writer *writer);
void parcel_write_u32(Parcel_Writer *writer, uint32_t value);
void parcel_write_bytes(Parcel_Writer *writer, const void *data, uint32_t size);
void parcel_write_object(Parcel_Writer *writer, const void *data, uint32_t size);
/* Fills in the header and returns the parcel's whole size. `objects` (NULL
 * if objects_size is 0) goes behind the payload. 0 if anything failed. */
uint32_t parcel_writer_finish(Parcel_Writer *writer, const void *objects, uint32_t objects_size);

#endif /* SWITCH_HLE_SERVICES_VI_PARCEL_H */
