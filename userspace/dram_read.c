/* Read a u32 from a physical address via the spaghettify driver, with optional
 * bank/swizzle toggle applied around the read.  Run with all non-boot cores
 * offlined.
 *
 * Usage: dram_read --pa <pa> --do-swizzle <0|1> --do-bankswap <0|1>
 *
 *   --pa <pa>            target physical address (hex with 0x, or decimal)
 *   --do-swizzle <0|1>   apply D18F2x94[22] toggle during the read
 *   --do-bankswap <0|1>  apply D18F2xA8[20] toggle during the read
 *
 * The flags must match those used during alias discovery (dram_alias) for the
 * read to land in the same DRAM cell.
 */

#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <getopt.h>
#include "../kernel/spaghettify.h"
#include "cpu_offline.h"
#include "module_load.h"
#include "args.h"

enum {
  OPT_PA = 256,
  OPT_DO_SWIZZLE,
  OPT_DO_BANKSWAP,
};

static void usage(FILE *out, const char *prog)
{
  fprintf(out,
      "usage: %s --pa <pa> --do-swizzle <0|1> --do-bankswap <0|1>\n"
      "\n"
      "Read one dword from a physical address through the spaghettify driver,\n"
      "with the given bank-swizzle / bank-swap toggle applied around the read.\n"
      "\n"
      "  --pa <pa>            target physical address (0x hex, or decimal)\n"
      "  --do-swizzle <0|1>   apply D18F2x94[22] BankSwizzleMode toggle\n"
      "  --do-bankswap <0|1>  apply D18F2xA8[20] BankSwap toggle\n"
      "  -h, --help           show this help and exit\n"
      "\n"
      "The toggles must match the dram_alias run that discovered the alias.\n",
      prog);
}

int main(int argc, char **argv)
{
  int handle;
  dram_req_t req;
  uint64_t target = 0;
  int do_swizzle = -1, do_bankswap = -1;
  int pa_set = 0;
  int opt;
  static const struct option long_opts[] = {
    {"pa",          required_argument, 0, OPT_PA},
    {"do-swizzle",  required_argument, 0, OPT_DO_SWIZZLE},
    {"do-bankswap", required_argument, 0, OPT_DO_BANKSWAP},
    {"help",        no_argument,       0, 'h'},
    {0, 0, 0, 0}
  };

  while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
    switch (opt) {
    case 'h':
      usage(stdout, argv[0]);
      return 0;
    case OPT_PA:
      if (parse_u64(optarg, &target) < 0) {
        fprintf(stderr, "%s: bad --pa: %s\n", argv[0], optarg);
        return 1;
      }
      pa_set = 1;
      break;
    case OPT_DO_SWIZZLE:
      if (parse_bit(optarg, &do_swizzle) < 0) {
        fprintf(stderr, "%s: bad --do-swizzle (want 0 or 1): %s\n", argv[0], optarg);
        return 1;
      }
      break;
    case OPT_DO_BANKSWAP:
      if (parse_bit(optarg, &do_bankswap) < 0) {
        fprintf(stderr, "%s: bad --do-bankswap (want 0 or 1): %s\n", argv[0], optarg);
        return 1;
      }
      break;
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
  if (!pa_set || do_swizzle < 0 || do_bankswap < 0) {
    fprintf(stderr, "%s: --pa, --do-swizzle, and --do-bankswap are all required\n",
            argv[0]);
    usage(stderr, argv[0]);
    return 1;
  }

  offline_secondary_cpus();
  reload_spaghettify_module();

  handle = open("/dev/spaghettify", O_RDWR);
  if (handle < 0) {
    perror("/dev/spaghettify");
    return 1;
  }

  memset(&req, 0, sizeof(req));
  req.pa          = target;
  req.rw          = DRAM_RW_READ;
  req.do_swizzle  = do_swizzle;
  req.do_bankswap = do_bankswap;

  if (ioctl(handle, DRAM_RW, &req) < 0) {
    perror("ioctl DRAM_RW");
    close(handle);
    return 1;
  }
  if (req.failed) {
    printf("driver failed to map pa %lx\n", target);
    close(handle);
    return 1;
  }

  printf("%08lx: %08x (%02x %02x %02x %02x)\n",
      req.pa, req.value,
      (req.value & 0x000000ff) >> 0,
      (req.value & 0x0000ff00) >> 8,
      (req.value & 0x00ff0000) >> 16,
      (req.value & 0xff000000) >> 24);

  close(handle);
  return 0;
}
