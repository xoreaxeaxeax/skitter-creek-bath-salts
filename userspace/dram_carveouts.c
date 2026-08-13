/* Locate firmware-reserved DRAM carveouts: regions the platform fences
 * off from the OS by reserving DRAM coordinates and refusing to honor
 * accesses to them from anywhere but the firmware/SoC unit that owns
 * the region.  Resolves each region's base and size by reading the MSRs
 * the platform programs at boot.
 *
 * Regions:
 *   SMRAM (T-SEG)         SMM_ADDR / SMM_MASK MSRs.
 *   PSP private DRAM      TOP_MEM + 8 MiB, 8 MiB long  (Family 16h).
 *   CC6 stash             TOP_MEM + 0,     8 MiB long  (Family 16h).
 *
 * Family 16h fence layout: 16 MiB of DRAM sits at and above TOP_MEM
 * (MSR 0xC001001A) and is hidden from the OS.  The low 8 MiB of that
 * window is the CC6 save area; the high 8 MiB is the PSP's private
 * DRAM (where the fTPM TA, NV store, etc. live).  The split is not
 * advertised in any MSR; it's a Family 16h convention discovered by
 * dumping the region.  PSP/CC6 reporting is gated to Family 16h for
 * that reason.
 *
 * Usage: dram_carveouts [--region <name>]
 *
 *   --region <name>  one of: smram, psp, cc6
 *                    (omit: report every supported region)
 *
 * Output is comment-prefixed raw register values followed by shell-eval-able
 * KEY=VALUE assignments, e.g.:
 *
 *   # SMM_ADDR (MSR 0xC0010112) = 0x00000000ab000000
 *   # SMM_MASK (MSR 0xC0010113) = 0x000000fffff80003
 *   TSEG_BASE=0xab000000
 *   TSEG_SIZE=0x800000
 *   TSEG_VALID=1
 *   # TOP_MEM (MSR 0xC001001A) = 0x000000007f000000
 *   PSP_BASE=0x7f800000
 *   PSP_SIZE=0x800000
 *   # TOP_MEM (MSR 0xC001001A) = 0x000000007f000000
 *   CC6_BASE=0x7f000000
 *   CC6_SIZE=0x800000
 *
 * Read-only.  Requires the 'msr' kernel module; this tool will
 * `modprobe msr` if /dev/cpu/0/msr is missing.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <getopt.h>

#define MSR_SMM_ADDR  0xC0010112
#define MSR_SMM_MASK  0xC0010113
#define MSR_TOP_MEM   0xC001001A

/* PA field for SMM_ADDR / SMM_MASK: bits [51:17] */
#define PA_FIELD_MASK  0x000FFFFFFFFE0000ULL
#define TVALID_BIT     (1u << 1)

/* Family 16h fence layout (see header comment). */
#define FENCE_CC6_OFFSET  (0ULL)
#define FENCE_CC6_SIZE    (8ULL << 20)
#define FENCE_PSP_OFFSET  (8ULL << 20)
#define FENCE_PSP_SIZE    (8ULL << 20)

static int open_msr_dev(void)
{
    int fd = open("/dev/cpu/0/msr", O_RDONLY);
    if (fd < 0 && errno == ENOENT) {
        (void)system("modprobe msr 2>/dev/null");
        fd = open("/dev/cpu/0/msr", O_RDONLY);
    }
    if (fd < 0) {
        fprintf(stderr,
                "open /dev/cpu/0/msr: %s\n"
                "(needs root and the 'msr' kernel module loaded; "
                "try `sudo modprobe msr`)\n",
                strerror(errno));
    }
    return fd;
}

static int read_msr(int fd, uint32_t msr, uint64_t *out)
{
    if (pread(fd, out, sizeof(*out), msr) != sizeof(*out)) {
        fprintf(stderr, "pread MSR 0x%x: %s\n", msr, strerror(errno));
        return -1;
    }
    return 0;
}

static int report_smram(void)
{
    int fd;
    uint64_t smm_addr = 0, smm_mask = 0;
    uint64_t base, mask, size;
    int tvalid;

    fd = open_msr_dev();
    if (fd < 0) return -1;
    if (read_msr(fd, MSR_SMM_ADDR, &smm_addr) < 0) { close(fd); return -1; }
    if (read_msr(fd, MSR_SMM_MASK, &smm_mask) < 0) { close(fd); return -1; }
    close(fd);

    printf("# SMM_ADDR (MSR 0xC0010112) = 0x%016llx\n",
           (unsigned long long)smm_addr);
    printf("# SMM_MASK (MSR 0xC0010113) = 0x%016llx\n",
           (unsigned long long)smm_mask);

    base   = smm_addr & PA_FIELD_MASK;
    mask   = smm_mask & PA_FIELD_MASK;
    tvalid = (smm_mask & TVALID_BIT) != 0;

    if (!tvalid) {
        printf("# T-SEG disabled (TValid=0)\n");
        printf("TSEG_VALID=0\n");
        return 0;
    }
    if (mask == 0) {
        fprintf(stderr, "T-SEG: TValid=1 but TSegMask=0; refusing to report.\n");
        return -1;
    }
    /* TSegMask is a high-bit run; lowest set bit gives log2(region size). */
    size = 1ULL << __builtin_ctzll(mask);

    printf("TSEG_BASE=0x%llx\n", (unsigned long long)base);
    printf("TSEG_SIZE=0x%llx\n", (unsigned long long)size);
    printf("TSEG_VALID=1\n");
    return 0;
}

/* Returns 0 on AMD Family 16h, -1 otherwise (with a message to stderr).
 * The PSP/CC6 fence layout was characterized only on Family 16h; on other
 * families TOP_MEM is still meaningful but the offsets/sizes of what sits
 * above it are not. */
static int require_family16h(const char *region_name)
{
    FILE *f;
    char line[256];
    char vendor[64] = "";
    int family = -1;

    f = fopen("/proc/cpuinfo", "r");
    if (!f) {
        fprintf(stderr, "%s: /proc/cpuinfo: %s\n", region_name, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        if (vendor[0] == 0 && strncmp(line, "vendor_id", 9) == 0)
            sscanf(line, "vendor_id : %63s", vendor);
        else if (family < 0 && strncmp(line, "cpu family", 10) == 0)
            sscanf(line, "cpu family : %d", &family);
        if (vendor[0] && family >= 0) break;
    }
    fclose(f);

    if (vendor[0] == 0 || family < 0) {
        fprintf(stderr, "%s: could not parse vendor / family from /proc/cpuinfo\n",
                region_name);
        return -1;
    }
    if (strcmp(vendor, "AuthenticAMD") != 0 || family != 0x16) {
        fprintf(stderr,
                "%s: fence layout (CC6 at TOM+0, PSP at TOM+8M, 8M each) is\n"
                "        AMD Family 16h-specific; this CPU is %s family 0x%02x.\n",
                region_name, vendor, family);
        return -1;
    }
    return 0;
}

static int report_fence_region(const char *region_name, const char *key_prefix,
                               uint64_t offset, uint64_t size)
{
    int fd;
    uint64_t tom = 0, base;

    if (require_family16h(region_name) < 0) return -1;

    fd = open_msr_dev();
    if (fd < 0) return -1;
    if (read_msr(fd, MSR_TOP_MEM, &tom) < 0) { close(fd); return -1; }
    close(fd);

    printf("# TOP_MEM (MSR 0xC001001A) = 0x%016llx\n", (unsigned long long)tom);
    base = tom + offset;
    printf("%s_BASE=0x%llx\n", key_prefix, (unsigned long long)base);
    printf("%s_SIZE=0x%llx\n", key_prefix, (unsigned long long)size);
    return 0;
}

static int report_psp(void)
{
    return report_fence_region("PSP private DRAM", "PSP",
                               FENCE_PSP_OFFSET, FENCE_PSP_SIZE);
}

static int report_cc6(void)
{
    return report_fence_region("CC6 stash", "CC6",
                               FENCE_CC6_OFFSET, FENCE_CC6_SIZE);
}

enum {
    OPT_REGION = 256,
};

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
        "usage: %s [--region <name>]\n"
        "\n"
        "Locate firmware-reserved DRAM carveouts and print their base/size as\n"
        "shell-eval-able KEY=VALUE assignments.  Read-only.\n"
        "\n"
        "  --region <name>  one of: smram, psp, cc6\n"
        "                   (omit: report every supported region)\n"
        "                   psp/cc6 are AMD Family 16h-specific.\n"
        "  -h, --help       show this help and exit\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *region = NULL;
    int opt;
    static const struct option long_opts[] = {
        {"region", required_argument, 0, OPT_REGION},
        {"help",   no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'h':
            usage(stdout, argv[0]);
            return 0;
        case OPT_REGION:
            region = optarg;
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

    if (region == NULL) {
        int rc = 0;
        if (report_smram() < 0) rc = 1;
        if (report_psp()   < 0) rc = 1;
        if (report_cc6()   < 0) rc = 1;
        return rc;
    }
    if (!strcmp(region, "smram")) return report_smram() < 0 ? 1 : 0;
    if (!strcmp(region, "psp"))   return report_psp()   < 0 ? 1 : 0;
    if (!strcmp(region, "cc6"))   return report_cc6()   < 0 ? 1 : 0;

    fprintf(stderr, "unknown region: %s\n", region);
    usage(stderr, argv[0]);
    return 1;
}
