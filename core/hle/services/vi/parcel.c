#include "hle/services/vi/parcel.h"

#include <string.h>

#define PARCEL_ALIGN 4u

static uint64_t aligned(uint64_t size) {
  return (size + PARCEL_ALIGN - 1u) / PARCEL_ALIGN * PARCEL_ALIGN;
}

Parcel_Reader parcel_reader_open(const uint8_t *data, uint32_t size) {
  Parcel_Reader reader = {.failed = true};
  Parcel_Header header;
  if (!data || size < sizeof header) return reader;
  memcpy(&header, data, sizeof header);
  if (header.payload_offset > size || header.payload_size > size - header.payload_offset) {
    return reader;
  }
  reader.payload = data + header.payload_offset;
  reader.size = header.payload_size;
  reader.failed = false;
  return reader;
}

const uint8_t *parcel_read_bytes(Parcel_Reader *reader, uint32_t size) {
  if (reader->failed || aligned(size) > reader->size - reader->position) {
    reader->failed = true;
    return NULL;
  }
  const uint8_t *bytes = reader->payload + reader->position;
  reader->position += (uint32_t)aligned(size);
  return bytes;
}

uint32_t parcel_read_u32(Parcel_Reader *reader) {
  uint32_t value = 0;
  const uint8_t *bytes = parcel_read_bytes(reader, sizeof value);
  if (bytes) memcpy(&value, bytes, sizeof value);
  return value;
}

const uint8_t *parcel_read_object(Parcel_Reader *reader, uint32_t *out_size) {
  const uint32_t size = parcel_read_u32(reader);
  const uint32_t descriptors = parcel_read_u32(reader);
  if (descriptors != 0) reader->failed = true;
  const uint8_t *bytes = parcel_read_bytes(reader, size);
  *out_size = bytes ? size : 0;
  return bytes;
}

bool parcel_read_interface_token(Parcel_Reader *reader, const char *interface) {
  (void)parcel_read_u32(reader); /* strict-mode policy */
  const size_t length = strlen(interface);
  if (parcel_read_u32(reader) != length) return false;
  /* UTF-16, terminated. */
  const uint8_t *name = parcel_read_bytes(reader, (uint32_t)(2u * (length + 1u)));
  if (!name) return false;
  for (size_t i = 0; i <= length; i++) {
    if (name[2u * i] != (uint8_t)interface[i] || name[2u * i + 1u] != 0) return false;
  }
  return true;
}

void parcel_writer_init(Parcel_Writer *writer) { memset(writer, 0, sizeof(*writer)); }

void parcel_write_bytes(Parcel_Writer *writer, const void *data, uint32_t size) {
  const uint32_t used = (uint32_t)sizeof(Parcel_Header) + writer->payload_size;
  if (writer->failed || aligned(size) > PARCEL_MAX_BYTES - used) {
    writer->failed = true;
    return;
  }
  if (size > 0) memcpy(writer->data + used, data, size);
  writer->payload_size += (uint32_t)aligned(size);
}

void parcel_write_u32(Parcel_Writer *writer, uint32_t value) {
  parcel_write_bytes(writer, &value, sizeof value);
}

void parcel_write_object(Parcel_Writer *writer, const void *data, uint32_t size) {
  parcel_write_u32(writer, size);
  parcel_write_u32(writer, 0); /* file descriptors */
  parcel_write_bytes(writer, data, size);
}

uint32_t parcel_writer_finish(Parcel_Writer *writer, const void *objects, uint32_t objects_size) {
  const Parcel_Header header = {
      .payload_size = writer->payload_size,
      .payload_offset = sizeof(Parcel_Header),
      .objects_size = objects_size,
      .objects_offset = (uint32_t)sizeof(Parcel_Header) + writer->payload_size,
  };
  if (writer->failed || objects_size > PARCEL_MAX_BYTES - header.objects_offset) return 0;
  memcpy(writer->data, &header, sizeof header);
  if (objects_size > 0) memcpy(writer->data + header.objects_offset, objects, objects_size);
  return header.objects_offset + objects_size;
}
