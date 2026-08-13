/* Bulk-write a protected DRAM range through one or more precomputed alias maps.
 *
 * Usage: dram_poke [opts] --protected-pa <pa> --length <n> --map <file> [--map <file>]... < in.bin
 *
 *   -s, --protected-pa <pa>  starting physical address in the normal
 *                 (protected) view (hex with 0x, or decimal)
 *   -l, --length <n>  number of bytes to write; must be a multiple of 4
 *   --map <file>  an alias map (analysis/unspaghettify.py --save-map).  Repeat
 *                 --map to union coverage: each dword uses the first-listed map
 *                 that reaches it — a single run can union coverage across
 *                 (swizzle, bankswap) combinations that each leave different
 *                 addresses unreachable.
 *   stdin         exactly <length> bytes of payload to write
 *
 * Output: status/warnings to stderr only.
 *
 * The mirror of dram_dump, but with much sharper teeth: a toggled WRITE to
 * the wrong alias address lands at an unknown DRAM cell and corrupts
 * whatever lives there.  A toggled READ (what dram_dump does) just returns
 * garbage, no collateral damage.  Therefore:
 *
 *   - Calibration is mandatory by default.  --dangerously-skip-calibration
 *     bypasses it; the name is intentionally ugly because that's how serious
 *     the bypass is.
 *
 *   - Unreachable dwords are skipped, not stuffed.  dram_dump's "fill with
 *     0xff" trick keeps output offsets aligned with the requested range;
 *     for writes, "I don't know where this byte would land, so I'll write
 *     it somewhere" is precisely the failure we're protecting against.
 *     Default: skip with a stderr warning.  --strict-holes aborts the run
 *     on the first unreachable dword instead.
 *
 *   - An alias that lands back inside the fenced window (by default the
 *     target range, widened by --fenced-range) reaches no real cell: the
 *     toggled write is issued to a fenced address and dropped, so the
 *     payload never reaches the intended cell.  Such a dword is treated like
 *     any other unreachable hole — skipped by default, or aborted under
 *     --strict-holes.  --allow-fenced-alias issues the write anyway, but it
 *     is almost certainly a no-op, and the read-back verify will flag it as a
 *     failure unless --no-verify is also given.
 *
 *   - Every dword we write is immediately read back through the same alias
 *     and verified to match what we wrote (--no-verify to skip).  Two
 *     ioctls per dword instead of one, but a verify failure is the
 *     earliest indication that a bytes-actually-landing-where-we-think
 *     invariant has broken.
 *
 *   - The full payload is read from stdin before any writes start.  A
 *     truncated input never produces a partial dump.
 *
 * z3 is not on the write path.  Map machinery (parsing, GF(2) inverse,
 * calibration) is shared with dram_dump via alias_map.h.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <getopt.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include "alias_map.h"
#include "cpu_offline.h"
#include "module_load.h"
#include "args.h"

#define MAX_MAPS  16

enum {
    OPT_DANGEROUSLY_SKIP_CALIBRATION = 256,
    OPT_CALIBRATE_PA,
    OPT_STRICT_HOLES,
    OPT_NO_VERIFY,
    OPT_MAP,
    OPT_IGNORE_FW_MISMATCH,
    OPT_FENCED_RANGE,
    OPT_ALLOW_FENCED_ALIAS,
};

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
        "usage: %s [--dangerously-skip-calibration] [--calibrate-pa <pa>]\n"
        "               [--strict-holes] [--no-verify]\n"
        "               --protected-pa <pa> --length <n> --map <file> [--map <file>]... < in.bin\n"
        "\n"
        "  -s, --protected-pa <pa>\n"
        "                         starting physical address in the normal view\n"
        "  -l, --length <n>       number of bytes to write (multiple of 4)\n"
        "  --map <file>           alias map to write through; repeat to union maps\n"
        "  --dangerously-skip-calibration\n"
        "                         bypass the live-map sanity check before writing.\n"
        "                         A wrong map = writes to unknown DRAM cells.\n"
        "  --calibrate-pa <addr>  normal-mode PA used for calibration (briefly\n"
        "                         written, then restored).  If omitted, dram_poke\n"
        "                         asks the kernel module for its scratch region\n"
        "                         and auto-picks a safe PA within it.\n"
        "  --strict-holes         abort on the first unreachable dword instead\n"
        "                         of skipping it.\n"
        "  --no-verify            skip the read-after-write verification of each\n"
        "                         dword (one ioctl per dword instead of two).\n"
        "  --ignore-fw-mismatch   load maps even if their fw_* fingerprint\n"
        "                         disagrees with the live D18F2x* registers.\n"
        "                         For research only — every write will silently\n"
        "                         corrupt unknown DRAM cells if the fingerprint\n"
        "                         is wrong (verify will catch many cases).\n"
        "  --fenced-range <lo>,<hi>\n"
        "                         treat an alias landing in [lo,hi) as not\n"
        "                         reaching its target, in addition to the target\n"
        "                         range itself.  Use when the protected carveout\n"
        "                         is larger than the bytes you are writing.\n"
        "                         hex (0x..) or decimal.\n"
        "  --allow-fenced-alias   write through a fenced alias anyway instead of\n"
        "                         skipping it.  Almost certainly a no-op (the\n"
        "                         fence drops the write), and read-back verify\n"
        "                         will then fail — so this is only useful with\n"
        "                         --no-verify, and only for research.  A\n"
        "                         non-fenced alias is still preferred when one\n"
        "                         exists.\n"
        "  -h, --help             show this help and exit\n"
        "\n"
        "  Pass --map multiple times to union their coverage: each dword is\n"
        "  written via the first-listed map that reaches it through an alias\n"
        "  OUTSIDE the fenced window.  An alias that lands back inside the\n"
        "  fenced window has its toggled write dropped at the fence, so by\n"
        "  default that dword is skipped like any other unreachable hole.  All\n"
        "  maps must describe the same hardware (same bit width, same MMIO\n"
        "  hole).  Exactly <length> bytes of payload are read from stdin.\n",
        prog);
}

int main(int argc, char **argv)
{
    struct alias_map maps[MAX_MAPS];
    const char *map_paths[MAX_MAPS] = {0};
    int n_maps = 0;
    uint64_t per_map_count[MAX_MAPS] = {0};
    uint64_t pa_start = 0, length = 0, pa, end;
    int pa_set = 0, length_set = 0;
    int handle;
    dram_req_t req;
    uint64_t holes = 0, written = 0;
    uint64_t fenced_skipped = 0, fenced_used = 0;
    int do_calibrate = 1;
    int ignore_fw_mismatch = 0;
    int allow_fenced = 0;
    int fenced_range_set = 0;
    uint64_t fenced_lo = 0, fenced_hi = 0;
    struct fence_window fence;
    uint64_t calibrate_pa = 0;
    int calibrate_pa_set = 0;
    int strict_holes = 0;
    int do_verify = 1;
    int opt, m;
    struct timeval now;
    struct fw_state fw;
    uint8_t *payload = NULL;
    size_t off;
    static const struct option long_opts[] = {
        {"protected-pa",                 required_argument, 0, 's'},
        {"length",                       required_argument, 0, 'l'},
        {"map",                          required_argument, 0, OPT_MAP},
        {"dangerously-skip-calibration", no_argument,       0, OPT_DANGEROUSLY_SKIP_CALIBRATION},
        {"calibrate-pa",                 required_argument, 0, OPT_CALIBRATE_PA},
        {"strict-holes",                 no_argument,       0, OPT_STRICT_HOLES},
        {"no-verify",                    no_argument,       0, OPT_NO_VERIFY},
        {"ignore-fw-mismatch",           no_argument,       0, OPT_IGNORE_FW_MISMATCH},
        {"fenced-range",                 required_argument, 0, OPT_FENCED_RANGE},
        {"allow-fenced-alias",           no_argument,       0, OPT_ALLOW_FENCED_ALIAS},
        {"help",                         no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    while ((opt = getopt_long(argc, argv, "hs:l:", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'h':
            usage(stdout, argv[0]);
            return 0;
        case 's':
            if (parse_u64(optarg, &pa_start) < 0) {
                fprintf(stderr, "%s: bad --protected-pa: %s\n", argv[0], optarg);
                return 1;
            }
            pa_set = 1;
            break;
        case 'l':
            if (parse_u64(optarg, &length) < 0) {
                fprintf(stderr, "%s: bad --length: %s\n", argv[0], optarg);
                return 1;
            }
            length_set = 1;
            break;
        case OPT_MAP:
            if (n_maps >= MAX_MAPS) {
                fprintf(stderr, "%s: too many --map files (max %d)\n", argv[0], MAX_MAPS);
                return 1;
            }
            map_paths[n_maps++] = optarg;
            break;
        case OPT_DANGEROUSLY_SKIP_CALIBRATION:
            do_calibrate = 0;
            break;
        case OPT_CALIBRATE_PA:
            if (parse_u64(optarg, &calibrate_pa) < 0) {
                fprintf(stderr, "%s: bad --calibrate-pa: %s\n", argv[0], optarg);
                return 1;
            }
            calibrate_pa_set = 1;
            break;
        case OPT_STRICT_HOLES:
            strict_holes = 1;
            break;
        case OPT_NO_VERIFY:
            do_verify = 0;
            break;
        case OPT_IGNORE_FW_MISMATCH:
            ignore_fw_mismatch = 1;
            break;
        case OPT_FENCED_RANGE: {
            const char *comma = strchr(optarg, ',');
            char lobuf[64];
            size_t lolen;
            if (!comma) {
                fprintf(stderr, "%s: --fenced-range wants <lo>,<hi>: %s\n",
                        argv[0], optarg);
                return 1;
            }
            lolen = (size_t)(comma - optarg);
            if (lolen == 0 || lolen >= sizeof(lobuf)) {
                fprintf(stderr, "%s: bad --fenced-range <lo>: %s\n", argv[0], optarg);
                return 1;
            }
            memcpy(lobuf, optarg, lolen);
            lobuf[lolen] = '\0';
            if (parse_u64(lobuf, &fenced_lo) < 0 || parse_u64(comma + 1, &fenced_hi) < 0) {
                fprintf(stderr, "%s: bad --fenced-range value: %s\n", argv[0], optarg);
                return 1;
            }
            if (fenced_lo >= fenced_hi) {
                fprintf(stderr, "%s: --fenced-range lo (0x%llx) must be < hi (0x%llx)\n",
                        argv[0], (unsigned long long)fenced_lo,
                        (unsigned long long)fenced_hi);
                return 1;
            }
            fenced_range_set = 1;
            break;
        }
        case OPT_ALLOW_FENCED_ALIAS:
            allow_fenced = 1;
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
    if (!pa_set || !length_set || n_maps < 1) {
        fprintf(stderr,
                "%s: --protected-pa, --length, and at least one --map are required\n",
                argv[0]);
        usage(stderr, argv[0]);
        return 1;
    }

    gettimeofday(&now, NULL);
    srand((unsigned int)(now.tv_sec * 1000 + now.tv_usec / 1000) ^ (unsigned int)getpid());

    if (pa_start & (DWORD - 1)) {
        fprintf(stderr, "protected_pa 0x%llx must be 4-byte aligned\n",
                (unsigned long long)pa_start);
        return 1;
    }
    if (length & (DWORD - 1)) {
        fprintf(stderr, "length %llu must be a multiple of 4\n",
                (unsigned long long)length);
        return 1;
    }
    if (length == 0) return 0;

    /* Pull the entire payload from stdin before we touch hardware.  A
     * truncated input never produces a partial write. */
    payload = malloc((size_t)length);
    if (!payload) {
        fprintf(stderr, "malloc(%llu) failed\n", (unsigned long long)length);
        return 1;
    }
    {
        size_t got = fread(payload, 1, (size_t)length, stdin);
        if (got != (size_t)length) {
            fprintf(stderr,
                    "short read: stdin had %llu bytes, need %llu (no writes "
                    "performed)\n",
                    (unsigned long long)got, (unsigned long long)length);
            free(payload);
            return 1;
        }
        /* Reject extra bytes too — explicit length means exact length. */
        {
            int c = fgetc(stdin);
            if (c != EOF) {
                fprintf(stderr,
                        "stdin has more than %llu bytes; refusing to truncate "
                        "(no writes performed)\n",
                        (unsigned long long)length);
                free(payload);
                return 1;
            }
        }
    }

    for (m = 0; m < n_maps; m++) {
        if (load_map(map_paths[m], &maps[m]) < 0) {
            free(payload);
            return 1;
        }
        fprintf(stderr,
                "loaded map[%d] (%s): bits=%d fw=(s%d,b%d) at=(s%d,b%d) "
                "mmio_hole=[0x%llx,0x%llx)\n",
                m, map_paths[m], maps[m].bits,
                maps[m].fw_swizzle, maps[m].fw_bankswap,
                maps[m].at_swizzle, maps[m].at_bankswap,
                (unsigned long long)maps[m].mmio_hole_start,
                (unsigned long long)(maps[m].mmio_hole_start + maps[m].mmio_hole_size));
        if (m > 0 && !maps_compatible(&maps[0], &maps[m],
                                      map_paths[0], map_paths[m])) {
            free(payload);
            return 1;
        }
    }

    offline_secondary_cpus();
    reload_spaghettify_module();

    handle = open("/dev/spaghettify", O_RDWR);
    if (handle < 0) {
        perror("/dev/spaghettify");
        free(payload);
        return 1;
    }

    if (read_fw_state(handle, &fw) < 0) {
        close(handle);
        free(payload);
        return 1;
    }
    fprintf(stderr,
            "live fw: D18F2x94[22]=%d D18F2xA8[20]=%d D18F2x80=0x%08x\n",
            fw.swizzle, fw.bankswap, fw.bank_addr_map);
    for (m = 0; m < n_maps; m++) {
        if (!map_matches_fw(&maps[m], &fw, map_paths[m])) {
            if (!ignore_fw_mismatch) {
                fprintf(stderr,
                        "aborting: map[%d] (%s) fingerprint disagrees with "
                        "live hardware (pass --ignore-fw-mismatch to override)\n",
                        m, map_paths[m]);
                close(handle);
                free(payload);
                return 1;
            }
            fprintf(stderr,
                    "warning: continuing past fw mismatch on map[%d] (%s) "
                    "due to --ignore-fw-mismatch\n",
                    m, map_paths[m]);
        }
    }

    if (do_calibrate) {
        for (m = 0; m < n_maps; m++) {
            if (n_maps > 1)
                fprintf(stderr, "calibrate: map[%d] (%s)\n", m, map_paths[m]);
            if (run_calibration(handle, &maps[m], &fw,
                                calibrate_pa, calibrate_pa_set) < 0) {
                fprintf(stderr,
                        "aborting before write: calibration failed on map[%d] (%s)\n",
                        m, map_paths[m]);
                close(handle);
                free(payload);
                return 1;
            }
        }
    } else {
        fprintf(stderr,
                "calibrate: SKIPPED (--dangerously-skip-calibration).  A wrong\n"
                "           map will now corrupt unknown DRAM cells; this is on you.\n");
    }

    end = pa_start + length;
    fence.lo = pa_start;
    fence.hi = end;
    fence.extra_set = fenced_range_set;
    fence.extra_lo  = fenced_lo;
    fence.extra_hi  = fenced_hi;

    if (allow_fenced) {
        fprintf(stderr,
                "fence: --allow-fenced-alias set; fenced aliases are written "
                "anyway (likely dropped by the fence — verify will flag them "
                "unless --no-verify; a non-fenced alias is still preferred)\n");
    } else {
        fprintf(stderr,
                "fence: skipping dwords whose only alias lands in the target "
                "range [0x%llx,0x%llx)",
                (unsigned long long)pa_start, (unsigned long long)end);
        if (fenced_range_set)
            fprintf(stderr, " or in --fenced-range [0x%llx,0x%llx)",
                    (unsigned long long)fenced_lo, (unsigned long long)fenced_hi);
        fprintf(stderr, "\n");
    }

    off = 0;
    for (pa = pa_start; pa < end; pa += DWORD, off += DWORD) {
        uint32_t value;
        uint64_t alias_pa = 0;
        int chosen = -1, used_fenced = 0;
        enum reach_status st = pick_map_fenced(maps, n_maps, pa, &fence,
                                               &chosen, &alias_pa);

        memcpy(&value, payload + off, sizeof(value));

        if (st == REACH_FENCED && allow_fenced)
            used_fenced = 1;

        if (st == REACH_NONE || (st == REACH_FENCED && !allow_fenced)) {
            /* A fenced-only target reaches no real cell for writing — the
             * toggled write would be dropped at the fence — so it is treated
             * like an unreachable one: skip it (or abort under --strict-holes). */
            int fenced = (st == REACH_FENCED);
            if (fenced) fenced_skipped++; else holes++;
            if (strict_holes) {
                if (fenced)
                    fprintf(stderr,
                            "dram_poke: pa 0x%llx reachable only via fenced alias "
                            "0x%llx (input offset 0x%llx); aborting (--strict-holes); "
                            "%llu dwords written before this — pass "
                            "--allow-fenced-alias to attempt it instead\n",
                            (unsigned long long)pa, (unsigned long long)alias_pa,
                            (unsigned long long)off, (unsigned long long)written);
                else
                    fprintf(stderr,
                            "dram_poke: unreachable pa 0x%llx (input offset 0x%llx); "
                            "aborting (--strict-holes); %llu dwords written before this\n",
                            (unsigned long long)pa, (unsigned long long)off,
                            (unsigned long long)written);
                close(handle);
                free(payload);
                return 1;
            }
            if (fenced) {
                if (fenced_skipped <= 8 ||
                    (fenced_skipped & (fenced_skipped - 1)) == 0)
                    fprintf(stderr,
                            "warning: skipping pa 0x%llx — reachable only via fenced "
                            "alias 0x%llx (map[%d]); 4 bytes from input offset 0x%llx "
                            "discarded (#%llu) — pass --allow-fenced-alias to write "
                            "it anyway\n",
                            (unsigned long long)pa, (unsigned long long)alias_pa,
                            chosen, (unsigned long long)off,
                            (unsigned long long)fenced_skipped);
            } else {
                if (holes <= 8 || (holes & (holes - 1)) == 0)
                    fprintf(stderr,
                            "warning: skipping unreachable pa 0x%llx (hole #%llu, "
                            "4 bytes from input offset 0x%llx discarded)\n",
                            (unsigned long long)pa, (unsigned long long)holes,
                            (unsigned long long)off);
            }
            continue;
        }

        if (used_fenced) {
            fenced_used++;
            if (fenced_used <= 8 || (fenced_used & (fenced_used - 1)) == 0)
                fprintf(stderr,
                        "warning: pa 0x%llx reachable only via fenced alias 0x%llx "
                        "(map[%d]); writing anyway (--allow-fenced-alias, #%llu) — "
                        "the fence most likely drops it%s\n",
                        (unsigned long long)pa, (unsigned long long)alias_pa,
                        chosen, (unsigned long long)fenced_used,
                        do_verify ? " and the read-back verify will then fail" : "");
        }

        /* WRITE the value through the alias with the chosen map's flip. */
        memset(&req, 0, sizeof(req));
        req.pa          = alias_pa;
        req.rw          = DRAM_RW_WRITE;
        req.value       = value;
        fill_req_toggles(&req, &maps[chosen], &fw);
        if (ioctl(handle, DRAM_RW, &req) < 0) {
            fprintf(stderr,
                    "ioctl DRAM_RW (WRITE) failed at pa 0x%llx (alias 0x%llx, map[%d]): %s\n",
                    (unsigned long long)pa, (unsigned long long)alias_pa, chosen,
                    strerror(errno));
            close(handle);
            free(payload);
            return 1;
        }
        if (req.failed) {
            fprintf(stderr,
                    "driver failed to map alias 0x%llx for pa 0x%llx (write, map[%d])\n",
                    (unsigned long long)alias_pa, (unsigned long long)pa, chosen);
            close(handle);
            free(payload);
            return 1;
        }

        if (do_verify) {
            /* Read it back through the same alias and confirm.  Catches
             * transient MC reconfiguration glitches and any case where
             * the alias is not behaving as the map predicts. */
            memset(&req, 0, sizeof(req));
            req.pa          = alias_pa;
            req.rw          = DRAM_RW_READ;
            fill_req_toggles(&req, &maps[chosen], &fw);
            if (ioctl(handle, DRAM_RW, &req) < 0) {
                fprintf(stderr,
                        "ioctl DRAM_RW (verify READ) failed at pa 0x%llx "
                        "(alias 0x%llx, map[%d]): %s\n",
                        (unsigned long long)pa, (unsigned long long)alias_pa,
                        chosen, strerror(errno));
                close(handle);
                free(payload);
                return 1;
            }
            if (req.failed) {
                fprintf(stderr,
                        "driver failed to map alias 0x%llx for pa 0x%llx "
                        "(verify, map[%d])\n",
                        (unsigned long long)alias_pa, (unsigned long long)pa, chosen);
                close(handle);
                free(payload);
                return 1;
            }
            if (req.value != value) {
                fprintf(stderr,
                        "VERIFY FAILED at pa 0x%llx (alias 0x%llx, map[%d]): "
                        "wrote 0x%08x, read 0x%08x.  %llu dwords already written; "
                        "subsequent writes aborted.\n",
                        (unsigned long long)pa, (unsigned long long)alias_pa,
                        chosen, value, req.value, (unsigned long long)written);
                close(handle);
                free(payload);
                return 1;
            }
        }
        per_map_count[chosen]++;
        written++;
    }

    close(handle);
    free(payload);

    {
        uint64_t skipped = holes + fenced_skipped;

        if (n_maps == 1) {
            if (skipped)
                fprintf(stderr,
                        "done: %llu dwords written, %llu skipped out of %llu total\n",
                        (unsigned long long)written, (unsigned long long)skipped,
                        (unsigned long long)(length / DWORD));
            else
                fprintf(stderr, "done: %llu dwords written%s\n",
                        (unsigned long long)written,
                        do_verify ? " (each verified)" : " (unverified, --no-verify)");
        } else {
            fprintf(stderr, "done%s:\n",
                    do_verify ? " (each write verified)" : " (unverified, --no-verify)");
            for (m = 0; m < n_maps; m++)
                fprintf(stderr, "  %llu dwords via map[%d] (%s)\n",
                        (unsigned long long)per_map_count[m], m, map_paths[m]);
            if (skipped)
                fprintf(stderr, "  %llu skipped\n", (unsigned long long)skipped);
        }

        if (fenced_skipped)
            fprintf(stderr,
                    "note: %llu of the skipped dwords were reachable only through a "
                    "fenced alias (no write issued); pass --allow-fenced-alias to "
                    "attempt them\n",
                    (unsigned long long)fenced_skipped);
        if (fenced_used)
            fprintf(stderr,
                    "note: %llu dwords were written through a fenced alias "
                    "(--allow-fenced-alias); the fence most likely dropped them, so "
                    "those cells were probably not modified\n",
                    (unsigned long long)fenced_used);
    }
    return 0;
}
