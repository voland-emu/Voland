/**
 * voland-cli from arguments to exit code (docs/DESIGN.md §17). main() only
 * forwards to cli_main(), so the tests drive the whole program in process.
 *
 * Output: once a run or test-frame has started, exactly one report line on
 * `out`, `key=value` pairs separated by spaces, in this order, absent keys
 * left out (`help` prints the usage there instead; usage errors, unreadable
 * input and a missing GPU print nothing there):
 *
 *   outcome=frame-goal frames=3 virtual_ms=50 hash=<64 hex digits>
 *   outcome=stopped frames=0 virtual_ms=12 reason=fault pc=0x8004120 thread=1
 *   outcome=exited frames=0 virtual_ms=275 audio_ms=175 audio_hash=<64 hex digits>
 *   outcome=test-frame frames=1 hash=<64 hex digits>
 *
 * `audio_ms` and `audio_hash` are there when an option asks for the sound
 * (audio_capture.h). `hash` is the last frame's (frame_image.h), after drawing when a renderer
 * is on. With a renderer the drawn frame must also equal the published one
 * (offscreen.h); a difference is CLI_EXIT_RENDER_FAILED. Every message for
 * people, usage errors and logs included, goes to `err` or the core's log
 * (stderr). Nothing in the report depends on the host or its clock.
 *
 * Exit codes are an interface for CI and launcher frontends: values are
 * never reused or renumbered.
 */
#ifndef VOLAND_CLI_CLI_H
#define VOLAND_CLI_CLI_H

#include <stdio.h>

typedef enum Cli_Exit {
  CLI_EXIT_OK = 0,            /* the goal was met (the program ended, if no --frames),
                               * and the hash matches if one was given */
  CLI_EXIT_HASH_MISMATCH = 1, /* ... but the hash does not match */
  CLI_EXIT_USAGE = 2,
  CLI_EXIT_LOAD_FAILED = 3,   /* unreadable, encrypted (§1.6) or malformed input */
  CLI_EXIT_GUEST_STOPPED = 4, /* fault, halt or breakpoint */
  CLI_EXIT_DEADLOCK = 5,
  CLI_EXIT_TIME_LIMIT = 6,
  CLI_EXIT_GOAL_MISSED = 7,   /* the program ended or skipped past the wanted
                               * frame, or there is no frame to hash or dump */
  CLI_EXIT_NO_GPU = 8,        /* --renderer webgpu without a library or an adapter:
                               * a test may skip on this one */
  CLI_EXIT_RENDER_FAILED = 9,
  CLI_EXIT_HOST_ERROR = 10,   /* emulator_create failed, or --dump-frame could not
                               * be written */
} Cli_Exit;

/* A mismatching hash still writes --dump-frame first, so CI can keep the
 * picture. */
Cli_Exit cli_main(int argc, const char *const *argv, FILE *out, FILE *err);

#endif /* VOLAND_CLI_CLI_H */
