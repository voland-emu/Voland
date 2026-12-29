#include "options.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define DECIMAL_BASE 10u
#define HEX_BASE 16u
#define HEX_PREFIX_CHARS 2u

static const char k_usage[] =
    "usage: voland-cli run <file> [options]     run a decrypted NCA or an NRO, headless\n"
    "       voland-cli test-frame [options]     show the core's diagnostic frame\n"
    "       voland-cli help\n"
    "\n"
    "run only:\n"
    "  --frames N         stop once the guest has shown N frames\n"
    "  --max-ms N         limit in virtual milliseconds (default 60000)\n"
    "  --aslr-seed N      randomize the address space from this seed (default 0: off)\n"
    "  --dump-audio PATH  write the sound as a WAV file\n"
    "  --expect-audio-hash HEX\n"
    "                     the sound's samples must have this SHA-256\n"
    "\n"
    "both:\n"
    "  --renderer NAME    none (default) or webgpu\n"
    "  --adapter NAME     default or software; needs --renderer webgpu\n"
    "  --expect-hash HEX  the last frame must have this SHA-256\n"
    "  --dump-frame PATH  write the last frame as a PPM image\n"
    "  --log LEVEL        trace, debug, info, warn (default) or error\n";

const char *cli_usage(void) { return k_usage; }

typedef enum Option_Id {
  OPTION_FRAMES = 0,
  OPTION_MAX_MS,
  OPTION_ASLR_SEED,
  OPTION_RENDERER,
  OPTION_ADAPTER,
  OPTION_EXPECT_HASH,
  OPTION_DUMP_FRAME,
  OPTION_LOG,
  OPTION_DUMP_AUDIO,
  OPTION_EXPECT_AUDIO_HASH,
  OPTION_COUNT,
} Option_Id;

typedef struct Option_Spec {
  const char *name;
  bool run_only;
} Option_Spec;

static const Option_Spec k_options[OPTION_COUNT] = {
    [OPTION_FRAMES] = {"--frames", true},
    [OPTION_MAX_MS] = {"--max-ms", true},
    [OPTION_ASLR_SEED] = {"--aslr-seed", true},
    [OPTION_RENDERER] = {"--renderer", false},
    [OPTION_ADAPTER] = {"--adapter", false},
    [OPTION_EXPECT_HASH] = {"--expect-hash", false},
    [OPTION_DUMP_FRAME] = {"--dump-frame", false},
    [OPTION_LOG] = {"--log", false},
    [OPTION_DUMP_AUDIO] = {"--dump-audio", true},
    [OPTION_EXPECT_AUDIO_HASH] = {"--expect-audio-hash", true},
};

/* Index is the enum value. */
static const char *const k_renderers[] = {"none", "webgpu"};
static const char *const k_adapters[] = {"default", "software"};
static const char *const k_log_levels[] = {"trace", "debug", "info", "warn", "error"};
#define COUNT_OF(array) ((uint32_t)(sizeof(array) / sizeof((array)[0])))

static bool fail(char error[CLI_ERROR_BYTES], const char *format, ...) SWITCH_PRINTF_FORMAT(2, 3);
static bool fail(char error[CLI_ERROR_BYTES], const char *format, ...) {
  va_list args;
  va_start(args, format);
  (void)vsnprintf(error, CLI_ERROR_BYTES, format, args);
  va_end(args);
  return false;
}

static bool digit_value(char c, uint32_t base, uint32_t *out) {
  uint32_t value = 0;
  if (c >= '0' && c <= '9') value = (uint32_t)(c - '0');
  else if (c >= 'a' && c <= 'f') value = (uint32_t)(c - 'a') + DECIMAL_BASE;
  else if (c >= 'A' && c <= 'F') value = (uint32_t)(c - 'A') + DECIMAL_BASE;
  else return false;
  *out = value;
  return value < base;
}

static bool parse_number(const char *text, uint64_t max, uint64_t *out) {
  const bool hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
  const uint32_t base = hex ? HEX_BASE : DECIMAL_BASE;
  if (hex) text += HEX_PREFIX_CHARS;
  if (*text == '\0') return false;
  uint64_t value = 0;
  for (; *text; text++) {
    uint32_t digit = 0;
    if (!digit_value(*text, base, &digit)) return false;
    if (value > (max - digit) / base) return false;
    value = value * base + digit;
  }
  *out = value;
  return true;
}

static bool parse_name(const char *text, const char *const *names, uint32_t count, uint32_t *out) {
  for (uint32_t i = 0; i < count; i++) {
    if (strcmp(text, names[i]) == 0) {
      *out = i;
      return true;
    }
  }
  return false;
}

static bool set_option(Cli_Options *options, Option_Id id, const char *value) {
  uint64_t number = 0;
  uint32_t name = 0;
  switch (id) {
    case OPTION_FRAMES:
      if (!parse_number(value, UINT32_MAX, &number) || number == 0) return false;
      options->frames = (uint32_t)number;
      return true;
    case OPTION_MAX_MS:
      if (!parse_number(value, CLI_MAX_VIRTUAL_MS, &number) || number == 0) return false;
      options->max_ms = (uint32_t)number;
      return true;
    case OPTION_ASLR_SEED:
      return parse_number(value, UINT64_MAX, &options->aslr_seed);
    case OPTION_RENDERER:
      if (!parse_name(value, k_renderers, COUNT_OF(k_renderers), &name)) return false;
      options->renderer = (Cli_Renderer)name;
      return true;
    case OPTION_ADAPTER:
      if (!parse_name(value, k_adapters, COUNT_OF(k_adapters), &name)) return false;
      options->adapter = (Cli_Adapter)name;
      return true;
    case OPTION_EXPECT_HASH:
      options->has_expected_hash = frame_hash_parse(value, &options->expected_hash);
      return options->has_expected_hash;
    case OPTION_DUMP_FRAME:
      options->dump_path = value;
      return value[0] != '\0';
    case OPTION_LOG:
      if (!parse_name(value, k_log_levels, COUNT_OF(k_log_levels), &name)) return false;
      options->log_level = (Log_Level)name;
      return true;
    case OPTION_DUMP_AUDIO:
      options->audio_dump_path = value;
      return value[0] != '\0';
    case OPTION_EXPECT_AUDIO_HASH:
      options->has_expected_audio_hash = frame_hash_parse(value, &options->expected_audio_hash);
      return options->has_expected_audio_hash;
    case OPTION_COUNT: break;
  }
  return false;
}

static Option_Id find_option(const char *text) {
  for (uint32_t i = 0; i < OPTION_COUNT; i++) {
    if (strcmp(text, k_options[i].name) == 0) return (Option_Id)i;
  }
  return OPTION_COUNT;
}

static bool parse_command(const char *text, Cli_Command *out) {
  if (strcmp(text, "run") == 0) *out = CLI_COMMAND_RUN;
  else if (strcmp(text, "test-frame") == 0) *out = CLI_COMMAND_TEST_FRAME;
  else if (strcmp(text, "help") == 0 || strcmp(text, "--help") == 0) *out = CLI_COMMAND_HELP;
  else return false;
  return true;
}

bool cli_options_parse(int argc, const char *const *argv, Cli_Options *out,
                       char error[CLI_ERROR_BYTES]) {
  memset(out, 0, sizeof *out);
  out->max_ms = CLI_DEFAULT_MAX_MS;
  out->log_level = LOG_LEVEL_WARN;
  error[0] = '\0';
  if (argc < 2) return fail(error, "no command given");
  if (!parse_command(argv[1], &out->command)) return fail(error, "unknown command '%s'", argv[1]);
  if (out->command == CLI_COMMAND_HELP) return true;

  const bool is_run = out->command == CLI_COMMAND_RUN;
  bool seen[OPTION_COUNT] = {false};
  for (int i = 2; i < argc; i++) {
    const char *text = argv[i];
    if (text[0] != '-') {
      if (!is_run) return fail(error, "%s takes no file: '%s'", argv[1], text);
      if (out->input_path) return fail(error, "more than one file: '%s'", text);
      if (text[0] == '\0') return fail(error, "empty file name");
      out->input_path = text;
      continue;
    }
    const Option_Id id = find_option(text);
    if (id == OPTION_COUNT) return fail(error, "unknown option '%s'", text);
    if (k_options[id].run_only && !is_run) return fail(error, "%s is for 'run' only", text);
    if (seen[id]) return fail(error, "%s given twice", text);
    seen[id] = true;
    if (i + 1 >= argc) return fail(error, "%s needs a value", text);
    i++;
    if (!set_option(out, id, argv[i])) return fail(error, "bad value for %s: '%s'", text, argv[i]);
  }
  if (is_run && !out->input_path) return fail(error, "run needs a file");
  if (seen[OPTION_ADAPTER] && out->renderer != CLI_RENDERER_WEBGPU) {
    return fail(error, "--adapter needs --renderer webgpu");
  }
  return true;
}
