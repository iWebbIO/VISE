"""Texture pool (.ttpf) directory reading, PNG -> BC encoding and Gfx10 tiling.

Used by scripts/stream-texture/stream_texture.py to build .dgtex add/replace files.
Only the pool directory (header, key/record lists, chunk table) is read from the stock
pool; no game file is ever written. PNG encoding uses Pillow and (for BC7) NumPy.
"""

from __future__ import annotations

import struct
from pathlib import Path

# DXGI BC format numbers used by GTA VI 1.0.2.1 texture pools.
FORMAT_NAMES = {
    71: "BC1_UNORM",
    72: "BC1_UNORM_SRGB",
    77: "BC3_UNORM",
    78: "BC3_UNORM_SRGB",
    80: "BC4_UNORM",
    81: "BC4_SNORM",
    83: "BC5_UNORM",
    84: "BC5_SNORM",
    95: "BC6H_UF16",
    96: "BC6H_SF16",
    98: "BC7_UNORM",
    99: "BC7_UNORM_SRGB",
}
ELEMENT_BYTES = {
    71: 8, 72: 8,
    77: 16, 78: 16,
    80: 8, 81: 8,
    83: 16, 84: 16,
    95: 16, 96: 16,
    98: 16, 99: 16,
}
BLOCK_FORMATS = set(range(70, 85)) | {95, 96, 98, 99}

# Gfx10 4 KiB / 64 KiB tile swizzle patterns (Mesa addrlib, MIT).
PATTERNS_4K = [
    [1, 2, 3, 4, -1, -2, -3, -4, -5, 5, -6, 6],
    [0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6],
    [0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5],
    [0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5],
    [0, 0, 0, 0, -1, -2, 1, 2, -3, 3, -4, 4],
]
PATTERNS_64K = [
    [1, 2, 3, -2, -1, -3, 4, -4, -5, 5, -6, 6, -7, 7, -8, 8],
    [0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6, -6, 7, -7, 8],
    [0, 0, 1, 2, -1, -2, 3, -3, -4, 4, -5, 5, -6, 6, -7, 7],
    [0, 0, 0, 1, -1, 2, 3, -2, -3, 4, -4, 5, -5, 6, -6, 7],
    [0, 0, 0, 0, 1, -1, 2, -2, -3, 3, -4, 4, -5, 5, -6, 6],
]
TAIL_GRID = [(16, 16), (16, 8), (8, 8), (8, 4), (4, 4)]


def format_name(fmt: int) -> str:
    return FORMAT_NAMES.get(fmt, f"format{fmt}")


def tile_for_mode(mode: int) -> int:
    """Stock pools with mode 0 use 64 KiB tiles; other modes (e.g. 4) use 4 KiB tiles."""
    return 65536 if ((mode >> 1) & 0xF) == 0 else 4096


def element_bytes(fmt: int) -> int:
    if fmt not in ELEMENT_BYTES:
        raise ValueError(f"unsupported texture format {fmt}")
    return ELEMENT_BYTES[fmt]


def descriptor_fields(desc: bytes) -> dict:
    a, b, c = struct.unpack_from("<III", desc)
    base = (c & 0x1FFFFF) * 4096 if (c & 0x1FFFFF) not in (0, 0x1FFFFF) else None
    return {
        "width": (a & 0x3FFF) + 1,
        "height": ((a >> 14) & 0x3FFF) + 1,
        "mips": (a >> 28) + (b & 7),
        "format": (b >> 3) & 0x7F,
        "depth": ((b >> 10) & 0x7FF) + 1,
        "dimension": (b >> 21) & 3,
        "mode": b >> 23,
        "base": base,
    }


# ---- Gfx10 tiling ---------------------------------------------------------------------------------

def _part(pattern, v: int, from_x: bool) -> int:
    acc = 0
    for bit, shift in enumerate(pattern):
        if from_x and shift > 0:
            acc |= ((v >> (shift - 1)) & 1) << bit
        elif not from_x and shift < 0:
            acc |= ((v >> (-shift - 1)) & 1) << bit
    return acc


class Level:
    __slots__ = ("across", "down", "stored_across", "tile_x", "tile_y", "offset", "region", "tail")

    def __init__(self, across, down, stored_across, tile_x, tile_y, region, tail=False):
        self.across = across
        self.down = down
        self.stored_across = stored_across
        self.tile_x = tile_x
        self.tile_y = tile_y
        self.offset = 0
        self.region = region
        self.tail = tail


class Layout:
    """Maps mip levels of one 2D texture into a tiled GPU allocation."""

    def __init__(self, width: int, height: int, mips: int, fmt: int, tile: int):
        if tile not in (4096, 65536):
            raise ValueError(f"unsupported tile size {tile}")
        element = element_bytes(fmt)
        log = element.bit_length() - 1
        block = 4 if fmt in BLOCK_FORMATS else 1
        across = (width + block - 1) // block
        down = (height + block - 1) // block
        if mips < 1:
            raise ValueError("mips must be >= 1")
        half_bits, max_tail = (6, 8) if tile == 4096 else (8, 12)
        self.tile = tile
        self.element = element
        self.tile_across = 1 << (half_bits - log // 2)
        self.tile_down = 1 << (half_bits - (log + 1) // 2)

        def size_of(level):
            return max(1, (across + (1 << level) - 1) >> level), max(1, (down + (1 << level) - 1) >> level)

        levels = []
        tail = mips
        for i in range(mips):
            w, h = size_of(i)
            if mips > 1 and w <= self.tile_across // 2 and h <= self.tile_down and mips - i <= max_tail:
                tail = i
                break
            stored_across = ((w + self.tile_across - 1) // self.tile_across) * self.tile_across
            stored_down = ((h + self.tile_down - 1) // self.tile_down) * self.tile_down
            levels.append(Level(w, h, stored_across, 0, 0, stored_across * stored_down * element))
        offset = tile if tail < mips else 0
        for level in reversed(levels):
            level.offset = offset
            offset += level.region
        grid_x, grid_y = TAIL_GRID[log]
        for i in range(tail, mips):
            entry = max_tail - 1 - (i - tail)
            place = (16 << entry) if entry > 6 else (entry << 8)
            x = y = 0
            for bit in range(6):
                x |= ((place >> (9 + 2 * bit)) & 1) << bit
                y |= ((place >> (8 + 2 * bit)) & 1) << bit
            w, h = size_of(i)
            levels.append(Level(w, h, self.tile_across, x * grid_x, y * grid_y, tile, tail=True))
        self.levels = levels
        self.tail = tail
        self.size = offset

    def _encode_level(self, level_index: int, data: bytes, out: bytearray, tail_buf: bytearray | None):
        level = self.levels[level_index]
        element = self.element
        expect = level.across * level.down * element
        if len(data) != expect:
            raise ValueError(f"level {level_index}: expected {expect} bytes, got {len(data)}")
        pattern = PATTERNS_4K if self.tile == 4096 else PATTERNS_64K
        pat = pattern[element.bit_length() - 1]
        tiles_across = level.stored_across // self.tile_across
        xparts = [_part(pat, x + level.tile_x, True) for x in range(level.across)]
        src = 0
        if level.tail:
            for y in range(level.down):
                ypart = _part(pat, y + level.tile_y, False)
                for x in range(level.across):
                    at = xparts[x] | ypart
                    tail_buf[at:at + element] = data[src:src + element]
                    src += element
            return
        for y in range(level.down):
            row = (y // self.tile_down) * tiles_across
            ypart = _part(pat, y, False)
            for x in range(level.across):
                tile_index = row + x // self.tile_across
                at = level.offset + tile_index * self.tile + (xparts[x] | ypart)
                out[at:at + element] = data[src:src + element]
                src += element

    def tiled(self, levels: list[bytes]) -> bytes:
        """Tile mip payloads (largest first, linear block rows) into one allocation."""
        if len(levels) != len(self.levels):
            raise ValueError(f"expected {len(self.levels)} mip levels, got {len(levels)}")
        out = bytearray(self.size)
        tail_buf = bytearray(self.tile) if self.tail < len(self.levels) else None
        for i, data in enumerate(levels):
            self._encode_level(i, data, out, tail_buf)
        if tail_buf is not None:
            out[0:self.tile] = tail_buf
        return bytes(out)


# ---- stock pool directory -------------------------------------------------------------------------

def read_pool_directory(path: Path) -> dict:
    """Read a stock .ttpf pool's header, records, keys and chunk table (no texture data)."""
    path = Path(path)
    with open(path, "rb") as f:
        head = f.read(16)
        if len(head) < 16 or head[:4] != b"RDS5":
            raise ValueError(f"{path}: not an RDS5 texture pool")
        chunk_count = struct.unpack_from("<I", head, 4)[0]
        virtual_size = struct.unpack_from("<Q", head, 8)[0] & 0x00FFFFFFFFFFFFFF
        if chunk_count < 3 or chunk_count > 4000000:
            raise ValueError(f"{path}: impossible chunk count {chunk_count}")
        rows_raw = f.read(chunk_count * 8)
        if len(rows_raw) != chunk_count * 8:
            raise ValueError(f"{path}: chunk table is truncated")
        rows = list(struct.unpack_from(f"<{chunk_count}Q", rows_raw, 0))
        etpf = (24 + (chunk_count - 1) * 8 + 255) // 256 * 256
        f.seek(etpf)
        header = f.read(16)
        if len(header) < 16 or header[:4] != b"ETPF":
            raise ValueError(f"{path}: pool has no ETPF table")
        version, count, record_bytes = struct.unpack_from("<III", header, 4)
        if version != 634:
            raise ValueError(f"{path}: unsupported ETPF version {version}")
        if count == 0 or count > 1000000:
            raise ValueError(f"{path}: impossible texture count {count}")
        listed = f.read(count * 24)
    if len(listed) != count * 24:
        raise ValueError(f"{path}: pool directory is truncated")
    records = [listed[i * 16:i * 16 + 16] for i in range(count)]
    keys = list(struct.unpack_from(f"<{count}Q", listed, count * 16))
    for i in range(1, count):
        if keys[i] <= keys[i - 1]:
            raise ValueError(f"{path}: texture keys are not sorted")
    chunks = []
    for word, nxt in zip(rows, rows[1:]):
        off, end = (word & 0x3FFFFFF) * 256, (nxt & 0x3FFFFFF) * 256
        va, va_end = ((word >> 30) & 0x3FFFFF) * 4096, ((nxt >> 30) & 0x3FFFFF) * 4096
        chunks.append({
            "off": off, "end": end, "va": va, "size": va_end - va,
            "codec": (word >> 26) & 15, "pad": word >> 52,
        })
    return {
        "path": str(path), "chunk_count": chunk_count, "virtual_size": virtual_size,
        "etpf": etpf, "count": count, "record_bytes": record_bytes,
        "records": records, "keys": keys, "index_of": {k: i for i, k in enumerate(keys)},
        "chunks": chunks,
    }


def template_pieces(pool: dict, record: bytes, layout_size: int) -> list[int] | None:
    """Piece sizes for .dgtex: the template texture's own chunk split when it holds only it."""
    info = descriptor_fields(record)
    base = info["base"]
    if base is None:
        return None
    hits = [c for c in pool["chunks"] if c["va"] < base + layout_size and c["va"] + c["size"] > base]
    if (hits and hits[0]["va"] == base and sum(c["size"] for c in hits) == layout_size
            and len(hits) <= 32 and all(c["size"] % 4096 == 0 for c in hits)):
        return [c["size"] for c in hits]
    return None


def level_pieces(layout: Layout) -> list[int]:
    """Fallback split: small mips in one piece, large mips in pieces of at most 1 MiB."""
    big = [level for level in layout.levels if not level.tail]
    out = []
    small = layout.size - sum(level.region for level in big)
    if small:
        out.append(small)
    for level in sorted(big, key=lambda item: item.offset):
        left = level.region
        while left:
            take = min(left, 1 << 20)
            out.append(take)
            left -= take
    return out


# ---- PNG -> BC mip payloads -----------------------------------------------------------------------
def _rgb565(r: int, g: int, b: int) -> int:
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def _unpack565(c: int) -> tuple[int, int, int]:
    r5 = (c >> 11) & 0x1F
    g6 = (c >> 5) & 0x3F
    b5 = c & 0x1F
    return ((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2))


def _encode_bc1_block(rgbs: list[tuple[int, int, int]]) -> bytes:
    # Choose min/max endpoints by luminance for a fast, deterministic 4-color block.
    lums = [r * 3 + g * 6 + b for r, g, b in rgbs]
    c_min = _rgb565(*rgbs[lums.index(min(lums))])
    c_max = _rgb565(*rgbs[lums.index(max(lums))])
    if c_max < c_min:
        c0, c1 = c_min, c_max
    else:
        c0, c1 = c_max, c_min
    p0 = _unpack565(c0)
    p1 = _unpack565(c1)
    if c0 > c1:
        palette = [
            p0,
            p1,
            ((2 * p0[0] + p1[0]) // 3, (2 * p0[1] + p1[1]) // 3, (2 * p0[2] + p1[2]) // 3),
            ((p0[0] + 2 * p1[0]) // 3, (p0[1] + 2 * p1[1]) // 3, (p0[2] + 2 * p1[2]) // 3),
        ]
    else:
        # Solid/equal endpoints: force 3-color + transparent encoding with index 0..2 only.
        palette = [
            p0,
            p1,
            ((p0[0] + p1[0]) // 2, (p0[1] + p1[1]) // 2, (p0[2] + p1[2]) // 2),
        ]
    bits = 0
    for i, (r, g, b) in enumerate(rgbs):
        best_idx = 0
        best_err = 1 << 30
        for idx, (pr, pg, pb) in enumerate(palette):
            dr, dg, db = r - pr, g - pg, b - pb
            err = dr * dr + dg * dg + db * db
            if err < best_err:
                best_err = err
                best_idx = idx
        bits |= best_idx << (i * 2)
    return struct.pack("<HHI", c0, c1, bits)


def _encode_bc4_block(vals: list[int]) -> bytes:
    v_min = min(vals)
    v_max = max(vals)
    if v_max > v_min:
        a0, a1 = v_max, v_min
        palette = [
            a0,
            a1,
            (6 * a0 + 1 * a1) // 7,
            (5 * a0 + 2 * a1) // 7,
            (4 * a0 + 3 * a1) // 7,
            (3 * a0 + 4 * a1) // 7,
            (2 * a0 + 5 * a1) // 7,
            (1 * a0 + 6 * a1) // 7,
        ]
    else:
        a0, a1 = v_min, v_max
        palette = [a0]
    bits = 0
    for i, v in enumerate(vals):
        best_idx = min(range(len(palette)), key=lambda idx: abs(v - palette[idx]))
        bits |= best_idx << (i * 3)
    return bytes((a0, a1)) + bits.to_bytes(6, "little")


def _encode_bc_fallback(image, kind: str) -> bytes:
    rgba = image.convert("RGBA")
    w, h = rgba.size
    raw = rgba.tobytes()
    out = bytearray()
    bw = (w + 3) // 4
    bh = (h + 3) // 4
    for by in range(bh):
        for bx in range(bw):
            rgbs: list[tuple[int, int, int]] = []
            alphas: list[int] = []
            rs: list[int] = []
            gs: list[int] = []
            for py in range(4):
                sy = min(by * 4 + py, h - 1)
                for px in range(4):
                    sx = min(bx * 4 + px, w - 1)
                    off = (sy * w + sx) * 4
                    r, g, b, a = raw[off], raw[off + 1], raw[off + 2], raw[off + 3]
                    rgbs.append((r, g, b))
                    alphas.append(a)
                    rs.append(r)
                    gs.append(g)
            if kind == "BC1":
                out += _encode_bc1_block(rgbs)
            elif kind == "BC3":
                out += _encode_bc4_block(alphas)
                out += _encode_bc1_block(rgbs)
            elif kind == "BC5":
                out += _encode_bc4_block(rs)
                out += _encode_bc4_block(gs)
            else:
                raise ValueError(kind)
    return bytes(out)


def _compress_bc(image, kind: str) -> bytes:
    import io
    from PIL import Image
    if kind == "BC1":
        buf = io.BytesIO()
        # Drop alpha instead of compositing onto black: a cutout's empty texels
        # have already been filled by _mip_chain, and compositing would grey them.
        rgb = image.convert("RGBA")
        Image.merge("RGB", rgb.split()[:3]).save(buf, format="DDS", pixel_format="DXT1")
        data = buf.getvalue()
        if len(data) >= 128 and data[84:88] == b"DXT1":
            return data[128:]
        return _encode_bc_fallback(image, kind)
    if kind == "BC3":
        buf = io.BytesIO()
        image.convert("RGBA").save(buf, format="DDS", pixel_format="DXT5")
        data = buf.getvalue()
        if len(data) >= 128 and data[84:88] == b"DXT5":
            return data[128:]
        return _encode_bc_fallback(image, kind)
    if kind == "BC5":
        buf = io.BytesIO()
        image.convert("RGB").save(buf, format="DDS", pixel_format="BC5")
        data = buf.getvalue()
        if len(data) >= 148 and data[84:88] == b"DX10":
            return data[148:]
        if len(data) >= 128 and data[84:88] in (b"ATI2", b"BC5U", b"BC5S"):
            return data[128:]
        return _encode_bc_fallback(image, kind)
    raise ValueError(kind)


def _bleed_rgb(image):
    """Copy the nearest drawn colour into texels whose alpha is 0.

    Empty texels are stored as black. A mip at or below 128px is coarse enough
    that every BC block mixes those texels in and quantises to flat grey, while
    the 256px level is still mostly the drawn colour. Coverage (alpha) is left
    alone so BC3/BC7 keep the cutout.
    """
    from collections import deque
    from PIL import Image

    rgba = image.convert("RGBA")
    w, h = rgba.size
    raw = bytearray(rgba.tobytes())
    seen = bytearray(w * h)
    queue = deque()
    for i in range(w * h):
        if raw[i * 4 + 3] != 0:
            seen[i] = 1
            queue.append(i)
    if not queue or len(queue) == w * h:
        return rgba
    while queue:
        i = queue.popleft()
        x, y = i % w, i // w
        colour = raw[i * 4:i * 4 + 3]
        for nx, ny in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
            if nx < 0 or ny < 0 or nx >= w or ny >= h:
                continue
            j = ny * w + nx
            if seen[j]:
                continue
            seen[j] = 1
            raw[j * 4:j * 4 + 3] = colour
            queue.append(j)
    return Image.frombytes("RGBA", (w, h), bytes(raw))


def _mip_chain(image, mips: int):
    from PIL import Image
    base = image.convert("RGBA")
    levels = [base]
    for _ in range(1, mips):
        prev = levels[-1]
        levels.append(prev.resize((max(1, prev.width // 2), max(1, prev.height // 2)), Image.LANCZOS))
    # Opaque images already keep their colour at every level. A cutout does not:
    # rebuild only the <=128px levels from a colour-filled copy so the 256px
    # level (the one the game samples up close) stays byte for byte.
    if base.getchannel("A").getextrema()[0] == 255:
        return levels
    # Resize the filled colour with alpha discarded. Lanczos on RGBA
    # premultiplies, which would turn the filled texels black again.
    src = _bleed_rgb(base).convert("RGB")
    for i in range(1, mips):
        src = src.resize((levels[i].width, levels[i].height), Image.LANCZOS)
        if levels[i].width <= 128 or levels[i].height <= 128:
            levels[i] = Image.merge("RGBA", (*src.split(), levels[i].getchannel("A")))
    return levels


def _blocks_of(image):
    import numpy as np
    a = np.asarray(image.convert("RGBA"), dtype=np.float32)
    h, w = a.shape[:2]
    padded = np.pad(a, ((0, (-h) % 4), (0, (-w) % 4), (0, 0)), mode="edge")
    rows, cols = padded.shape[0] // 4, padded.shape[1] // 4
    return padded.reshape(rows, 4, cols, 4, 4).transpose(0, 2, 1, 3, 4).reshape(rows, cols, 16, 4)


def _bc7_mode6_blocks(rgba):
    import numpy as np
    px = rgba.astype(np.float32)
    mean = px.mean(-2, keepdims=True)
    d = px - mean
    cov = np.einsum("...ki,...kj->...ij", d, d)
    v = np.ones(cov.shape[:-1], dtype=np.float32) / 2.0
    v /= np.linalg.norm(v, axis=-1, keepdims=True)
    for _ in range(8):
        v2 = np.einsum("...ij,...j->...i", cov, v)
        norm = np.linalg.norm(v2, axis=-1, keepdims=True)
        v = np.where(norm > 1e-9, v2 / np.maximum(norm, 1e-9), v)
    t = np.einsum("...ki,...i->...k", d, v)
    lo, hi = t.min(-1)[..., None], t.max(-1)[..., None]
    e0, e1 = mean[..., 0, :] + v * lo, mean[..., 0, :] + v * hi

    def quant(e):
        best_err = np.full(e.shape[:-1], np.inf, dtype=np.float32)
        best_c = np.zeros(e.shape, dtype=np.int64)
        best_p = np.zeros(e.shape[:-1], dtype=np.int64)
        for bit in (0, 1):
            c = np.clip(np.rint((e - bit) / 2.0), 0, 127).astype(np.int64)
            err = ((c * 2 + bit - e) ** 2).sum(-1)
            take = err < best_err
            best_err = np.where(take, err, best_err)
            best_c = np.where(take[..., None], c, best_c)
            best_p = np.where(take, bit, best_p)
        return best_c, best_p

    c0, p0 = quant(e0)
    c1, p1 = quant(e1)
    v0 = (c0 * 2 + p0[..., None]).astype(np.float32)
    v1 = (c1 * 2 + p1[..., None]).astype(np.float32)
    weights = np.array([0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64], dtype=np.float32) / 64.0
    idx = np.zeros(px.shape[:-1], dtype=np.int64)
    best = np.full(px.shape[:-1], np.inf, dtype=np.float32)
    for k, wk in enumerate(weights):
        col = v0 * (1.0 - wk) + v1 * wk
        dist = ((px - col[:, :, None, :]) ** 2).sum(-1)
        take = dist < best
        best = np.where(take, dist, best)
        idx = np.where(take, k, idx)
    flip = idx[..., 0] >= 8
    c0, c1 = np.where(flip[..., None], c1, c0), np.where(flip[..., None], c0, c1)
    p0, p1 = np.where(flip, p1, p0), np.where(flip, p0, p1)
    idx = np.where(flip[..., None], 15 - idx, idx)
    rows, cols = idx.shape[:2]
    out = np.zeros((rows, cols, 16), dtype=np.uint8)
    for y in range(rows):
        for x in range(cols):
            bits, n = 1 << 6, 7  # mode 6: six zero bits then a one bit
            for ch in range(4):
                for c in (c0, c1):
                    bits |= int(c[y, x, ch]) << n
                    n += 7
            bits |= int(p0[y, x]) << n
            n += 1
            bits |= int(p1[y, x]) << n
            n += 1
            for k in range(16):
                width_bits = 3 if k == 0 else 4
                bits |= int(idx[y, x, k]) << n
                n += width_bits
            out[y, x] = np.frombuffer(bits.to_bytes(16, "little"), dtype=np.uint8)
    return out


def encode_png(path: Path, fmt: int, mips: int, tile: int, size: tuple[int, int] | None = None,
               normal_map: bool = False):
    """Encode a PNG into BC payloads and tile them. Returns (w, h, mips, fmt, raw, layout)."""
    from PIL import Image
    image = Image.open(path)
    if size is not None and image.size != tuple(size):
        image = image.resize(tuple(size), Image.LANCZOS)
    w, h = image.size
    if fmt in (71, 72):
        kind = "BC1"
    elif fmt in (77, 78):
        kind = "BC3"
    elif fmt in (83, 84):
        kind = "BC5"
    elif fmt in (98, 99):
        kind = "BC7"
    else:
        raise ValueError(f"PNG encoder does not support texture format {fmt} ({format_name(fmt)})")
    levels = _mip_chain(image, mips)
    payloads = []
    for level in levels:
        if normal_map and kind in ("BC5", "BC7"):
            import numpy as np
            a = np.asarray(level.convert("RGB"), dtype=np.float32) / 127.5 - 1.0
            length = np.sqrt((a * a).sum(axis=2, keepdims=True))
            length = np.where(length > 1e-6, length, 1.0)
            a = a / length
            level = Image.fromarray(np.round((a * 0.5 + 0.5) * 255.0).clip(0, 255).astype("uint8"), "RGB")
        if kind == "BC7":
            payloads.append(_bc7_mode6_blocks(_blocks_of(level)).tobytes())
        else:
            payloads.append(_compress_bc(level, kind))
    layout = Layout(w, h, len(levels), fmt, tile)
    return w, h, len(levels), fmt, layout.tiled(payloads), layout
