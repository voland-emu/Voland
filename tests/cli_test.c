/* platform/cli/cli.h: whole commands in process, by their report line,
 * messages and exit code. A real GPU, where there is one, only for draws;
 * offscreen_test covers the rest. */
#define CHECK_NAME "cli_test"
#include "check.h"

#include "cli.h"
#include "cli_programs.h"
#include "gpu_draw_program.h"
#include "gpu_loop_program.h"
#include "startup_program.h"
#include "tone_program.h"
#include "cpu/cpu.h"
#include "frame_image.h"
#include "offscreen.h"

#define PROGRAM_PATH "cli_test.nro"
#define DUMP_PATH "cli_test.ppm"
#define SOUND_PATH "cli_test.wav"
#define OUT_PATH "cli_test.out"
#define ERR_PATH "cli_test.err"
#define TEXT_BYTES 4096
#define MAX_ARGS 16

/* The test frame's canonical image, hashed with Python's hashlib. */
#define GOLDEN "6056b7c29f70ea8661a50700a574faf45bb42d60bb44afe0ec64c90ba681b1e3"
#define WRONG "0056b7c29f70ea8661a50700a574faf45bb42d60bb44afe0ec64c90ba681b1e3"
/* gpu_draw_program_pixel's picture, hashed the same way. */
#define DRAW_GOLDEN "5f3d2fcdb7c8673d75a2a5411214f778c586b8983a9eeef54349edb68ea8d036"
/* tone_program.h's samples, hashed the same way. */
#define TONE_GOLDEN "99aff49ab1ccccc6579f0303ba5b5c17b505ebe20c62d36b7d2f72b3bb8ddf84"
#define TEST_FRAME_LINE "outcome=test-frame frames=1 hash=" GOLDEN "\n"

static char g_out[TEXT_BYTES];
static char g_err[TEXT_BYTES];
static char g_frame_hash[80]; /* test_frame's " hash=...", for test_startup */

static void read_all(FILE *file, char text[TEXT_BYTES]) {
  rewind(file);
  const size_t length = fread(text, 1, TEXT_BYTES - 1, file);
  text[length] = '\0';
  CHECK(fclose(file) == 0);
}

static Cli_Exit run(const char *const *args) {
  const char *argv[MAX_ARGS] = {"voland-cli"};
  int argc = 1;
  while (args[argc - 1]) {
    CHECK(argc < MAX_ARGS);
    argv[argc] = args[argc - 1];
    argc++;
  }
  FILE *out = fopen(OUT_PATH, "w+b");
  FILE *err = fopen(ERR_PATH, "w+b");
  CHECK(out != NULL && err != NULL);
  const Cli_Exit code = cli_main(argc, argv, out, err);
  read_all(out, g_out);
  read_all(err, g_err);
  return code;
}
#define RUN(...) run((const char *const[]){__VA_ARGS__, NULL})

static void save(const void *data, size_t size) {
  FILE *file = fopen(PROGRAM_PATH, "wb");
  CHECK(file != NULL);
  CHECK(fwrite(data, 1, size, file) == size && fclose(file) == 0);
}

static void save_program(const uint32_t *code, size_t size) {
  Fixture_Buffer image;
  build_program(code, size, &image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
}
#define SAVE_PROGRAM(code) save_program(code, sizeof(code))

static bool file_exists(const char *path) {
  FILE *file = fopen(path, "rb");
  if (file) (void)fclose(file);
  return file != NULL;
}

static void test_usage(void) {
  CHECK(RUN("help") == CLI_EXIT_OK && strstr(g_out, "usage:") && g_err[0] == '\0');
  CHECK(RUN("run") == CLI_EXIT_USAGE && g_out[0] == '\0');
  CHECK(strstr(g_err, "run needs a file") && strstr(g_err, "usage:"));
}

static void test_test_frame(void) {
  CHECK(RUN("test-frame") == CLI_EXIT_OK && strcmp(g_out, TEST_FRAME_LINE) == 0 && g_err[0] == '\0');
  CHECK(RUN("test-frame", "--expect-hash", GOLDEN) == CLI_EXIT_OK);
  CHECK(!file_exists(DUMP_PATH));

  /* A mismatch still reports the real hash and writes the dump. */
  CHECK(RUN("test-frame", "--expect-hash", WRONG, "--dump-frame", DUMP_PATH) == CLI_EXIT_HASH_MISMATCH);
  CHECK(strcmp(g_out, TEST_FRAME_LINE) == 0 && strstr(g_err, WRONG));
  FILE *dump = fopen(DUMP_PATH, "rb");
  CHECK(dump != NULL);
  char start[16] = "";
  CHECK(fread(start, 1, 15, dump) == 15 && memcmp(start, "P6\n1280 720\n255", 15) == 0);
  CHECK(fseek(dump, 0, SEEK_END) == 0 && ftell(dump) == 16 + 1280 * 720 * 3);
  CHECK(fclose(dump) == 0 && remove(DUMP_PATH) == 0);

  CHECK(RUN("test-frame", "--dump-frame", "no-such-folder/f.ppm") == CLI_EXIT_HOST_ERROR);
  CHECK(strcmp(g_out, TEST_FRAME_LINE) == 0 && strstr(g_err, "no-such-folder/f.ppm"));
  if (!offscreen_available()) {
    CHECK(RUN("test-frame", "--renderer", "webgpu") == CLI_EXIT_NO_GPU);
    CHECK(g_out[0] == '\0' && strstr(g_err, "native-cli"));
  }
}

static void test_refused_files(void) {
  CHECK(RUN("run", "no-such-file.nro") == CLI_EXIT_LOAD_FAILED);
  CHECK(g_out[0] == '\0' && strstr(g_err, "no-such-file.nro"));
  /* High-entropy bytes, as an encrypted dump has: refused, never decoded. */
  static uint8_t noise[0x4000];
  uint32_t x = 1;
  for (size_t i = 0; i < sizeof noise; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    noise[i] = (uint8_t)x;
  }
  save(noise, sizeof noise);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_LOAD_FAILED && g_out[0] == '\0');
  CHECK(strstr(g_err, PROGRAM_PATH) && strstr(g_err, "crypt"));
}

/* The report line starts with `start`. */
static bool reports(const char *start) {
  const char *newline = strchr(g_out, '\n');
  return strncmp(g_out, start, strlen(start)) == 0 && newline && newline[1] == '\0';
}

static void test_runs(void) {
  SAVE_PROGRAM(k_program_exit);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=exited frames=0 virtual_ms=") && !strstr(g_out, "hash") && !strstr(g_out, "pc="));
  CHECK(g_err[0] == '\0');
  /* It ended without what was asked of it. */
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1") == CLI_EXIT_GOAL_MISSED && reports("outcome=exited"));
  CHECK(RUN("run", PROGRAM_PATH, "--expect-hash", GOLDEN) == CLI_EXIT_GOAL_MISSED);
  CHECK(RUN("run", PROGRAM_PATH, "--dump-frame", DUMP_PATH) == CLI_EXIT_GOAL_MISSED);
  CHECK(!file_exists(DUMP_PATH) && strstr(g_err, "showed none"));

  /* Homebrew loads at the start of the code region: 0x8000000. */
  SAVE_PROGRAM(k_program_break);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_GUEST_STOPPED);
  CHECK(reports("outcome=stopped frames=0 virtual_ms="));
  CHECK(strstr(g_out, " reason=breakpoint pc=0x8000084 thread="));
  /* The guest's stop outranks the missing frame. */
  CHECK(RUN("run", PROGRAM_PATH, "--expect-hash", GOLDEN) == CLI_EXIT_GUEST_STOPPED);
  CHECK(RUN("run", PROGRAM_PATH, "--aslr-seed", "81985529216486895") == CLI_EXIT_GUEST_STOPPED);
  CHECK(!strstr(g_out, "pc=0x8000084"));

  SAVE_PROGRAM(k_program_fault);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_GUEST_STOPPED);
  CHECK(strstr(g_out, " reason=fault pc=0x8000084 thread="));

  SAVE_PROGRAM(k_program_wait_forever);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_DEADLOCK && reports("outcome=deadlock frames=0 "));

  SAVE_PROGRAM(k_program_loop);
  CHECK(RUN("run", PROGRAM_PATH, "--max-ms", "25") == CLI_EXIT_TIME_LIMIT);
  CHECK(strcmp(g_out, "outcome=time-limit frames=0 virtual_ms=25\n") == 0);
}

/* The dumped 64x32 frame: a header of 13 bytes, then RGB. */
static const uint8_t *read_dump(void) {
  static uint8_t ppm[13 + FRAME_PROGRAM_WIDTH * FRAME_PROGRAM_HEIGHT * 3 + 1];
  FILE *dump = fopen(DUMP_PATH, "rb");
  CHECK(dump != NULL);
  CHECK(fread(ppm, 1, sizeof ppm, dump) == sizeof ppm - 1 && fclose(dump) == 0);
  CHECK(remove(DUMP_PATH) == 0 && memcmp(ppm, "P6\n64 32\n255\n", 13) == 0);
  return ppm;
}

/* A program's own picture, by way of the kernel, sm:, nvdrv and vi:. */
static void test_frame(void) {
  Fixture_Buffer image;
  build_frame_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1", "--dump-frame", DUMP_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=frame-goal frames=1 virtual_ms="));
  char *hash = strstr(g_out, " hash=");
  CHECK(hash != NULL);
  CHECK(strlen(hash) < sizeof g_frame_hash);
  memcpy(g_frame_hash, hash, strlen(hash) + 1);
  char expected[65];
  memcpy(expected, hash + 6, 64);
  expected[64] = '\0';

  const uint8_t *ppm = read_dump();
  for (uint32_t y = 0; y < FRAME_PROGRAM_HEIGHT; y++) {
    for (uint32_t x = 0; x < FRAME_PROGRAM_WIDTH; x++) {
      const uint8_t *pixel = ppm + 13 + (y * FRAME_PROGRAM_WIDTH + x) * 3;
      CHECK(pixel[0] == 4 * x && pixel[1] == 8 * y && pixel[2] == 128);
    }
  }

  /* The same picture at the same time in every run; it exits after it. */
  CHECK(RUN("run", PROGRAM_PATH, "--expect-hash", expected) == CLI_EXIT_OK);
  CHECK(reports("outcome=exited frames=1 virtual_ms="));
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1", "--expect-hash", WRONG) == CLI_EXIT_HASH_MISMATCH);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "2") == CLI_EXIT_GOAL_MISSED);
}

/* The same picture by way of everything libnx starts first (§12), with a
 * RomFS that is read from the file while the program runs. */
static void test_startup(void) {
  static uint8_t data[0x3000];
  for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7 + (i >> 8) * 13);
  const Fixture_RomFS_Entry entries[] = {{"/data.bin", false, data, sizeof data}};
  Fixture_Buffer romfs, image;
  fixture_build_romfs(entries, 1, 0, &romfs);
  build_startup_program(romfs.bytes, romfs.size, &image);
  save(image.bytes, image.size);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1") == CLI_EXIT_OK);
  CHECK(reports("outcome=frame-goal frames=1 virtual_ms="));
  CHECK(strstr(g_out, " hash=") && strcmp(strstr(g_out, " hash="), g_frame_hash) == 0);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_OK && reports("outcome=exited frames=1 virtual_ms="));

  /* The program does check: with one byte of its file changed it stops. */
  image.bytes[image.size - 1] ^= 1;
  save(image.bytes, image.size);
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_GUEST_STOPPED && strstr(g_out, "reason=breakpoint"));
  fixture_buffer_free(&image);
  fixture_buffer_free(&romfs);
}

/* A frame the GPU drew (§13): deko3d-like commands from a program that runs. */
static void test_gpu_frame(void) {
  Fixture_Buffer image;
  build_gpu_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1", "--dump-frame", DUMP_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=frame-goal frames=1 virtual_ms="));
  char hash[65];
  CHECK(strstr(g_out, " hash="));
  memcpy(hash, strstr(g_out, " hash=") + 6, 64);
  hash[64] = '\0';
  const uint8_t *ppm = read_dump();
  for (uint32_t y = 0; y < FRAME_PROGRAM_HEIGHT; y++) {
    for (uint32_t x = 0; x < FRAME_PROGRAM_WIDTH; x++) {
      uint8_t expected[3];
      gpu_program_pixel(x, y, expected);
      CHECK(memcmp(ppm + 13 + (y * FRAME_PROGRAM_WIDTH + x) * 3, expected, 3) == 0);
    }
  }
  CHECK(RUN("run", PROGRAM_PATH, "--expect-hash", hash) == CLI_EXIT_OK);
  CHECK(reports("outcome=exited frames=1 virtual_ms="));
}

/* The one that goes on for ever, for as long as the browser test needs. */
static void test_gpu_loop(void) {
  Fixture_Buffer image;
  build_gpu_loop_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "5", "--dump-frame", DUMP_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=frame-goal frames=5 virtual_ms="));
  const uint8_t *ppm = read_dump();
  for (uint32_t i = 0; i < FRAME_PROGRAM_WIDTH * FRAME_PROGRAM_HEIGHT; i++) {
    CHECK(memcmp(ppm + 13 + i * 3, gpu_loop_program_color, 3) == 0);
  }
}

/* Triangles need the renderer: without it they are missing, and the program
 * still gets to its end. */
static void test_gpu_draw(void) {
  Fixture_Buffer image;
  build_gpu_draw_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1", "--dump-frame", DUMP_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=frame-goal frames=1 virtual_ms="));
  const uint8_t *ppm = read_dump();
  for (uint32_t i = 0; i < FRAME_PROGRAM_WIDTH * FRAME_PROGRAM_HEIGHT; i++) {
    CHECK(memcmp(ppm + 13 + i * 3, (const uint8_t[]){51, 102, 153}, 3) == 0);
  }
  if (!offscreen_available()) return;

  const Cli_Exit code = RUN("run", PROGRAM_PATH, "--frames", "1", "--renderer", "webgpu",
                            "--dump-frame", DUMP_PATH);
  if (code == CLI_EXIT_NO_GPU) {
    printf("[" CHECK_NAME "] no adapter: draws are skipped\n");
    return;
  }
  CHECK(code == CLI_EXIT_OK && reports("outcome=frame-goal frames=1 virtual_ms="));
  ppm = read_dump();
  for (uint32_t y = 0; y < FRAME_PROGRAM_HEIGHT; y++) {
    for (uint32_t x = 0; x < FRAME_PROGRAM_WIDTH; x++) {
      uint8_t expected[3];
      gpu_draw_program_pixel(x, y, expected);
      const uint8_t *got = ppm + 13 + (y * FRAME_PROGRAM_WIDTH + x) * 3;
      if (memcmp(got, expected, 3) == 0) continue;
      fprintf(stderr, "pixel %u, %u is %u %u %u\n", x, y, got[0], got[1], got[2]);
      CHECK(false);
    }
  }
  CHECK(RUN("run", PROGRAM_PATH, "--renderer", "webgpu", "--expect-hash", DRAW_GOLDEN) ==
        CLI_EXIT_OK);
  CHECK(reports("outcome=exited frames=1 virtual_ms="));
}

static void test_sound(void) {
  Fixture_Buffer image;
  build_tone_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);

  /* Nobody listens: nothing about sound in the report. */
  CHECK(RUN("run", PROGRAM_PATH) == CLI_EXIT_OK);
  CHECK(reports("outcome=exited frames=0 virtual_ms=") && !strstr(g_out, "audio"));
  char silent[TEXT_BYTES];
  memcpy(silent, g_out, sizeof silent);
  *strchr(silent, '\n') = '\0';

  /* The same time passes for the program when somebody does. */
  CHECK(RUN("run", PROGRAM_PATH, "--dump-audio", SOUND_PATH, "--expect-audio-hash", TONE_GOLDEN) ==
        CLI_EXIT_OK);
  CHECK(reports(silent) && strstr(g_out, " audio_ms=175 audio_hash=" TONE_GOLDEN "\n"));
  static uint8_t wav[44 + 4 * TONE_PLAYED_FRAMES + 1];
  FILE *file = fopen(SOUND_PATH, "rb");
  CHECK(file != NULL && fread(wav, 1, sizeof wav, file) == sizeof wav - 1 && fclose(file) == 0);
  CHECK(remove(SOUND_PATH) == 0);
  static const char k_header[45] = "RIFF\x64\x83\0\0WAVEfmt \x10\0\0\0\1\0\2\0"
                                      "\x80\xBB\0\0\0\xEE\2\0\4\0\x10\0data\x40\x83\0";
  CHECK(memcmp(wav, k_header, 44) == 0);
  for (uint32_t i = 0; i < TONE_PLAYED_FRAMES; i++) {
    for (uint32_t c = 0; c < 2; c++) {
      const int16_t expected = i < TONE_FRAMES ? tone_program_sample(i, c) : 0;
      const uint8_t *at = wav + 44 + 4 * i + 2 * c;
      CHECK((int16_t)(at[0] | at[1] << 8) == expected);
    }
  }

  CHECK(RUN("run", PROGRAM_PATH, "--expect-audio-hash", WRONG) == CLI_EXIT_HASH_MISMATCH);
  CHECK(strstr(g_out, TONE_GOLDEN) && strstr(g_err, "audio hash mismatch, expected " WRONG));
  CHECK(RUN("run", PROGRAM_PATH, "--frames", "1", "--expect-audio-hash", WRONG) ==
        CLI_EXIT_GOAL_MISSED);
  CHECK(RUN("run", PROGRAM_PATH, "--dump-audio", "no-such-folder/s.wav") == CLI_EXIT_HOST_ERROR);
  CHECK(g_out[0] == '\0' && strstr(g_err, "no-such-folder/s.wav"));

  /* A tone without an end is not taken for a deadlock. */
  build_tone_loop_program(&image);
  save(image.bytes, image.size);
  fixture_buffer_free(&image);
  CHECK(RUN("run", PROGRAM_PATH, "--max-ms", "2000", "--dump-audio", SOUND_PATH) ==
        CLI_EXIT_TIME_LIMIT);
  CHECK(strstr(g_out, " virtual_ms=2000 audio_ms=2000 ") && remove(SOUND_PATH) == 0);
}

int main(void) {
  test_usage();
  test_test_frame();
  test_refused_files();
  if (strcmp(cpu_get_active_backend()->name, "interpreter") == 0) {
    test_runs();
    test_frame();
    test_startup();
    test_gpu_frame();
    test_gpu_loop();
    test_gpu_draw();
    test_sound();
  } else {
    printf("[" CHECK_NAME "] this backend does not execute; the runs are skipped\n");
  }
  (void)remove(PROGRAM_PATH);
  (void)remove(OUT_PATH);
  (void)remove(ERR_PATH);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
