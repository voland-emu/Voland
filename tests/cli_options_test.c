/* platform/cli/options.h: every option, every default, every refusal. */
#define CHECK_NAME "cli_options_test"
#include "check.h"

#include "options.h"

#include <string.h>

#define HASH_TEXT "00112233445566778899aabbccddeeff0123456789ABCDEFfedcba9876543210"
#define MAX_ARGS 24

/* Splits nothing: the arguments are given one by one, NULL-terminated. */
static bool parse(const char *const *args, Cli_Options *out, char error[CLI_ERROR_BYTES]) {
  const char *argv[MAX_ARGS] = {"voland-cli"};
  int argc = 1;
  while (args[argc - 1]) {
    CHECK(argc < MAX_ARGS);
    argv[argc] = args[argc - 1];
    argc++;
  }
  return cli_options_parse(argc, argv, out, error);
}

#define PARSE(out, ...) parse((const char *const[]){__VA_ARGS__, NULL}, out, error)

/* Refused, with a message that names the culprit. */
#define REFUSED(mention, ...)                         \
  do {                                                \
    Cli_Options refused;                              \
    error[0] = '\0';                                  \
    CHECK(!PARSE(&refused, __VA_ARGS__));             \
    CHECK(strstr(error, mention) != NULL);            \
  } while (0)

static void test_defaults(void) {
  Cli_Options o;
  char error[CLI_ERROR_BYTES];
  CHECK(PARSE(&o, "run", "game.nro"));
  CHECK(o.command == CLI_COMMAND_RUN && strcmp(o.input_path, "game.nro") == 0);
  CHECK(o.frames == 0 && o.max_ms == 60000 && o.aslr_seed == 0);
  CHECK(o.renderer == CLI_RENDERER_NONE && o.adapter == CLI_ADAPTER_DEFAULT);
  CHECK(!o.has_expected_hash && o.dump_path == NULL && o.log_level == LOG_LEVEL_WARN);
  CHECK(PARSE(&o, "test-frame") && o.command == CLI_COMMAND_TEST_FRAME && o.input_path == NULL);
  CHECK(PARSE(&o, "help") && o.command == CLI_COMMAND_HELP);
  CHECK(PARSE(&o, "--help") && o.command == CLI_COMMAND_HELP);
}

static void test_every_option(void) {
  Cli_Options o;
  char error[CLI_ERROR_BYTES];
  CHECK(PARSE(&o, "run", "--frames", "3", "--max-ms", "86400000", "a b", "--aslr-seed",
              "0xFFFFFFFFFFFFFFFF", "--renderer", "webgpu", "--adapter", "software",
              "--expect-hash", HASH_TEXT, "--dump-frame", "out.ppm", "--log", "trace",
              "--dump-audio", "out.wav", "--expect-audio-hash", HASH_TEXT));
  CHECK(strcmp(o.audio_dump_path, "out.wav") == 0 && o.has_expected_audio_hash);
  CHECK(frame_hash_equal(&o.expected_audio_hash, &o.expected_hash));
  CHECK(o.frames == 3 && o.max_ms == 86400000 && o.aslr_seed == UINT64_MAX);
  CHECK(strcmp(o.input_path, "a b") == 0 && strcmp(o.dump_path, "out.ppm") == 0);
  CHECK(o.renderer == CLI_RENDERER_WEBGPU && o.adapter == CLI_ADAPTER_SOFTWARE);
  CHECK(o.has_expected_hash && o.expected_hash.bytes[1] == 0x11 && o.expected_hash.bytes[31] == 0x10);
  CHECK(o.log_level == LOG_LEVEL_TRACE);
  static const char *const levels[] = {"trace", "debug", "info", "warn", "error"};
  static const Log_Level values[] = {LOG_LEVEL_TRACE, LOG_LEVEL_DEBUG, LOG_LEVEL_INFO,
                                     LOG_LEVEL_WARN, LOG_LEVEL_ERROR};
  for (int i = 0; i < 5; i++) {
    CHECK(PARSE(&o, "test-frame", "--log", levels[i]) && o.log_level == values[i]);
  }
  CHECK(PARSE(&o, "run", "f", "--frames", "4294967295") && o.frames == UINT32_MAX);
  CHECK(PARSE(&o, "run", "f", "--frames", "0x1f") && o.frames == 31);
  CHECK(PARSE(&o, "run", "f", "--aslr-seed", "18446744073709551615") && o.aslr_seed == UINT64_MAX);
  /* The order of --adapter and --renderer does not matter. */
  CHECK(PARSE(&o, "test-frame", "--adapter", "default", "--renderer", "webgpu"));
}

static void test_refusals(void) {
  char error[CLI_ERROR_BYTES];
  Cli_Options o;
  const char *const none[] = {NULL};
  CHECK(!parse(none, &o, error) && error[0] != '\0');
  REFUSED("play", "play");
  REFUSED("needs a file", "run");
  REFUSED("empty", "run", "");
  REFUSED("second", "run", "first", "second");
  REFUSED("game.nro", "test-frame", "game.nro");
  REFUSED("--nope", "run", "f", "--nope");
  REFUSED("--frames", "run", "f", "--frames");
  REFUSED("twice", "run", "f", "--log", "info", "--log", "info");
  REFUSED("--frames", "test-frame", "--frames", "1");
  REFUSED("--max-ms", "test-frame", "--max-ms", "1");
  REFUSED("--aslr-seed", "test-frame", "--aslr-seed", "1");
  static const char *const numbers[] = {"", "0", "-1", "+1", " 1", "1 ", "1x", "0x", "1.5", "4294967296"};
  for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; i++) {
    REFUSED("--frames", "run", "f", "--frames", numbers[i]);
    REFUSED("--max-ms", "run", "f", "--max-ms", numbers[i]);
  }
  REFUSED("--max-ms", "run", "f", "--max-ms", "86400001");
  REFUSED("--aslr-seed", "run", "f", "--aslr-seed", "");
  REFUSED("--aslr-seed", "run", "f", "--aslr-seed", "0x");
  REFUSED("--aslr-seed", "run", "f", "--aslr-seed", "18446744073709551616");
  REFUSED("--aslr-seed", "run", "f", "--aslr-seed", "0x10000000000000000");
  REFUSED("--renderer", "test-frame", "--renderer", "vulkan");
  REFUSED("--adapter", "test-frame", "--renderer", "webgpu", "--adapter", "fast");
  REFUSED("--adapter", "test-frame", "--adapter", "software");
  REFUSED("--adapter", "test-frame", "--renderer", "none", "--adapter", "default");
  REFUSED("--log", "test-frame", "--log", "WARN");
  REFUSED("--dump-frame", "test-frame", "--dump-frame", "");
  REFUSED("--expect-hash", "test-frame", "--expect-hash", "00112233");
  REFUSED("--dump-audio", "run", "a", "--dump-audio", "");
  REFUSED("--expect-audio-hash", "run", "a", "--expect-audio-hash", "00112233");
  REFUSED("--dump-audio is for 'run' only", "test-frame", "--dump-audio", "a.wav");
  REFUSED("--expect-hash", "test-frame", "--expect-hash", HASH_TEXT "0");
  REFUSED("--expect-hash", "test-frame", "--expect-hash",
          "g0112233445566778899aabbccddeeff0123456789abcdeffedcba9876543210");
  /* A culprit longer than the message is cut, not overrun. */
  char longest[2 * CLI_ERROR_BYTES];
  memset(longest, 'x', sizeof longest - 1);
  longest[sizeof longest - 1] = '\0';
  const char *const args[] = {longest, NULL};
  CHECK(!parse(args, &o, error) && strlen(error) == CLI_ERROR_BYTES - 1);
}

int main(void) {
  test_defaults();
  test_every_option();
  test_refusals();
  CHECK(strstr(cli_usage(), "--dump-frame") != NULL);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
