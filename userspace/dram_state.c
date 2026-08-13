/* Dump the live DCT/MCT register state relevant to alias research:
 * BankSwizzleMode, BankSwap, BankAddrMap, and the NB config-space anchor.
 *
 * The starting point for the alias-collection workflow. The
 * spaghettification function depends on the absolute (BankSwizzleMode,
 * BankSwap) state in effect during the access — call it `at`. To find
 * an alias to a target, pick an `at` state that DIFFERS from the live
 * BIOS default (`fw`) in one or both bits. Run this tool first to read
 * the live `fw` fingerprint; gather_aliases.py then takes the desired
 * `at` directly via --at-swizzle / --at-bankswap and computes the XOR
 * flip args to dram_alias on its own. See USAGE.md.
 *
 * Read-only. Does not offline cores; does not toggle any register. The
 * module is reloaded at startup only so /dev/spaghettify exists.
 *
 * Usage: dram_state
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <getopt.h>
#include <sys/ioctl.h>
#include "../kernel/spaghettify.h"
#include "module_load.h"

static const char *yesno(int bit) { return bit ? "yes" : "no"; }

static void usage(FILE *out, const char *prog)
{
  fprintf(out,
      "usage: %s\n"
      "\n"
      "Dump the live DCT/MCT register state (BankSwizzleMode, BankSwap,\n"
      "BankAddrMap) and the NB config-space anchor.  Read-only; takes no\n"
      "arguments.\n"
      "\n"
      "  -h, --help   show this help and exit\n",
      prog);
}

int main(int argc, char **argv)
{
  int handle;
  dram_state_t st;
  unsigned swizzle, bankswap;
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

  reload_spaghettify_module();

  handle = open("/dev/spaghettify", O_RDWR);
  if (handle < 0) {
    perror("/dev/spaghettify");
    return 1;
  }

  if (ioctl(handle, DRAM_STATE, &st) < 0) {
    perror("ioctl DRAM_STATE");
    close(handle);
    return 1;
  }
  close(handle);

  if (st.failed) {
    fprintf(stderr, "driver failed to map northbridge config space\n");
    return 1;
  }

  swizzle  = (st.dram_cfg_high  >> 22) & 1u;
  bankswap = (st.dram_ctrl_misc >> 20) & 1u;

  printf("MmioCfgBaseAddr:          0x%016lx\n", (unsigned long)st.mmio_cfg_base);
  printf("D18F2 (DCT0) config PA:   0x%016lx\n", (unsigned long)st.d18f2_pa);
  printf("\n");
  printf("D18F2x80 BankAddrMap:     0x%08x\n", st.dram_bank_addr_map);
  printf("    per-CS nibbles (CS7..CS0):");
  for (int i = 7; i >= 0; i--)
    printf(" %x", (st.dram_bank_addr_map >> (i * 4)) & 0xfu);
  printf("\n");
  printf("D18F2x94 DramCfgHigh:     0x%08x\n", st.dram_cfg_high);
  printf("    BankSwizzleMode[22]:  %u (%s)\n", swizzle, yesno(swizzle));
  printf("D18F2xA8 DramCtrlMisc:    0x%08x\n", st.dram_ctrl_misc);
  printf("    BankSwap[20]:         %u (%s)\n", bankswap, yesno(bankswap));
  printf("\n");
  printf("current BIOS state:       swizzle=%u  bankswap=%u\n", swizzle, bankswap);
  printf("\n");
  printf("fw_* fingerprint that every saved map must match:\n");
  printf("  fw_swizzle       = %u\n", swizzle);
  printf("  fw_bankswap      = %u\n", bankswap);
  printf("  fw_bank_addr_map = 0x%08x\n", st.dram_bank_addr_map);
  printf("\n");
  printf("the v2 alias-map pipeline (gather_aliases.py, unspaghettify.py,\n");
  printf("dram_dump, dram_poke) takes ABSOLUTE state via --at-swizzle /\n");
  printf("--at-bankswap (or .map fw_*/at_* headers) and computes the\n");
  printf("per-access flip = at XOR fw on its own.\n");
  printf("\n");
  printf("low-level tools (dram_alias, dram_read) still take XOR flip\n");
  printf("args: do_swizzle=1 means 'invert this bit relative to the BIOS\n");
  printf("state above', not 'set to 1'.\n");

  return 0;
}
