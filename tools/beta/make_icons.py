#!/usr/bin/env python3
"""Make the beta's icon files from the mainline icons.

The beta keeps the Q's shape, the white Q and the cyan arcs. Only the purple plate turns orange,
so a tester with stock QGroundControl sees two different icons. The variants are written to
`tools/beta/icons/` and `BetaSpec` copies each one over its mainline file in the beta branch.
Mainline icons are never edited.

Example:
    uv run --frozen --project tools python tools/beta/make_icons.py

Needs Pillow (a `tools` dependency) and, to read the mainline .icns, macOS `iconutil`.
Run it again after a mainline icon changes.
"""

from __future__ import annotations

import io
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

# Imported only for its side effect: it installs the CI error and debug hooks.
import _bootstrap as _bootstrap
from common.file_traversal import find_repo_root
from PIL import IcoImagePlugin, Image

PURPLE = (0x4B, 0x2C, 0x6D)
ORANGE = (0xDF, 0x85, 0x40)
ORANGE_HEX = "#{:02X}{:02X}{:02X}".format(*ORANGE)
WHITE = (255, 255, 255)
CYAN = (0x5E, 0xCB, 0xF1)
BLACK = (0, 0, 0)
# A pixel this close to white or cyan is not plate when finding the plate shade.
_FOREGROUND_RADIUS = 60
# A pixel further than this from every plate/foreground blend is left alone.
_MIX_RESIDUAL = 25

ICON_DIR = "tools/beta/icons"
# (mainline source, variant file name under ICON_DIR). BetaSpec copies each variant over its source.
ICONS = (
    ("deploy/windows/WindowsQGC.ico", "WindowsQGC.ico"),
    ("resources/icons/qgroundcontrol.ico", "qgroundcontrol.ico"),
    ("deploy/macos/qgroundcontrol.icns", "qgroundcontrol.icns"),
    ("deploy/linux/QGroundControl_256.png", "QGroundControl_256.png"),
    ("deploy/linux/QGroundControl.svg", "QGroundControl.svg"),
)

_RGB = tuple[int, int, int]


def _dist2(a: _RGB, b: _RGB) -> float:
    return float(sum((x - y) ** 2 for x, y in zip(a, b, strict=True)))


def _plate_shade(raw: bytes) -> _RGB:
    """The most common opaque colour that is not white or cyan: this image's plate."""
    counts: dict[_RGB, int] = {}
    for i in range(0, len(raw), 4):
        if raw[i + 3] < 250:
            continue
        key = (raw[i], raw[i + 1], raw[i + 2])
        if _dist2(key, WHITE) < _FOREGROUND_RADIUS**2 or _dist2(key, CYAN) < _FOREGROUND_RADIUS**2:
            continue
        counts[key] = counts.get(key, 0) + 1
    return max(counts, key=lambda k: counts[k]) if counts else PURPLE


def _recolor_pixel(rgb: _RGB, plate: _RGB = PURPLE) -> _RGB:
    """Unmix *rgb* as t*plate + (1-t)*foreground and swap the plate share for orange.

    The foreground is whichever of white, cyan and black leaves the smaller residual. A shaded plate pixel
    is a plate/black blend and keeps its shade. A pixel no blend explains is left unchanged. A plate pixel
    becomes ORANGE exactly, white and cyan stay exact, an antialiased edge keeps its blend.
    """
    best_t, best_residual = 0.0, None
    for fg in (WHITE, CYAN, BLACK):
        axis = tuple(p - f for p, f in zip(plate, fg, strict=True))
        norm = sum(a * a for a in axis)
        if norm == 0:
            continue  # the measured plate equals this foreground: no axis to project on
        rel = tuple(c - f for c, f in zip(rgb, fg, strict=True))
        t = min(1.0, max(0.0, sum(r * a for r, a in zip(rel, axis, strict=True)) / norm))
        residual = sum((r - t * a) ** 2 for r, a in zip(rel, axis, strict=True))
        if best_residual is None or residual < best_residual:
            best_t, best_residual = t, residual
    if best_residual is None or best_residual > _MIX_RESIDUAL**2:
        return rgb  # not a plate/foreground mix, such as a drop-shadow pixel
    red, green, blue = (
        min(255, max(0, round(c + best_t * (o - p))))
        for c, o, p in zip(rgb, ORANGE, plate, strict=True)
    )
    return red, green, blue


def recolor(image: Image.Image) -> Image.Image:
    """Return a copy of *image* with its purple plate turned orange; alpha is untouched."""
    rgba = image.convert("RGBA")
    raw = rgba.tobytes()
    plate = _plate_shade(raw)
    cache: dict[_RGB, _RGB] = {}
    out = bytearray(len(raw))
    for i in range(0, len(raw), 4):
        key = (raw[i], raw[i + 1], raw[i + 2])
        if key not in cache:
            cache[key] = _recolor_pixel(key, plate)
        out[i : i + 3] = bytes(cache[key])
        out[i + 3] = raw[i + 3]
    return Image.frombytes("RGBA", rgba.size, bytes(out))


def ico_frames(path: Path) -> dict[int, Image.Image]:
    """Each size of an .ico, from its highest bit depth entry, as an RGBA image."""
    ico = IcoImagePlugin.IcoFile(path.open("rb"))
    best: dict[int, int] = {}
    for entry in ico.entry:
        best[entry.width] = max(best.get(entry.width, 0), entry.bpp)
    return {w: ico.getimage((w, w), bpp).convert("RGBA") for w, bpp in sorted(best.items())}


def _make_ico(src: Path, dest: Path) -> None:
    """Recolour every size at its native size. Only 32-bit frames are written: the source's
    4-bit and 8-bit duplicates of 16, 32 and 48 collapse into one 32-bit frame per size."""
    frames = [recolor(image) for image in ico_frames(src).values()]
    biggest = frames[-1]
    biggest.save(dest, format="ICO", sizes=[f.size for f in frames], append_images=frames[:-1])


def icns_frames(path: Path) -> dict[int, Image.Image]:
    """Each square size of an .icns at 1x, as an RGBA image, unpacked with `iconutil` (macOS only).

    Pillow decodes the legacy 16/32/48 types of the mainline file without their alpha, so it
    cannot be used here.
    """
    frames = {}
    with tempfile.TemporaryDirectory() as tmp:
        iconset = Path(tmp) / "x.iconset"
        subprocess.run(["iconutil", "-c", "iconset", str(path), "-o", str(iconset)], check=True)
        for png in iconset.glob("icon_*x*.png"):
            width = int(png.stem.split("_")[1].split("x")[0])
            if "@" not in png.stem:
                with Image.open(png) as image:
                    frames[width] = image.convert("RGBA")
    return dict(sorted(frames.items()))


# Chunk types of an .icns by pixel size: PNG for 128 and up, `ARGB` (run-length coded channels)
# for 16 and 32, as `iconutil` writes them. `iconutil` reads a PNG chunk at 16 or 32 as raw
# pixels, so those two sizes cannot be PNG. A 48x48 frame has no such chunk, so the beta drops it.
_ICNS_PNG_TYPES = {128: b"ic07", 256: b"ic08", 512: b"ic09"}
_ICNS_ARGB_TYPES = {16: b"ic04", 32: b"ic05"}


def _icns_rle(channel: bytes) -> bytes:
    """Run-length code one 8-bit channel the way an .icns does: runs of 3-130 and literals of 1-128."""
    out = bytearray()
    i = 0
    while i < len(channel):
        run = 1
        while i + run < len(channel) and channel[i + run] == channel[i] and run < 130:
            run += 1
        if run >= 3:
            out += bytes([run - 3 + 128, channel[i]])
            i += run
            continue
        start = i
        while i < len(channel) and i - start < 128:
            ahead = 1
            while i + ahead < len(channel) and channel[i + ahead] == channel[i] and ahead < 3:
                ahead += 1
            if ahead >= 3:
                break
            i += 1
        out += bytes([i - start - 1]) + channel[start:i]
    return bytes(out)


def _icns_chunk(size: int, image: Image.Image) -> bytes:
    if size in _ICNS_PNG_TYPES:
        png = io.BytesIO()
        image.save(png, format="PNG", optimize=True)
        kind, data = _ICNS_PNG_TYPES[size], png.getvalue()
    else:
        raw = bytearray(image.convert("RGBA").tobytes())
        # The ARGB chunks hold premultiplied colour: `iconutil` divides by alpha when it reads one.
        for i in range(0, len(raw), 4):
            for c in range(3):
                raw[i + c] = round(raw[i + c] * raw[i + 3] / 255)
        kind = _ICNS_ARGB_TYPES[size]
        data = b"ARGB" + b"".join(_icns_rle(bytes(raw[c::4])) for c in (3, 0, 1, 2))
    return kind + struct.pack(">I", len(data) + 8) + data


def _make_icns(src: Path, dest: Path) -> None:
    """Recolour each size at its native size and write the .icns directly, one chunk per size.

    `iconutil -c icns` was tried and rejected: it wrote the 16 and 32 pixel sizes only as 2x
    entries, and its pack and unpack round trip rewrote the colour of low-alpha edge pixels.
    """
    body = b"".join(
        _icns_chunk(size, recolor(image))
        for size, image in icns_frames(src).items()
        if size in _ICNS_PNG_TYPES or size in _ICNS_ARGB_TYPES
    )
    dest.write_bytes(b"icns" + struct.pack(">I", len(body) + 8) + body)


def _make_png(src: Path, dest: Path) -> None:
    with Image.open(src) as image:
        recolor(image).save(dest, format="PNG", optimize=True)


def _make_svg(src: Path, dest: Path) -> None:
    text = src.read_text(encoding="utf-8")
    new, count = re.subn(re.escape("#4b2c6d"), ORANGE_HEX.lower(), text, flags=re.IGNORECASE)
    if not count:
        raise SystemExit(f"{src}: no purple fill to replace")
    dest.write_text(new, encoding="utf-8")


_MAKERS = {".ico": _make_ico, ".icns": _make_icns, ".png": _make_png, ".svg": _make_svg}


def make_icons(root: Path, icons: tuple[tuple[str, str], ...] = ICONS) -> list[Path]:
    """Write the variants of *icons* under *root*/tools/beta/icons and return the paths."""
    out_dir = root / ICON_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    written = []
    for src_rel, name in icons:
        dest = out_dir / name
        _MAKERS[dest.suffix](root / src_rel, dest)
        written.append(dest)
    return written


def main() -> int:
    for path in make_icons(find_repo_root()):
        print(f"wrote {path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
