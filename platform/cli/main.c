#include "cli.h"

int main(int argc, char **argv) {
  return (int)cli_main(argc, (const char *const *)argv, stdout, stderr);
}
