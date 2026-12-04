"""The frozen texture name fci_texname v1 (src/xbr/fci_texname.cpp, re/notes/TEXTURES.md).

A texture pack's files are named ``<fci_texname>.dds`` or ``<fci_texname>.png``: 16 lowercase hex
digits of the 64-bit hash of the texture's top level as the guest holds it (the XBT payload after
the 32-byte header, ``LevelSize`` of level 0), chained with the 256 palette colours for P8. The
function is frozen: if the runtime's ``gpu::Hash`` ever changes, this definition stands.

The pack tool imports ``texname()`` and ``texhash()`` from here.
"""

M64 = (1 << 64) - 1
_K0 = 0x9E3779B97F4A7C15
_K1 = 0xE7037ED1A0B428DB


def _mix(a, b):
    r = (a * b) & ((1 << 128) - 1)
    return (r & M64) ^ (r >> 64)


def texhash(data, seed=0):
    """TexHash(data, len(data), seed): 16-byte steps through a 64 x 64 -> 128-bit multiply-xor mix."""
    data = bytes(data)
    n = len(data)
    s = seed ^ _K0
    i = 0
    while i + 16 <= n:
        x = int.from_bytes(data[i : i + 8], "little")
        y = int.from_bytes(data[i + 8 : i + 16], "little")
        s = _mix(x ^ _K1, y ^ s)
        i += 16
    r = n - i
    if r:
        x = y = 0
        if r >= 8:
            x = int.from_bytes(data[i : i + 8], "little")
            y = int.from_bytes(data[n - 8 : n], "little")
        else:
            x = int.from_bytes(data[i : i + r], "little")
        s = _mix(x ^ _K1, y ^ s ^ r)
    return _mix(s ^ _K0, n ^ _K1)


def texname(payload, palette=None):
    """The 16-hex texture name: the top level as the guest holds it; P8 chains the palette.

    payload: the top level bytes (XBT file: bytes 32 to 32 + LevelSize).
    palette: for P8, the 256 colours as 1024 bytes; None for every other format.
    """
    h = texhash(payload)
    if palette is not None:
        h = texhash(bytes(palette), h)
    return "%016x" % h


if __name__ == "__main__":
    # the frozen vectors (src/xbr/fci_texname.cpp, asserted by tests/test_texname_c.py)
    assert texname(bytes(range(64))) == "45424f3f820d2602"
    assert texname(bytes([0xA0 + i for i in range(13)])) == "70aaf97e5be51d87"
    assert texname(bytes([(i * 7 + 3) & 0xFF for i in range(1024)])) == "2210755ef8f4328a"
    print("texname: all test vectors match the C fci_texname")
