/* Sanity-check the CPU before running anything else in this repo.
 *
 * Everything here was developed on AMD Family 16h. Two things are baked
 * in to that platform: the SMBASE MSR (0xC0010111) is AMD-specific, and
 * the northbridge config-space B/D/F where the bank swizzle / swap /
 * address-map registers live is family-specific. Other AMD families may
 * port with effort; Intel will not work as-is.
 *
 * Exits 0 on a tested platform (or when SKITTER_FORCE=1), non-zero
 * otherwise. Reads /proc/cpuinfo - no root, no module required.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>

static void usage(FILE *out, const char *prog)
{
  fprintf(out,
      "usage: %s\n"
      "\n"
      "Sanity-check the CPU vendor/family before running anything else in this\n"
      "repo.  Exits 0 on a tested platform (AMD Family 16h) or when\n"
      "SKITTER_FORCE=1, non-zero otherwise.  Takes no arguments.\n"
      "\n"
      "  -h, --help   show this help and exit\n",
      prog);
}

int main(int argc, char **argv)
{
  FILE *f;
  char line[256];
  char vendor[64] = "";
  int  family = -1;
  const char *force = getenv("SKITTER_FORCE");
  int forced = force && strcmp(force, "1") == 0;
  int opt;
  static const struct option long_opts[] = {
    {"help", no_argument, 0, 'h'},
    {0, 0, 0, 0}
  };

  while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
    switch (opt) {
    case 'h':
      usage(stdout, argv[0]);
      return 0;
    case '?':
    default:
      usage(stderr, argv[0]);
      return 1;
    }
  }
  if (optind != argc) {
    fprintf(stderr, "%s: unexpected argument: %s\n", argv[0], argv[optind]);
    usage(stderr, argv[0]);
    return 1;
  }

  f = fopen("/proc/cpuinfo", "r");
  if (!f) {
    perror("/proc/cpuinfo");
    return 1;
  }
  while (fgets(line, sizeof line, f)) {
    if (vendor[0] == 0 && strncmp(line, "vendor_id", 9) == 0) {
      sscanf(line, "vendor_id : %63s", vendor);
    } else if (family < 0 && strncmp(line, "cpu family", 10) == 0) {
      sscanf(line, "cpu family : %d", &family);
    }
    if (vendor[0] && family >= 0) break;
  }
  fclose(f);

  if (vendor[0] == 0 || family < 0) {
    fprintf(stderr, "could not parse vendor / family from /proc/cpuinfo\n");
    return 1;
  }

  printf("vendor: %s\n", vendor);
  printf("family: 0x%02x\n", family);

  if (strcmp(vendor, "AuthenticAMD") == 0 && family == 0x16) {
    printf("status: tested platform (AMD Family 16h) - proceed.\n");
    return 0;
  }

  if (strcmp(vendor, "AuthenticAMD") == 0) {
    fprintf(stderr,
            "status: untested AMD family. The northbridge config-space\n"
            "        B/D/F where bank swizzle / swap / address-map live\n"
            "        is family-specific and will not match.\n");
  } else {
    fprintf(stderr,
            "status: non-AMD vendor. SMBASE MSR (0xC0010111) and the NB\n"
            "        config-space layout are AMD-specific; this will\n"
            "        not work without a port.\n");
  }

  if (forced) {
    fprintf(stderr, "SKITTER_FORCE=1 set - continuing anyway.\n");
    return 0;
  }
  fprintf(stderr, "set SKITTER_FORCE=1 to override.\n");
  return 1;
}
