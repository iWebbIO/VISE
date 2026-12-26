"""Build the UI kit's texture atlas and its glyph table.

Usage (Windows; Python standard library only):
    py -I scripts/make-ui-kit-atlas.py --ttf <font.ttf> [--face "Roboto Medium"] [--charset latin]
    py -I scripts/make-ui-kit-atlas.py --swf <gfxfontlib_efigs.gfx> --out <folder> [--charset latin]
        [--plain NAME] [--bold NAME] [--condensed NAME] [--heavy NAME] [--icons FILE]
    --icons FILE: the game's controller buttons, rasterised from its vector art
    (input_icons.gfx) as btn_a, btn_lb...

--ttf writes scripts/lib/ui_kit_atlas.png and scripts/lib/ui_kit_font.luau: the
kit's own atlas (white shapes and glyphs on transparent RGBA) and where each
shape and glyph sits in it, with glyph metrics. The glyphs are rasterised by
Windows GDI (grayscale antialiasing) from a font file loaded privately for this
process. The shipped atlas uses Roboto Medium (Apache License 2.0), which Dear
ImGui ships in misc/fonts and VISE already fetches as a build dependency.

--charset picks the scalars that are drawn: latin (the default: U+0020..U+007E
and the extras below), cyrillic (U+0400..U+04FF), cjk (U+3000..U+9FFF and
hangul U+AC00..U+D7AF), or all. cjk is tens of thousands of cells; the shipped
scripts/lib atlas stays latin so it remains under the 262144-byte Luau limit.

--swf is a test oracle only: players never run it. VISE builds the kit's
game atlas itself, in the game, from the game's own files (core/src/kit_atlas.cpp);
scripts/test-swf-raster.py --atlas checks that build against this one, made
from a copy of the same files. It writes ui_kit_atlas_game.png and
ui_kit_font_game.luau into --out, which it needs: those files hold the game's
glyphs, so they never go in scripts/lib or a repository.
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import math
import os
import struct
import sys
import zlib

W = 2048
H = 4096
PAD = 2
SIZES = (30, 60)  # glyph pixel sizes: body text and titles (each face)
FIRST, LAST = 32, 126
EXTRA = " £©°·éèàçöüäñ–—‘’“”•…€×←↑→↓"

# Inclusive ranges. Kana, ideographs and the punctuation block share 0x3000..0x9FFF.
CHARSET_RANGES = {
    "latin": [(FIRST, LAST)] + [(ord(ch), ord(ch)) for ch in EXTRA],
    "cyrillic": [(0x0400, 0x04FF)],
    "cjk": [(0x3000, 0x9FFF), (0xAC00, 0xD7AF)],
}


def charset_codes(name: str) -> list[int]:
    """Scalars for --charset. `all` is latin, then cyrillic, then cjk, deduped."""
    key = name.strip().lower()
    if key == "all":
        order = ("latin", "cyrillic", "cjk")
    elif key in CHARSET_RANGES:
        order = (key,)
    else:
        known = ", ".join(("latin", "cyrillic", "cjk", "all"))
        raise SystemExit(f"unknown --charset {name!r} (use {known})")
    seen: set[int] = set()
    out: list[int] = []
    for part in order:
        for first, last in CHARSET_RANGES[part]:
            for code in range(first, last + 1):
                if code not in seen:
                    seen.add(code)
                    out.append(code)
    return out


def decode_utf8(text: str | bytes) -> list[int]:
    """UTF-8 scalars. A short or illegal sequence becomes its lead byte (Latin-1)."""
    data = text.encode("latin-1") if isinstance(text, str) else text
    # str is already Unicode. Callers that pass a str want its scalar values,
    # which is how the kit's Luau strings arrive. bytes exercise truncation.
    if isinstance(text, str):
        return [ord(ch) for ch in text]
    out: list[int] = []
    i = 0
    n = len(data)
    while i < n:
        lead = data[i]
        if lead < 0x80 or lead < 0xC0 or lead >= 0xF8:
            out.append(lead)
            i += 1
            continue
        if lead < 0xE0:
            need, cp, min_cp = 1, lead - 0xC0, 0x80
        elif lead < 0xF0:
            need, cp, min_cp = 2, lead - 0xE0, 0x800
        else:
            need, cp, min_cp = 3, lead - 0xF0, 0x10000
        if i + need >= n:
            out.append(lead)
            i += 1
            continue
        ok = True
        for k in range(1, need + 1):
            cont = data[i + k]
            if cont < 0x80 or cont >= 0xC0:
                ok = False
                break
            cp = (cp << 6) + (cont - 0x80)
        if not ok or cp < min_cp or cp > 0x10FFFF or 0xD800 <= cp <= 0xDFFF:
            out.append(lead)
            i += 1
            continue
        out.append(cp)
        i += 1 + need
    return out


# Written into ui_kit_font.luau. Same rules as decode_utf8 / kit_utf8_next.
UTF8_LUAU = """
local function decode_utf8(text: string): { number }
    local out = {}
    local i, n = 1, #text
    while i <= n do
        local b = string.byte(text, i)
        local need, code, minv = 0, b, 0
        if b < 0x80 or b < 0xC0 or b >= 0xF8 then
            need = 0
        elseif b < 0xE0 then
            need, code, minv = 1, b - 0xC0, 0x80
        elseif b < 0xF0 then
            need, code, minv = 2, b - 0xE0, 0x800
        else
            need, code, minv = 3, b - 0xF0, 0x10000
        end
        local ok = need > 0 and i + need <= n
        if ok then
            for k = 1, need do
                local c = string.byte(text, i + k)
                if c < 0x80 or c >= 0xC0 then
                    ok = false
                    break
                end
                code = code * 64 + (c - 0x80)
            end
        end
        if ok and code >= minv and code <= 0x10FFFF and not (code >= 0xD800 and code <= 0xDFFF) then
            table.insert(out, code)
            i += 1 + need
        else
            table.insert(out, b)
            i += 1
        end
    end
    return out
end
""".strip("\n")

gdi = ctypes.windll.gdi32 if hasattr(ctypes, "windll") else None


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG),
                ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


class TEXTMETRICW(ctypes.Structure):
    _fields_ = [("tmHeight", wt.LONG), ("tmAscent", wt.LONG), ("tmDescent", wt.LONG),
                ("tmInternalLeading", wt.LONG), ("tmExternalLeading", wt.LONG),
                ("tmAveCharWidth", wt.LONG), ("tmMaxCharWidth", wt.LONG), ("tmWeight", wt.LONG),
                ("tmOverhang", wt.LONG), ("tmDigitizedAspectX", wt.LONG),
                ("tmDigitizedAspectY", wt.LONG), ("tmFirstChar", wt.WCHAR),
                ("tmLastChar", wt.WCHAR), ("tmDefaultChar", wt.WCHAR), ("tmBreakChar", wt.WCHAR),
                ("tmItalic", ctypes.c_ubyte), ("tmUnderlined", ctypes.c_ubyte),
                ("tmStruckOut", ctypes.c_ubyte), ("tmPitchAndFamily", ctypes.c_ubyte),
                ("tmCharSet", ctypes.c_ubyte)]


class ABC(ctypes.Structure):
    _fields_ = [("abcA", ctypes.c_int), ("abcB", ctypes.c_uint), ("abcC", ctypes.c_int)]


if gdi is not None:
    gdi.CreateFontW.restype = wt.HANDLE
    gdi.CreateFontW.argtypes = [ctypes.c_int] * 5 + [wt.DWORD] * 8 + [wt.LPCWSTR]
    gdi.CreateCompatibleDC.restype = wt.HANDLE
    gdi.CreateDIBSection.restype = wt.HANDLE
    gdi.CreateDIBSection.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.UINT, ctypes.POINTER(ctypes.c_void_p),
                                     wt.HANDLE, wt.DWORD]
    gdi.SelectObject.restype = wt.HANDLE
    gdi.SelectObject.argtypes = [wt.HANDLE, wt.HANDLE]
    gdi.TextOutW.argtypes = [wt.HANDLE, ctypes.c_int, ctypes.c_int, wt.LPCWSTR, ctypes.c_int]
    gdi.GetTextFaceW.argtypes = [wt.HANDLE, ctypes.c_int, wt.LPWSTR]
    gdi.GetTextMetricsW.argtypes = [wt.HANDLE, ctypes.c_void_p]
    gdi.GetCharABCWidthsW.argtypes = [wt.HANDLE, wt.UINT, wt.UINT, ctypes.c_void_p]
    gdi.SetTextColor.argtypes = [wt.HANDLE, wt.DWORD]
    gdi.SetBkMode.argtypes = [wt.HANDLE, ctypes.c_int]
    gdi.DeleteObject.argtypes = [wt.HANDLE]
    gdi.DeleteDC.argtypes = [wt.HANDLE]
    gdi.CreateCompatibleDC.argtypes = [wt.HANDLE]
    gdi.AddFontResourceExW.argtypes = [wt.LPCWSTR, wt.DWORD, ctypes.c_void_p]
    gdi.TextOutW.restype = wt.BOOL
    gdi.GdiFlush.restype = wt.BOOL
    gdi.GdiFlush.argtypes = []


def _require_gdi():
    if gdi is None:
        raise SystemExit("GDI font rasterization requires Windows (ctypes.windll.gdi32 unavailable).")
    return gdi


def png(path: str, w: int, h: int, rgba: bytearray) -> None:
    raw = bytearray()
    stride = w * 4
    for y in range(h):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    out += chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(out)


class Atlas:
    def __init__(self) -> None:
        self.px = bytearray(W * H * 4)
        self.x = 0
        self.y = 0
        self.row = 0

    def place(self, w: int, h: int) -> tuple[int, int]:
        if self.x + w > W:
            self.x, self.y, self.row = 0, self.y + self.row + 1, 0
        if self.y + h > H:
            sys.exit("atlas full")
        at = (self.x, self.y)
        self.x += w + 1
        self.row = max(self.row, h)
        return at

    def put(self, x: int, y: int, a: float) -> None:
        i = (y * W + x) * 4
        v = max(0, min(255, int(round(a * 255))))
        self.px[i:i + 4] = bytes((255, 255, 255, v))


    def put_rgba(self, x: int, y: int, px: bytes) -> None:
        i = (y * W + x) * 4
        self.px[i:i + 4] = px


# The game's controller buttons (Xbox layout) by the kit's names <- the export
# numbers in input_icons.gfx (platform_xbsx.input_icons.Main_Button_<n>).
BUTTONS = {
    "btn_dpad_up": 4, "btn_dpad_down": 5, "btn_dpad_left": 6, "btn_dpad_right": 7,
    "btn_dpad": 9, "btn_dpad_ud": 10, "btn_dpad_lr": 11,
    "btn_ls_up": 12, "btn_ls_down": 13, "btn_ls_left": 14, "btn_ls_right": 15,
    "btn_l3": 16, "btn_ls": 17, "btn_ls_ud": 18, "btn_ls_lr": 19, "btn_ls_turn": 20,
    "btn_rs_up": 21, "btn_rs_down": 22, "btn_rs_left": 23, "btn_rs_right": 24,
    "btn_r3": 25, "btn_rs": 26, "btn_rs_ud": 27, "btn_rs_lr": 28, "btn_rs_turn": 29,
    "btn_a": 30, "btn_b": 31, "btn_x": 32, "btn_y": 33,
    "btn_lb": 34, "btn_lt": 35, "btn_rb": 36, "btn_rt": 37,
    "btn_menu": 38, "btn_view": 39,
}
BUTTON_PX = 40  # a round button's height in the atlas (the game's hints draw ~26 px at 1041 high)


def add_buttons(at: Atlas, path: str, here: str) -> dict[str, tuple[int, int, int, int]]:
    """Rasterises the game's own button icons (vector art) into the atlas, tightly cropped."""
    sys.path.insert(0, here)
    import ui_kit_swf_icons as icons_swf  # noqa: E402

    exports = icons_swf.list_icons(path)
    out: dict[str, tuple[int, int, int, int]] = {}
    for name, number in BUTTONS.items():
        export = f"platform_xbsx.input_icons.Main_Button_{number}"
        if export not in exports:
            # As kit_atlas.cpp does: the kit keeps its stand-in for this button.
            print(f"note: {path} has no {export}", file=sys.stderr)
            continue
        try:
            w, h, px = icons_swf.render(path, export, BUTTON_PX / 1280.0, pad=1)
        except ValueError as e:
            print(f"note: {export} not drawn: {e}", file=sys.stderr)
            continue
        if w < 3 or h < 3:
            continue
        x0, y0 = at.place(w, h)
        for y in range(h):
            for x in range(w):
                i = (y * w + x) * 4
                at.put_rgba(x0 + x, y0 + y, px[i:i + 4])
        out[name] = (x0 + 1, y0 + 1, w - 2, h - 2)
    return out


def coverage(fn, x: int, y: int, n: int = 4) -> float:
    """Antialiased coverage of pixel (x, y) by sampling n*n points."""
    hit = 0
    for j in range(n):
        for i in range(n):
            if fn(x + (i + 0.5) / n, y + (j + 0.5) / n):
                hit += 1
    return hit / (n * n)


def add_shapes(at: Atlas) -> dict[str, tuple[int, int, int, int]]:
    shapes: dict[str, tuple[int, int, int, int]] = {}

    def shape(name: str, w: int, h: int, fn) -> None:
        x0, y0 = at.place(w, h)
        for y in range(h):
            for x in range(w):
                at.put(x0 + x, y0 + y, fn(x, y))
        shapes[name] = (x0, y0, w, h)

    shape("white", 8, 8, lambda x, y: 1.0)
    r = 32.0
    shape("circle", 64, 64, lambda x, y: coverage(lambda u, v: (u - r) ** 2 + (v - r) ** 2 <= r * r, x, y))
    shape("ring", 64, 64, lambda x, y: coverage(
        lambda u, v: (r - 5) ** 2 <= (u - r) ** 2 + (v - r) ** 2 <= r * r, x, y))
    shape("soft", 64, 64, lambda x, y: max(0.0, 1.0 - math.hypot(x + 0.5 - r, y + 0.5 - r) / r) ** 2)
    shape("fade_down", 4, 64, lambda x, y: 1.0 - (y + 0.5) / 64)
    shape("fade_right", 64, 4, lambda x, y: 1.0 - (x + 0.5) / 64)
    shape("fade_mid", 64, 4, lambda x, y: 1.0 - abs((x + 0.5) / 32 - 1.0))

    def tri(u: float, v: float) -> bool:  # pointing right, inside a 32x32 box
        return u >= 8 and abs(v - 16) <= (u - 8) * 0.75 and u <= 26

    shape("arrow", 32, 32, lambda x, y: coverage(lambda u, v: tri(34 - u, v), x, y))

    def check(u: float, v: float) -> bool:
        def seg(ax, ay, bx, by, wdt):
            dx, dy = bx - ax, by - ay
            t = max(0.0, min(1.0, ((u - ax) * dx + (v - ay) * dy) / (dx * dx + dy * dy)))
            return math.hypot(u - (ax + t * dx), v - (ay + t * dy)) <= wdt
        return seg(6, 17, 13, 24, 2.6) or seg(13, 24, 26, 8, 2.6)

    shape("check", 32, 32, lambda x, y: coverage(check, x, y))

    def chevron(u: float, v: float) -> bool:
        # a thin ">" in a 32 box: two strokes 3.2 px thick meeting at (22, 16)
        d = abs(v - 16)
        if d > 10:
            return False
        xc = 22 - d * 0.75
        return xc - 3.6 <= u <= xc
    shape("chevron_right", 32, 32, lambda x, y: coverage(chevron, x, y))
    shape("chevron_left", 32, 32, lambda x, y: coverage(lambda u, v: chevron(32 - u, v), x, y))
    shape("tri_down", 32, 32, lambda x, y: coverage(lambda u, v: v >= 6 and abs(u - 16) <= (26 - v) * 0.8, x, y))

    def lock(u: float, v: float) -> bool:  # a padlock in a 32 box: shackle over a body
        body = 7 <= u <= 25 and 14 <= v <= 27
        d = math.hypot(u - 16, v - 13)
        shackle = v <= 14 and 4.2 <= d <= 7.0
        return body or shackle
    shape("lock", 32, 32, lambda x, y: coverage(lock, x, y))

    # The backdrop gradients: colours measured on the game's screens at 5 x 4
    # points (x = 0, 1/4 .. 1 of the width, y = 0, 1/3 .. 1 of the height).
    # Drawn stretched with the texel centres on those points, the sampler
    # blends them as the game's gradient does. A copy of each edge pixel round
    # it keeps the neighbours out.
    for name, grid in (("backdrop", BACKDROP), ("alert_backdrop", ALERT_BACKDROP)):
        gx, gy = len(grid[0]), len(grid)
        x0, y0 = at.place(gx + 2, gy + 2)
        for y in range(gy + 2):
            for x in range(gx + 2):
                r, g, b = grid[min(gy - 1, max(0, y - 1))][min(gx - 1, max(0, x - 1))]
                at.put_rgba(x0 + x, y0 + y, bytes((r, g, b, 255)))
        shapes[name] = (x0 + 1, y0 + 1, gx, gy)
    return shapes


BACKDROP = [
    [(97, 61, 104), (115, 68, 115), (133, 76, 127), (144, 80, 134), (144, 80, 134)],
    [(82, 52, 91), (93, 58, 101), (109, 66, 112), (127, 73, 123), (144, 80, 134)],
    [(69, 44, 81), (79, 50, 88), (89, 56, 98), (104, 63, 108), (121, 71, 119)],
    [(66, 42, 78), (66, 42, 78), (76, 48, 86), (86, 54, 94), (95, 60, 102)],
]

# The full-screen alert's (No network connection): navy, teal towards the top
# right. Fitted to the screen's bare background (mean error 0.4 levels).
ALERT_BACKDROP = [
    [(40, 59, 96), (40, 68, 104), (39, 86, 120), (37, 105, 130), (35, 113, 134)],
    [(40, 54, 91), (40, 58, 95), (40, 66, 103), (38, 85, 118), (37, 103, 129)],
    [(40, 55, 92), (40, 54, 91), (40, 57, 94), (40, 65, 101), (39, 80, 115)],
    [(40, 55, 92), (40, 55, 92), (40, 54, 91), (40, 57, 94), (40, 65, 100)],
]


# The kit's own atlas stands in for these game images with its plain shapes.
STAND_INS = {"lock": "lock", "arrow_right": "chevron_right", "arrow_left": "chevron_left",
             "tick": "check"}


def place_font(at: Atlas, face: str, size: int, ascent: int, descent: int, line: int,
               bitmaps: list) -> dict:
    """bitmaps: (code, w, h, xoff, advance, alpha bytes w*h) with PAD on every side."""
    glyphs = []
    for code, gw, gh, xoff, adv, alpha in bitmaps:
        x0, y0 = at.place(gw, gh)
        for y in range(gh):
            row = y * gw
            for x in range(gw):
                at.put(x0 + x, y0 + y, (alpha[row + x] / 255.0) if code != 32 else 0.0)
        glyphs.append((code, x0, y0, gw, gh, xoff, adv))
    # Cap height: the rows of 'H' with ink, for placing text by its cap line.
    cap_top, cap = 0, size
    for code, gw, gh, xoff, adv, alpha in bitmaps:
        if code == 72:
            rows = [y for y in range(gh) if max(alpha[y * gw:(y + 1) * gw]) >= 128]
            if rows:
                cap_top, cap = rows[0], rows[-1] - rows[0] + 1
    return {"face": face, "size": size, "line": line, "ascent": ascent, "descent": descent,
            "pad": PAD, "cap_top": cap_top, "cap": cap, "glyphs": glyphs}


def gdi_font(path: str, face: str, size: int, weight: int, chars: list[int],
             squeeze: float = 1.0) -> tuple:
    """squeeze < 1 asks GDI for narrower glyphs (the kit's stand-in condensed faces)."""
    gdi = _require_gdi()
    hdc = gdi.CreateCompatibleDC(None)
    made = []  # objects to delete once nothing selects them
    first_font = None  # the DC's own font and bitmap, put back before the deletes
    first_bitmap = None
    try:
        width = 0
        if squeeze != 1.0:
            probe = gdi.CreateFontW(-size, 0, 0, 0, weight, 0, 0, 0, 1, 0, 0, 4, 0, face)
            made.append(probe)
            first_font = gdi.SelectObject(hdc, probe)
            ptm = TEXTMETRICW()
            gdi.GetTextMetricsW(hdc, ctypes.byref(ptm))
            width = max(1, int(round(ptm.tmAveCharWidth * squeeze)))
        font = gdi.CreateFontW(-size, width, 0, 0, weight, 0, 0, 0, 1, 0, 0, 4, 0, face)
        made.append(font)
        previous = gdi.SelectObject(hdc, font)
        if first_font is None:
            first_font = previous
        got = ctypes.create_unicode_buffer(64)
        gdi.GetTextFaceW(hdc, 64, got)
        if got.value.lower() != face.lower():
            sys.exit(f"GDI picked {got.value!r}, not {face!r}: check --face")
        tm = TEXTMETRICW()
        gdi.GetTextMetricsW(hdc, ctypes.byref(tm))
        cell_h = tm.tmHeight + PAD * 2
        bw, bh = W, cell_h
        bmi = BITMAPINFOHEADER(ctypes.sizeof(BITMAPINFOHEADER), bw, -bh, 1, 32, 0, 0, 0, 0, 0, 0)
        bits = ctypes.c_void_p()
        dib = gdi.CreateDIBSection(hdc, ctypes.byref(bmi), 0, ctypes.byref(bits), None, 0)
        if not dib:
            sys.exit("GDI could not make the glyph bitmap")
        made.append(dib)
        first_bitmap = gdi.SelectObject(hdc, dib)
        gdi.SetTextColor(hdc, 0x00FFFFFF)
        gdi.SetBkMode(hdc, 1)
        out = []
        for code in chars:
            abc = ABC()
            if not gdi.GetCharABCWidthsW(hdc, code, code, ctypes.byref(abc)):
                continue
            a, b, c = abc.abcA, abc.abcB, abc.abcC
            gw = (b if code != 32 else 1) + PAD * 2
            ctypes.memset(bits, 0, bw * bh * 4)
            if not gdi.TextOutW(hdc, PAD - a, PAD, chr(code), 1):
                sys.exit(f"GDI could not draw U+{code:04X}")
            gdi.GdiFlush()  # GDI may batch the draw: finish it before reading the DIB
            buf = ctypes.string_at(bits, bw * bh * 4)
            alpha = bytearray(gw * cell_h)
            for y in range(cell_h):
                for x in range(gw):
                    i = (y * bw + x) * 4
                    alpha[y * gw + x] = max(buf[i], buf[i + 1], buf[i + 2])
            out.append((code, gw, cell_h, a - PAD, a + b + c, bytes(alpha)))
        return tm.tmAscent, tm.tmDescent, tm.tmHeight + tm.tmExternalLeading, out
    finally:
        if first_bitmap:
            gdi.SelectObject(hdc, first_bitmap)
        if first_font:
            gdi.SelectObject(hdc, first_font)
        for obj in made:
            gdi.DeleteObject(obj)
        gdi.DeleteDC(hdc)


def main() -> None:
    args = sys.argv[1:]
    if not args or ("--ttf" not in args and "--swf" not in args):
        sys.exit(__doc__)
    if "--swf" in args and "--out" not in args:
        sys.exit("--swf needs --out: the game's glyphs never go in scripts/lib")
    if "--icons" in args and "--swf" not in args:
        sys.exit("--icons needs --swf: the game's icons never go in the shipped fallback atlas")

    def opt(name: str, default: str | None = None) -> str | None:
        return args[args.index(name) + 1] if name in args else default

    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.abspath(opt("--out", os.path.join(here, "lib")) or "")
    lib_dir = os.path.realpath(os.path.join(here, "lib"))
    if "--swf" in args and os.path.normcase(os.path.realpath(out_dir)) == os.path.normcase(lib_dir):
        sys.exit("--out may not be scripts/lib: the bundles collect it, and the game's "
                 "pixels are never shipped")
    chars = charset_codes(opt("--charset", "latin") or "latin")
    at = Atlas()
    shapes = add_shapes(at)
    fonts = []
    icons: dict = {name: shapes[shape] for name, shape in STAND_INS.items()}
    if "--icons" in args:
        icons.update(add_buttons(at, os.path.abspath(opt("--icons") or ""), here))
    if "--swf" in args:
        sys.path.insert(0, here)
        import ui_kit_swf_font as swf  # noqa: E402

        src = os.path.abspath(opt("--swf") or "")
        # Measured against the game's own screens (2026-12-10): rows and body text,
        # bold words in body text, titles / tabs / headings, button hints.
        faces = {"plain": opt("--plain", opt("--regular", "gta_art_deco_regular")),
                 "bold": opt("--bold", "gta_art_deco_bold"),
                 "condensed": opt("--condensed", "gta_art_deco_condensed_bold"),
                 "heavy": opt("--heavy", "gta_art_deco_condensed_heavy")}
        # Placed size by size (every face at 30 px, then at 60 px), as
        # kit_atlas.cpp does: a row is as tall as its tallest glyph, and rows
        # that mix the two sizes push the game's fonts past 1024 rows. The
        # game makes a 2048x1024 picture; it made none of 2048x2048. The table
        # keeps its order: each face at 30, then at 60.
        placed = {}
        for size in SIZES:
            for face, name in faces.items():
                r = swf.rasterize(src, name, size, chars)
                bitmaps = [(c, w, h, x, a, bytes(b)) for (c, w, h, x, a, b) in r["glyphs"]]
                placed[(face, size)] = place_font(at, face, size, r["ascent"], r["descent"],
                                                  r["line"], bitmaps)
        for face in faces:
            for size in SIZES:
                fonts.append(placed[(face, size)])
        label = "the game's " + " / ".join(faces.values()) + " (from the player's own install)"
        tag = "_game"
    else:
        path = os.path.abspath(opt("--ttf") or "")
        face = opt("--face", "Roboto Medium") or "Roboto Medium"
        if not _require_gdi().AddFontResourceExW(path, 0x10, None):
            sys.exit(f"could not load {path}")
        # condensed / heavy: narrowed by GDI, stand-ins for the game's condensed faces
        for fname, weight, squeeze in (("plain", 400, 1.0), ("bold", 700, 1.0),
                                       ("condensed", 700, 0.78), ("heavy", 900, 0.78)):
            for size in SIZES:
                asc, desc, line, bitmaps = gdi_font(path, face, size, weight, chars, squeeze)
                fonts.append(place_font(at, fname, size, asc, desc, line, bitmaps))
        label = f"{face} (Apache License 2.0; see docs/ui/kit.md)"
        tag = ""
    used = at.y + at.row  # rows 0 .. used-1 hold pixels
    height = 256
    while height < used:
        height *= 2
    png(os.path.join(out_dir, f"ui_kit_atlas{tag}.png"), W, height, at.px[:W * height * 4])

    out = ["--!strict",
           "-- Generated by scripts/make-ui-kit-atlas.py: do not edit by hand.",
           UTF8_LUAU,
           "",
           f"-- Atlas {W}x{height}: white shapes and glyphs of {label}.",
           "-- Rectangles are x, y, w, h in atlas pixels.",
           "-- glyphs: code, x, y, w, h, xoff, advance (pixels at the font's size).",
           "return {",
           f'    file = "lib/ui_kit_atlas{tag}.png",',
           f'    name = "vise_ui_kit_atlas{tag}",',
           f"    width = {W},", f"    height = {height},", "    shapes = {"]
    for name, (x, y, w, h) in shapes.items():
        out.append(f"        {name} = {{ {x}, {y}, {w}, {h} }},")
    out.append("    },")
    out.append("    icons = {")
    for name, (x, y, w, h) in icons.items():
        out.append(f"        {name} = {{ {x}, {y}, {w}, {h} }},")
    out.append("    },")
    out.append("    fonts = {")
    for f in fonts:
        out.append(f"        {{ face = \"{f['face']}\", size = {f['size']}, line = {f['line']}, "
                   f"ascent = {f['ascent']}, descent = {f['descent']}, pad = {f['pad']}, "
                   f"cap_top = {f['cap_top']}, cap = {f['cap']}, glyphs = {{")
        row = []
        for g in f["glyphs"]:
            row.append(", ".join(str(v) for v in g))
            if len(row) == 4:
                out.append("            " + ", ".join(row) + ",")
                row = []
        if row:
            out.append("            " + ", ".join(row) + ",")
        out.append("        } },")
    out.append("    },")
    out.append("    decode_utf8 = decode_utf8,")
    out.append("}")
    with open(os.path.join(out_dir, f"ui_kit_font{tag}.luau"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out) + "\n")
    print(f"atlas {W}x{height}, {len(fonts)} fonts, {len(fonts[0]['glyphs'])} glyphs in the first, "
          f"{len(icons)} icons")


if __name__ == "__main__":
    main()
