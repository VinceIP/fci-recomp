"""CRC-32 (zlib) helpers: run the register backwards over a known suffix, and
forge a string that reaches a given register.

Map index hashes are CRC-32 of the full path (see predator_map.py), so a
known hash pins the register after the path prefix; with enough free
positions a new string can be solved that reaches the same register, keeping
every entry's hash valid.
"""

from __future__ import annotations

POLY = 0xEDB88320
TAB = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ POLY if _c & 1 else _c >> 1
    TAB.append(_c)
TOP = {t >> 24: i for i, t in enumerate(TAB)}  # top bytes are unique


def fwd(state: int, data: bytes) -> int:
    """Advance the CRC register over ``data`` (start from 0xFFFFFFFF)."""
    for b in data:
        state = (state >> 8) ^ TAB[(state ^ b) & 0xFF]
    return state


def back(state: int, data: bytes) -> int:
    """Run the CRC register backwards over ``data``."""
    for b in reversed(data):
        i = TOP[state >> 24]
        state = ((state ^ TAB[i]) << 8 | (i ^ b)) & 0xFFFFFFFF
    return state


def state_before(crc: int, suffix: bytes) -> int:
    """The internal register before ``suffix``, given a full zlib.crc32 ending in it."""
    return back(crc ^ 0xFFFFFFFF, suffix)


def forge(prefix_state: int, fixed: bytes, free_pos, target: int) -> bytes | None:
    """Set each position in ``free_pos`` to one of '0'..'7' so the register
    reaches ``target`` (GF(2) solve over the 32-bit register).

    ``fixed`` is the full string template (free positions may hold any
    placeholder byte); returns the solved string, or None if unsolvable.
    """
    base = bytearray(fixed)
    for p in free_pos:
        base[p] = 0x30
    s0 = fwd(prefix_state, bytes(base))
    cols = []
    for p in free_pos:
        for bit in range(3):
            t = bytearray(base)
            t[p] ^= 1 << bit
            cols.append((p, bit, fwd(prefix_state, bytes(t)) ^ s0))
    want = s0 ^ target
    # gaussian elimination: one row per free bit, solving for the bit combo
    piv = {}
    for k, (_p, _bit, v) in enumerate(cols):
        m = 1 << k
        for bitpos in range(31, -1, -1):
            if not (v >> bitpos) & 1:
                continue
            if bitpos in piv:
                pv, pm = piv[bitpos]
                v ^= pv
                m ^= pm
            else:
                piv[bitpos] = (v, m)
                break
    r = want
    combo = 0
    for bitpos in range(31, -1, -1):
        if (r >> bitpos) & 1:
            if bitpos not in piv:
                return None
            pv, pm = piv[bitpos]
            r ^= pv
            combo ^= pm
    out = bytearray(base)
    for k, (p, bit, _v) in enumerate(cols):
        if (combo >> k) & 1:
            out[p] ^= 1 << bit
    assert fwd(prefix_state, bytes(out)) == target
    return bytes(out)
