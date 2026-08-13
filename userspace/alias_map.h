/* Shared map-loading, GF(2) inverse, and live-map calibration for the tools
 * that drive protected-memory access through a precomputed alias map
 * (dram_dump for bulk read, dram_poke for bulk write).
 *
 * Header-only following the cpu_offline.h / module_load.h pattern: each
 * tool gets its own translation-unit copy.  The shared code is large enough
 * (~250 lines) that duplicating it across the .c files would be a real
 * maintenance hazard — load_map's text format, the pseudo-inverse via
 * Gauss-Jordan, the four-ioctl calibration sequence, and the safe-PA scan
 * over the kernel's scratch region all need to stay in lockstep between
 * tools.
 *
 * z3 is not invoked here.  The expensive solve happens once offline in
 * analysis/unspaghettify.py; everything in this header is linear algebra
 * over GF(2). */
#ifndef ALIAS_MAP_H
#define ALIAS_MAP_H

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/ioctl.h>
#include "../kernel/spaghettify.h"

#define MAX_BITS  64
#define FOUR_GB   (1ULL << 32)
#define DWORD     4u

#define MAP_VERSION 2

/* Live MC fingerprint at the time a tool runs.  Used to (a) verify a loaded
 * map was solved against this exact platform state, and (b) compute the
 * XOR-flip arguments to the kernel's DRAM_RW ioctl from each map's recorded
 * at-collection state. */
struct fw_state {
    int      swizzle;          /* D18F2x94[22] BankSwizzleMode current value     */
    int      bankswap;         /* D18F2xA8[20] BankSwap current value            */
    uint32_t bank_addr_map;    /* D18F2x80 full word — DIMM-training fingerprint */
};

struct alias_map {
    int      bits;
    /* Platform fingerprint the map was solved against. fw_* are the BIOS-
     * default register values that were live during the gather run; tools
     * refuse to apply the map if the live machine disagrees. */
    int      fw_swizzle;
    int      fw_bankswap;
    int      has_fw_bank_addr_map;  /* 0 if absent from the header (migrated)   */
    uint32_t fw_bank_addr_map;
    /* MC state during alias collection: the absolute D18F2x94[22] /
     * D18F2xA8[20] values that were in effect for the bridge-mode access
     * that produced this map's pairs.  The runtime flip arg is at XOR fw. */
    int      at_swizzle;
    int      at_bankswap;
    uint64_t mmio_hole_start;
    uint64_t mmio_hole_size;
    uint64_t forward[MAX_BITS];   /* spa[i] = parity(pa & forward[i])             */
    uint64_t inverse[MAX_BITS];   /* pa[i]  = parity(spa & inverse[i])            */
};

/* Compute the XOR-flip args the kernel's DRAM_RW ioctl expects to drive the
 * MC from the live fw state to this map's at state.  All four assignments
 * happen in one place so callers can't accidentally pass map->at_swizzle
 * straight through (the v1-era bug). */
static inline void fill_req_toggles(dram_req_t *req,
                                    const struct alias_map *map,
                                    const struct fw_state *fw)
{
    req->do_swizzle  = map->at_swizzle  ^ fw->swizzle;
    req->do_bankswap = map->at_bankswap ^ fw->bankswap;
}

/* Snapshot the live DCT/MCT bits that the map should match.  Returns 0 on
 * success, -1 on ioctl failure (with stderr). */
static int read_fw_state(int handle, struct fw_state *fw)
{
    dram_state_t st;
    memset(&st, 0, sizeof(st));
    if (ioctl(handle, DRAM_STATE, &st) < 0) {
        perror("ioctl DRAM_STATE");
        return -1;
    }
    if (st.failed) {
        fprintf(stderr, "DRAM_STATE: driver failed to map northbridge config\n");
        return -1;
    }
    fw->swizzle       = (int)((st.dram_cfg_high  >> 22) & 1u);
    fw->bankswap      = (int)((st.dram_ctrl_misc >> 20) & 1u);
    fw->bank_addr_map = st.dram_bank_addr_map;
    return 0;
}

/* Verify a map's recorded fw_* fingerprint matches the live hardware. Returns
 * 1 on match, 0 on mismatch (with stderr explaining which field is off).
 * Missing fw_bank_addr_map (e.g. migrated v1 maps) emits a single-line
 * warning and is accepted — older artifacts don't carry the fingerprint. */
static int map_matches_fw(const struct alias_map *map,
                          const struct fw_state *fw,
                          const char *path)
{
    int ok = 1;
    if (map->fw_swizzle != fw->swizzle) {
        fprintf(stderr,
                "%s: fw_swizzle=%d but live D18F2x94[22]=%d; map was solved "
                "for a different BIOS-default state\n",
                path, map->fw_swizzle, fw->swizzle);
        ok = 0;
    }
    if (map->fw_bankswap != fw->bankswap) {
        fprintf(stderr,
                "%s: fw_bankswap=%d but live D18F2xA8[20]=%d; map was solved "
                "for a different BIOS-default state\n",
                path, map->fw_bankswap, fw->bankswap);
        ok = 0;
    }
    if (map->has_fw_bank_addr_map) {
        if (map->fw_bank_addr_map != fw->bank_addr_map) {
            fprintf(stderr,
                    "%s: fw_bank_addr_map=0x%08x but live D18F2x80=0x%08x; "
                    "DIMM training has changed since this map was solved\n",
                    path, map->fw_bank_addr_map, fw->bank_addr_map);
            ok = 0;
        }
    } else {
        fprintf(stderr,
                "%s: no fw_bank_addr_map fingerprint in map (migrated v1?); "
                "skipping DIMM-training check\n",
                path);
    }
    return ok;
}

static int parity64(uint64_t x)
{
    return __builtin_popcountll(x) & 1;
}

static uint64_t apply_xor_map(const uint64_t *map, int bits, uint64_t addr)
{
    uint64_t r = 0;
    int i;
    for (i = 0; i < bits; i++) {
        if (parity64(addr & map[i]))
            r |= 1ULL << i;
    }
    return r;
}

/* GF(2) Gauss-Jordan: invert the forward map in place, leaving the inverse
 * in map->inverse.  Mirrors invert_xor_map() in analysis/unspaghettify.py:
 * unrecoverable PA bits get a zeroed inverse row, so the inverse is a
 * pseudo-inverse and may not roundtrip — callers verify by forward-applying. */
static void compute_inverse(struct alias_map *map)
{
    uint64_t L[MAX_BITS], R[MAX_BITS];
    int bits = map->bits;
    int col, row, piv;

    for (row = 0; row < bits; row++) {
        L[row] = map->forward[row];
        R[row] = 1ULL << row;
    }

    for (col = 0; col < bits; col++) {
        piv = -1;
        for (row = col; row < bits; row++) {
            if (L[row] & (1ULL << col)) { piv = row; break; }
        }
        if (piv < 0)
            continue;   /* pa[col] unrecoverable; row left as identity, zeroed below */
        if (piv != col) {
            uint64_t t = L[col]; L[col] = L[piv]; L[piv] = t;
                     t = R[col]; R[col] = R[piv]; R[piv] = t;
        }
        for (row = 0; row < bits; row++) {
            if (row != col && (L[row] & (1ULL << col))) {
                L[row] ^= L[col];
                R[row] ^= R[col];
            }
        }
    }

    for (row = 0; row < bits; row++) {
        if (L[row] == 0)
            R[row] = 0;
        map->inverse[row] = R[row];
    }
}

static int load_map(const char *path, struct alias_map *map)
{
    FILE *f;
    char line[1024];
    int version = 0;
    int got_bits = 0, got_fw_swizzle = 0, got_fw_bankswap = 0;
    int got_at_swizzle = 0, got_at_bankswap = 0, got_hole = 0;
    int filled[MAX_BITS] = {0};
    unsigned x;
    int j;

    f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        return -1;
    }

    memset(map, 0, sizeof(*map));
    map->mmio_hole_start = FOUR_GB;

    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0') continue;

        if (sscanf(p, "version %d", &version) == 1)         continue;
        if (sscanf(p, "bits %d", &map->bits) == 1)          { got_bits = 1; continue; }
        if (sscanf(p, "fw_swizzle %d",  &map->fw_swizzle)  == 1) { got_fw_swizzle  = 1; continue; }
        if (sscanf(p, "fw_bankswap %d", &map->fw_bankswap) == 1) { got_fw_bankswap = 1; continue; }
        if (sscanf(p, "fw_bank_addr_map 0x%x", &x) == 1) {
            map->fw_bank_addr_map = (uint32_t)x;
            map->has_fw_bank_addr_map = 1;
            continue;
        }
        if (sscanf(p, "at_swizzle %d",  &map->at_swizzle)  == 1) { got_at_swizzle  = 1; continue; }
        if (sscanf(p, "at_bankswap %d", &map->at_bankswap) == 1) { got_at_bankswap = 1; continue; }
        if (sscanf(p, "mmio_hole_start 0x%llx", (unsigned long long *)&map->mmio_hole_start) == 1) {
            got_hole = 1; continue;
        }
        if (strncmp(p, "solution ", 9) == 0) {
            char *q = p + 9;
            int idx;
            uint64_t mask = 0;
            int b;
            if (sscanf(q, "%d", &idx) != 1 || idx < 0 || idx >= MAX_BITS) {
                fprintf(stderr, "%s: malformed solution line: %s", path, line);
                fclose(f);
                return -1;
            }
            while (*q && *q != ' ') q++;          /* skip the index token */
            while (*q == ' ') q++;
            while (sscanf(q, "%d", &b) == 1) {
                if (b < 0 || b >= MAX_BITS) {
                    fprintf(stderr, "%s: solution bit %d out of range\n", path, b);
                    fclose(f);
                    return -1;
                }
                mask |= 1ULL << b;
                while (*q == '-' || (*q >= '0' && *q <= '9')) q++;
                while (*q == ' ') q++;
            }
            map->forward[idx] = mask;
            filled[idx] = 1;
            continue;
        }
        fprintf(stderr, "%s: unrecognized line: %s", path, line);
    }
    fclose(f);

    if (version == 1) {
        fprintf(stderr,
                "%s: this is a v1 map; the do_swizzle/do_bankswap fields are\n"
                "  ambiguous about whether the map describes the BIOS default or a\n"
                "  flipped state.  Run scripts/migrate_v1_to_v2.py to convert it\n"
                "  to v%d (capturing both fw_* and at_* explicitly).\n",
                path, MAP_VERSION);
        return -1;
    }
    if (version != MAP_VERSION) {
        fprintf(stderr, "%s: unsupported version %d (expected %d)\n",
                path, version, MAP_VERSION);
        return -1;
    }
    if (!got_bits || !got_fw_swizzle || !got_fw_bankswap
            || !got_at_swizzle || !got_at_bankswap || !got_hole) {
        fprintf(stderr,
                "%s: missing required header field (need bits, fw_swizzle, "
                "fw_bankswap, at_swizzle, at_bankswap, mmio_hole_start)\n",
                path);
        return -1;
    }
    if (map->bits <= 0 || map->bits > MAX_BITS) {
        fprintf(stderr, "%s: bits=%d out of range\n", path, map->bits);
        return -1;
    }
    for (j = 0; j < map->bits; j++) {
        if (!filled[j]) {
            fprintf(stderr, "%s: missing solution for spa[%d]\n", path, j);
            return -1;
        }
    }
    map->mmio_hole_size = (map->mmio_hole_start < FOUR_GB)
                          ? (FOUR_GB - map->mmio_hole_start) : 0;

    compute_inverse(map);
    return 0;
}

/* MMIO hole correction: addresses at or above the hole start are shifted
 * down by the hole size to produce the contiguous DRAM address the memory
 * controller actually sees.  Mirrors adjust() in unspaghettify.py. */
static uint64_t adjust(const struct alias_map *map, uint64_t pa)
{
    if (map->mmio_hole_size && pa >= map->mmio_hole_start)
        return pa - map->mmio_hole_size;
    return pa;
}

static uint64_t unadjust(const struct alias_map *map, uint64_t adj)
{
    if (map->mmio_hole_size && adj >= map->mmio_hole_start)
        return adj + map->mmio_hole_size;
    return adj;
}

/* Compute the spaghettified-view alias for a normal-view protected PA.
 * Returns 0 with *out_alias_pa filled on success, -1 if the target is
 * unreachable (in the MMIO hole or rank-deficient). */
static int target_to_alias(const struct alias_map *map, uint64_t pa,
                           uint64_t *out_alias_pa)
{
    uint64_t adj_target, adj_alias;
    if (map->mmio_hole_size && pa >= map->mmio_hole_start && pa < FOUR_GB)
        return -1;
    adj_target = adjust(map, pa);
    adj_alias  = apply_xor_map(map->inverse, map->bits, adj_target);
    if (apply_xor_map(map->forward, map->bits, adj_alias) != adj_target)
        return -1;
    *out_alias_pa = unadjust(map, adj_alias);
    return 0;
}

/* Quiet predicate: is this PA usable as a calibration safe_pa?
 * Must be 4-byte aligned, in DRAM (not the MMIO hole), reachable under the
 * map, and not a fixed point of the spaghettification (fixed points would
 * make calibration pass even with a wrong map). */
static int pa_calibratable(const struct alias_map *map, uint64_t pa)
{
    uint64_t adj_safe, adj_alias;
    if (pa & (DWORD - 1)) return 0;
    if (map->mmio_hole_size && pa >= map->mmio_hole_start && pa < FOUR_GB) return 0;
    adj_safe  = adjust(map, pa);
    adj_alias = apply_xor_map(map->inverse, map->bits, adj_safe);
    if (apply_xor_map(map->forward, map->bits, adj_alias) != adj_safe) return 0;
    if (adj_alias == adj_safe) return 0;   /* fixed point — no toggle effect */
    return 1;
}

/* Scan a contiguous PA range for the first cell suitable as a calibration
 * safe_pa.  The kernel's scratch region is the intended caller. */
static int find_safe_pa_in_range(const struct alias_map *map,
                                 uint64_t base, uint64_t size,
                                 uint64_t *out_pa)
{
    uint64_t pa, end;
    if (size < DWORD) return -1;
    end = base + size;
    for (pa = base; pa + DWORD <= end; pa += DWORD) {
        if (pa_calibratable(map, pa)) {
            *out_pa = pa;
            return 0;
        }
    }
    return -1;
}

/* Verify the loaded map matches the live hardware.
 *
 *   safe_pa  is a normal-mode PA we briefly write to.  We plant a random
 *            magic there with a no-flip write (MC stays at the live fw
 *            state), then read the map-predicted alias with the flip args
 *            derived from (map->at XOR fw).  If the map is consistent with
 *            the live MC, the read returns the magic.  If not, the map is
 *            stale or describes a different platform state, and any
 *            subsequent dump/poke would silently land at the wrong cells.
 *
 * Round-trip direction: at-state READ + fw-state WRITE.  We intentionally
 * never write through the flipped MC during calibration — if the map is
 * wrong, a flipped write lands at an unknown cell and corrupts whatever's
 * there.  A flipped read just returns garbage, no collateral damage.
 *
 * Returns 0 on success, -1 on failure (with an explanation on stderr). */
static int calibrate(int handle, const struct alias_map *map,
                     const struct fw_state *fw, uint64_t safe_pa)
{
    uint64_t alias_pa;
    uint32_t magic, original, got;
    dram_req_t req;

    if (safe_pa & (DWORD - 1)) {
        fprintf(stderr, "calibrate: safe_pa 0x%llx must be 4-byte aligned\n",
                (unsigned long long)safe_pa);
        return -1;
    }
    if (map->mmio_hole_size && safe_pa >= map->mmio_hole_start && safe_pa < FOUR_GB) {
        fprintf(stderr,
                "calibrate: safe_pa 0x%llx is in the MMIO hole [0x%llx,0x%llx); "
                "no DRAM cell at this address\n",
                (unsigned long long)safe_pa,
                (unsigned long long)map->mmio_hole_start,
                (unsigned long long)(map->mmio_hole_start + map->mmio_hole_size));
        return -1;
    }
    if (target_to_alias(map, safe_pa, &alias_pa) < 0) {
        fprintf(stderr,
                "calibrate: safe_pa 0x%llx is unreachable under this map "
                "(rank-deficient row); pick a different address\n",
                (unsigned long long)safe_pa);
        return -1;
    }
    {
        uint64_t adj_safe  = adjust(map, safe_pa);
        uint64_t adj_alias = apply_xor_map(map->inverse, map->bits, adj_safe);
        if (adj_alias == adj_safe) {
            fprintf(stderr,
                    "calibrate: safe_pa 0x%llx is a fixed point of the "
                    "spaghettification (toggle has no effect at this address, "
                    "so the test would pass even with a wrong map); pick a "
                    "different address\n",
                    (unsigned long long)safe_pa);
            return -1;
        }
    }

    /* 1. capture the cell's current value (no-toggle read) */
    memset(&req, 0, sizeof(req));
    req.pa = safe_pa;
    req.rw = DRAM_RW_READ;
    if (ioctl(handle, DRAM_RW, &req) < 0 || req.failed) {
        fprintf(stderr, "calibrate: failed to read original at 0x%llx: %s\n",
                (unsigned long long)safe_pa,
                req.failed ? "driver failed" : strerror(errno));
        return -1;
    }
    original = req.value;

    /* 2. pick a random magic that differs from the original */
    do {
        magic = (uint32_t)rand() ^ ((uint32_t)rand() << 16);
    } while (magic == original);

    /* 3. plant the magic via a no-toggle write to the same cell */
    memset(&req, 0, sizeof(req));
    req.pa = safe_pa;
    req.rw = DRAM_RW_WRITE;
    req.value = magic;
    if (ioctl(handle, DRAM_RW, &req) < 0 || req.failed) {
        fprintf(stderr, "calibrate: failed to write magic at 0x%llx: %s\n",
                (unsigned long long)safe_pa,
                req.failed ? "driver failed" : strerror(errno));
        return -1;
    }

    /* 4. read the predicted alias with the map's at-vs-fw flip.  If the
     * map is right, this lands in the same DRAM cell we just wrote and
     * returns the magic. */
    memset(&req, 0, sizeof(req));
    req.pa = alias_pa;
    req.rw = DRAM_RW_READ;
    fill_req_toggles(&req, map, fw);
    got = ~magic;   /* fail-safe if the ioctl errors before setting req.value */
    if (ioctl(handle, DRAM_RW, &req) < 0 || req.failed) {
        fprintf(stderr,
                "calibrate: failed to read alias at 0x%llx (will still restore): %s\n",
                (unsigned long long)alias_pa,
                req.failed ? "driver failed" : strerror(errno));
    } else {
        got = req.value;
    }

    /* 5. restore the original value (no-toggle write to the same cell).
     * Always attempt this even on earlier failures so we don't leave the
     * magic resident in DRAM. */
    memset(&req, 0, sizeof(req));
    req.pa = safe_pa;
    req.rw = DRAM_RW_WRITE;
    req.value = original;
    if (ioctl(handle, DRAM_RW, &req) < 0 || req.failed) {
        fprintf(stderr,
                "calibrate: CRITICAL: restore failed; cell at 0x%llx still holds "
                "magic 0x%08x (original was 0x%08x): %s\n",
                (unsigned long long)safe_pa, magic, original,
                req.failed ? "driver failed" : strerror(errno));
        return -1;
    }

    if (got == magic) {
        fprintf(stderr,
                "calibrate: ok (safe_pa=0x%llx <-> alias_pa=0x%llx, magic=0x%08x)\n",
                (unsigned long long)safe_pa, (unsigned long long)alias_pa, magic);
        return 0;
    }

    fprintf(stderr,
            "calibrate: FAILED at safe_pa=0x%llx (alias_pa=0x%llx): wrote 0x%08x, "
            "read 0x%08x\n",
            (unsigned long long)safe_pa, (unsigned long long)alias_pa, magic, got);
    fprintf(stderr,
            "calibrate: the loaded map does not match the live hardware.\n"
            "  the fw_* fingerprint check passed, so this is not a stale-default\n"
            "  mismatch.  probable causes:\n"
            "    - DIMM training landed differently this boot (rare; BIOS-rev or\n"
            "      DIMM swap)\n"
            "    - the solver's choice from a rank-deficient kernel doesn't apply\n"
            "      at this scratch PA (try --calibrate-pa with a PA known to be\n"
            "      well-covered by the gather log)\n"
            "  re-collect aliases (gather_aliases.py) and re-solve\n"
            "  (unspaghettify.py --save-map) on this hardware in its current state.\n");
    return -1;
}

/* A region of physical addresses that a tool treats as fenced: the alias an
 * access is issued through must land OUTSIDE this window, or it reaches no real
 * data (a toggled read re-hits the fence and returns its fill; a toggled write
 * is dropped).  `lo`/`hi` is the primary window — the dump/poke target range,
 * which is itself protected — and `extra_*` is an optional second window from
 * --fenced-range, for covering the rest of a carveout when only a slice of it
 * is being accessed.  Either window is empty when lo >= hi. */
struct fence_window {
    uint64_t lo, hi;
    int      extra_set;
    uint64_t extra_lo, extra_hi;
};

static int fence_contains(const struct fence_window *f, uint64_t pa)
{
    if (f->lo < f->hi && pa >= f->lo && pa < f->hi)
        return 1;
    if (f->extra_set && f->extra_lo < f->extra_hi
            && pa >= f->extra_lo && pa < f->extra_hi)
        return 1;
    return 0;
}

/* Result of fence-aware multi-map dispatch. */
enum reach_status {
    REACH_NONE   = 0,  /* no loaded map reaches the target at all          */
    REACH_OK     = 1,  /* reached via an alias OUTSIDE the fenced window    */
    REACH_FENCED = 2,  /* reached only via an alias INSIDE the fenced window*/
};

/* Pick the first map (by array order) that reaches target_pa.  A map whose
 * predicted alias lands outside `fence` is preferred and returns REACH_OK; if
 * no map yields an escaping alias but at least one reaches the target through a
 * fenced alias, the first such candidate is returned as REACH_FENCED.  In both
 * cases *out_map and *out_alias_pa are filled.  REACH_NONE means no loaded map
 * reaches it (and the outputs are untouched).
 *
 * The fenced alias is surfaced rather than silently dropped so callers can
 * choose policy: dram_dump/dram_poke discard it by default (it reaches no real
 * data) but read/write through it anyway under --allow-fenced-alias. */
static enum reach_status pick_map_fenced(const struct alias_map *maps, int n_maps,
                                         uint64_t target_pa,
                                         const struct fence_window *fence,
                                         int *out_map, uint64_t *out_alias_pa)
{
    int fenced_map = -1;
    uint64_t fenced_alias = 0;
    int i;

    for (i = 0; i < n_maps; i++) {
        uint64_t cand;
        if (target_to_alias(&maps[i], target_pa, &cand) != 0)
            continue;
        if (fence_contains(fence, cand)) {
            if (fenced_map < 0) {
                fenced_map   = i;
                fenced_alias = cand;
            }
            continue;
        }
        *out_map      = i;
        *out_alias_pa = cand;
        return REACH_OK;
    }
    if (fenced_map >= 0) {
        *out_map      = fenced_map;
        *out_alias_pa = fenced_alias;
        return REACH_FENCED;
    }
    return REACH_NONE;
}

/* Two maps must agree on the hardware they describe: same bit width, same
 * MMIO hole, and same fw fingerprint.  They may differ in at_swizzle /
 * at_bankswap — that's the point of loading several together.  Disagreement
 * on bits or hole or fw_* means at least one map is stale for the live
 * hardware; refuse rather than silently mix them.  Returns 1 if compatible,
 * 0 otherwise (with stderr). */
static int maps_compatible(const struct alias_map *a, const struct alias_map *b,
                           const char *path_a, const char *path_b)
{
    if (a->bits != b->bits) {
        fprintf(stderr,
                "incompatible maps: %s has bits=%d, %s has bits=%d\n",
                path_a, a->bits, path_b, b->bits);
        return 0;
    }
    if (a->mmio_hole_start != b->mmio_hole_start) {
        fprintf(stderr,
                "incompatible maps: %s mmio_hole_start=0x%llx, %s mmio_hole_start=0x%llx; "
                "at least one map is stale for the live hardware\n",
                path_a, (unsigned long long)a->mmio_hole_start,
                path_b, (unsigned long long)b->mmio_hole_start);
        return 0;
    }
    if (a->fw_swizzle != b->fw_swizzle || a->fw_bankswap != b->fw_bankswap) {
        fprintf(stderr,
                "incompatible maps: %s fw=(s%d,b%d), %s fw=(s%d,b%d); "
                "maps were solved against different BIOS-default states\n",
                path_a, a->fw_swizzle, a->fw_bankswap,
                path_b, b->fw_swizzle, b->fw_bankswap);
        return 0;
    }
    if (a->has_fw_bank_addr_map && b->has_fw_bank_addr_map
            && a->fw_bank_addr_map != b->fw_bank_addr_map) {
        fprintf(stderr,
                "incompatible maps: %s fw_bank_addr_map=0x%08x, "
                "%s fw_bank_addr_map=0x%08x\n",
                path_a, a->fw_bank_addr_map,
                path_b, b->fw_bank_addr_map);
        return 0;
    }
    return 1;
}

/* End-to-end calibration helper: if calibrate_pa is zero (user did not
 * supply --calibrate-pa), auto-pick a safe_pa from the kernel module's
 * scratch region; then run the round-trip check.  Returns 0 on success,
 * -1 on any failure (already explained on stderr). */
static int run_calibration(int handle, const struct alias_map *map,
                           const struct fw_state *fw,
                           uint64_t calibrate_pa, int calibrate_pa_user_set)
{
    if (!calibrate_pa_user_set) {
        dram_scratch_info_t scratch;
        if (ioctl(handle, DRAM_SCRATCH_INFO, &scratch) < 0) {
            fprintf(stderr,
                    "calibrate: kernel module does not support "
                    "DRAM_SCRATCH_INFO (rebuild and reinsmod required); "
                    "pass --calibrate-pa <hex> explicitly\n");
            return -1;
        }
        if (scratch.size == 0) {
            fprintf(stderr, "calibrate: kernel reported empty scratch region\n");
            return -1;
        }
        if (find_safe_pa_in_range(map, scratch.base_pa, scratch.size,
                                  &calibrate_pa) < 0) {
            fprintf(stderr,
                    "calibrate: kernel scratch [0x%llx,0x%llx) has no PA "
                    "satisfying this map's reachability and non-fixed-point "
                    "constraints; pass --calibrate-pa explicitly or rebuild "
                    "the module with a larger SCRATCH_ORDER\n",
                    (unsigned long long)scratch.base_pa,
                    (unsigned long long)(scratch.base_pa + scratch.size));
            return -1;
        }
        fprintf(stderr,
                "calibrate: auto-picked safe_pa 0x%llx from kernel scratch "
                "[0x%llx,0x%llx)\n",
                (unsigned long long)calibrate_pa,
                (unsigned long long)scratch.base_pa,
                (unsigned long long)(scratch.base_pa + scratch.size));
    }
    return calibrate(handle, map, fw, calibrate_pa);
}

#endif /* ALIAS_MAP_H */
