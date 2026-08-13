// SPDX-License-Identifier: GPL-2.0
/*
 * spaghettify — character device exposing two ioctls for AMD Family
 * 16h DRAM-aliasing research.
 *
 *   DRAM_RW    Read or write a u32 at a physical address through an
 *              uncacheable mapping, optionally toggling
 *              D18F2x94[22] BankSwizzleMode and D18F2xA8[20] BankSwap
 *              for the duration of the access.
 *   DRAM_FIND  Linear u32 scan over [start_pa, end_pa).
 *
 * Why this driver is mostly plain C, but the critical section is
 * inline asm:
 *
 *   The bank/swizzle toggle rewires the on-die DRAM controller
 *   mid-access. Between the toggle and the restore, any unintended
 *   memory access — a stack spill, a function-prologue push, a TLB
 *   refill, a hardware prefetch, an interrupt — could land at a DRAM
 *   row neither we nor the kernel can predict. The toggle/access/
 *   restore therefore lives in a single `asm volatile` block so the
 *   compiler cannot inject anything between the steps, and the entire
 *   sequence is performed with interrupts disabled after the target
 *   line is flushed and the NB-register cache lines are primed.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <asm/msr.h>
#include <asm/set_memory.h>

#include "spaghettify.h"

#define DRV_NAME "spaghettify"

/*
 * Scratch region for userspace calibration / sanity-check tooling.
 *
 * The module reserves a 16 KB (order=2, four contiguous pages) block of
 * normal RAM at insmod time and holds it until rmmod. Nothing else in
 * the kernel knows about this page-set — the buddy allocator considers
 * it allocated, no inode is associated with it, no driver maps it for
 * DMA. dram_dump scribbles a magic value into one cell here to verify
 * the loaded alias map matches the live hardware. Picking a cell within
 * this block means the calibration cannot accidentally trash live
 * kernel state (PTEs, slab metadata, kernel stacks, etc).
 *
 * 16 KB gives userspace 14 bits of address freedom (bits 0-13) within
 * the contiguous block when picking a calibration cell, which is enough
 * to satisfy bit-pattern constraints for every map in logs/ — including
 * rank-deficient 2x4GB-class maps that require specific bit-11/12 values.
 */
#define SCRATCH_ORDER  2  /* 2^2 pages = 16 KB */
static unsigned long scratch_va;
static phys_addr_t   scratch_pa;

/* ------------------------------------------------------------------ */
/* AMD northbridge layout                                             */
/* ------------------------------------------------------------------ */

/* MmioCfgBaseAddr (AMD): PCIe extended-config window. */
#define MSR_MMIO_CFG_BASE      0xc0010058u
#define MMIO_CFG_BASE_ENABLE   BIT_ULL(0)
#define MMIO_CFG_BASE_PA_MASK  GENMASK_ULL(47, 20)

/* PCIe extended-config offset: bus[27:20] dev[19:15] func[14:12] reg[11:0]. */
#define PCIE_CFG_OFFSET(bus, dev, func) \
    (((unsigned long)(bus)  << 20) | \
     ((unsigned long)(dev)  << 15) | \
     ((unsigned long)(func) << 12))

/* Family 16h DCT0 (DRAM Controller, channel 0) lives at D18F2. */
#define NB_BUS                 0x00u
#define NB_DEV                 0x18u
#define NB_FUNC_DCT0           0x02u

#define D18F2_DRAM_BANK_ADDR   0x080u  /* DramBankAddrMap — per-CS row/col/bank map */
#define D18F2_DRAM_CFG_HI      0x094u  /* DramCfgHi    — [22] BankSwizzleMode */
#define D18F2_DRAM_CTRL_MISC   0x0a8u  /* DramCtrlMisc — [20] BankSwap        */

#define BANK_SWIZZLE_MASK      BIT(22)
#define BANK_SWAP_MASK         BIT(20)

/* ------------------------------------------------------------------ */
/* Northbridge MMIO config                                            */
/* ------------------------------------------------------------------ */

/*
 * Probe MmioCfgBaseAddr from the MSR rather than hard-coding 0xf8000000;
 * BIOS is free to relocate it (the value the firmware programs is just a
 * fairly conventional default on Family 16h).
 */
static int nb_dct0_map(void __iomem **out_va, phys_addr_t *out_pa)
{
    u64 msr;
    phys_addr_t base_pa, dev_pa;
    void __iomem *map;
    int rc;

    rc = rdmsrl_safe(MSR_MMIO_CFG_BASE, &msr);
    if (rc) {
        pr_warn("rdmsr MmioCfgBaseAddr failed: %d\n", rc);
        return rc;
    }
    if (!(msr & MMIO_CFG_BASE_ENABLE)) {
        pr_warn("PCIe MMIO config space is disabled in MmioCfgBaseAddr\n");
        return -ENODEV;
    }

    base_pa = (phys_addr_t)(msr & MMIO_CFG_BASE_PA_MASK);
    dev_pa  = base_pa + PCIE_CFG_OFFSET(NB_BUS, NB_DEV, NB_FUNC_DCT0);

    map = ioremap(dev_pa, PAGE_SIZE);
    if (!map) {
        pr_warn("ioremap NB D18F2 (%pap) failed\n", &dev_pa);
        return -ENOMEM;
    }

    pr_debug("NB D18F2 @ %pap -> %p (MmioCfgBase=%pap)\n",
             &dev_pa, map, &base_pa);

    *out_va = map;
    if (out_pa)
        *out_pa = dev_pa;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Uncacheable alias mapping                                          */
/* ------------------------------------------------------------------ */

/*
 * The target PA may be normal RAM or it may be in an E820-reserved /
 * MMIO hole. ioremap rejects RAM (pfn_valid → struct page exists), so
 * for RAM we reuse the kernel's direct map and flip its PAT entry to
 * UC; for non-RAM the usual ioremap path applies.
 */
struct uc_alias {
    void __iomem *iomap;        /* set on the ioremap path                  */
    unsigned long direct_kva;   /* page-aligned KVA on the direct-map path  */
    bool          used_direct;
    void         *va;           /* effective KVA at the requested PA        */
};

static int uc_alias_acquire(phys_addr_t pa, struct uc_alias *out)
{
    phys_addr_t page = pa & PAGE_MASK;
    unsigned long off = pa - page;

    memset(out, 0, sizeof(*out));

    if (pfn_valid(page >> PAGE_SHIFT)) {
        void *kva = phys_to_virt(page);
        int rc = set_memory_uc((unsigned long)kva, 1);
        if (rc == 0) {
            out->used_direct = true;
            out->direct_kva  = (unsigned long)kva;
            out->va          = (u8 *)kva + off;
            pr_debug("alias %pap mapped UC via direct map @ %p\n", &pa, out->va);
            return 0;
        }
        /*
         * -EFAULT here means the page is pfn_valid but has no kernel
         * direct-map entry (e.g. reserved TSEG / SMRAM carved out of the
         * linear map). Only that case is safe to retry via ioremap: there is
         * no WB direct mapping to UC-alias against, and ioremap still refuses
         * genuine System RAM. Any other failure (e.g. a memtype conflict on a
         * page that IS mapped WB) must NOT fall through, or we could build a
         * UC alias over a live WB mapping and #MC.
         *
         * Note the access that follows touches a page firmware deliberately
         * walled off; the result is hardware-defined - TSEG fence-fills to
         * 0xff, but another reserved region could machine-check.
         */
        if (rc != -EFAULT) {
            pr_warn("set_memory_uc(%pap) failed: %d\n", &page, rc);
            return rc;
        }
        pr_warn_ratelimited(
            "set_memory_uc(%pap) faulted (-EFAULT): pfn_valid but not in the "
            "direct map (reserved/protected); retrying via ioremap - a direct "
            "access is hardware-defined (fence-fill or possible #MC)\n", &page);
    }

    out->iomap = ioremap(page, PAGE_SIZE);
    if (!out->iomap) {
        pr_warn("ioremap(%pap) failed\n", &page);
        return -ENOMEM;
    }
    out->va = (u8 __force *)out->iomap + off;
    pr_debug("alias %pap mapped UC via ioremap @ %p\n", &pa, out->va);
    return 0;
}

static void uc_alias_release(struct uc_alias *m)
{
    if (m->used_direct)
        set_memory_wb(m->direct_kva, 1);
    else if (m->iomap)
        iounmap(m->iomap);
}

/* ------------------------------------------------------------------ */
/* Critical section                                                   */
/* ------------------------------------------------------------------ */

/*
 * Enter with NB programmed normally. Apply (new_swap, new_swizzle),
 * perform exactly one UC u32 access, restore (old_swap, old_swizzle).
 *
 * Constraints:
 *   - EAX is reserved via "=&a"(scratch) early-clobber. AMD MMIO PCI
 *     config space writes have historically required EAX as the source
 *     register; the PoC uses the same pattern.
 *   - The "memory" clobber + asm volatile prevents the compiler from
 *     hoisting any load or store across the block.
 *   - All inputs are register-allocated ("r"), so no stack spill is
 *     required inside the asm body.
 *   - pushf/cli/popf live inside the asm so the interrupt-disabled
 *     window starts strictly after the inputs are materialised and
 *     ends strictly after the NB has been restored.
 *   - The target line is clflushed before toggling; the WRITE path
 *     also clflushes after writing so the value reaches DRAM before
 *     the restore (UC writes are uncached but flushing any
 *     write-combining residue is cheap insurance).
 *   - Caller must have primed the TLB+cache for all participating
 *     addresses (alias, swap reg, swizzle reg) before invoking.
 */
static __always_inline void aliased_read(u32 __iomem *target,
                                         u32 __iomem *swizzle_reg,
                                         u32 __iomem *swap_reg,
                                         u32 old_swizzle, u32 new_swizzle,
                                         u32 old_swap,    u32 new_swap,
                                         u32 *out_value)
{
    u32 value, scratch;

    asm volatile(
        "pushf                          \n\t"
        "cli                            \n\t"

        /* Flush target so the upcoming UC load truly hits DRAM. */
        "clflush (%[va])                \n\t"
        "mfence                         \n\t"
        "lfence                         \n\t"

        /* Apply the new NB routing (swap first, then swizzle). */
        "movl    %[ns], %%eax           \n\t"
        "movl    %%eax, (%[rswap])      \n\t"
        "movl    %[nz], %%eax           \n\t"
        "movl    %%eax, (%[rswiz])      \n\t"

        /* The one access that should land at the aliased DRAM row. */
        "movl    (%[va]), %[value]      \n\t"

        /* Restore the original NB routing. */
        "movl    %[os], %%eax           \n\t"
        "movl    %%eax, (%[rswap])      \n\t"
        "movl    %[oz], %%eax           \n\t"
        "movl    %%eax, (%[rswiz])      \n\t"

        "mfence                         \n\t"
        "lfence                         \n\t"
        "popf                           \n\t"
        : [value] "=&r" (value),
                  "=&a" (scratch)
        : [va]    "r"   (target),
          [rswiz] "r"   (swizzle_reg),
          [rswap] "r"   (swap_reg),
          [oz]    "r"   (old_swizzle),
          [nz]    "r"   (new_swizzle),
          [os]    "r"   (old_swap),
          [ns]    "r"   (new_swap)
        : "memory");

    *out_value = value;
}

static __always_inline void aliased_write(u32 __iomem *target,
                                          u32 __iomem *swizzle_reg,
                                          u32 __iomem *swap_reg,
                                          u32 old_swizzle, u32 new_swizzle,
                                          u32 old_swap,    u32 new_swap,
                                          u32 value)
{
    u32 scratch;

    asm volatile(
        "pushf                          \n\t"
        "cli                            \n\t"

        /* Flush target so the upcoming UC store truly hits DRAM. */
        "clflush (%[va])                \n\t"
        "mfence                         \n\t"
        "lfence                         \n\t"

        /* Apply the new NB routing (swap first, then swizzle). */
        "movl    %[ns], %%eax           \n\t"
        "movl    %%eax, (%[rswap])      \n\t"
        "movl    %[nz], %%eax           \n\t"
        "movl    %%eax, (%[rswiz])      \n\t"

        /* The one access that should land at the aliased DRAM row;
         * flush again so the value reaches DRAM before the restore. */
        "movl    %[value], (%[va])      \n\t"
        "clflush (%[va])                \n\t"

        /* Restore the original NB routing. */
        "movl    %[os], %%eax           \n\t"
        "movl    %%eax, (%[rswap])      \n\t"
        "movl    %[oz], %%eax           \n\t"
        "movl    %%eax, (%[rswiz])      \n\t"

        "mfence                         \n\t"
        "lfence                         \n\t"
        "popf                           \n\t"
        : "=&a" (scratch)
        : [va]    "r" (target),
          [rswiz] "r" (swizzle_reg),
          [rswap] "r" (swap_reg),
          [oz]    "r" (old_swizzle),
          [nz]    "r" (new_swizzle),
          [os]    "r" (old_swap),
          [ns]    "r" (new_swap),
          [value] "r" (value)
        : "memory");
}

/* ------------------------------------------------------------------ */
/* ioctl handlers                                                     */
/* ------------------------------------------------------------------ */

static long handle_dram_rw(dram_req_t *req)
{
    void __iomem *nb;
    phys_addr_t   nb_pa;
    struct uc_alias alias;
    u32 __iomem  *swizzle_reg, *swap_reg;
    u32 old_swizzle, old_swap, new_swizzle, new_swap;
    int rc;

    rc = nb_dct0_map(&nb, &nb_pa);
    if (rc) {
        req->failed = 1;
        return 0;
    }
    swizzle_reg = (u32 __iomem *)((u8 __iomem *)nb + D18F2_DRAM_CFG_HI);
    swap_reg    = (u32 __iomem *)((u8 __iomem *)nb + D18F2_DRAM_CTRL_MISC);

    rc = uc_alias_acquire(req->pa, &alias);
    if (rc) {
        iounmap(nb);
        req->failed = 1;
        return 0;
    }

    old_swizzle = readl(swizzle_reg);
    old_swap    = readl(swap_reg);
    new_swizzle = req->do_swizzle  ? (old_swizzle ^ BANK_SWIZZLE_MASK) : old_swizzle;
    new_swap    = req->do_bankswap ? (old_swap    ^ BANK_SWAP_MASK)    : old_swap;

    pr_debug("DRAM_RW %-5s pa=%pap "
             "swizzle %08x->%08x  swap %08x->%08x\n",
             req->rw == DRAM_RW_WRITE ? "WRITE" : "READ",
             &req->pa,
             old_swizzle, new_swizzle, old_swap, new_swap);

    /*
     * Prime TLB + cache for every address the critical section will
     * touch. Once interrupts are off and the NB is toggled, any
     * additional refill could fetch from the wrong DRAM row.
     */
    (void)readl(swizzle_reg);
    (void)readl(swap_reg);
    (void)READ_ONCE(*(volatile u32 __force *)alias.va);

    if (req->rw == DRAM_RW_WRITE)
        aliased_write((u32 __iomem __force *)alias.va,
                      swizzle_reg, swap_reg,
                      old_swizzle, new_swizzle,
                      old_swap,    new_swap,
                      req->value);
    else
        aliased_read((u32 __iomem __force *)alias.va,
                     swizzle_reg, swap_reg,
                     old_swizzle, new_swizzle,
                     old_swap,    new_swap,
                     &req->value);

    uc_alias_release(&alias);
    iounmap(nb);
    return 0;
}

static long handle_dram_state(dram_state_t *st)
{
    void __iomem *nb;
    phys_addr_t   nb_pa;
    u64 msr;
    int rc;

    memset(st, 0, sizeof(*st));

    rc = rdmsrl_safe(MSR_MMIO_CFG_BASE, &msr);
    if (!rc)
        st->mmio_cfg_base = (uintptr_t)(msr & MMIO_CFG_BASE_PA_MASK);

    rc = nb_dct0_map(&nb, &nb_pa);
    if (rc) {
        st->failed = 1;
        st->dram_bank_addr_map = 0xFFFFFFFFu;
        st->dram_cfg_high      = 0xFFFFFFFFu;
        st->dram_ctrl_misc     = 0xFFFFFFFFu;
        return 0;
    }
    st->d18f2_pa = (uintptr_t)nb_pa;

    st->dram_bank_addr_map = readl((u8 __iomem *)nb + D18F2_DRAM_BANK_ADDR);
    st->dram_cfg_high      = readl((u8 __iomem *)nb + D18F2_DRAM_CFG_HI);
    st->dram_ctrl_misc     = readl((u8 __iomem *)nb + D18F2_DRAM_CTRL_MISC);

    iounmap(nb);
    return 0;
}

static long handle_dram_find(dram_req_t *req)
{
    void __iomem *base;
    size_t size, off;

    if (req->end_pa <= req->start_pa) {
        pr_warn("DRAM_FIND empty range %pap..%pap\n",
                &req->start_pa, &req->end_pa);
        req->failed = 1;
        return 0;
    }
    size = req->end_pa - req->start_pa;

    base = ioremap(req->start_pa, size);
    if (!base) {
        pr_warn("DRAM_FIND ioremap(%pap, %zu) failed\n",
                &req->start_pa, size);
        req->failed = 1;
        return 0;
    }

    req->found       = 0;
    req->found_at_pa = 0;
    for (off = 0; off + sizeof(u32) <= size; off += sizeof(u32)) {
        if (readl((u8 __iomem *)base + off) == req->find_value) {
            req->found       = 1;
            req->found_at_pa = req->start_pa + off;
            pr_debug("DRAM_FIND hit %08x @ %pap\n",
                     req->find_value, &req->found_at_pa);
            break;
        }
    }

    iounmap(base);
    return 0;
}

static long spaghettify_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    dram_req_t req;
    long rc;
    int cpu;
    unsigned int nr_online;

    /* SCRATCH_INFO is pure metadata; doesn't touch the MC and doesn't
     * need the single-core guard or the dram_req_t copy path. */
    if (cmd == DRAM_SCRATCH_INFO) {
        dram_scratch_info_t info;
        info.base_pa = (uintptr_t)scratch_pa;
        info.size    = (uintptr_t)((unsigned long)PAGE_SIZE << SCRATCH_ORDER);
        if (copy_to_user((void __user *)arg, &info, sizeof(info)))
            return -EFAULT;
        return 0;
    }

    /* DRAM_STATE only reads NB config registers (no MC reconfiguration);
     * same single-core-guard exemption as SCRATCH_INFO. */
    if (cmd == DRAM_STATE) {
        dram_state_t st;
        long srv = handle_dram_state(&st);
        if (srv)
            return srv;
        if (copy_to_user((void __user *)arg, &st, sizeof(st)))
            return -EFAULT;
        return 0;
    }

    /* Hard guard for the documented invariant: the NB toggle critical
     * section is unsafe with secondary cores live (see spaghettify.h).
     * Refuse rather than risk corrupting RAM. */
    nr_online = num_online_cpus();
    if (nr_online != 1) {
        pr_warn("refusing ioctl: %u CPUs online (expected 1)\n", nr_online);
        return -EBUSY;
    }

    if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
        return -EFAULT;
    req.failed = 0;

    cpu = get_cpu();  /* pin to current CPU + disable preemption */
    pr_debug("ioctl cmd=0x%x on cpu %d\n", cmd, cpu);

    switch (cmd) {
    case DRAM_RW:
        rc = handle_dram_rw(&req);
        break;
    case DRAM_FIND:
        rc = handle_dram_find(&req);
        break;
    default:
        pr_warn("unrecognised ioctl 0x%x\n", cmd);
        rc = -EINVAL;
        break;
    }

    put_cpu();

    if (rc == 0 && copy_to_user((void __user *)arg, &req, sizeof(req)))
        return -EFAULT;
    return rc;
}

/* ------------------------------------------------------------------ */
/* Character-device plumbing                                          */
/* ------------------------------------------------------------------ */

static dev_t          spaghettify_devno;
static struct cdev    spaghettify_cdev;
static struct class  *spaghettify_class;

static const struct file_operations spaghettify_fops = {
    .owner          = THIS_MODULE,
    .unlocked_ioctl = spaghettify_ioctl,
};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
static char *spaghettify_devnode(const struct device *dev, umode_t *mode)
#else
static char *spaghettify_devnode(struct device *dev, umode_t *mode)
#endif
{
    if (mode)
        *mode = 0666;  /* research convenience: world-rw */
    return NULL;
}

static int __init spaghettify_init(void)
{
    struct device *dev;
    int rc;

    pr_info("init: registering /dev/%s\n", DRV_NAME);

    /* Reserve the calibration scratch block before anything else so the
     * /dev node only appears once we can promise it. Held until exit. */
    scratch_va = __get_free_pages(GFP_KERNEL, SCRATCH_ORDER);
    if (!scratch_va) {
        pr_err("__get_free_pages(order=%d) failed\n", SCRATCH_ORDER);
        return -ENOMEM;
    }
    scratch_pa = virt_to_phys((void *)scratch_va);
    pr_info("scratch: %lu bytes @ pa=%pap\n",
            (unsigned long)PAGE_SIZE << SCRATCH_ORDER, &scratch_pa);

    rc = alloc_chrdev_region(&spaghettify_devno, 0, 1, DRV_NAME);
    if (rc) {
        pr_err("alloc_chrdev_region failed: %d\n", rc);
        goto err_chrdev;
    }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
    spaghettify_class = class_create(DRV_NAME);
#else
    spaghettify_class = class_create(THIS_MODULE, DRV_NAME);
#endif
    if (IS_ERR(spaghettify_class)) {
        rc = PTR_ERR(spaghettify_class);
        pr_err("class_create failed: %d\n", rc);
        goto err_class;
    }
    spaghettify_class->devnode = spaghettify_devnode;

    dev = device_create(spaghettify_class, NULL,
                        spaghettify_devno, NULL, DRV_NAME);
    if (IS_ERR(dev)) {
        rc = PTR_ERR(dev);
        pr_err("device_create failed: %d\n", rc);
        goto err_dev;
    }

    cdev_init(&spaghettify_cdev, &spaghettify_fops);
    rc = cdev_add(&spaghettify_cdev, spaghettify_devno, 1);
    if (rc) {
        pr_err("cdev_add failed: %d\n", rc);
        goto err_cdev;
    }

    pr_info("ready (major %u, minor %u)\n",
            MAJOR(spaghettify_devno), MINOR(spaghettify_devno));
    return 0;

err_cdev:
    device_destroy(spaghettify_class, spaghettify_devno);
err_dev:
    class_destroy(spaghettify_class);
err_class:
    unregister_chrdev_region(spaghettify_devno, 1);
err_chrdev:
    free_pages(scratch_va, SCRATCH_ORDER);
    return rc;
}

static void __exit spaghettify_exit(void)
{
    pr_info("exit\n");
    cdev_del(&spaghettify_cdev);
    device_destroy(spaghettify_class, spaghettify_devno);
    class_destroy(spaghettify_class);
    unregister_chrdev_region(spaghettify_devno, 1);
    free_pages(scratch_va, SCRATCH_ORDER);
}

module_init(spaghettify_init);
module_exit(spaghettify_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("xoreaxeaxeax");
MODULE_DESCRIPTION("AMD Family 16h DRAM-alias research driver");
