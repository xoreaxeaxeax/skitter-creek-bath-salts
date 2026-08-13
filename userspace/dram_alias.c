/* dram_alias — discover physical-address aliases created by the DRAM
 * controller's bank/swizzle remap.
 *
 * The trick: force the controller's swizzle/bankswap bits to a chosen state
 * and write a random sentinel to one physical address.  Because of the remap,
 * the sentinel actually lands in a different DRAM cell than the address would
 * normally select.  Put the controller back, then sweep a masked slice of
 * physical memory looking for the sentinel.  Wherever it surfaces is an
 * address that — under the BIOS-default mapping — hits the very same cell the
 * toggled write reached: an alias.
 *
 * Each invocation prints one line per probe, in a shape analysis/
 * gather_aliases.py knows how to parse:
 *
 *     <pa> -> <alias>  m=<sentinel>  r=<remap-failures>
 *     <pa> -> --------  m=<sentinel>  r=<remap-failures>     (nothing found)
 *
 * Multiple aliases from a single call print one line apiece.
 *
 * The toggled write perturbs DRAM, so by default the target cell is read back
 * first and the original contents rewritten afterwards, leaving memory as it
 * was found.  --no-restore drops both of those accesses (one fewer pair of
 * controller-reconfiguration windows) and leaves the sentinel resident.  This
 * pokes live memory-controller state, so be ready to power-cycle.  Research
 * use only.
 *
 * usage: dram_alias --pa <pa> --mask <mask> --do-swizzle <0|1>
 *                   --do-bankswap <0|1> [--samples <n>] [--no-restore]
 *
 *   --pa            physical address to find aliases for (0x hex or decimal)
 *   --mask          which PA bits to vary while searching.  Only the bits set
 *                   here are walked.  The remapped bits are hardware-specific;
 *                   gather_aliases.py grows this mask on its own from observed
 *                   (pa ^ alias) pairs.  A few hand-measured starting points,
 *                   not portable between machines: 0x4000e700 (2x1gb, swizzle
 *                   on), 0xe001ff00 (under 3 GB), 0x3e001ff00 (4 GB+, past the
 *                   MMIO hole).
 *   --do-swizzle    XOR-flip D18F2x94[22] BankSwizzleMode around the write
 *   --do-bankswap   XOR-flip D18F2xA8[20] BankSwap around the write
 *   --samples       0 or omitted: enumerate the whole masked subspace
 *                   (2^popcount(mask) probes — only sane for narrow masks).
 *                   n>0: draw n random points from it instead, so a wide mask
 *                   still makes steady, killable progress under a timeout.
 *   --no-restore    leave the sentinel in DRAM (skip the read-back and rewrite)
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <getopt.h>
#include <sys/ioctl.h>
#include <sys/time.h>

#include "../kernel/spaghettify.h"
#include "cpu_offline.h"
#include "module_load.h"
#include "args.h"

#define PROBE_SPAN    0x100   /* bytes covered by each DRAM_FIND window */
#define MAX_ALIASES   16      /* hits retained per target */

/* Scatter the low set bits of `value` into the positions selected by `mask`,
 * lowest mask bit first — the software equivalent of x86 PDEP. */
static uintptr_t deposit_masked(uintptr_t value, uintptr_t mask)
{
    uintptr_t out = 0;
    unsigned pos;

    for (pos = 0; mask; mask >>= 1, pos++) {
        if (mask & 1u) {
            out |= (value & 1u) << pos;
            value >>= 1;
        }
    }
    return out;
}

/* rand() only guarantees 15 usable bits (RAND_MAX >= 0x7fff), so build a wider
 * random value 15 bits at a time. */
static uintptr_t random_bits(unsigned width)
{
    uintptr_t out = 0;
    unsigned have;

    for (have = 0; have < width; ) {
        unsigned take = (width - have < 15) ? width - have : 15;
        out |= (uintptr_t)(rand() & ((1u << take) - 1)) << have;
        have += take;
    }
    return out;
}

enum probe_result {
    PROBE_IOCTL_ERR = -1,  /* the ioctl itself failed; abandon this target  */
    PROBE_ABSENT    =  0,  /* sentinel not present in this window           */
    PROBE_UNMAPPED  =  1,  /* driver could not map the window; try the next */
    PROBE_HIT       =  2,  /* sentinel found; *alias receives its address   */
};

/* Search one PROBE_SPAN-byte window for the sentinel under the normal mapping. */
static int probe_window(int fd, uintptr_t base, uint32_t sentinel, uintptr_t *alias)
{
    dram_req_t req;

    memset(&req, 0, sizeof req);
    req.start_pa   = base;
    req.end_pa     = base + PROBE_SPAN;
    req.find_value = sentinel;

    if (ioctl(fd, DRAM_FIND, &req) < 0) {
        perror("DRAM_FIND ioctl");
        return PROBE_IOCTL_ERR;
    }
    if (req.failed)
        return PROBE_UNMAPPED;
    if (req.found) {
        *alias = req.found_at_pa;
        return PROBE_HIT;
    }
    return PROBE_ABSENT;
}

static void search_aliases(uintptr_t target, uintptr_t mask,
                           int do_swizzle, int do_bankswap,
                           int restore, uintptr_t samples)
{
    uintptr_t hits[MAX_ALIASES];
    int n_hits = 0;
    int unmapped = 0;
    uint32_t sentinel, saved = 0;
    int have_saved = 0;
    dram_req_t req;
    int fd;

    fd = open("/dev/spaghettify", O_RDWR);
    if (fd < 0) {
        perror("/dev/spaghettify");
        return;
    }

    sentinel = (uint32_t)rand();

    /* Read the cell back through the toggled alias first, so its original
     * contents can be restored once the sweep finishes. */
    if (restore) {
        memset(&req, 0, sizeof req);
        req.pa          = target;
        req.rw          = DRAM_RW_READ;
        req.do_swizzle  = do_swizzle;
        req.do_bankswap = do_bankswap;
        if (ioctl(fd, DRAM_RW, &req) < 0) { perror("DRAM_RW read ioctl"); goto out; }
        if (req.failed) { printf("driver could not map target 0x%lx\n", target); goto out; }
        saved = req.value;
        have_saved = 1;
    }

    /* Plant the sentinel through the toggled mapping. */
    memset(&req, 0, sizeof req);
    req.pa          = target;
    req.rw          = DRAM_RW_WRITE;
    req.value       = sentinel;
    req.do_swizzle  = do_swizzle;
    req.do_bankswap = do_bankswap;
    if (ioctl(fd, DRAM_RW, &req) < 0) { perror("DRAM_RW write ioctl"); goto out; }
    if (req.failed) { printf("driver could not map target 0x%lx\n", target); goto out; }

    /* Sweep candidates under the restored (BIOS-default) mapping, recording
     * every address whose window still holds the sentinel. */
    if (samples == 0) {
        uintptr_t base = target & ~mask;
        uintptr_t count = mask ? ((uintptr_t)1 << __builtin_popcountll(mask)) : 0;
        uintptr_t i;

        for (i = 0; i < count; i++) {
            uintptr_t alias;
            int r = probe_window(fd, base | deposit_masked(i, mask), sentinel, &alias);
            if (r == PROBE_IOCTL_ERR) break;
            if (r == PROBE_UNMAPPED) { unmapped++; continue; }
            if (r == PROBE_HIT && n_hits < MAX_ALIASES) hits[n_hits++] = alias;
        }
    } else {
        unsigned width = __builtin_popcountll(mask);
        uintptr_t base = target & ~mask;
        uintptr_t s;

        for (s = 0; s < samples; s++) {
            uintptr_t alias;
            uintptr_t cand = base | deposit_masked(random_bits(width), mask);
            int r = probe_window(fd, cand, sentinel, &alias);
            if (r == PROBE_IOCTL_ERR) break;
            if (r == PROBE_UNMAPPED) { unmapped++; continue; }
            if (r == PROBE_HIT && n_hits < MAX_ALIASES) hits[n_hits++] = alias;
        }
    }

    if (n_hits == 0) {
        printf("%08lx -> --------  m=%08x  r=%d\n", target, sentinel, unmapped);
    } else {
        int i;
        for (i = 0; i < n_hits; i++)
            printf("%08lx -> %08lx  m=%08x  r=%d\n",
                   target, hits[i], sentinel, unmapped);
    }

out:
    if (have_saved) {
        memset(&req, 0, sizeof req);
        req.pa          = target;
        req.rw          = DRAM_RW_WRITE;
        req.value       = saved;
        req.do_swizzle  = do_swizzle;
        req.do_bankswap = do_bankswap;
        if (ioctl(fd, DRAM_RW, &req) < 0)
            perror("DRAM_RW restore ioctl");
        else if (req.failed)
            printf("driver could not restore target 0x%lx\n", target);
    }
    close(fd);
}

enum {
    OPT_PA = 256,
    OPT_MASK,
    OPT_DO_SWIZZLE,
    OPT_DO_BANKSWAP,
    OPT_SAMPLES,
    OPT_NO_RESTORE,
};

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
        "usage: %s --pa <pa> --mask <mask> --do-swizzle <0|1> --do-bankswap <0|1>\n"
        "               [--samples <n>] [--no-restore]\n"
        "\n"
        "Plant a random sentinel through the toggled DRAM mapping and scan the\n"
        "masked address subspace for wherever it resurfaces.\n"
        "\n"
        "  --pa <pa>            physical address to find aliases for\n"
        "  --mask <mask>        PA bits to vary while searching\n"
        "  --do-swizzle <0|1>   XOR-flip D18F2x94[22] BankSwizzleMode for the write\n"
        "  --do-bankswap <0|1>  XOR-flip D18F2xA8[20] BankSwap for the write\n"
        "  --samples <n>        0/omitted: enumerate the masked subspace;\n"
        "                       n>0: sample n random points from it\n"
        "  --no-restore         leave the sentinel in DRAM (skip read-back/rewrite)\n"
        "  -h, --help           print this message and exit\n",
        prog);
}

static int reject(const char *prog, const char *opt, const char *value)
{
    fprintf(stderr, "%s: invalid %s value: %s\n", prog, opt, value);
    return 1;
}

int main(int argc, char **argv)
{
    uint64_t target = 0, mask = 0, samples = 0;
    int do_swizzle = -1, do_bankswap = -1;
    int restore = 1;
    int got_pa = 0, got_mask = 0;
    struct timeval now;
    int opt;
    static const struct option long_opts[] = {
        { "pa",          required_argument, NULL, OPT_PA          },
        { "mask",        required_argument, NULL, OPT_MASK        },
        { "do-swizzle",  required_argument, NULL, OPT_DO_SWIZZLE  },
        { "do-bankswap", required_argument, NULL, OPT_DO_BANKSWAP },
        { "samples",     required_argument, NULL, OPT_SAMPLES     },
        { "no-restore",  no_argument,       NULL, OPT_NO_RESTORE  },
        { "help",        no_argument,       NULL, 'h'             },
        { 0, 0, 0, 0 }
    };

    while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'h':
            usage(stdout, argv[0]);
            return 0;
        case OPT_PA:
            if (parse_u64(optarg, &target) < 0) return reject(argv[0], "--pa", optarg);
            got_pa = 1;
            break;
        case OPT_MASK:
            if (parse_u64(optarg, &mask) < 0) return reject(argv[0], "--mask", optarg);
            got_mask = 1;
            break;
        case OPT_DO_SWIZZLE:
            if (parse_bit(optarg, &do_swizzle) < 0) return reject(argv[0], "--do-swizzle", optarg);
            break;
        case OPT_DO_BANKSWAP:
            if (parse_bit(optarg, &do_bankswap) < 0) return reject(argv[0], "--do-bankswap", optarg);
            break;
        case OPT_SAMPLES:
            if (parse_u64(optarg, &samples) < 0) return reject(argv[0], "--samples", optarg);
            break;
        case OPT_NO_RESTORE:
            restore = 0;
            break;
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
    if (!got_pa || !got_mask || do_swizzle < 0 || do_bankswap < 0) {
        fprintf(stderr,
                "%s: --pa, --mask, --do-swizzle, and --do-bankswap are all required\n",
                argv[0]);
        usage(stderr, argv[0]);
        return 1;
    }

    gettimeofday(&now, NULL);
    srand((unsigned)(now.tv_sec * 1000 + now.tv_usec / 1000));

    offline_secondary_cpus();
    reload_spaghettify_module();
    search_aliases(target, mask, do_swizzle, do_bankswap, restore, samples);
    return 0;
}
