"""The DDS files of a texture pack (re/notes/TEXTURES.md): DXT1/3/5 and BGRA8, 2D, with the mip
chain. The pack tool (tools/pack.py) names its files with tools/texname.py; the runtime's parser
(src/xbr/fci_texmods.cpp) accepts exactly these, and tests/test_texmods_c.py checks the round trip.

The header is the 128-byte DIRECTDRAWSURFACE; the pixel data is the levels back to back, the guest's
layout (4x4 BC blocks, 8 bytes for DXT1, 16 for DXT3/5, four bytes a texel for BGRA8).
"""

from pathlib import Path
import struct

MAGIC = 0x20534444  # "DDS "

# the header flags
CAPS = 0x1
HEIGHT = 0x2
WIDTH = 0x4
PITCH = 0x8
MIPS = 0x20000
PF = 0x1000

# the pixel format flags
PF_RGBA = 0x41  # DDSPF_RGB | DDSPF_ALPHAPIXELS
PF_FOURCC = 0x4

# the fourCCs
DXT1 = 0x31545844
DXT3 = 0x33545844
DXT5 = 0x35545844

# the surface caps
SURF = 0x1000
COMPLEX = 0x8
MIPMAP = 0x400000

# fmt -> (the pixel format flags, the fourcc (0 for BGRA8), the bytes a 4x4 block)
FORMATS = {
    "dxt1": (PF_FOURCC, DXT1, 8),
    "dxt3": (PF_FOURCC, DXT3, 16),
    "dxt5": (PF_FOURCC, DXT5, 16),
    "bgra8": (PF_RGBA, 0, 0),
}


def level_bytes(width: int, height: int, level: int, fmt: str) -> int:
    """One level's bytes: DXT in 4x4 blocks, BGRA8 four bytes a texel."""
    w = max(width >> level, 1)
    h = max(height >> level, 1)
    if fmt == "bgra8":
        return w * h * 4
    return ((w + 3) // 4) * ((h + 3) // 4) * FORMATS[fmt][2]


def chain_bytes(width: int, height: int, levels: int, fmt: str) -> int:
    return sum(level_bytes(width, height, lv, fmt) for lv in range(levels))


def header(width: int, height: int, levels: int, fmt: str) -> bytes:
    """The 128-byte header: magic@0, size@4, flags@8, h@12, w@16, pitch@20, depth@24, mipcount@28,
    reserved@32, ddspf@76, caps@108, caps2@112."""
    hdr = bytearray(128)

    def put(off, val):
        struct.pack_into("<I", hdr, off, val)

    put(0, MAGIC)
    put(4, 124)
    put(8, CAPS | HEIGHT | WIDTH | PITCH | PF | (MIPS if levels > 1 else 0))
    put(12, height)
    put(16, width)
    put(20, level_bytes(width, height, 0, fmt))  # pitchOrLinearSize
    put(28, levels)  # mipMapCount: the total level count
    pfflags, fourcc, _ = FORMATS[fmt]
    put(76, 32)  # ddspf.dwSize
    put(80, pfflags)
    put(84, fourcc)
    if fmt == "bgra8":
        put(88, 32)  # RGBBitCount
        put(92, 0x00FF0000)  # R
        put(96, 0x0000FF00)  # G
        put(100, 0x000000FF)  # B
        put(104, 0xFF000000)  # A
    put(108, SURF | (COMPLEX | MIPMAP if levels > 1 else 0))
    return bytes(hdr)


def write_dds(path: Path, width: int, height: int, levels: int, fmt: str, data: bytes) -> None:
    """The levels back to back in data; the file is header plus data."""
    if fmt not in FORMATS:
        raise ValueError(fmt)
    if len(data) != chain_bytes(width, height, levels, fmt):
        raise ValueError(f"{len(data)} bytes, {chain_bytes(width, height, levels, fmt)} wanted")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header(width, height, levels, fmt) + data)
