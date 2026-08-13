# Tool for recovering the physical->spaghettified address mapping used by the DRAM controller.
# The controller transforms physical addresses into "spaghettified" addresses in two steps:
#   1. MMIO hole correction: x86 reserves a chunk of physical address space below 4GB for
#      MMIO devices; the northbridge removes this gap before routing addresses to DRAM by
#      subtracting the hole size from any address that falls above the hole start.
#   2. Swizzling: the corrected address bits are rearranged and XOR-mixed into a new layout.
# This is driven by DRAM bank organization:
#   - Bank bits are derived from physical address bits (e.g., A13-A21)
#   - Swizzling = XOR-based mixing of address bits to distribute bank selection
#   - Bank swapping = replacing bank bits with low-order bits
#   - Interleaving = distributing memory across DIMMs using selected address bits
#
# The MMIO hole start address X is unknown; we enumerate candidate values at
# MMIO_HOLE_GRANULARITY steps and run the boolean solver on each. Pre-computing the
# adjusted addresses as concrete integers (rather than making X symbolic) keeps the
# inner solver in pure boolean SAT, matching the original performance.
#
# Goal: find a succinct representation of the physical<->spaghettified address mapping.
# Most bits are 1:1 (spaghettified bit N = physical bit N); the exceptions are bits that
# are XOR-mixed with one or more other physical bits. The complete mapping is:
#   spaghettified_bit[i] = XOR of a subset of physical bits (solved per-bit by Z3)
#   physical_addr        = spaghettified_addr + mmio_hole  (if above hole start)
# Once the solver converges, --demo-render renders this as a binary matrix (rows = spaghettified
# bit index, columns = physical bit index) so the XOR structure is immediately visible.
#
# Usage: cat ../data/aliases/1x1gb_s0_b0.jsonl | python3 unspaghettify.py [--progress]

from z3 import And, Bool, BoolVal, Extract, If, Or, Solver, is_true, sat, unknown
from itertools import combinations
import argparse
import atexit
import glob
import json
import os
import random
import select
import shutil
import subprocess
import sys
import re
import termios
import threading
import time
import tty

try:
    import numpy as np
    from PIL import Image as _PIL_Image

    _image_deps = True
except ImportError:
    _image_deps = False

BITS = 34
FOUR_GB = 1 << 32
MMIO_HOLE_GRANULARITY = 0x00800000  # expected alignment of the mmio hole start address
# (per docs, DramHoleOffset[31:23])
PROGRESS_INTERVAL = 1  # show updated map after every N new aliases (with --progress)
UNSAT_PAUSE_SECONDS = (
    1.0  # how long to show [unsat] overlay before moving to the next candidate
)
SAT_HOLD_FRAMES = 6  # extra demo-render frames duplicated to hold the [sat] overlay

# --- Live map visualization settings (used with --progress) ---
COLOR_DOTS = True  # True: color dot cells by stability; False: keep all dots dim gray
DURATION_THRESHOLDS = [
    3,
    8,
    16,
    32,
]  # frame counts at which color steps up (red→orange→yellow→green→bright green)
_COLORS_RED_BLUE = [
    "\033[91m",  # bright red   — just changed / highly unstable
    "\033[33m",  # orange
    "\033[93m",  # yellow
    "\033[34m",  # blue
    "\033[94m",  # bright blue  — longest-running / most stable
]
_COLORS_RED_GREEN = [
    "\033[91m",  # bright red   — just changed / highly unstable
    "\033[33m",  # orange
    "\033[93m",  # yellow
    "\033[32m",  # green
    "\033[92m",  # bright green — longest-running / most stable
]
DURATION_COLORS = _COLORS_RED_GREEN
_DIM_DOT = "\033[2;37m"  # dot color when COLOR_DOTS=False
_RESET = "\033[0m"

# --- Composite frame rendering ---
_IMAGE_BG = (18, 18, 18)
_IMAGE_FG = (200, 200, 200)
_ANSI_PALETTE = {
    "91": (255, 80, 80),
    "33": (210, 140, 0),
    "93": (220, 220, 60),
    "32": (50, 200, 50),
    "92": (80, 255, 80),
    "34": (80, 120, 255),
    "94": (150, 170, 255),
    "2;37": (110, 110, 110),
    "91;1": (255, 80, 80),
    "92;1": (80, 255, 80),
}


def pa_bit(addr, bit):
    """Extract bit position `bit` from plain integer physical address `addr`."""
    return bool(addr & (1 << bit))


def bv_bit(bv, bit):
    """Extract bit position `bit` from Z3 BitVec `bv` as a 1-bit Z3 expression."""
    return Extract(bit, bit, bv)


class IncrementalAliasSolver:
    """Per-bit Z3 solvers that accept alias pairs one at a time.

    Each spa_bit gets its own Solver. Fixed constraints (xor_mask shape and the
    unexplored-bit rules) are added once at construction. Each call to add_alias()
    appends only the new pair's constraints. Z3 retains learned clauses between
    check() calls on the same Solver, so each successive check is cheaper than
    rebuilding from scratch.
    """

    def __init__(self, unexplored_bits, show_stats=True):
        self._solvers = []
        self._xor_masks = []
        self._n = 0  # number of alias pairs added so far
        self._show_stats = show_stats

        for spa_bit in range(BITS):
            s = Solver()
            if show_stats:
                s.set("timeout", 100)

            # xor_mask[i] is True if adjusted physical bit i contributes (via XOR) to spa_bit
            xor_mask = [Bool("xor_mask_%d" % i) for i in range(BITS)]
            s.add(Or([xor_mask[i] for i in range(BITS)]))

            if spa_bit in unexplored_bits:
                # No variation to learn from: force identity mapping for this bit
                s.add(And([xor_mask[i] == (spa_bit == i) for i in range(BITS)]))
            else:
                # Unexplored physical bits cannot contribute to an explored spaghettified bit
                s.add(And([xor_mask[i] == False for i in unexplored_bits]))

            self._solvers.append(s)
            self._xor_masks.append(xor_mask)

    def add_alias(self, adj_pa1, adj_pa2):
        """Append one alias pair's constraints to all per-bit solvers."""
        k = self._n
        self._n += 1
        for spa_bit in range(BITS):
            # Encode the adjusted physical address as a Z3 boolean vector
            pa_bits = [Bool("pa_%d_%d" % (i, k)) for i in range(BITS)]
            self._solvers[spa_bit].add(
                And([pa_bits[i] == pa_bit(adj_pa1, i) for i in range(BITS)])
            )

            # Compute the XOR of adjusted bits selected by xor_mask
            xor_result = BoolVal(False)
            for i in range(BITS):
                xor_result = If(
                    self._xor_masks[spa_bit][i], pa_bits[i] ^ xor_result, xor_result
                )

            # The spaghettified bit must match the corresponding bit of the (adjusted) pa2
            self._solvers[spa_bit].add(xor_result == pa_bit(adj_pa2, spa_bit))

    def check(self):
        """Check all per-bit solvers. Returns (solution_list, is_sat).

        solution_list[i] is the list of physical bit indices that XOR to produce spa_bit i.
        Returns early with is_sat=False on the first unsatisfiable spa_bit; Z3 retains
        learned clauses from all prior check() calls on each solver.
        Each solver has a 100ms timeout; on unknown the solver is retried and stats are
        refreshed so the display updates live without any cross-thread solver access.
        """
        solution = []
        for spa_bit in range(BITS):
            while True:
                result = self._solvers[spa_bit].check()
                if result == sat:
                    model = self._solvers[spa_bit].model()
                    solution.append(
                        [i for i in range(BITS) if model[self._xor_masks[spa_bit][i]]]
                    )
                    break
                elif result == unknown:
                    if self._show_stats:
                        _cached_stats.update(self.get_stats())
                else:
                    return solution, False
        return solution, True

    def get_stats(self):
        totals = {}
        for s in self._solvers:
            try:
                for k, v in s.statistics():
                    if isinstance(v, (int, float)):
                        totals[k] = totals.get(k, 0) + v
            except Exception:
                pass
        return totals


_duration_matrix = [[0] * BITS for _ in range(BITS)]
_state_matrix = [[False] * BITS for _ in range(BITS)]


def _duration_color(duration):
    for threshold, color in zip(DURATION_THRESHOLDS, DURATION_COLORS):
        if duration < threshold:
            return color
    return DURATION_COLORS[-1]


def reset_duration_tracking():
    global _duration_matrix, _state_matrix
    _duration_matrix = [[0] * BITS for _ in range(BITS)]
    _state_matrix = [[False] * BITS for _ in range(BITS)]


def format_exceptions(solution, mmio_hole_start):
    """Single-line condensed summary of non-identity spa↔pa bit mappings."""
    parts = []
    if mmio_hole_start != FOUR_GB:
        parts.append("h=0x%x" % mmio_hole_start)
    for j in range(len(solution)):
        if solution[j] != [j]:
            parts.append("%d=%s" % (j, "^".join(str(i) for i in solution[j])))
    return " ".join(parts) if parts else "identity"


# --- GF(2) map utilities for image generation ---


def xor_masks_from_solution(solution):
    """Convert z3 solution list to a list of integer bitmasks (one per spa bit).
    Bits not yet in solution fall back to identity."""
    return [
        sum(1 << i for i in (solution[j] if j < len(solution) else [j]))
        for j in range(BITS)
    ]


def xor_masks_from_string(s):
    """Parse a format_exceptions() string into xor_masks (identity for unspecified bits)."""
    masks = [1 << i for i in range(BITS)]
    for part in s.split():
        if "=" not in part or part.startswith("h="):
            continue
        eq = part.index("=")
        spa = int(part[:eq])
        masks[spa] = sum(1 << int(b) for b in part[eq + 1 :].split("^"))
    return masks


def invert_xor_map(masks):
    """Return a pseudo-inverse GF(2) map via Gaussian elimination.

    For rank-deficient maps (some input bits lost, or output bits duplicated),
    unrecoverable output bits are zeroed rather than raising.
    """
    L, R = list(masks), [1 << i for i in range(BITS)]
    for col in range(BITS):
        piv = next((r for r in range(col, BITS) if L[r] & (1 << col)), None)
        if piv is None:
            continue  # pa[col] is unrecoverable; leave its inverse row as-is for now
        L[col], L[piv] = L[piv], L[col]
        R[col], R[piv] = R[piv], R[col]
        for row in range(BITS):
            if row != col and L[row] & (1 << col):
                L[row] ^= L[col]
                R[row] ^= R[col]
    for row in range(BITS):
        if L[row] == 0:
            R[row] = 0  # redundant spa bit — contributes nothing to pa reconstruction
    return R


def compose_xor_maps(inner, outer):
    """Return the GF(2) map equivalent to outer(inner(x))."""
    result = []
    for out_bit in range(BITS):
        m = 0
        for j in range(BITS):
            if outer[out_bit] & (1 << j):
                m ^= inner[j]
        result.append(m)
    return result


def inverse_transform(inv_masks, addr):
    """Apply the inverse of a GF(2) map to a single adjusted address integer."""
    result = 0
    for bit in range(BITS):
        if bin(addr & inv_masks[bit]).count("1") & 1:
            result |= 1 << bit
    return result


def forward_transform(solution, addr):
    """Apply z3's current solution map to a single adjusted address integer."""
    masks = xor_masks_from_solution(solution)
    result = 0
    for bit in range(BITS):
        if bin(addr & masks[bit]).count("1") & 1:
            result |= 1 << bit
    return result


def _ansi_to_segments(line):
    """Parse ANSI-escaped text into [(text, rgb), ...] segments."""
    segments, pos, color = [], 0, _IMAGE_FG
    for m in re.finditer(r"\033\[([0-9;]*)m", line):
        if m.start() > pos:
            segments.append((line[pos : m.start()], color))
        code = m.group(1)
        color = (
            _ANSI_PALETTE.get(code, _IMAGE_FG) if code not in ("0", "") else _IMAGE_FG
        )
        pos = m.end()
    if pos < len(line):
        segments.append((line[pos:], color))
    return segments


def _image_font(size=13):
    """Load a monospace PIL font, falling back to the bitmap default."""
    from PIL import ImageFont

    for path in (
        "/System/Library/Fonts/Menlo.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/Library/Fonts/Courier New.ttf",
        "/System/Library/Fonts/Courier.ttc",
    ):
        try:
            return ImageFont.truetype(path, size)
        except Exception:
            pass
    return ImageFont.load_default()


def _map_to_pil(map_lines, font_size=13):
    """Render ANSI-colored map lines to a PIL RGB image."""
    from PIL import Image, ImageDraw

    font = _image_font(font_size)
    try:
        cw = max(1, int(font.getlength("X")))
    except AttributeError:
        cw = font_size
    lh = font_size + 4
    stripped = [re.sub(r"\033\[[0-9;]*m", "", l) for l in map_lines]
    w = max((len(l) for l in stripped), default=0) * cw + 24
    h = len(map_lines) * lh + 24
    img = Image.new("RGB", (w, h), _IMAGE_BG)
    draw = ImageDraw.Draw(img)
    for row, line in enumerate(map_lines):
        y, x = 12 + row * lh, 12
        for text, color in _ansi_to_segments(line):
            if not text:
                continue
            draw.text((x, y), text, font=font, fill=color)
            try:
                x += int(font.getlength(text))
            except AttributeError:
                x += len(text) * cw
    return img


def _generate_gradient_source(num_pixels):
    """Default source 'image': grayscale ramp packed as RGB (R=G=B=gray)."""
    gray = (np.arange(num_pixels) * 255 // max(1, num_pixels - 1)).astype(np.uint8)
    return np.stack([gray, gray, gray], axis=-1)


_source_pixels_cache = {}


def _source_pixels(source_image, width, height, crop=True):
    """Return an (num_pixels, 3) uint8 RGB array for the given source.

    source_image=None yields the synthetic gradient. A PIL Image is resized to
    (width, height) and converted to RGB. When crop is True (default), the image
    is first center-cropped to the target aspect ratio so the resize does not
    distort it. Resizes are cached since the per-frame geometry is constant for
    a given run.
    """
    if source_image is None:
        return _generate_gradient_source(width * height)
    key = (id(source_image), width, height, crop)
    cached = _source_pixels_cache.get(key)
    if cached is not None:
        return cached
    img = source_image
    if crop:
        src_w, src_h = img.size
        # Pick the largest centered rectangle of the target aspect ratio that fits.
        # Compare src_w * height vs src_h * width to avoid float division.
        if src_w * height > src_h * width:
            new_w = (src_h * width) // height
            left = (src_w - new_w) // 2
            img = img.crop((left, 0, left + new_w, src_h))
        elif src_w * height < src_h * width:
            new_h = (src_w * height) // width
            top = (src_h - new_h) // 2
            img = img.crop((0, top, src_w, top + new_h))
    resized = img.resize((width, height), _PIL_Image.LANCZOS).convert("RGB")
    arr = np.asarray(resized, dtype=np.uint8).reshape(width * height, 3)
    _source_pixels_cache[key] = arr
    return arr


def _memory_image_pil(
    current_solution,
    target_inv_masks,
    width,
    height,
    render_bits=BITS,
    source_image=None,
    source_crop=True,
    bit_window=None,
):
    """Compute and return the memory map as a PIL RGB image.

    Treats source_image as a linear in-memory RGB bitmap and renders what it would look
    like when read through the (partially-recovered) spaghettification. For each output
    pixel position i we form an address addrs[i], apply composed = current_solution ∘
    target_inv to it, and use the result as an index into source_image. When
    current_solution matches the target the composition is identity and source_image
    appears unscrambled; partial solutions scatter pixels across the canvas.

    render_bits sets the upper bound of the address-space sweep: addrs span
    0..2^render_bits-1. Smaller values tile the source image (fewer distinct sample
    positions) and isolate the residual scrambling in the low-order bits.

    bit_window=(lo, hi) instead restricts the sweep to bits [lo, hi] inclusive: the
    pixel index enumerates only those bits (bits outside the window held at 0) and the
    same window is read back after the transform. This aims the whole frame at a chosen
    band of address bits, so a transform that only mixes mid-order bits (e.g. DRAM
    bank/row swizzling) fills the frame instead of scrambling sub-pixel. render_bits is
    ignored when bit_window is set.
    """
    num_pixels = width * height
    source_pixels = _source_pixels(source_image, width, height, crop=source_crop)

    composed = compose_xor_maps(
        target_inv_masks, xor_masks_from_solution(current_solution)
    )

    if bit_window is not None:
        lo, hi = bit_window
        span = 1 << (hi - lo + 1)  # number of distinct window values
        addrs = np.linspace(0, span - 1, num_pixels, dtype=np.int64) << np.int64(lo)
        out_bits = range(lo, hi + 1)
        read_shift, read_mask, divisor = np.int64(lo), np.int64(span - 1), span
    else:
        max_addr = (1 << render_bits) - 1
        addrs = np.linspace(0, max_addr, num_pixels, dtype=np.int64)
        out_bits = range(render_bits)
        read_shift, read_mask, divisor = np.int64(0), None, max_addr + 1

    lost = np.int64(sum(1 << j for j in out_bits if target_inv_masks[j] == 0))

    transformed = np.zeros(num_pixels, dtype=np.int64)
    for out_bit in out_bits:
        m = np.int64(composed[out_bit])
        if m == 0:
            continue
        x = addrs & m
        x ^= x >> np.int64(1)
        x ^= x >> np.int64(2)
        x ^= x >> np.int64(4)
        x ^= x >> np.int64(8)
        x ^= x >> np.int64(16)
        x ^= x >> np.int64(32)
        transformed |= (x & np.int64(1)) << np.int64(out_bit)
    transformed = (transformed & ~lost) | (addrs & lost)

    read = transformed >> read_shift
    if read_mask is not None:
        read = read & read_mask
    indices = (read * num_pixels) // divisor
    np.clip(indices, 0, num_pixels - 1, out=indices)
    output = source_pixels[indices]
    return _PIL_Image.fromarray(output.reshape(height, width, 3), "RGB")


def generate_memory_image(
    current_solution,
    target_inv_masks,
    width,
    height,
    path,
    render_bits=BITS,
    source_image=None,
    source_crop=True,
    bit_window=None,
):
    """Write a PNG showing source_image read through the current spaghettification estimate.

    When current_solution matches the target the composition is the identity and the
    source image is shown unmolested (defaults to a grayscale gradient). Partial/wrong
    solutions scatter pixels. Requires numpy and Pillow.

    For rank-deficient target maps (some pa bits lost, some spa bits duplicated), the
    pseudo-inverse cannot recover the lost bits; target_inv_masks[j]==0 marks them. The
    corresponding index bits fall back to the input address so they don't add scrambling
    on top of what the transform can't recover.
    """
    if not _image_deps:
        print(
            "warning: --demo-render requires numpy and Pillow (pip install numpy pillow)"
        )
        return
    _memory_image_pil(
        current_solution,
        target_inv_masks,
        width,
        height,
        render_bits,
        source_image,
        source_crop,
        bit_window,
    ).save(path)


def generate_composite_frame(
    map_lines,
    current_solution,
    target_inv_masks,
    frame_width,
    frame_height,
    path,
    render_bits=BITS,
    font_size=13,
    source_image=None,
    source_mode="crop",
    bit_window=None,
):
    """Write a side-by-side PNG of the rendered ASCII map and the memory image.

    frame_width and frame_height describe the target final output dimensions.
    The ASCII map is scaled to frame_height; the memory image fills the remaining width.

    source_mode controls how the source image is fitted to the memory panel:
      "crop"    — center-crop the source to the panel's aspect ratio, then resize.
      "stretch" — resize directly to the panel, distorting the aspect ratio.
      "fit"     — preserve the source aspect ratio by sizing the memory panel from
                  the source's dimensions at frame_height; frame_width is ignored.
    """
    if not _image_deps:
        print(
            "warning: --demo-render requires numpy and Pillow (pip install numpy pillow)"
        )
        return
    from PIL import Image

    gap = 16
    asc = _map_to_pil(map_lines, font_size=font_size)
    asc_scale = frame_height / asc.height
    asc_w = max(1, int(asc.width * asc_scale))
    asc = asc.resize((asc_w, frame_height), Image.LANCZOS)
    if source_mode == "fit" and source_image is not None:
        mem_w = max(1, round(source_image.width * frame_height / source_image.height))
    else:
        if frame_width is None:
            frame_width = 2 * asc_w + gap
        mem_w = max(1, frame_width - gap - asc_w)
    mem = _memory_image_pil(
        current_solution,
        target_inv_masks,
        mem_w,
        frame_height,
        render_bits,
        source_image,
        source_crop=(source_mode != "stretch"),
        bit_window=bit_window,
    )
    w = asc.width + gap + mem.width
    h = frame_height
    w += w % 2  # libx264 requires even dimensions
    h += h % 2
    out = Image.new("RGB", (w, h), _IMAGE_BG)
    out.paste(asc, (0, 0))
    out.paste(mem.convert("RGB"), (asc.width + gap, 0))
    out.save(path)


def render_map(solution, footnote=""):
    """Return a list of strings for the bit-mapping matrix.

    solution may be shorter than BITS (partial solve); missing rows are shown as '?'.
    Each cell (X or dot) is colored by how long it has held its current state —
    red when recently changed, green when stable.
    """
    solution_sets = [set(row) for row in solution]
    for i in range(BITS):
        for j in range(BITS):
            is_x = i < len(solution) and j in solution_sets[i]
            if is_x != _state_matrix[i][j]:
                _duration_matrix[i][j] = 1
                _state_matrix[i][j] = is_x
            else:
                _duration_matrix[i][j] += 1

    x_title = "physical address".center(2 * BITS + 1)
    y_title = "spaghettified address".center(BITS)
    _border = "─" * (2 * BITS - 1)
    lines = [
        "       " + x_title,
        "",
        "        " + " ".join([str(i // 10) for i in range(BITS)]),
        "        " + " ".join([str(i % 10) for i in range(BITS)]),
        "       ┌" + _border + "┐",
    ]
    for i in range(BITS):
        parts = []
        for j in range(BITS):
            if i >= len(solution):
                parts.append(_DIM_DOT + "?" + _RESET)
            elif _state_matrix[i][j]:
                parts.append(_duration_color(_duration_matrix[i][j]) + "▪" + _RESET)
            elif COLOR_DOTS:
                parts.append(_duration_color(_duration_matrix[i][j]) + "·" + _RESET)
            else:
                parts.append(_DIM_DOT + "·" + _RESET)
        lines.append(" %c  %2d │" % (y_title[i], i) + " ".join(parts) + "│")
    _bottom = "       └" + _border + "┘"
    lines.append(_bottom)
    lines.extend(
        ("       " + line).center(len(_bottom)) for line in footnote.split("\n")
    )
    return lines


_prev_map_lines = 0
_display_lock = threading.Lock()
_cached_map_lines = []
_cached_stats = {
    "conflicts": 0,
    "decisions": 0,
    "propagations": 0,
    "restarts": 0,
    "memory": 0.0,
}
_solve_start = None
_solve_total_start = None

_quit_requested = False
_tty_fd = None
_orig_termios = None


def _fmt_stat(n, width=7):
    n = int(n)
    s = str(n)
    if len(s) <= width:
        return s.rjust(width)
    for div, sfx in [(10**9, "G"), (10**6, "M"), (10**3, "K")]:
        if n >= div:
            abbr = "%.1f%s" % (n / div, sfx)
            if len(abbr) <= width:
                return abbr.rjust(width)
            return ("%d%s" % (n // div, sfx)).rjust(width)[:width]
    return s[:width]


def _fmt_mem(mb, width=7):
    if mb >= 1024:
        return ("%.1fg" % (mb / 1024)).rjust(width)[:width]
    if mb >= 1:
        return ("%.1fm" % mb).rjust(width)[:width]
    return ("%dk" % int(mb * 1024)).rjust(width)[:width]


def _overlay_stats_and_timer(lines, stats):
    """Insert z3 stats line with right-aligned timer after the bottom border."""
    _D = _DIM_DOT
    _N = _RESET
    c = _fmt_stat(int(stats.get("conflicts", 0)), 6)
    d = _fmt_stat(int(stats.get("decisions", 0)), 6)
    p = _fmt_stat(int(stats.get("propagations", 0)), 6)
    r = _fmt_stat(int(stats.get("restarts", 0)), 6)
    m = _fmt_mem(float(stats.get("memory", 0.0)), 6)

    stats_visible = "z3: c:%s d:%s p:%s r:%s m:%s" % (c, d, p, r, m)

    now = time.time()
    timer = "[+%s/%s]" % (
        _fmt_elapsed(now - _solve_start),
        _fmt_elapsed(now - _solve_total_start),
    )

    padding = max(0, 2 * BITS - len(stats_visible) - len(timer))

    stats_colored = (
        "z3: "
        + _D
        + "c:"
        + _N
        + c
        + " "
        + _D
        + "d:"
        + _N
        + d
        + " "
        + _D
        + "p:"
        + _N
        + p
        + " "
        + _D
        + "r:"
        + _N
        + r
        + " "
        + _D
        + "m:"
        + _N
        + m
    )

    stats_line = " " * 8 + stats_colored + " " * padding + timer

    bottom_idx = 5 + BITS
    return lines[: bottom_idx + 1] + [stats_line] + lines[bottom_idx + 1 :]


def _fmt_elapsed(elapsed):
    ms = int((elapsed % 1) * 1000)
    m, s = divmod(int(elapsed), 60)
    return "%d:%02d.%03d" % (m, s, ms) if m else "%d.%03d" % (s, ms)


def _write_map(lines):
    global _prev_map_lines
    buf = []
    if _prev_map_lines > 0:
        buf.append("\033[%dA" % _prev_map_lines)
    for line in lines:
        buf.append("\r" + line + "\033[K\n")
    for _ in range(_prev_map_lines - len(lines)):
        buf.append("\r\033[K\n")
    sys.stdout.write("".join(buf))
    sys.stdout.flush()
    _prev_map_lines = max(len(lines), _prev_map_lines)


def _overlay_timer(lines):
    """Return lines with elapsed timer right-aligned on lines[-2]."""
    now = time.time()
    t = "[+%s/%s]" % (
        _fmt_elapsed(now - _solve_start),
        _fmt_elapsed(now - _solve_total_start),
    )
    line = lines[-2]
    return lines[:-2] + [line[: len(line) - len(t)] + t] + [lines[-1]]


def display_map(lines, stats=None):
    """Print map lines, overwriting the previous display_map output in-place."""
    global _cached_map_lines, _cached_stats, _solve_start, _solve_total_start
    with _display_lock:
        _cached_map_lines = list(lines)
        if stats is not None:
            _cached_stats = stats
        _solve_start = time.time()
        if _solve_total_start is None:
            _solve_total_start = _solve_start
            sys.stdout.write("\033[?25l")
            sys.stdout.flush()
        _write_map(
            _overlay_stats_and_timer(_cached_map_lines, _cached_stats)
            if show_stats
            else _overlay_timer(_cached_map_lines)
        )


def _overlay_unsat(lines):
    """Return lines with '[unsat]' stamped in bright red at the center of the matrix."""
    matrix_start = 5  # indices 0-4 are: x-title, blank, tens-row, ones-row, top-border
    center_row = matrix_start + BITS // 2
    if center_row >= len(lines):
        return lines
    orig = lines[center_row]
    sep = orig.index("│") + 1
    content_width = 2 * BITS - 1
    colored_msg = "\033[91;1m" + "[unsat]".center(content_width) + "\033[0m"
    result = list(lines)
    result[center_row] = orig[:sep] + colored_msg + "│"
    return result


def display_unsat_pause(lines, duration=UNSAT_PAUSE_SECONDS):
    """Show the map with [unsat] overlaid in the matrix center, hold for `duration` seconds."""
    global _cached_map_lines, _solve_start, _solve_total_start
    unsat_lines = _overlay_unsat(lines)
    with _display_lock:
        _cached_map_lines = unsat_lines
        _solve_start = time.time()
        if _solve_total_start is None:
            _solve_total_start = _solve_start
        _write_map(
            _overlay_stats_and_timer(unsat_lines, _cached_stats)
            if show_stats
            else _overlay_timer(unsat_lines)
        )
    end = time.time() + duration
    while time.time() < end and not _quit_requested:
        time.sleep(0.05)


def _overlay_sat(lines):
    """Return lines with '[sat]' stamped in bright green at the center of the matrix."""
    matrix_start = 5
    center_row = matrix_start + BITS // 2
    if center_row >= len(lines):
        return lines
    orig = lines[center_row]
    sep = orig.index("│") + 1
    content_width = 2 * BITS - 1
    colored_msg = "\033[92;1m" + "[sat]".center(content_width) + "\033[0m"
    result = list(lines)
    result[center_row] = orig[:sep] + colored_msg + "│"
    return result


def display_sat_pause(lines, duration=UNSAT_PAUSE_SECONDS):
    """Show the map with [sat] overlaid in the matrix center, hold for `duration` seconds."""
    global _cached_map_lines, _solve_start, _solve_total_start
    sat_lines = _overlay_sat(lines)
    with _display_lock:
        _cached_map_lines = sat_lines
        _solve_start = time.time()
        if _solve_total_start is None:
            _solve_total_start = _solve_start
        _write_map(
            _overlay_stats_and_timer(sat_lines, _cached_stats)
            if show_stats
            else _overlay_timer(sat_lines)
        )
    end = time.time() + duration
    while time.time() < end and not _quit_requested:
        time.sleep(0.05)


def _timer_loop():
    while True:
        time.sleep(0.1)
        with _display_lock:
            if len(_cached_map_lines) >= 2 and _solve_start is not None:
                _write_map(
                    _overlay_stats_and_timer(_cached_map_lines, _cached_stats)
                    if show_stats
                    else _overlay_timer(_cached_map_lines)
                )


def _restore_terminal():
    global _tty_fd, _orig_termios
    sys.stdout.write("\033[?25h")
    sys.stdout.flush()
    if _tty_fd is not None and _orig_termios is not None:
        try:
            termios.tcsetattr(_tty_fd, termios.TCSADRAIN, _orig_termios)
        except Exception:
            pass
    if _tty_fd is not None:
        try:
            os.close(_tty_fd)
        except Exception:
            pass
    _tty_fd = None
    _orig_termios = None


def _quit_listener_loop():
    global _quit_requested
    while not _quit_requested:
        try:
            r, _, _ = select.select([_tty_fd], [], [], 0.1)
            if r and os.read(_tty_fd, 1).lower() == b"q":
                _quit_requested = True
        except Exception:
            break


def _start_quit_listener():
    global _tty_fd, _orig_termios
    try:
        _tty_fd = os.open("/dev/tty", os.O_RDONLY)
        _orig_termios = termios.tcgetattr(_tty_fd)
        tty.setcbreak(_tty_fd)
        atexit.register(_restore_terminal)
        threading.Thread(target=_quit_listener_loop, daemon=True).start()
    except Exception:
        pass


# --- Parse arguments ---
parser = argparse.ArgumentParser(
    description="Recover DRAM spaghettification mapping from alias pairs."
)
parser.add_argument(
    "--target-pa",
    type=lambda x: int(x, 0),
    default=None,
    metavar="PA",
    help="Physical address to look up (hex or decimal)",
)
parser.add_argument(
    "--progress",
    action="store_true",
    help="Show live map updates as aliases are added to the model",
)
parser.add_argument(
    "--color-speed",
    type=float,
    default=1.0,
    metavar="F",
    help="Compress (F<1) or stretch (F>1) the duration→color curve by raising "
    "each threshold in %s to the power F (with a monotonic floor so bands "
    "stay distinct). F=1 is unchanged; F=0.8 gives [2,5,9,16] — red barely "
    "moves while the green tail tightens, useful when [sat] arrives before "
    "cells have settled past yellow" % DURATION_THRESHOLDS,
)
parser.add_argument(
    "--no-stats",
    action="store_true",
    help="Disable Z3 statistics collection and sidebar display",
)
parser.add_argument(
    "--max-aliases",
    type=int,
    default=None,
    metavar="N",
    help="Use only the first N aliases from the input (extras are discarded)",
)
parser.add_argument(
    "--demo-render",
    metavar="PATH",
    default=None,
    help="Write side-by-side composite frames to PATH and encode render.mp4 on exit",
)
parser.add_argument(
    "--demo-render-target",
    metavar="SOLUTION",
    default=None,
    help="Known target solution in format_exceptions format (e.g. '8=13^16^19 13=8'); "
    "used as the pre-transform inverse so the image unscrambles when solved",
)
parser.add_argument(
    "--demo-render-width",
    type=int,
    default=None,
    metavar="W",
    help="Width of the final rendered frame in pixels; "
    "defaults to twice the ASCII map width so both panels are equal size",
)
parser.add_argument(
    "--demo-render-height",
    type=int,
    default=800,
    metavar="H",
    help="Height of the final rendered frame in pixels (default 1200); "
    "the ASCII map is scaled to this height",
)
parser.add_argument(
    "--demo-render-bits",
    type=int,
    default=BITS,
    metavar="N",
    help="Width of the address-space sweep used for rendering (default %d); "
    "smaller values tile the source image and isolate residual "
    "scrambling in the low-order bits" % BITS,
)
parser.add_argument(
    "--demo-render-bit-window",
    type=int,
    nargs=2,
    default=None,
    metavar=("LO", "HI"),
    help="Restrict the rendered address sweep to bits [LO, HI] inclusive: the pixel "
    "index enumerates only those bits (bits outside the window held at 0) and the "
    "same window is read back after the transform. Aims the whole frame at a chosen "
    "band of address bits so a transform that only mixes mid-order bits (e.g. DRAM "
    "bank/row swizzling) fills the frame instead of scrambling sub-pixel. Overrides "
    "--demo-render-bits for the sweep",
)
parser.add_argument(
    "--demo-render-still",
    metavar="PATH",
    default=None,
    help="Render a single maximally-scrambled memory image (the pre-solve state, no "
    "ASCII matrix) of --demo-render-image read through --demo-render-target, write it "
    "to PATH, then exit. Does not read stdin or run the solver; honors "
    "--demo-render-bit-window / --demo-render-bits / --demo-render-height / "
    "--demo-render-image-mode",
)
parser.add_argument(
    "--demo-render-no-map",
    action="store_true",
    help="In --demo-render output, emit only the memory panel (omit the ASCII "
    "bit-mapping matrix and its stats/[sat] overlays)",
)
parser.add_argument(
    "--demo-render-image",
    metavar="PATH",
    default=None,
    help="Path to a source image (resized to the memory panel's dimensions) "
    "to render as if it were the in-memory bitmap; defaults to a "
    "grayscale gradient when omitted",
)
parser.add_argument(
    "--demo-render-image-mode",
    choices=("crop", "stretch", "fit"),
    default="crop",
    help="How to fit --demo-render-image to the memory panel: "
    "'crop' (default) center-crops to the panel's aspect ratio before resizing; "
    "'stretch' resizes directly without preserving the aspect ratio (may distort); "
    "'fit' preserves the source aspect ratio by scaling its height to the frame and "
    "sizing the memory panel from its width (--demo-render-width is ignored)",
)
parser.add_argument(
    "--demo-render-no-sat",
    action="store_true",
    help="Suppress the [sat] center overlay (and its %d-frame hold) in --demo-render output"
    % SAT_HOLD_FRAMES,
)
parser.add_argument(
    "--demo-render-no-stats",
    action="store_true",
    help="Suppress the z3 stats / timer line in --demo-render output",
)
parser.add_argument(
    "--equations",
    action="store_true",
    help="Print map equations (e.g. '8=13^16^19 13=8') after each new alias "
    "instead of the live matrix display",
)
parser.add_argument(
    "--save-map",
    metavar="PATH",
    default=None,
    help="On a successful solve, write the alias map to PATH for use by "
    "userspace/dram_dump. The fw_*/at_* platform-state header is read "
    "from the input log's ram_probed preamble.",
)
args = parser.parse_args()
if args.color_speed != 1.0:
    if args.color_speed <= 0:
        parser.error("--color-speed must be > 0")
    _scaled = []
    _prev = 0
    for _t in DURATION_THRESHOLDS:
        _v = max(_prev + 1, round(_t ** args.color_speed))
        _scaled.append(_v)
        _prev = _v
    DURATION_THRESHOLDS = _scaled
target_pa = args.target_pa
show_progress = args.progress
show_equations = args.equations
show_stats = not args.no_stats
render_path = args.demo_render
render_width = args.demo_render_width
render_height = args.demo_render_height
render_bits = args.demo_render_bits
render_image_path = args.demo_render_image
render_image_mode = args.demo_render_image_mode
render_bit_window = args.demo_render_bit_window
if render_bit_window is not None:
    _lo, _hi = render_bit_window
    if not (0 <= _lo <= _hi < BITS):
        parser.error(
            "--demo-render-bit-window LO HI must satisfy 0 <= LO <= HI < %d" % BITS
        )
render_source = None
_render_frame = 0


def _encode_render():
    if _render_frame == 0:
        return
    out = os.path.join(render_path, "render.mp4")
    cmd = [
        "ffmpeg",
        "-y",
        "-framerate",
        "5",
        "-i",
        os.path.join(render_path, "frame_%06d.png"),
        "-vcodec",
        "libx264",
        "-pix_fmt",
        "yuv420p",
        out,
    ]
    print("encoding %d frames -> %s" % (_render_frame, out))
    try:
        subprocess.run(cmd, check=True)
        print("render saved to %s" % out)
    except FileNotFoundError:
        print("ffmpeg not found; frames are in %s" % render_path)
    except subprocess.CalledProcessError as e:
        print("ffmpeg failed (exit %d); frames are in %s" % (e.returncode, render_path))


if render_path:
    if os.path.exists(render_path) and not os.path.isdir(render_path):
        parser.error("--demo-render PATH must be a directory, not a file")
    os.makedirs(render_path, exist_ok=True)
    for _stale in glob.glob(os.path.join(render_path, "frame_*.png")):
        os.remove(_stale)
    show_equations = True
    atexit.register(_encode_render)

if render_image_path:
    if not _image_deps:
        parser.error(
            "--demo-render-image requires numpy and Pillow (pip install numpy pillow)"
        )
    try:
        render_source = _PIL_Image.open(render_image_path)
        render_source.load()
    except Exception as e:
        parser.error(
            "--demo-render-image: failed to load %s: %s" % (render_image_path, e)
        )


def _render_next_path():
    global _render_frame
    p = os.path.join(render_path, "frame_%06d.png" % _render_frame)
    _render_frame += 1
    return p


def _still_panel_size():
    """Return (width, height) for a standalone memory panel (no ASCII map).

    Mirrors generate_composite_frame's 'fit' sizing: height is --demo-render-height,
    and width follows the source's aspect ratio unless --demo-render-width forces it.
    Both dimensions are rounded up to even so the frames can be encoded by libx264
    (which rejects odd dimensions) in --demo-render-no-map mode.
    """
    h = render_height
    if render_width and not (render_image_mode == "fit" and render_source is not None):
        w = render_width
    elif render_source is not None:
        w = max(1, round(render_source.width * h / render_source.height))
    else:
        w = h
    return w + (w % 2), h + (h % 2)


def _emit_demo_frame(map_lines, current_solution, stats, is_sat_frame=False):
    """Render one frame for --demo-render, with overlays applied.

    Mirrors the terminal display: the z3 stats / timer line is appended below the
    matrix (unless --demo-render-no-stats), and on the completion frame the [sat]
    center overlay is stamped and the frame is duplicated SAT_HOLD_FRAMES extra
    times so the solved state lingers in the encoded video.

    With --demo-render-no-map the ASCII matrix is dropped entirely and only the
    memory panel is written; the stats/[sat] overlays (which stamp onto the matrix)
    do not apply, but the SAT_HOLD_FRAMES duplication still holds the solved image.
    """
    show_sat = is_sat_frame and not args.demo_render_no_sat
    first_path = _render_next_path()
    if args.demo_render_no_map:
        w, h = _still_panel_size()
        generate_memory_image(
            current_solution,
            target_inv_masks,
            w,
            h,
            first_path,
            render_bits,
            source_image=render_source,
            source_crop=(render_image_mode != "stretch"),
            bit_window=render_bit_window,
        )
    else:
        overlayed = map_lines
        if not args.demo_render_no_stats:
            overlayed = _overlay_stats_and_timer(overlayed, stats)
        if show_sat:
            overlayed = _overlay_sat(overlayed)
        generate_composite_frame(
            overlayed,
            current_solution,
            target_inv_masks,
            render_width,
            render_height,
            first_path,
            render_bits,
            source_image=render_source,
            source_mode=render_image_mode,
            bit_window=render_bit_window,
        )
    if show_sat and os.path.exists(first_path):
        for _ in range(SAT_HOLD_FRAMES):
            shutil.copy(first_path, _render_next_path())


target_inv_masks = (
    invert_xor_map(xor_masks_from_string(args.demo_render_target))
    if args.demo_render_target
    else [1 << i for i in range(BITS)]
)

# --- One-shot still render ---
# Renders the fully-scrambled memory image (current_solution empty => composition is
# just target_inv) and exits, without reading stdin or invoking the solver. This is the
# "before z3 resolves the translation" view; a bare memory panel (no ASCII matrix).
if args.demo_render_still:
    if not _image_deps:
        parser.error(
            "--demo-render-still requires numpy and Pillow (pip install numpy pillow)"
        )
    _sw, _sh = _still_panel_size()
    _still_dir = os.path.dirname(os.path.abspath(args.demo_render_still))
    os.makedirs(_still_dir, exist_ok=True)
    generate_memory_image(
        [],  # empty solution => fully scrambled (composition == target_inv)
        target_inv_masks,
        _sw,
        _sh,
        args.demo_render_still,
        render_bits,
        source_image=render_source,
        source_crop=(render_image_mode != "stretch"),
        bit_window=render_bit_window,
    )
    print(
        "wrote scrambled still (%dx%d, %s) to %s"
        % (
            _sw,
            _sh,
            ("bit-window %d-%d" % tuple(render_bit_window))
            if render_bit_window
            else ("bits 0-%d" % (render_bits - 1)),
            args.demo_render_still,
        )
    )
    sys.exit(0)

_start_quit_listener()
if show_progress:
    threading.Thread(target=_timer_loop, daemon=True).start()


# --- Parse alias pairs from stdin ---
# An alias pair (pa1, pa2) is two physical addresses that map to the same DRAM row.
# The bit differences between pa1 and pa2 reveal how the spaghettification works.
#
# Input format: newline-delimited JSON records emitted by gather_aliases[_remote].py.
# The first informative event is "ram_probed", whose fields carry the platform
# fingerprint (fw_swizzle/fw_bankswap/fw_bank_addr_map) and the MC state during
# collection (at_swizzle/at_bankswap).  Per-probe records look like:
#   {"event":"probe","target":"00c523c8","alias":"00c561c8","magic":"14ce3c03", ...}
# Misses set "alias":null and are skipped here.  Session events (connect, reboot,
# mask_update, ...) and non-JSON noise lines are also skipped.  Optional fields
# (restore, samples, mask, at_swizzle, at_bankswap) aren't used by the solver —
# accessed via .get() where they appear.
print("importing known aliases...")
aliases = []
preamble = {}
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        rec = json.loads(line)
    except json.JSONDecodeError:
        continue
    if not isinstance(rec, dict):
        continue
    if rec.get("event") == "ram_probed":
        # Only the FIRST ram_probed counts — later ones (from re-attached
        # log runs) would clobber the platform fingerprint that's already
        # consistent with the alias pairs above.
        if not preamble:
            preamble = rec
        continue
    if rec.get("event") != "probe":
        continue
    target = rec.get("target")
    alias = rec.get("alias")
    if not target or alias is None:
        continue
    aliases.append((int(target, 16), int(alias, 16)))


# --- Validate: discard alias pairs with duplicate source addresses ---
# A pa1 appearing in multiple pairs would give conflicting constraints.
print("validating aliases...")
pa2s_by_pa1 = {}
for pa1, pa2 in aliases:
    pa2s_by_pa1.setdefault(pa1, []).append(pa2)

unique_aliases = []
reported = set()
for pa1, pa2 in aliases:
    dests = pa2s_by_pa1[pa1]
    if len(dests) > 1:
        if pa1 not in reported:
            reported.add(pa1)
            print(
                "warning: ignoring duplicate alias %x with conflicting destinations: %s"
                % (pa1, ", ".join("%x" % p for p in dests))
            )
    else:
        unique_aliases.append((pa1, pa2))

aliases = unique_aliases

if args.max_aliases is not None and len(aliases) > args.max_aliases:
    aliases = aliases[: args.max_aliases]


# --- Solve: enumerate MMIO hole candidates, recover spaghettification mapping ---
# For each candidate hole start X, physical addresses >= X are shifted down by the hole
# size (4GB - X), producing concrete adjusted addresses. The boolean solver then finds
# the XOR combination of adjusted bits that produces each spaghettified bit. The first X
# that yields a consistent mapping across all bits is accepted.
#
# Bits that are constant across all adjusted alias pairs provide no information; for these
# we fall back to an identity mapping (spaghettified bit i = physical bit i).
print("solving...")

# Seed the elapsed-time baseline for the demo-render stats overlay. In --progress
# mode display_map() does this; in --demo-render-only mode nothing else would set
# them, and _overlay_stats_and_timer would crash on None.
if render_path and _solve_total_start is None:
    _solve_total_start = time.time()

solution = None
mmio_hole_start = None
winning_unexplored_bits = None

# Pre-compute hole candidates in binary subdivision order so round hole sizes
# (2GB, 1GB, 512MB, ...) are tried before finer intermediates at each level.
hole_candidates = [FOUR_GB]  # hole_size=0 (no correction) checked first
seen = {0}
step = FOUR_GB // 2
while step >= MMIO_HOLE_GRANULARITY:
    for hole_size in range(step, FOUR_GB, step):
        if hole_size not in seen:
            seen.add(hole_size)
            hole_candidates.append(FOUR_GB - hole_size)
    step //= 2

for x_candidate in hole_candidates:
    if show_progress:
        reset_duration_tracking()
    if render_path:
        _solve_start = time.time()
    hole_size = FOUR_GB - x_candidate

    # Apply hole correction to both addresses; mask to BITS width for unsigned wraparound safety.
    def adjust(pa):
        return (pa - hole_size) & ((1 << BITS) - 1) if pa >= x_candidate else pa

    adjusted_aliases = [(adjust(pa1), adjust(pa2)) for pa1, pa2 in aliases]

    # Identify bits that are constant across all adjusted pairs — no variation to learn from.
    if adjusted_aliases:
        unexplored_bits = [
            i
            for i in range(BITS)
            if all(
                pa_bit(a1, i) == pa_bit(a2, i) == pa_bit(adjusted_aliases[0][0], i)
                for a1, a2 in adjusted_aliases
            )
        ]
    else:
        unexplored_bits = list(range(BITS))

    _hole_str = "mmio hole: 0x%x-0x%x" % (x_candidate, x_candidate + hole_size - 1)

    if not show_progress and not show_equations:
        print(
            "  trying mmio hole 0x%x-0x%x ..."
            % (x_candidate, x_candidate + hole_size - 1),
            end=" ",
            flush=True,
        )

    inc_solver = IncrementalAliasSolver(unexplored_bits, show_stats=show_stats)
    n = len(adjusted_aliases)
    candidate_solution = []
    candidate_sat = True

    for k, (adj_pa1, adj_pa2) in enumerate(adjusted_aliases):
        if _quit_requested:
            break
        inc_solver.add_alias(adj_pa1, adj_pa2)

        if (k + 1) % PROGRESS_INTERVAL != 0 and k != n - 1:
            continue

        # Incremental check — runs in every mode so the solver accumulates learned
        # clauses, phase savings, and VSIDS activity across the easy early instances.
        # Without this, a cold solve over all n aliases hits CDCL's worst case on the
        # XOR system and effectively never returns.
        candidate_solution, candidate_sat = inc_solver.check()
        is_complete = k == n - 1
        status = (
            " sat"
            if is_complete and candidate_sat
            else " unsat" if not candidate_sat else ""
        )

        if show_progress:
            _left = "aliases solved: %d / %d%s" % (k + 1, n, status)
            rendered = render_map(
                candidate_solution,
                " "
                + _left
                + " " * (2 * BITS - len(_left) - len(_hole_str))
                + _hole_str,
            )
            display_map(rendered, stats=inc_solver.get_stats())
            if render_path:
                _emit_demo_frame(
                    rendered,
                    candidate_solution,
                    inc_solver.get_stats(),
                    is_sat_frame=(is_complete and candidate_sat),
                )
            if not candidate_sat:
                display_unsat_pause(rendered)
            elif is_complete:
                display_sat_pause(rendered)
        elif show_equations:
            eq_str = format_exceptions(candidate_solution, x_candidate)
            print("[%d/%d%s] %s" % (k + 1, n, status, eq_str), flush=True)
            if render_path:
                _left = "aliases solved: %d / %d%s" % (k + 1, n, status)
                _eqn_map = render_map(
                    candidate_solution,
                    " "
                    + _left
                    + " " * (2 * BITS - len(_left) - len(_hole_str))
                    + _hole_str,
                )
                _emit_demo_frame(
                    _eqn_map,
                    candidate_solution,
                    inc_solver.get_stats(),
                    is_sat_frame=(is_complete and candidate_sat),
                )

        if not candidate_sat:
            break

    # n==0 edge case: the loop never ran, so no incremental check fired. Do one now
    # so each mode still emits its terminal status line.
    if n == 0:
        candidate_solution, candidate_sat = inc_solver.check()
        if show_progress:
            _left = "aliases solved: 0 / 0 %s" % ("sat" if candidate_sat else "unsat")
            display_map(
                render_map(
                    candidate_solution,
                    " "
                    + _left
                    + " " * (2 * BITS - len(_left) - len(_hole_str))
                    + _hole_str,
                ),
                stats=inc_solver.get_stats(),
            )
        elif show_equations:
            eq_str = format_exceptions(candidate_solution, x_candidate)
            print(
                "[0/0 %s] %s" % ("sat" if candidate_sat else "unsat", eq_str),
                flush=True,
            )

    if not show_progress and not show_equations:
        print("sat" if candidate_sat else "unsat")

    if _quit_requested:
        break

    if candidate_sat:
        mmio_hole_start = x_candidate
        solution = candidate_solution
        winning_unexplored_bits = unexplored_bits
        break

if _quit_requested:
    sys.exit(0)

if solution is None:
    print(
        "no solution found (%d candidates searched, granularity 0x%x)"
        % (len(hole_candidates), MMIO_HOLE_GRANULARITY)
    )
    sys.exit(1)


# --- Print results ---
print()
print(format_exceptions(solution, mmio_hole_start))
print()
print("mmio hole: start=0x%x  size=0x%x" % (mmio_hole_start, FOUR_GB - mmio_hole_start))
print()

for j in range(BITS):
    formula = ["pa[%d]" % i for i in solution[j]]
    tag = " [unexplored]" if j in winning_unexplored_bits else ""
    print("spa[%d] = %s%s" % (j, " ^ ".join(formula), tag))


# --- Persist the solution for downstream tools (userspace/dram_dump) ---
# The map is the only thing those tools need from this script — z3 is not on the read
# path. Format is line-oriented text so a small C parser can consume it.
if args.save_map is not None:
    required = ("fw_swizzle", "fw_bankswap", "at_swizzle", "at_bankswap")
    missing = [k for k in required if k not in preamble]
    if missing:
        sys.exit(
            "--save-map: input log is missing %s in its ram_probed preamble; "
            "this looks like a pre-v2 jsonl. Run scripts/migrate_v1_to_v2.py "
            "on it first." % ", ".join(missing))
    with open(args.save_map, "w") as f:
        f.write("# spaghettify alias map (saved by analysis/unspaghettify.py)\n")
        f.write("version 2\n")
        f.write("bits %d\n" % BITS)
        f.write("fw_swizzle %d\n"  % preamble["fw_swizzle"])
        f.write("fw_bankswap %d\n" % preamble["fw_bankswap"])
        if "fw_bank_addr_map" in preamble:
            # Stored as a hex string in the preamble; re-emit in canonical 8-hex form.
            f.write("fw_bank_addr_map 0x%08x\n"
                    % int(preamble["fw_bank_addr_map"], 16))
        f.write("at_swizzle %d\n"  % preamble["at_swizzle"])
        f.write("at_bankswap %d\n" % preamble["at_bankswap"])
        f.write("mmio_hole_start 0x%x\n" % mmio_hole_start)
        for j in range(BITS):
            bits = " ".join(str(i) for i in solution[j])
            f.write("solution %d %s\n" % (j, bits))
    print()
    print("saved alias map to %s" % args.save_map)


# --- Print mapping as a matrix ---
# Rows = spaghettified address bits; columns = physical address bits.
# 'X' at position (row, col) means physical bit col contributes (via XOR) to spaghettified bit row.
print()
x_title = "physical address".center(2 * BITS)
y_title = "spaghettified address".center(BITS)
print("       " + x_title)
print()
print("       " + " ".join(["%d" % (i // 10) for i in range(BITS)]))
print("       " + " ".join(["%d" % (i - i // 10 * 10) for i in range(BITS)]))
for i in range(BITS):
    print(
        " %c  %2d " % (y_title[i], i)
        + " ".join(["X" if j in solution[i] else " " for j in range(BITS)])
    )


if target_pa is not None:
    print()
    hole_size = FOUR_GB - mmio_hole_start
    if mmio_hole_start <= target_pa < FOUR_GB:
        # Address falls in the MMIO hole — no DRAM mapping exists
        print(
            "0x%x is in the MMIO hole [0x%x, 0x%x); no spaghettified address"
            % (target_pa, mmio_hole_start, FOUR_GB)
        )
    else:
        adj_target = (
            (target_pa - hole_size) & ((1 << BITS) - 1)
            if target_pa >= mmio_hole_start
            else target_pa
        )
        spa_addr = 0
        for j in range(BITS):
            bit = False
            for i in solution[j]:
                bit ^= pa_bit(adj_target, i)
            if bit:
                spa_addr |= 1 << j
        print(
            "0x%x in the spaghettified view -> 0x%x in the normal view"
            % (target_pa, spa_addr)
        )

# --- Alias lookup for a target physical address ---
# Given a normal-mode physical address that cannot be accessed directly (e.g. T-SEG/SMRAM),
# finds the physical address P to access in the modified (spaghettified) view that resolves
# to the same DRAM cell — i.e., finds P such that swizzle(adjust(P)) = adjust(target_pa).
# This is the inverse of the forward spaghettification recovered above.
if target_pa is not None:
    print()
    hole_size = FOUR_GB - mmio_hole_start
    if mmio_hole_start <= target_pa < FOUR_GB:
        # Address falls in the MMIO hole — no DRAM cell here
        print(
            "0x%x is in the MMIO hole [0x%x, 0x%x); no DRAM mapping"
            % (target_pa, mmio_hole_start, FOUR_GB)
        )
    else:
        # Adjust target to get its DRAM cell address
        adj_target = (
            (target_pa - hole_size) & ((1 << BITS) - 1)
            if target_pa >= mmio_hole_start
            else target_pa
        )

        # Invert the spaghettification: find the adjusted physical address P such that
        # f(adj_P) = adj_target, i.e. the input to the XOR mapping that produces adj_target.
        s = Solver()
        input_bits = [Bool("in_%d" % i) for i in range(BITS)]
        for j in range(BITS):
            xor_result = BoolVal(False)
            for i in solution[j]:
                xor_result = xor_result ^ input_bits[i]
            s.add(xor_result == pa_bit(adj_target, j))

        # Enumerate all solutions — the spaghettification is not injective (some input
        # bits contribute to no output bit and are therefore free in the inverse), so
        # there may be multiple physical addresses in the modified view that all alias
        # to the same DRAM cell as target_pa. The number of solutions is 2^k where k
        # is the number of input bits absent from every output expression.
        aliases_found = []
        while s.check() == sat:
            model = s.model()
            adj_P = sum(
                (1 << i)
                for i in range(BITS)
                if is_true(model.eval(input_bits[i], model_completion=True))
            )
            aliases_found.append(adj_P)
            # Block this solution: require at least one input bit to differ
            s.add(
                Or(
                    [
                        input_bits[i]
                        != BoolVal(
                            is_true(model.eval(input_bits[i], model_completion=True))
                        )
                        for i in range(BITS)
                    ]
                )
            )

        if aliases_found:
            for adj_P in aliases_found:
                # Un-apply hole correction: adj_P >= mmio_hole_start means it came from above 4GB
                P = adj_P + hole_size if adj_P >= mmio_hole_start else adj_P
                print(
                    "to reach normal-mode 0x%x, access 0x%x in the spaghettified view"
                    % (target_pa, P)
                )
        else:
            print(
                "no address in the spaghettified view maps to 0x%x in the normal view"
                % target_pa
            )
