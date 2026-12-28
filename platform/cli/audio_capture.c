#include "audio_capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio/audio_ring.h"

#define WAV_HEADER_BYTES 44u
#define WAV_RIFF_EXTRA_BYTES 36u /* of the header, counted in the RIFF size */
#define WAV_FORMAT_BYTES 16u
#define WAV_FORMAT_PCM 1u
#define SAMPLE_BYTES 2u
#define FRAME_BYTES (AUDIO_RING_CHANNELS * SAMPLE_BYTES)
#define MAX_DATA_BYTES (UINT32_MAX - WAV_RIFF_EXTRA_BYTES)
#define CHUNK_FRAMES 512u
#define FULL_SCALE 32768.0f

struct Audio_Capture {
  FILE *file; /* NULL: only the hash */
  Frame_Hasher hasher;
  uint64_t frames;
  uint32_t dropped_before;
};

static void put_u16(uint8_t *at, uint32_t value) {
  at[0] = (uint8_t)value;
  at[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *at, uint32_t value) {
  put_u16(at, value);
  put_u16(at + 2, value >> 16);
}

static bool write_header(FILE *file, uint32_t data_bytes) {
  uint8_t header[WAV_HEADER_BYTES];
  memcpy(header, "RIFF", 4);
  put_u32(header + 4, data_bytes + WAV_RIFF_EXTRA_BYTES);
  memcpy(header + 8, "WAVEfmt ", 8);
  put_u32(header + 16, WAV_FORMAT_BYTES);
  put_u16(header + 20, WAV_FORMAT_PCM);
  put_u16(header + 22, AUDIO_RING_CHANNELS);
  put_u32(header + 24, AUDIO_RING_SAMPLE_RATE_HZ);
  put_u32(header + 28, AUDIO_RING_SAMPLE_RATE_HZ * FRAME_BYTES);
  put_u16(header + 32, FRAME_BYTES);
  put_u16(header + 34, SAMPLE_BYTES * 8u);
  memcpy(header + 36, "data", 4);
  put_u32(header + 40, data_bytes);
  return fwrite(header, 1, sizeof header, file) == sizeof header;
}

Error audio_capture_create(const char *path, Audio_Capture **out) {
  *out = NULL;
  Audio_Capture *capture = calloc(1, sizeof *capture);
  if (!capture) return ERR(RESULT_OUT_OF_MEMORY, "no memory for the sound capture");
  frame_hasher_begin(&capture->hasher);
  float discarded[CHUNK_FRAMES * AUDIO_RING_CHANNELS];
  while (audio_ring_read(discarded, CHUNK_FRAMES) > 0) continue;
  capture->dropped_before = audio_ring_status().dropped_frames;
  if (path) {
    capture->file = fopen(path, "wb");
    if (!capture->file) {
      free(capture);
      return ERR(RESULT_IO_ERROR, "the sound file cannot be created");
    }
    if (!write_header(capture->file, 0)) {
      audio_capture_destroy(capture);
      return ERR(RESULT_IO_ERROR, "the sound file cannot be written");
    }
  }
  *out = capture;
  return OK;
}

Error audio_capture_drain(void *userdata) {
  Audio_Capture *capture = userdata;
  if (audio_ring_status().dropped_frames != capture->dropped_before) {
    return ERR(RESULT_IO_ERROR, "the audio ring overflowed");
  }
  float samples[CHUNK_FRAMES * AUDIO_RING_CHANNELS];
  uint8_t bytes[CHUNK_FRAMES * FRAME_BYTES];
  uint32_t frames;
  while ((frames = audio_ring_read(samples, CHUNK_FRAMES)) > 0) {
    for (uint32_t i = 0; i < frames * AUDIO_RING_CHANNELS; i++) {
      put_u16(bytes + (size_t)i * SAMPLE_BYTES, (uint32_t)(int32_t)(samples[i] * FULL_SCALE));
    }
    const size_t size = (size_t)frames * FRAME_BYTES;
    frame_hasher_add(&capture->hasher, bytes, size);
    capture->frames += frames;
    if (!capture->file) continue;
    if (capture->frames * FRAME_BYTES > MAX_DATA_BYTES) {
      return ERR(RESULT_IO_ERROR, "the sound is too long for a WAV file");
    }
    if (fwrite(bytes, 1, size, capture->file) != size) {
      return ERR(RESULT_IO_ERROR, "the sound file cannot be written");
    }
  }
  return OK;
}

Error audio_capture_finish(Audio_Capture *capture, uint64_t *out_frames, Frame_Hash *out_hash) {
  *out_frames = capture->frames;
  *out_hash = frame_hasher_end(&capture->hasher);
  if (!capture->file) return OK;
  FILE *file = capture->file;
  capture->file = NULL;
  const bool written = fseek(file, 0, SEEK_SET) == 0 &&
                       write_header(file, (uint32_t)(capture->frames * FRAME_BYTES));
  const bool closed = fclose(file) == 0;
  if (!written || !closed) return ERR(RESULT_IO_ERROR, "the sound file could not be written in full");
  return OK;
}

void audio_capture_destroy(Audio_Capture *capture) {
  if (!capture) return;
  if (capture->file) (void)fclose(capture->file);
  free(capture);
}
