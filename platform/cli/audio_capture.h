/**
 * voland-cli's audio consumer: empties the audio ring after every slice into
 * a hash and, if asked, a WAV file (DESIGN.md §14, §17). It serves `run`'s
 * --dump-audio and --expect-audio-hash.
 *
 * The file is a 48 kHz stereo 16-bit WAV. The hash is the SHA-256 of its
 * samples (little-endian, without the header). Every sample in the ring is a
 * 16-bit value over 32768 (audio/audio_output.h), so turning it back loses
 * nothing. Time in which nothing played is not in the file. A slice is 1 ms
 * and the ring holds 85, so nothing is dropped, and a drop is an error.
 */
#ifndef VOLAND_CLI_AUDIO_CAPTURE_H
#define VOLAND_CLI_AUDIO_CAPTURE_H

#include <stdint.h>

#include "common/result.h"
#include "frame_image.h"

typedef struct Audio_Capture Audio_Capture;

/* What is in the ring already is not this run's and is thrown away. `path`
 * NULL: only the hash. RESULT_IO_ERROR if the file cannot be made. */
Error audio_capture_create(const char *path, Audio_Capture **out);
/* A Runner_Audio_Handler; `userdata` is the capture. RESULT_IO_ERROR if the
 * file cannot be written or would pass a WAV's 4 GiB, or the ring dropped
 * frames. */
Error audio_capture_drain(void *userdata);
/* Completes the WAV header and closes the file. Call once, after the run. */
Error audio_capture_finish(Audio_Capture *capture, uint64_t *out_frames, Frame_Hash *out_hash);
/* NULL is allowed. */
void audio_capture_destroy(Audio_Capture *capture);

#endif /* VOLAND_CLI_AUDIO_CAPTURE_H */
