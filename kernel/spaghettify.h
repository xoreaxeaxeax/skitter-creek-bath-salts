/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SPAGHETTIFY_H
#define SPAGHETTIFY_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

/*
 * spaghettify — user/kernel ABI for the AMD Family 16h DRAM-alias
 * research driver.
 *
 *   DRAM_RW            Read or write one u32 at a physical address
 *                      through a freshly created uncacheable mapping.
 *                      The northbridge D18F2x94[22] BankSwizzleMode
 *                      and D18F2xA8[20] BankSwap bits may be flipped
 *                      (XOR) for the duration of the access — both
 *                      flags must match those used during alias
 *                      discovery for the access to land in the same
 *                      DRAM cell.
 *
 *   DRAM_FIND          Linear u32 scan of [start_pa, end_pa) for
 *                      find_value. On success, found is non-zero and
 *                      found_at_pa is the physical address of the
 *                      first match.
 *
 *   DRAM_SCRATCH_INFO  Returns the base PA and size of a contiguous
 *                      block of normal RAM that the module allocated
 *                      at insmod time and holds for its entire life.
 *                      Userspace can scribble freely on this region
 *                      without touching live kernel state — nothing
 *                      else in the kernel reads or writes it. Used by
 *                      dram_dump to find a known-safe normal-mode PA
 *                      for its live-map calibration check.
 *
 *   DRAM_STATE         Snapshots the DCT/MCT register state relevant
 *                      to alias research: BankSwizzleMode, BankSwap,
 *                      BankAddrMap, plus the NB config-space anchor.
 *                      Read-only, no controller reconfiguration — the
 *                      single-core guard does not apply.
 *
 * All non-boot CPUs must be offline before issuing DRAM_RW / DRAM_FIND:
 * the DRAM_RW critical section reprograms the on-die memory controller
 * and any concurrent access from another core could fault or corrupt
 * RAM. The driver enforces this by returning -EBUSY when
 * num_online_cpus() != 1. DRAM_SCRATCH_INFO and DRAM_STATE are pure
 * metadata / read-only probes and are exempt from the single-core guard.
 */

#define DRAM_RW            0x8001
#define DRAM_FIND          0x8002
#define DRAM_SCRATCH_INFO  0x8003
#define DRAM_STATE         0x8004

#define DRAM_RW_READ       0u
#define DRAM_RW_WRITE      1u

typedef struct {
    /* DRAM_RW inputs / outputs */
    uintptr_t pa;             /* target physical address                */
    uint32_t  rw;             /* DRAM_RW_READ or DRAM_RW_WRITE          */
    uint32_t  value;          /* in for WRITE, out for READ             */
    int       do_swizzle;     /* XOR D18F2x94[22] around the access     */
    int       do_bankswap;    /* XOR D18F2xA8[20] around the access     */

    /* DRAM_FIND inputs / outputs */
    uintptr_t start_pa;       /* inclusive                              */
    uintptr_t end_pa;         /* exclusive                              */
    uint32_t  find_value;     /* magic to search for                    */
    int       found;          /* non-zero if a match was located        */
    uintptr_t found_at_pa;    /* physical address of the first match    */

    int       failed;         /* non-zero if mapping/setup failed       */
} dram_req_t;

typedef struct {
    uintptr_t base_pa;        /* physical address of the scratch block  */
    uintptr_t size;           /* size in bytes (page-multiple)          */
} dram_scratch_info_t;

/*
 * Snapshot of the live DCT/MCT register state. All values are raw u32
 * reads from D18F2 northbridge config space — userspace is responsible
 * for bit-field decoding (the most useful ones — BankSwizzleMode and
 * BankSwap — are in dram_state.c). Fields that the kernel could not
 * read are set to 0xFFFFFFFF and `failed` is non-zero.
 */
typedef struct {
    uintptr_t mmio_cfg_base;        /* MmioCfgBaseAddr MSR PA           */
    uintptr_t d18f2_pa;             /* PA of NB DCT0 config space       */

    uint32_t  dram_bank_addr_map;   /* D18F2x80                         */
    uint32_t  dram_cfg_high;        /* D18F2x94 — [22] BankSwizzleMode  */
    uint32_t  dram_ctrl_misc;       /* D18F2xA8 — [20] BankSwap         */

    int       failed;               /* non-zero if NB mapping failed    */
} dram_state_t;

#endif /* DRAM_CONFIG_H */
