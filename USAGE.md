# Usage

The complete guide to the `skitter-creek-bath-salts` toolchain — every tool and
its arguments, worked end-to-end examples, and how the pipeline works under the
hood. [README.md](README.md) has the quick-start walkthroughs; this is the
reference.

## Table of contents

- [The pipeline at a glance](#the-pipeline-at-a-glance)
- [Tools](#tools)
  - [`dram_state`](#dram_state)
  - [`dram_carveouts`](#dram_carveouts)
  - [`dram_alias`](#dram_alias)
  - [`dram_read`](#dram_read)
  - [`dram_dump`](#dram_dump)
  - [`dram_poke`](#dram_poke)
  - [`gather_aliases.py`](#gather_aliasespy)
  - [`gather_aliases_remote.py`](#gather_aliases_remotepy)
  - [`unspaghettify.py`](#unspaghettifypy)
- [Worked examples](#worked-examples)
  - [Gather aliases and solve a map](#gather-aliases-and-solve-a-map)
  - [Read four bytes through a saved map](#read-four-bytes-through-a-saved-map)
  - [Alias-and-read without the Python layer](#alias-and-read-without-the-python-layer)
- [Fenced aliases](#fenced-aliases)
- [Two semantic layers: flip args vs. absolute state](#two-semantic-layers-flip-args-vs-absolute-state)
- [When a target is unreachable](#when-a-target-is-unreachable)
- [Under the hood](#under-the-hood)
  - [Kernel module: `spaghettify.ko`](#kernel-module-spaghettifyko)
  - [How `dram_alias` finds aliases](#how-dram_alias-finds-aliases)
  - [Labeling: `pa1` and `pa2`](#labeling-pa1-and-pa2)
- [Notes](#notes)

---

## The pipeline at a glance

End to end, the toolchain reads the live controller state, collects address
aliases, solves them into a map, and uses that map to read or write protected
DRAM:

```
# read the BIOS default for swizzle / bankswap (need this to decide
# what to invert):
sudo ./userspace/dram_state

# on the target (stable platforms):
python3 analysis/gather_aliases.py --log                      # collect → stdout + JSONL under data/

# or, from a dev box driving an unstable target with a switched PDU:
python3 analysis/gather_aliases_remote.py HOST --log          # collect → stdout + JSONL under data/

cat data/aliases/<config>.jsonl | python3 analysis/unspaghettify.py --target-pa <target_pa>

# for bulk reading: save the solved map once, then dump arbitrary ranges with no z3 in the loop
cat data/aliases/<config>.jsonl | python3 analysis/unspaghettify.py --save-map alias.map
sudo ./userspace/dram_dump --protected-pa <protected_pa> --length <length> --map alias.map > out.bin
```

No per-platform constants to set. Both collectors probe installed DIMM bytes via `dmidecode` to size `MAX_ADDRESS`, query `dram_state` for the live `fw_*` fingerprint, start with a wide mask + random sampling, OR `(pa1 ^ pa2)` from observed aliases into a running mask, and switch to exhaustive enumeration after 200 aliases. `--log` (alone) auto-derives the filename as `<ram>_fw-s<W>b<S>_at-s<W>b<S>.jsonl` from the probed RAM config plus the live `fw_*` and the requested `at_*` (defaults to `fw_*`); pass `--log PATH` to override. Mask growth is recorded as `mask_update` / `mask_switch` events in the JSONL. Override with `--mask-mode {reference,wide}` if needed.

---

## Tools

The userspace tools run as root. The two semantic layers they speak in —
**XOR flip args** (low-level) vs. **absolute MC state** (the pipeline) — are
explained in [Two semantic layers](#two-semantic-layers-flip-args-vs-absolute-state);
it is worth reading before the per-tool reference below.

### `dram_state`

Read-only snapshot of the live DCT/MCT register state — `BankSwizzleMode` (D18F2x94[22]), `BankSwap` (D18F2xA8[20]), `BankAddrMap` (D18F2x80), and the NB config-space anchor. No cores offlined, no controller reconfiguration. **Run this first:** it reports the live `fw_*` fingerprint that every saved map must match. Maps and jsonl logs carry the `fw_*` they were solved against, and `dram_dump` / `dram_poke` refuse to apply a map whose `fw_*` disagrees with the live machine unless `--ignore-fw-mismatch` is passed. The low-level tools (`dram_alias`, `dram_read`) take `do_swizzle` / `do_bankswap` as XOR flips against this state; the high-level pipeline (`gather_aliases.py`, `dram_dump`, `dram_poke`) speaks in absolute `at_*` state and computes the flip internally.

```
dram_state
```

### `dram_carveouts`

Locate firmware-reserved DRAM carveouts. SMRAM (T-SEG) via `SMM_ADDR` / `SMM_MASK`; PSP private DRAM and the CC6 stash as fixed offsets above `TOP_MEM` (MSR `0xC001001A`) on AMD Family 16h (8 MiB CC6 at TOM+0, 8 MiB PSP at TOM+8 MiB). Read-only; emits `# raw-register` comment lines followed by `KEY=VALUE` assignments suitable for `eval`. Needs the `msr` kernel module loaded (the tool will `modprobe msr` if `/dev/cpu/0/msr` is missing).

```
dram_carveouts
    [--region <name>]
```

### `dram_alias`

Find aliases to the `--pa` target. Injects a random magic value into the target PA with the D18F2 swizzle/bankswap bits XOR-flipped from the BIOS default (`--do-swizzle` / `--do-bankswap` are *flip args*, not absolute state) via `DRAM_RW` (write), then searches a mask-guided subset of physical address space for that value via `DRAM_FIND` under the restored BIOS-default state. The alias pair it prints is therefore between the write PA (seen under the flipped controller state) and the found PA (seen under BIOS default). `--mask` selects which PA bits are varied — wider masks surface more aliases at the cost of a longer search; `--samples 0` exhausts the mask, `>0` random-samples it. To later read through a discovered alias, the **same** flip must be applied (`dram_read`).

```
dram_alias
    --pa <pa>
    --mask <mask>
    --do-swizzle <0|1>
    --do-bankswap <0|1>
    [--samples <n>]
    [--no-restore]
```

### `dram_read`

Read a single dword from a physical address via the kernel module, with explicit XOR-flip settings — used to read data back through a known alias. The `--do-swizzle` / `--do-bankswap` flags must match those used in the `dram_alias` run that discovered the alias, or the read lands in a different DRAM row. (`gather_aliases.py` records the absolute MC state as `at_swizzle` / `at_bankswap` in the saved jsonl; for any later `dram_read` against that data, the flip is `at XOR fw`.)

```
dram_read
    --pa <pa>
    --do-swizzle <0|1>
    --do-bankswap <0|1>
```

### `dram_dump`

Bulk-read a range of protected memory through one or more saved alias maps. Loads the maps written by `unspaghettify.py --save-map`, computes the GF(2) pseudo-inverse once per map (via the shared `alias_map.h`), then issues one `DRAM_RW` read per dword across `[--protected-pa, --protected-pa + --length)`. Output is raw bytes on stdout; progress and warnings go to stderr. `z3` is not on the read path — the solve happens once, offline, then this tool walks the address range with linear algebra over GF(2).

```
dram_dump
    [--dangerously-skip-calibration]
    [--calibrate-pa <hex>]
    [--dry-run]
    [--ignore-fw-mismatch]
    [--fenced-range <lo>,<hi>]
    [--allow-fenced-alias]
    -s, --protected-pa <pa>
    -l, --length <n>
    --map <file> [--map <file>]...
```

Pass `--map` several times — the intended use is one map per `(at_swizzle, at_bankswap)` combination on the same hardware. Each at-state produces a different spaghettification with different rank-deficient holes; the first-listed map that reaches each dword through a non-fenced alias wins, so unioning them recovers addresses no single map reaches. All loaded maps must agree on bit width, MMIO hole start, and `fw_*` fingerprint (those describe the hardware itself); the tool refuses to start if any two disagree.

**Safety checks.** Before the dump loop, `dram_dump` runs two checks:

1. **fw-fingerprint.** It queries `DRAM_STATE` once and compares the live D18F2x80 / D18F2x94[22] / D18F2xA8[20] against each map's `fw_*` header. A BIOS update, DIMM swap, or different boot training that changes any of those aborts the run immediately (`--ignore-fw-mismatch` overrides).
2. **round-trip calibration.** Per map: plant a random magic at a safe normal-mode PA (briefly written, then restored), read the map-predicted alias under the flip derived from `at XOR fw`, and abort if the read does not return the magic. This catches what the fingerprint can't — solver under-determination producing a map right for the training set but wrong at the calibration PA, or rare bit-level retraining differences. The toggled access here is a **read**, never a write, so a wrong map yields garbage in the readback rather than collateral writes to unknown DRAM cells. The safe PA comes from the module's `DRAM_SCRATCH_INFO` ioctl — a 16 KB block of normal RAM the module reserves at insmod and nothing else in the kernel touches — scanned for a cell satisfying the map's constraints (4-byte aligned, in DRAM, reachable, not a fixed point of the spaghettification). `--calibrate-pa <hex>` forces a specific address; `--dangerously-skip-calibration` skips the check (e.g. re-dumping in the same boot session after a known-good run).

`--dry-run` runs both checks on each map and exits without dumping — useful for sanity-checking a map against the live hardware.

Unreachable dwords — those no loaded map reaches, plus those reachable only through an alias that lands back inside the fenced window — are filled with `0xff`, counted, and warned, so the output's byte alignment matches the requested range. See [Fenced aliases](#fenced-aliases) for the windowing rules and the `--fenced-range` / `--allow-fenced-alias` flags.

### `dram_poke`

The write-side mirror of `dram_dump`. Reads `--length` bytes from stdin, then issues one `DRAM_RW` write per dword across `[--protected-pa, --protected-pa + --length)` with the flip derived from the chosen map's `at XOR fw`. Stdin is consumed in full before any hardware write starts — a truncated input never produces a partial write. Accepts multiple maps with the same fence-aware first-reachable-wins dispatch as `dram_dump`, and runs the same fw-fingerprint check at startup.

```
dram_poke
    [--dangerously-skip-calibration]
    [--calibrate-pa <hex>]
    [--strict-holes]
    [--no-verify]
    [--ignore-fw-mismatch]
    [--fenced-range <lo>,<hi>]
    [--allow-fenced-alias]
    -s, --protected-pa <pa>
    -l, --length <n>
    --map <file> [--map <file>]...
    < in.bin
```

The hazard profile is qualitatively different from `dram_dump`: a toggled **write** to the wrong alias lands at an unknown DRAM cell and corrupts whatever lives there, where the dumper's toggled read just returns garbage. The defaults reflect that:

- **Calibration is mandatory.** `--dangerously-skip-calibration` bypasses it; the name is intentionally ugly to make casual use uncomfortable.
- **Unreachable dwords are skipped** with a stderr warning rather than written somewhere arbitrary. `--strict-holes` aborts on the first hole instead.
- **A fenced-only target is skipped** the same way — the toggled write would be dropped at the fence rather than landing in the intended cell. `--allow-fenced-alias` issues it anyway; since the fence drops it, that is almost always a no-op, and the read-back verify then fails unless `--no-verify` is also given — so the flag exists for symmetry and research, not routine use.
- **Every dword is read back** through the same alias and verified to match what was written. `--no-verify` skips this and halves the ioctl count.

### `gather_aliases.py`

Target-side alias collector and the higher-level driver over `dram_alias`. Iterates random physical addresses across the full RAM range — including addresses above 4 GB on large-RAM configs, where the remapped DRAM region lives — and runs `sudo ./userspace/dram_alias` locally. Self-configures `MAX_ADDRESS` (from `dmidecode`) and the search mask (dynamic: starts wide with random sampling, ORs observed `pa1 ^ pa2` into a running accumulator, switches to the converged mask + exhaustive search after 200 aliases); stops after `-c` aliases (default 250). Probes `dram_state` once at startup and records the live `fw_*` in the jsonl preamble. `--at-swizzle` / `--at-bankswap` pick the absolute MC state to drive bridge-mode accesses at (default: equal to `fw`, which collapses to identity and discovers nothing — see [Two semantic layers](#two-semantic-layers-flip-args-vs-absolute-state)). Also serves as the shared library that `gather_aliases_remote.py` imports.

```
gather_aliases.py
    [--mask-mode dynamic|reference|wide]
    [-c N]
    [--log [PATH]]
    [--at-swizzle 0|1]
    [--at-bankswap 0|1]
```

### `gather_aliases_remote.py`

The same collection over SSH, for platforms where `dram_alias` hangs the box. Power-cycles the target via a Netbooter NP-05B switched PDU when it hangs. Requires the PDU; for stable targets run `gather_aliases.py` directly on the target instead. Same collection flags, plus the host and PDU args.

```
gather_aliases_remote.py
    <host>
    [-u USER]
    [-p PASS]
    [--remote-dir PATH]
    [--pdu-host H]
    [--pdu-user U]
    [--pdu-password P]
    [--mask-mode ...]
    [-c N]
    [--log [PATH]]
    [--at-swizzle 0|1]
    [--at-bankswap 0|1]
```

### `unspaghettify.py`

The alias solver. Reads alias pairs from stdin (from either collector), enumerates MMIO hole-start candidates in binary-subdivision order (largest holes first, down to `MMIO_HOLE_GRANULARITY`), and for each candidate applies hole correction to both addresses in every pair before running a per-bit Z3 boolean solver to recover the spaghettification. Produces a per-bit XOR formula and a matrix of which physical-address bits feed each spaghettified bit. `--save-map` writes the solved map for `dram_dump` / `dram_poke`; the `fw_*` / `at_*` platform-state header is copied from the input jsonl's `ram_probed` preamble, so the map carries the state it was solved against. See [Labeling: `pa1` and `pa2`](#labeling-pa1-and-pa2) for the precise meaning of the two addresses in each pair.

```
unspaghettify.py
    [--target-pa PA]
    [--progress]
    [--equations]
    [--no-stats]
    [--max-aliases N]
    [--save-map PATH]
```

`--progress` watches the matrix fill in live as aliases are fed to the model one at a time (the current MMIO hole candidate and alias count show as a footnote, and bits converge toward a unique assignment as data accumulates); `--equations` dumps the per-bit linear system. Example solved map (2×4 GB dual-channel configuration):

```
                                 physical address

       0 0 0 0 0 0 0 0 0 0 1 1 1 1 1 1 1 1 1 1 2 2 2 2 2 2 2 2 2 2 3 3 3 3
       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3
     0 X
     1   X
     2     X
     3       X
     4         X
     5           X
 s   6             X
 p   7               X
 a   8                           X     X     X
 g   9                             X     X     X
 h  10                               X     X     X
 e  11                       X
 t  12                         X
 t  13                 X
 i  14                   X
 f  15                     X
 i  16                                 X
 e  17                                   X
 d  18                                     X
    19                                       X
 a  20                                         X
 d  21                                           X
 d  22                                             X
 r  23                                               X
 e  24                                                 X
 s  25                                                   X
 s  26                                                     X
    27                                                       X
    28                                                         X
    29                                                           X
    30                       X
    31                                                               X
    32                                                                 X
    33                                                                   X
```

`--target-pa` reports a target's image in both directions without performing a read. The forward direction gives the spaghettified address that hits the same DRAM cell as the target under the normal view; the inverse finds every physical address in the spaghettified view that aliases to the target — useful for locating the accessible alias of a protected address such as T-SEG or PSP memory:

```
cat data/aliases/<config>.jsonl | python3 analysis/unspaghettify.py --target-pa 0xabd00000
...
0xabd00000 in the spaghettified view -> 0x2bd00000 in the normal view
to reach normal-mode 0xabd00000, access 0x8bd00000 in the spaghettified view
to reach normal-mode 0xabd00000, access 0x0bd00000 in the spaghettified view
```

Multiple inverse results mean the spaghettification is non-injective at that PA — some physical bits feed no output bit, leaving them free in the inverse and producing 2^k aliases for k such bits. Any of them lands in the same DRAM cell.

---

## Worked examples

### Gather aliases and solve a map

To produce a fresh map for the live hardware, first collect alias pairs with
`gather_aliases.py`, then solve them into a map with `unspaghettify.py`.
`gather_aliases.py` reads `DRAM_STATE` itself and writes the live `fw_*`
fingerprint into the jsonl preamble, so the resulting map carries the
platform state it was solved against:

```
sudo python3 analysis/gather_aliases.py \
    --at-swizzle 0 --at-bankswap 0 \
    --log data/aliases/2x1gb_fw-s1b1_at-s0b0.jsonl
```

Pick `--at-swizzle` / `--at-bankswap` to choose which absolute MC state the
bridge-mode accesses are driven at; one jsonl per `(at_swizzle, at_bankswap)`
combination covers the address space the firmware state can't reach on its
own. Leave both flags off (or equal to the live fw) for an identity run.

Swap `gather_aliases.py` for `gather_aliases_remote.py` to drive the same
collection over SSH, with a Netbooter NP-05B yanking the target on hang —
same flags, plus the host and PDU args:

```
python3 analysis/gather_aliases_remote.py target.lan \
    -u root -p root \
    --pdu-host pdu.lan --pdu-user admin --pdu-password admin \
    --at-swizzle 0 --at-bankswap 0 \
    --log data/aliases/2x1gb_fw-s1b1_at-s0b0.jsonl
```

Solve the collected pairs into a map and save it for `dram_dump` /
`dram_poke`:

```
python3 analysis/unspaghettify.py \
    --save-map data/maps/2x1gb_fw-s1b1_at-s0b0.map \
    < data/aliases/2x1gb_fw-s1b1_at-s0b0.jsonl
```

The fw/at header is copied from the jsonl's `ram_probed` preamble into the
map, so `dram_dump` can later refuse it if the live hardware no longer
matches. Add `--progress` to watch the solver advance, or `--equations` to
dump the per-bit linear system it solved.

### Read four bytes through a saved map

For a one-off dword read at a protected PA, `dram_dump` with `--length 4`
is the simplest invocation. The tool reads `DRAM_STATE` itself, validates
the live fw fingerprint against the map's `fw_*` header, and derives the
per-access flip from `at XOR fw`:

```
sudo ./userspace/dram_dump \
    --protected-pa 0x6eff7a00 --length 4 \
    --map data/maps/2x1gb_fw-s1b1_at-s0b0.map > out.bin
```

Pick whichever map (`at-s0b0`, `at-s0b1`, `at-s1b0`) reaches your
target — `dram_dump` refuses a map whose `fw_*` doesn't match the live
hardware before any access happens. Pass several `--map`s to union their
coverage when no single one reaches every PA in the range; `dram_dump`
walks them in the order given and routes each dword through the first
map that covers it through a non-fenced alias (see [Fenced
aliases](#fenced-aliases) — a PA only any map reaches via an alias back
inside the carveout is reported as a hole, not silently filled with fence
garbage):

```
sudo ./userspace/dram_dump \
    --protected-pa 0x6eff7a00 --length 0x1000 \
    --map data/maps/2x1gb_fw-s1b1_at-s0b0.map \
    --map data/maps/2x1gb_fw-s1b1_at-s0b1.map \
    --map data/maps/2x1gb_fw-s1b1_at-s1b0.map > out.bin
```

To see which spaghettified-view address actually carries the data, without
performing a read, run `unspaghettify.py` in `--target-pa` mode against the
matching jsonl:

```
python3 analysis/unspaghettify.py --target-pa 0x6eff7a00 \
    < data/aliases/2x1gb_fw-s1b1_at-s0b0.jsonl
```

If multiple `to reach normal-mode ...` lines appear, the spaghettification
is non-injective at that PA — any of them lands in the same DRAM cell.

### Alias-and-read without the Python layer

To read a single dword by hand, skipping the gather/solve/dump pipeline,
drive `dram_alias` and `dram_read` directly. `dram_alias` plants a
sentinel through a toggled mapping and scans `--mask` for where it
resurfaces; pick any alias from its output and read it back with
`dram_read`, passing the **same** `--do-swizzle` / `--do-bankswap` flips
or the read lands in a different DRAM cell:

```
sudo ./userspace/dram_alias \
    --pa 0x6eff7a00 --mask 0x000fffff \
    --do-swizzle 1 --do-bankswap 0

sudo ./userspace/dram_read \
    --pa <alias-from-above> \
    --do-swizzle 1 --do-bankswap 0
```

`--mask` selects which PA bits `dram_alias` varies — wider masks surface
more aliases at the cost of a longer search; `--samples N` random-samples
the masked subspace instead of exhausting it. This is the workflow the
high-level pipeline builds on: `gather_aliases.py` is a loop over
`dram_alias` invocations, and `dram_dump` is `dram_read` driven by a
solved map.

---

## Fenced aliases

Both `dram_dump` and `dram_poke` reach a protected cell by issuing a toggled access to its *alias* — a different address that, under the map's swizzle/bankswap flip, lands in the same DRAM cell. For that to work, the alias must itself be a readable/writable, **un-fenced** address. Some maps are rank-deficient in exactly the bits that would carry a cell out of a top-of-memory carveout, so their mathematically-valid alias (the GF(2) round-trip `forward(inverse(pa)) == pa` holds) nonetheless lands **back inside the fenced carveout** — where it reaches no real data: a toggled read re-hits the fence and returns its fill (`0xffffffff`), indistinguishable from real data, and a toggled write is dropped.

The shared dispatch — `pick_map_fenced` in `alias_map.h`, returning `REACH_OK` / `REACH_FENCED` / `REACH_NONE` — prefers a map whose alias escapes the fence and only falls back to a fenced alias if no map escapes, so both tools can act on the distinction:

- **`dram_dump`** treats a fenced-only target as *not reached*: it becomes a hole (`0xff`, counted, warned) instead of silently reporting fence-fill as recovered data.
- **`dram_poke`** skips a fenced-only target (no write issued), exactly as it already skips unreachable dwords; `--strict-holes` aborts on the first one instead.

Calibration cannot catch this: its scratch PA lives in un-fenced low RAM, where even a map with this defect round-trips correctly. This is exactly the half-page failure mode where the bit-11=0 half of a top-of-memory carveout has no escaping alias under any loaded map, and now surfaces as holes instead of silent fence-fill.

The fenced window defaults to the access range `[--protected-pa, --protected-pa + --length)`. Two flags adjust it, on both tools:

- **`--fenced-range <lo>,<hi>`** marks `[lo,hi)` as fenced **in addition to** the access range. Use it when the protected carveout is larger than the slice you are touching, so an alias landing elsewhere in the carveout (outside your current window) is still caught.
- **`--allow-fenced-alias`** acts on a fenced alias anyway (a non-fenced alias is still preferred when one exists; only cells with *no* escaping alias fall back). For `dram_dump` this restores the pre-fence-check behavior — read it, usually get fence-fill. For `dram_poke` it is almost always a no-op: the fence drops the write and the read-back verify then fails, so it is useful only together with `--no-verify`, and only for research.

Rejections and skips are summarized at end-of-run and logged to stderr with the same throttle as holes (first 8, then powers of two), so a multi-million-dword run cannot flood the terminal. A 16 MB dump of a 2 GB-config PSP/fTPM carveout, for example, reports the unreachable low-2 KiB-of-each-page half as holes instead of claiming a full read.

---

## Two semantic layers: flip args vs. absolute state

The toolchain talks about controller state two ways, and the distinction matters:

- The kernel ioctl (`DRAM_RW`) and the low-level CLI tools (`dram_alias`, `dram_read`) take **XOR flip args**: `--do-swizzle 1` means "during this access, invert D18F2x94[22] from whatever the BIOS default is."
- The high-level pipeline (`gather_aliases.py`, `unspaghettify.py`, the `.jsonl` and `.map` files, `dram_dump`, `dram_poke`) speaks in **absolute MC state**: `fw_*` is the BIOS default (read live via `dram_state`), `at_*` is the state during the bridge-mode access.

The two convert via `flip = at XOR fw`. The split matters because the absolute state is the invariant a map describes: if the BIOS default changes, the flip args needed to reproduce the same MC state change too, but the map's `at_*` doesn't.

An alias is only possible when `at` differs from `fw` in at least one bit — `at == fw` collapses bridge mode to the BIOS-default mapping and discovers nothing. The three productive at-states are any `(at_swizzle, at_bankswap)` that disagrees with `fw_*` in either bit alone or both.

---

## When a target is unreachable

A clean solve does not guarantee that your specific target is reachable. If `unspaghettify.py` finds the map but the inverse direction returns no candidates for `<target_pa>`, the target has no image under the current spaghettification function. This is a property of the controller state and DIMM layout, not a solver failure — `z3` will not "try harder." Escalate in this order:

**1. Re-collect under a different `(at_swizzle, at_bankswap)` combination.** Three productive at-states exist: any `(at_swizzle, at_bankswap)` that differs from the live `fw_*` in at least one bit produces a non-identity spaghettification. (When `at` equals `fw` the bridge collapses to the BIOS-default mapping and discovers nothing; see [Two semantic layers](#two-semantic-layers-flip-args-vs-absolute-state).) A target unreachable under one at-state may be reachable under another. Re-run `gather_aliases.py` / `gather_aliases_remote.py` with new `--at-swizzle` / `--at-bankswap`, then re-solve. The `_fw-s<W>b<S>_at-s<W>b<S>` log-filename convention exists precisely to keep these runs separable.

**2. Change the DIMM configuration.** If no toggle combination reaches the target on the current DIMMs, the next lever is the hardware itself. Three knobs, each of which alters the address bits that feed the controller's interleave hash and thereby what the toggles can permute:

- **DIMM count.** One DIMM vs. two changes channel and rank interleaving — different PA bits land in the hash, exposing different bits to swizzle/bankswap.
- **Total installed RAM crossing 4 GB.** Triggers MMIO hole remapping: the top of low DRAM is displaced above 4 GB, both shifting which PA bit positions are populated and changing which bits the controller hashes. Targets sitting near the hole boundary are particularly sensitive to this.
- **Per-DIMM size.** Determines which address bits fall below the hole versus above, which in turn changes the hash inputs.

**3. Accept that some targets are unreachable under every configuration.** Usually some combination of (toggle state, DIMM count, DIMM size, total RAM) reaches a given target. Not always: when the solved map is rank-deficient in the forward direction, certain output bits are constant or constrained, and target addresses whose bit pattern requires those constants to differ are unreachable. No toggle or DIMM change rescues them — only a deeper attack on the controller would.

---

## Under the hood

Developer-facing notes on how the pipeline works beneath the tools above.

### Kernel module: `spaghettify.ko`

Built from `kernel/spaghettify.c`. Exposes `/dev/spaghettify` and accepts ioctl commands defined in `kernel/spaghettify.h`:

| ioctl | purpose |
|---|---|
| `DRAM_RW` | Reads or writes one dword at a physical address via a UC mapping, with optional D18F2x94[22] BankSwizzleMode / D18F2xA8[20] BankSwap toggle applied around the access. |
| `DRAM_FIND` | Scans a PA range for a 32-bit value via ioremap. Used to detect where a written sentinel re-appears after controller reconfiguration. |
| `DRAM_SCRATCH_INFO` | Returns the base PA and size of a 16 KB block of normal RAM the module allocates at insmod and holds for its lifetime. Nothing else in the kernel touches it, so userspace (`dram_dump`, `dram_poke`) can use a cell within the block for the live-map calibration write without risking live kernel state. |
| `DRAM_STATE` | Read-only snapshot of D18F2 register state relevant to alias research (`BankSwizzleMode`, `BankSwap`, `BankAddrMap`, NB config-space anchor). No controller reconfiguration, exempt from the single-core guard. |

The shared map-loading, GF(2) inverse, calibration round-trip, scratch-region safe-PA picker, and fence-aware multi-map dispatch (`pick_map_fenced`) all live in `userspace/alias_map.h` and are used by both `dram_dump` and `dram_poke`.

### How `dram_alias` finds aliases

`dram_alias` drives two kernel ioctls per address:

- **`DRAM_RW` (write):** enables swizzle/bankswap in the D18F2 DRAM controller registers, writes a random magic value to physical address `pa`, then restores the original register state. Because the write occurs while the controller is reconfigured, the magic lands in DRAM cell `swizzle(adjust(pa))` rather than `adjust(pa)`.
- **`DRAM_FIND`:** in normal (unmodified) mode, scans the mask-guided candidate address space for the magic. When found at `found_at_pa`, the match condition is
  ```
  adjust(found_at_pa)  ==  swizzle(adjust(pa))
  ```
  where `adjust` applies the MMIO hole correction — subtracting the hole size from any address ≥ the hole start, to produce the contiguous DRAM address that the memory controller actually sees.

The tool logs `found <magic> @ <found_at_pa> (alias: <pa> -> <found_at_pa>)`, and `unspaghettify.py` consumes those lines to recover the spaghettification function. The search mask encodes which PA bits are remapped under the write-phase controller state, so only those bits need iterating.

### Labeling: `pa1` and `pa2`

`unspaghettify.py` parses each alias pair as:

- **`pa1` = `pa`** (the write target) — a normal physical address. It was written to while the DRAM controller was in the swizzled/spaghettified state, but the physical address value itself is unremarkable. It is the **input** to the spaghettification function. `pa1` is not itself "spaghettified" — swizzle does not change the physical address, only which DRAM cell that address resolves to.
- **`pa2` = `found_at_pa`** — another normal physical address. `adjust(pa2)` equals the spaghettified DRAM cell address, i.e., the **output** of the spaghettification applied to `pa1`.

The solver finds the XOR mapping `f` such that `f(adjust(pa1)) = adjust(pa2)`, which is the forward spaghettification function. Both addresses require MMIO hole correction before the bit comparison is meaningful: for large-RAM configurations, either or both may be remapped above 4 GB.

---

## Notes

- **`analysis/build_alias_mask.py`** is superseded (kept for offline re-analysis of historical logs): it XOR-folds alias pairs from a log to compute the search mask, which `gather_aliases.py --mask-mode dynamic` (the default) now does in-process as aliases are collected.
- The `mask` argument to `dram_alias` is hardware-specific and tied to the at-state used during discovery. `gather_aliases.py` derives it dynamically (see [The pipeline at a glance](#the-pipeline-at-a-glance)); for direct `dram_alias` invocations, see the reference mask in the [alias-and-read example](#alias-and-read-without-the-python-layer).
- The PCI MMIO config base address (`0xf8000000` on Family 16h, `0xf0000000` on Family 19h) is read from MSR `0xc0010058` and must match the target platform in `kernel/spaghettify.c` (`MMIO_CFG_BASE`).
- `DRAM_RW` modifies live memory controller state during the access. Expect system instability; have a power-cycle path ready.
