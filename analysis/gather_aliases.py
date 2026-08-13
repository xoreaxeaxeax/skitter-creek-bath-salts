# Drive userspace/dram_alias on the local target to collect alias pairs.
# Picks random physical addresses across the full RAM range and invokes the
# alias finder until --count aliases have been observed.
#
# For platforms where dram_alias hangs the system (DRAM controller
# reconfiguration can destabilize the box), use gather_aliases_remote.py,
# which wraps this same logic with SSH transport and switched-PDU recovery.

import argparse
import json
import random
import re
import subprocess
import sys
from pathlib import Path

# dram_alias --no-restore is not currently exposed by the wrapper
DO_RESTORE  = 1

# Default behavior: start with the wide mask, accumulate (pa1 ^ pa2) over
# every discovered alias, and switch the active MASK to the accumulated value
# once we've seen MASK_SWITCH_AFTER aliases.  Each alias contributes the bits
# that differ between its two addresses; ORing across aliases converges to
# the true set of "bits capable of changing".
#
# Choosing the threshold (coupon-collector-with-replacement):
#   Model: ~10 candidate bits; per alias, each candidate bit independently
#   appears in the XOR with probability p.  For 99% confidence all bits seen:
#     p=0.50  -> N ~  10   (matches the toy "ONE will change with 50% prob")
#     p=0.10  -> N ~  44
#     p=0.05  -> N ~  90
#     p=0.02  -> N ~ 228
#   Real hardware is non-uniform: a few bits dominate, others are rare.  200
#   covers down to roughly p~0.02 (rare-tail bit appearing in ~1/50 aliases),
#   at a cost of ~2 target reboots' worth of wide-mask probing -- cheap
#   insurance vs. converging to a too-tight mask that misses rare aliases.
MASK_SWITCH_AFTER = 200

# Reference alias-search masks from userspace/dram_alias.c, selected by probed
# installed RAM when --mask-mode=reference is passed.  These were observed on
# one or two platforms and aren't a reliable baseline -- the default dynamic
# behavior is preferred unless you already know your platform matches.
MASK_NO_HOLE = 0xe001ff00   # general < 4gb (no mmio hole)
MASK_HOLE    = 0x3e001ff00  # general >= 4gb (mmio hole above 4gb)

# dram_alias gets a random-sampling mode (samples > 0) when the mask is too
# wide for exhaustive enumeration to complete inside a single call.  Per-probe
# cost is ~tens of microseconds; this sizes a call comfortably under the
# remote SSH timeout while still producing enough hits per call for the
# accumulator to converge in a reasonable number of target reboots.
RANDOM_SAMPLES = 10000

# random-PA selection.  MAX_ADDRESS is probed at startup from the target's
# SMBIOS (2x installed DIMM bytes, to probe above the populated range for
# DRAM controller aliases).
PA_ALIGN = 0xfffffffffffffffc

# Default --count: comfortably past MASK_SWITCH_AFTER so dynamic mode actually
# engages.  Existing runs in data/ cluster around 200-300 aliases.
DEFAULT_COUNT = 250

REPO_ROOT = Path(__file__).resolve().parent.parent
DRAM_ALIAS_BIN = REPO_ROOT / "userspace" / "dram_alias"
DRAM_STATE_BIN = REPO_ROOT / "userspace" / "dram_state"
DATA_DIR = REPO_ROOT / "data"
ALIASES_DIR = DATA_DIR / "aliases"

# Match the dram_alias.c one-line-per-probe summary:
#   "00040700 -> 0004e000  m=3f9fe246  r=0"   (hit)
#   "3fb85edc -> --------  m=40333dbe  r=0"   (miss)
# Addresses can extend past 8 hex digits for >4GB targets, so the patterns
# accept any positive run of hex.
PROBE_HIT_RE  = re.compile(r"^([0-9a-f]+) -> ([0-9a-f]+)\s+m=([0-9a-f]+)\s+r=(\d+)\s*$")
PROBE_MISS_RE = re.compile(r"^([0-9a-f]+) -> -+\s+m=([0-9a-f]+)\s+r=(\d+)\s*$")


# ---- run log ----------------------------------------------------------------

class RunLog:
    """Dual-target logger.  stdout: terse human-readable; file: JSONL.

    The file is opened lazily so the auto-derived path (which depends on
    a successful RAM probe) can be supplied after some pre-probe events
    have already happened.  Events emitted before open*() get buffered and
    flushed on open; if open*() is never called, they stay on stdout only.
    """

    def __init__(self):
        self._fh = None
        self._path = None
        self._buffered = []

    @property
    def path(self):
        return self._path

    def open(self, path):
        self._path = Path(path)
        self._path.parent.mkdir(parents=True, exist_ok=True)
        self._fh = open(self._path, "a")
        for rec in self._buffered:
            self._write_json(rec)
        self._buffered = []
        return self._path

    def open_auto(self, dimm_bytes, fw_swizzle, fw_bankswap,
                  at_swizzle, at_bankswap):
        return self.open(derived_log_path(
            dimm_bytes, fw_swizzle, fw_bankswap, at_swizzle, at_bankswap))

    def _write_json(self, rec):
        if self._fh is not None:
            self._fh.write(json.dumps(rec) + "\n")
            self._fh.flush()
        else:
            self._buffered.append(rec)

    def _stdout(self, line):
        print(line, flush=True)

    def event(self, name, **fields):
        """Emit a named session event (connect, reboot, ram_probed, ...).

        Fields are rendered as `k=v` on stdout and merged into the JSON
        record alongside the event name.
        """
        if fields:
            details = " ".join("%s=%s" % (k, v) for k, v in fields.items())
            self._stdout("%s  %s" % (name, details))
        else:
            self._stdout(name)
        rec = {"event": name}
        rec.update(fields)
        self._write_json(rec)

    def probe(self, target, alias, magic, retries, **extra):
        """Emit one probe record.

        target/alias/magic are ints; alias may be None for a miss.  extra
        accepts at_swizzle/at_bankswap/restore/samples/mask/etc — anything
        the Python wrapper knows that should land in the JSON record.
        """
        alias_str = "%08x" % alias if alias is not None else "--------"
        retries_str = ("  r=%d" % retries) if retries else ""
        self._stdout("%08x -> %s  m=%08x%s" % (target, alias_str, magic, retries_str))
        rec = {
            "event": "probe",
            "target": "%08x" % target,
            "alias": "%08x" % alias if alias is not None else None,
            "magic": "%08x" % magic,
            "retries": retries,
        }
        rec.update(extra)
        self._write_json(rec)

    def info(self, msg):
        """Stdout-only informational line.

        Use event() for anything that should appear in the JSONL log.
        """
        self._stdout(msg)


# ---- shared helpers ---------------------------------------------------------

def add_common_args(parser):
    parser.add_argument(
        "--mask-mode",
        choices=("dynamic", "reference", "wide"),
        default="dynamic",
        help=(
            "how to choose the alias-search mask: 'dynamic' (default) starts "
            "wide and converges to (OR of observed pa1^pa2) after %d aliases; "
            "'reference' uses the platform-specific values from dram_alias.c "
            "(only safe if you know your platform matches); 'wide' uses "
            "2x-installed-RAM forever with random sampling per call"
            % MASK_SWITCH_AFTER
        ),
    )
    parser.add_argument(
        "-c", "--count",
        type=int,
        default=DEFAULT_COUNT,
        help="stop after this many aliases have been observed",
    )
    parser.add_argument(
        "--log",
        nargs="?",
        const="<auto>",
        default=None,
        metavar="PATH",
        help="record this run as JSONL.  Pass --log alone to auto-derive the "
             "path from RAM config and fw/at state "
             "(data/aliases/<ram>_fw-s<W>b<S>_at-s<W>b<S>.jsonl); pass an "
             "explicit PATH to override.",
    )
    parser.add_argument(
        "--at-swizzle",
        type=int,
        choices=(0, 1),
        default=None,
        metavar="{0,1}",
        help="ABSOLUTE D18F2x94[22] BankSwizzleMode value the MC should be in "
             "during the bridge-mode access (not a flip).  Defaults to the "
             "live BIOS-default value (i.e. no flip).",
    )
    parser.add_argument(
        "--at-bankswap",
        type=int,
        choices=(0, 1),
        default=None,
        metavar="{0,1}",
        help="ABSOLUTE D18F2xA8[20] BankSwap value the MC should be in during "
             "the bridge-mode access (not a flip).  Defaults to the live "
             "BIOS-default value (i.e. no flip).",
    )


def parse_installed_dimm_bytes(lines):
    """Per-DIMM sizes (bytes) from dmidecode --type 17 output.

    dmidecode prints "Size: <n> MB|GB|TB" for populated slots and
    "Size: No Module Installed" (or similar) for empty ones.
    """
    units = {"MB": 1 << 20, "GB": 1 << 30, "TB": 1 << 40}
    dimms = []
    for raw in lines:
        parts = raw.strip().split()
        if len(parts) >= 3 and parts[0] == "Size:" and parts[1].isdigit():
            n = int(parts[1]) * units.get(parts[2].upper(), 0)
            if n > 0:
                dimms.append(n)
    return dimms


def parse_dram_state_output(text):
    """Extract (fw_swizzle, fw_bankswap, fw_bank_addr_map) from `dram_state`.

    The C tool prints a labelled D18F2x80 line and a "current BIOS state:
    swizzle=N bankswap=N" line; we match those directly so a stable parse
    survives small format tweaks elsewhere in the output.
    """
    sw = bk = None
    bam = None
    for raw in text.splitlines():
        s = raw.strip()
        if s.startswith("D18F2x80 BankAddrMap:"):
            tok = s.split()[-1]
            bam = int(tok, 16)
        elif s.startswith("current BIOS state:"):
            for token in s.split():
                if token.startswith("swizzle="):
                    sw = int(token.split("=", 1)[1])
                elif token.startswith("bankswap="):
                    bk = int(token.split("=", 1)[1])
    if sw is None or bk is None or bam is None:
        return None
    return sw, bk, bam


def probe_fw_state_local():
    """Run `sudo userspace/dram_state` and return the parsed fw_* triple.

    Returns (fw_swizzle, fw_bankswap, fw_bank_addr_map), or None on failure.
    """
    result = subprocess.run(
        ["sudo", str(DRAM_STATE_BIN)],
        capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        return None
    return parse_dram_state_output(result.stdout)


def _size_label(n):
    """Format a DIMM size as e.g. '1gb', '512m', or '<n>b' as a fallback."""
    if n >= (1 << 30) and n % (1 << 30) == 0:
        return "%dgb" % (n >> 30)
    if n >= (1 << 20) and n % (1 << 20) == 0:
        return "%dm" % (n >> 20)
    return "%db" % n


def format_ram_config(dimm_bytes):
    """Encode a list of DIMM sizes as a filename-safe string.

    Examples:
      [1 GB]              -> "1x1gb"
      [1 GB, 1 GB]        -> "2x1gb"
      [4 GB, 4 GB]        -> "2x4gb"
      [2 GB, 1 GB]        -> "2gb_1gb"   (sorted descending)
      [4 GB, 2 GB, 1 GB]  -> "4gb_2gb_1gb"
      []                  -> "nodimm"
    """
    if not dimm_bytes:
        return "nodimm"
    sizes = sorted(dimm_bytes, reverse=True)
    if len(set(sizes)) == 1:
        return "%dx%s" % (len(sizes), _size_label(sizes[0]))
    return "_".join(_size_label(n) for n in sizes)


def derived_log_path(dimm_bytes, fw_swizzle, fw_bankswap,
                     at_swizzle, at_bankswap):
    name = "%s_fw-s%db%d_at-s%db%d.jsonl" % (
        format_ram_config(dimm_bytes),
        fw_swizzle, fw_bankswap,
        at_swizzle, at_bankswap)
    return ALIASES_DIR / name


def make_run_log(args):
    """Build a RunLog and, if --log PATH was explicit, open it now.

    A bare --log defers the open until a caller invokes open_auto() with the
    probed DIMM list.
    """
    run_log = RunLog()
    if args.log is not None and args.log != "<auto>":
        run_log.open(args.log)
    return run_log


def choose_initial_mask(installed_bytes, mask_mode):
    max_address = installed_bytes * 2 - 1
    if mask_mode == "reference":
        mask = MASK_HOLE if installed_bytes >= (4 << 30) else MASK_NO_HOLE
    else:
        mask = max_address
    return max_address, mask


def pick_pa(max_address):
    return random.randint(0, max_address) & PA_ALIGN


def samples_for(mask_mode, switched_to_dynamic):
    # samples=0 -> exhaustive (narrow masks); samples>0 -> random sampling
    # (wide masks, where exhaustive can't finish in time).
    if mask_mode == "reference" or (mask_mode == "dynamic" and switched_to_dynamic):
        return 0
    return RANDOM_SAMPLES


def resolve_at_state(args, fw):
    """Apply the default --at-* := fw_* rule and return (at_sw, at_bk)."""
    fw_sw, fw_bk, _ = fw
    at_sw = fw_sw if args.at_swizzle  is None else args.at_swizzle
    at_bk = fw_bk if args.at_bankswap is None else args.at_bankswap
    return at_sw, at_bk


def flips_for(fw_sw, fw_bk, at_sw, at_bk):
    """Convert (fw, at) absolute states into the XOR flip args dram_alias takes."""
    return (fw_sw ^ at_sw, fw_bk ^ at_bk)


def dram_alias_argv_tail(pa, mask, samples, flip_sw, flip_bk):
    return ("--pa 0x%08x --mask 0x%x --do-swizzle %d --do-bankswap %d "
            "--samples %d" % (pa, mask, flip_sw, flip_bk, samples))


class MaskState:
    def __init__(self, mask_mode, initial_mask):
        self.mask_mode = mask_mode
        self.mask = initial_mask
        self.accumulated_mask = 0
        self.aliases_seen = 0
        self.switched_to_dynamic = False

    @property
    def samples(self):
        return samples_for(self.mask_mode, self.switched_to_dynamic)

    def observe_hit(self, target, alias, run_log):
        """Record one alias hit; update accumulated mask state.

        Called once per successful (target, alias) pair parsed out of a
        dram_alias call.  Emits mask_update / mask_switch events when the
        accumulated bitmask grows or when the active search mask is swapped
        to the converged version.
        """
        self.aliases_seen += 1
        if self.mask_mode != "dynamic":
            return
        new_mask = self.accumulated_mask | (target ^ alias)
        if new_mask != self.accumulated_mask:
            self.accumulated_mask = new_mask
            run_log.event("mask_update",
                accumulated_mask="0x%x" % self.accumulated_mask,
                aliases_seen=self.aliases_seen)
        if self.aliases_seen >= MASK_SWITCH_AFTER:
            if not self.switched_to_dynamic:
                run_log.event("mask_switch",
                    aliases_seen=self.aliases_seen,
                    mask="0x%x" % self.accumulated_mask)
                self.switched_to_dynamic = True
            self.mask = self.accumulated_mask


def process_dram_alias_output(out, state, run_log, **extra):
    """Parse one batch of dram_alias stdout into probe records.

    Each output line is one summary line from the C tool — emit a probe
    record (which logs to stdout + JSONL) and, on a hit, update the
    accumulated mask state.

    extra is merged into each JSON probe record — typically at_swizzle,
    at_bankswap, restore, samples, mask for that call.
    """
    for raw in out.splitlines():
        line = raw.rstrip()
        if not line.strip():
            continue
        m = PROBE_HIT_RE.match(line)
        if m:
            target  = int(m.group(1), 16)
            alias   = int(m.group(2), 16)
            magic   = int(m.group(3), 16)
            retries = int(m.group(4))
            run_log.probe(target, alias, magic, retries, **extra)
            state.observe_hit(target, alias, run_log)
            continue
        m = PROBE_MISS_RE.match(line)
        if m:
            target  = int(m.group(1), 16)
            magic   = int(m.group(2), 16)
            retries = int(m.group(3))
            run_log.probe(target, None, magic, retries, **extra)
            continue
        # Anything else — driver errors, perror output, etc. — flow to stdout
        # so the operator sees it, but isn't recorded as a structured event.
        run_log.info(line)


# ---- local main -------------------------------------------------------------

def parse_args():
    parser = argparse.ArgumentParser(
        description=(
            "Drive userspace/dram_alias on the local machine to collect "
            "DRAM alias pairs."
        ),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    add_common_args(parser)
    return parser.parse_args()


def probe_installed_dimm_bytes_local():
    result = subprocess.run(
        ["sudo", "dmidecode", "--type", "17"],
        capture_output=True, text=True, check=False,
    )
    return parse_installed_dimm_bytes(result.stdout.splitlines())


def run_dram_alias_local(pa, mask, samples, flip_sw, flip_bk):
    cmd = ["sudo", str(DRAM_ALIAS_BIN),
           "--pa", "0x%08x" % pa,
           "--mask", "0x%x" % mask,
           "--do-swizzle", str(flip_sw),
           "--do-bankswap", str(flip_bk),
           "--samples", str(samples)]
    result = subprocess.run(cmd, capture_output=True, text=True, check=False)
    return result.stdout, result.stderr


def main():
    args = parse_args()
    run_log = make_run_log(args)

    fw = probe_fw_state_local()
    if fw is None:
        run_log.info("failed to probe live MC state via dram_state (need sudo); aborting")
        return 1
    fw_sw, fw_bk, fw_bam = fw
    at_sw, at_bk = resolve_at_state(args, fw)
    flip_sw, flip_bk = flips_for(fw_sw, fw_bk, at_sw, at_bk)

    dimms = probe_installed_dimm_bytes_local()
    if not dimms:
        run_log.info("failed to probe installed RAM via dmidecode (need sudo); aborting")
        return 1

    installed = sum(dimms)
    max_address, mask = choose_initial_mask(installed, args.mask_mode)
    state = MaskState(args.mask_mode, mask)

    if args.log == "<auto>":
        path = run_log.open_auto(dimms, fw_sw, fw_bk, at_sw, at_bk)
        run_log.event("log_opened", path=str(path))

    run_log.event("ram_probed",
        dimms=[_size_label(n) for n in sorted(dimms, reverse=True)],
        installed_bytes=installed,
        max_address="0x%x" % max_address,
        mask="0x%x" % state.mask,
        fw_swizzle=fw_sw,
        fw_bankswap=fw_bk,
        fw_bank_addr_map="0x%08x" % fw_bam,
        at_swizzle=at_sw,
        at_bankswap=at_bk)

    try:
        while state.aliases_seen < args.count:
            pa = pick_pa(max_address)
            samples = state.samples
            out, err = run_dram_alias_local(pa, state.mask, samples,
                                            flip_sw, flip_bk)
            process_dram_alias_output(out, state, run_log,
                at_swizzle=at_sw,
                at_bankswap=at_bk,
                restore=DO_RESTORE,
                samples=samples,
                mask="0x%x" % state.mask)
            if err.strip():
                run_log.info(err.rstrip())
    except KeyboardInterrupt:
        run_log.event("interrupted", aliases_seen=state.aliases_seen)
        return 130

    run_log.event("done", aliases_seen=state.aliases_seen)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
