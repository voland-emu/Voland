/**
 * voland-cli command line (docs/DESIGN.md §17 "voland-cli").
 *
 *   voland-cli run <file> [options]     load a decrypted NCA or an NRO and
 *                                       run it headless, in virtual time
 *   voland-cli test-frame [options]     show the core's diagnostic frame;
 *                                       needs no file and runs no guest code
 *   voland-cli help | --help
 *
 * Options (`--name value`; each at most once):
 *   --frames N         stop once the guest has shown N frames (default: run
 *                      until the program ends)                      [run only]
 *   --max-ms N         virtual-time limit, 1..CLI_MAX_VIRTUAL_MS
 *                      (default CLI_DEFAULT_MAX_MS)                 [run only]
 *   --aslr-seed N      emulator_load_program's seed (default 0: off) [run only]
 *   --renderer NAME    none (default) | webgpu
 *   --adapter NAME     default | software; needs --renderer webgpu
 *   --expect-hash HEX  64 hex digits, either case: the last frame must
 *                      have this hash (frame_image.h)
 *   --dump-frame PATH  write the last frame there as a PPM
 *   --log LEVEL        trace|debug|info|warn|error (default warn)
 *
 * Numbers are decimal, or hexadecimal after 0x; no sign, no trailing text.
 *
 * The other subcommands of §17 (verify-dump, ptc-precompile, cache,
 * save-export, save-import) wait for the subsystems they need and are
 * unknown commands until then. So is `run --windowed`.
 *
 * Pure: parsing touches no file and prints nothing.
 */
#ifndef VOLAND_CLI_OPTIONS_H
#define VOLAND_CLI_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

#include "common/log.h"
#include "frame_image.h"

#define CLI_DEFAULT_MAX_MS 60000u       /* one virtual minute */
#define CLI_MAX_VIRTUAL_MS 86400000u    /* one virtual day */
#define CLI_ERROR_BYTES 256u

typedef enum Cli_Command {
  CLI_COMMAND_HELP = 0,
  CLI_COMMAND_RUN,
  CLI_COMMAND_TEST_FRAME,
} Cli_Command;

typedef enum Cli_Renderer {
  CLI_RENDERER_NONE = 0, /* hash the frame as the core published it */
  CLI_RENDERER_WEBGPU,   /* draw it offscreen first and hash the result */
} Cli_Renderer;

typedef enum Cli_Adapter {
  CLI_ADAPTER_DEFAULT = 0,
  CLI_ADAPTER_SOFTWARE, /* WebGPU's forceFallbackAdapter */
} Cli_Adapter;

typedef struct Cli_Options {
  Cli_Command command;
  const char *input_path; /* points into argv; NULL unless RUN */
  uint32_t frames;        /* 0: no frame goal */
  uint32_t max_ms;
  uint64_t aslr_seed;
  Cli_Renderer renderer;
  Cli_Adapter adapter;
  bool has_expected_hash;
  Frame_Hash expected_hash;
  const char *dump_path; /* points into argv; NULL if not given */
  bool has_expected_audio_hash;
  Frame_Hash expected_audio_hash;
  const char *audio_dump_path; /* as dump_path */
  Log_Level log_level;
} Cli_Options;

/* Parses argv[1..argc). True, with every field of *out set (defaults
 * included), or false with one line for the user in `error` and *out
 * unspecified. No arguments at all is an error, not HELP. */
bool cli_options_parse(int argc, const char *const *argv, Cli_Options *out,
                       char error[CLI_ERROR_BYTES]);

/* The usage text, ending in a newline. */
const char *cli_usage(void);

#endif /* VOLAND_CLI_OPTIONS_H */
