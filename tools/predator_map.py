#!/usr/bin/env python3
"""predator_map.py -- convert a Predator (360) STFS map package to an
Evolution (Xbox) user-map save folder.

A Predator map is a single STFS `CON ` package whose one embedded file,
`FC2_Save`, bundles:
  - a UTF-16BE map-name header (@ 0x14),
  - a `DAT2` index (@ 0x8108) of **16-byte** little-endian entries
    `(offset, size, size, hash)` -- the third field repeats the size,
  - a `CRY\\x01` level (@ 0x9108) that the index tiles from offset 0.

Every index hash is CRC-32 (zlib) of the full path `\\levels\\<map id>\\<file>`
(lower-case), so the map id is baked into each entry. The old id is not
stored in the package; `forge_map_id` recovers the CRC register after
`\\levels\\<old id>` by running the CRC backwards over `\\leveldata.xml` from
the level-data entry's hash, then solves a new 31-character id (16 hex chars
from SHA-1 of `FC2_Save`, then `2008`, then 11 chars from '0'-'7') that
reaches the same register, so every entry's hash stays valid (tools/crcforge.py).

An Evolution user map is a UDATA save folder:

  <SAVE>/SaveMeta.xbx      UTF-16LE "Name=<name>1000<id>\\r\\n" (166 bytes);
                           the name is the STFS display name, upper-case and
                           space-padded to 40
  <SAVE>/SaveImage.xbx     Xbox save-image header (`XPR0`, 4096 bytes)
  <SAVE>/<id>/<id>.dat     the level, exactly 0x1F0000 bytes (the fixed
                           Evolution map size; the last FAT entry is
                           0x01-padded to fill it)
  <SAVE>/<id>/<id>.fat     a `DAT2` table of **12-byte** entries
                           `(offset, size, hash)`, hashes ascending, tiling
                           the `.dat` from 0 to 0x1F0000
  <SAVE>/<id>/<id>.dat.sig HMAC-SHA1 signature of the `.dat`  (40 bytes)
  <SAVE>/<id>/<id>.fat.sig HMAC-SHA1 signature of the `.fat`  (40 bytes)

`<SAVE>` is 12 upper-case hex characters from SHA-1 of the package and
`<id>` the forged 31-character map id; both are derived from the package,
so a rerun gives the same names.

Predator's `<LevelInfo>` has no `LocalizedName`/`Author`/`Description`
(the game would show the id), so all three are inserted at the start of its
attributes, XML-escaped. LocalizedName is the STFS display name; Author and
Description come from the FC2_Save header (the description in the 42-char
field at 0x14, the author's gamertag at 0x68, both UTF-16BE NUL-terminated),
falling back to the STFS publisher (empty in every sample seen) and to
Evolution's own default "Player Created Map" respectively, each cut to 40
characters (the SaveMeta name width; no per-field keyboard limit is in the
lift). The Map Manager reads all three (sub_00107300); an empty Description
makes the editor refuse to save. `DateTime`/`CreationDate` are not written:
the lift has no `CreationDate` reader at all, and `DateTime`'s only source
would be the STFS file-table mtimes, which are unreliable (future dates).
The entry grows, so the `.dat` is re-laid out in offset order around it (all
offsets/sizes updated, rows kept in hash order) before padding and signing.

The 16 sectors are converted to Evolution's format in the same pass:
each `sdat/sd<N>.sdat` goes from Predator v0x19 to
Evolution v0x17 (header copy with version 0x17 and the sector min/max
heights at +0x20/+0x24, the 72-byte objects unchanged, 5 zero bytes, the
33x33 x 8 grid from every second Predator cell with the geomorph delta,
the 24-byte records, DXT1 64x64 and 32x32 colour from the sector's
diffuse `.xbt`, the mesh, and (64, 64) + DXT1 64x64 of the shadow `.xbt`);
each `sdat/ShortRange<N>.sdat` gets the shadow's DXT1 body inlined as a
`SHDW` block after FLAO + 4 + 256 + 29; `sdat/terrain.sdat` is written as
Evolution's 20-byte KNRT header; `zipline.dat` and `mountedweapon.dat`
have every u32 swapped to little-endian; and the 32 `*.xbt` entries are
dropped. The three sample maps then fit the 0x1F0000 size without
`--allow-oversize`.

A `screenshot.xbt` entry is added (the map preview the editor's list loads,
sub_00052090; a missing one leaks an archive slot per listed map). The
picture is the map's own screenshot, embedded in `FC2_Save` at 0x88 as a
256x256 DXT1 DDS (128-byte header, then 32768 DXT1 bytes, linear,
little-endian); those bytes are copied verbatim behind a 32-byte header
(`00 01 04 03`, then u32 LE 256, 256, 0x8000, 0x10, 1, 1, 0) -- 32800 bytes.
Only when the DDS check fails (magic, 256x256, DXT1, FC2_Save long enough)
it falls back to the STFS thumbnail (size u32be @ 0x1712, data @ 0x171A)
decoded with a pure Python PNG reader, scaled to 256x256 and encoded as
DXT1; a missing or undecodable thumbnail becomes a plain mid-grey picture
(noted on stderr). It is laid in before the entry with the highest offset
(which the size cap then stretches to fill the map), so it stays exactly
32800 bytes; it is added before the size cap and the sigs.

Signature scheme (confirmed byte-identical against the four Evolution
samples):

    sig = HMAC-SHA1(K, HMAC-SHA1(K, file)) || HMAC-SHA1(K, file)

with K = 16 zero bytes (the zero-key XboxHDKey substitution from B88).

The 12-byte `.fat` writer is proven byte-identical against all three
Evolution samples in `tests/test_predator_map.py`.

Size rule (0x1F0000 cap, from `sub_00085891`,
build/lift/evolution/ige/gen/recomp_0012.c:38571, which computes
`0x1F0000 - sum(entries)` as the padding):
  - data < 0x1F0000  -> pad the `.dat` with 0x01 bytes and extend the last
    entry's size to reach 0x1F0000 (as the Evolution samples do);
  - data == 0x1F0000 -> unchanged;
  - data > 0x1F0000  -> **fail** naming both sizes, unless `--allow-oversize`
    is given (experiments only).

Usage:
  predator_map.py convert <package> <outdir> [--allow-oversize]
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import os
import re
import struct
import sys
from xml.sax.saxutils import escape
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import crcforge  # noqa: E402
import stfs  # noqa: E402

# 16-byte zero key (the B88 XboxHDKey substitution).
ZERO_KEY = b"\x00" * 16

FC2_SAVE_NAME = "FC2_Save"

# The level-data entry's payload starts with this; its hash pins the map id.
LEVELDATA_MARKER = b"<LevelData"
LEVELDATA_SUFFIX = b"\\leveldata.xml"  # the path suffix its hash is CRC-32 of
ID_LEN = 31  # the map id length (16 hex + "2008" + 11 free chars)

# The fixed Evolution map size. The `.dat` is always exactly this many bytes;
# the last FAT entry is 0x01-padded to fill it. Source: sub_00085891
# (build/lift/evolution/ige/gen/recomp_0012.c:38571) computes
# 0x1F0000 - sum(entries) as the padding.
MAP_SIZE = 0x1F0000

# The padding byte used to fill the last entry up to MAP_SIZE. The three
# Evolution samples all pad with 0x01 (not zero).
PAD_BYTE = 0x01


class MapError(ValueError):
    """Raised when a package cannot be converted."""


# ---------------------------------------------------------------------------
# FC2_Save parsing
# ---------------------------------------------------------------------------
def find_cry(fc2: bytes) -> int:
    """Return the offset of the `CRY\\x01` level in `FC2_Save`."""
    i = fc2.find(b"CRY\x01")
    if i < 0:
        raise MapError("no CRY level section in FC2_Save")
    return i


# ---------------------------------------------------------------------------
# embedded index (16-byte entries)
# ---------------------------------------------------------------------------
def parse_embedded_index(fc2: bytes) -> tuple[list[tuple[int, int, int]], int]:
    """Parse and validate the 16-byte `DAT2` index embedded in `FC2_Save`.

    Returns ``(entries, end)`` where ``entries`` is a list of
    ``(offset, size, hash)`` (the redundant third size field dropped) sorted
    by offset, and ``end`` is the sum of the sizes (the tiling end).

    Validates: magic, count fits, sizes equal (field2 == field3), hashes
    ascending, tiling from 0 without gaps, and ``end`` inside the CRY region.
    """
    i = fc2.find(b"DAT2")
    if i < 0:
        raise MapError("no DAT2 index in FC2_Save")
    if fc2[i : i + 4] != b"DAT2":
        raise MapError("bad DAT2 magic")
    count = struct.unpack_from("<I", fc2, i + 4)[0]
    if count == 0:
        raise MapError("DAT2 index has zero entries")
    need = i + 8 + count * 16
    if need > len(fc2):
        raise MapError(f"DAT2 index runs past end of FC2_Save (need {need}, have {len(fc2)})")
    raw = [struct.unpack_from("<IIII", fc2, i + 8 + k * 16) for k in range(count)]
    # sizes equal (the third field repeats the size)
    for k, (_off, sz, sz2, _h) in enumerate(raw):
        if sz != sz2:
            raise MapError(f"DAT2 entry {k}: size fields differ ({sz:#x} != {sz2:#x})")
    # Keep the entries in their stored (hash-ascending) order: that is the
    # order the Evolution .fat uses. The (offset, size) fields still tile the
    # .dat; only the row order is by hash.
    entries = [(off, sz, h) for (off, sz, _sz2, h) in raw]
    # hashes ascending (as in the Evolution .fat)
    hashes = [h for (_o, _s, h) in entries]
    for k in range(len(hashes) - 1):
        if hashes[k] > hashes[k + 1]:
            raise MapError(f"DAT2 hashes not ascending at entry {k} ({hashes[k]:#x} > {hashes[k + 1]:#x})")
    # tiling from 0 without gaps (check on a copy sorted by offset)
    byoff = sorted(entries, key=lambda e: e[0])
    prev = 0
    for off, sz, _h in byoff:
        if off != prev:
            raise MapError(f"DAT2 tiling gap: entry at {off:#x} but expected {prev:#x}")
        prev = off + sz
    end = prev
    # end inside the CRY region
    cry = find_cry(fc2)
    if end > len(fc2) - cry:
        raise MapError(f"DAT2 index ends at {end:#x} past the CRY region ({len(fc2) - cry:#x} bytes)")
    return entries, end


# ---------------------------------------------------------------------------
# 12-byte .fat writer (the Evolution form)
# ---------------------------------------------------------------------------
def make_fat(entries: list[tuple[int, int, int]]) -> bytes:
    """Build the Evolution 12-byte `DAT2` fat from ``(offset, size, hash)``.

    Proven byte-identical against all three Evolution samples (see
    tests/test_predator_map.py).
    """
    out = bytearray()
    out += b"DAT2"
    out += struct.pack("<I", len(entries))
    for off, size, h in entries:
        out += struct.pack("<III", off, size, h)
    return bytes(out)


def parse_fat(raw: bytes) -> list[tuple[int, int, int]]:
    """Parse an Evolution 12-byte `DAT2` fat into ``(offset, size, hash)``."""
    if raw[:4] != b"DAT2":
        raise MapError("bad DAT2 magic in .fat")
    count = struct.unpack_from("<I", raw, 4)[0]
    if len(raw) < 8 + count * 12:
        raise MapError(f".fat is {len(raw)} bytes but holds {count} entries (needs {8 + count * 12})")
    return [struct.unpack_from("<III", raw, 8 + k * 12) for k in range(count)]


# ---------------------------------------------------------------------------
# size handling (the 0x1F0000 cap)
# ---------------------------------------------------------------------------
def fit_to_map_size(
    dat: bytes, entries: list[tuple[int, int, int]], allow_oversize: bool = False
) -> tuple[bytes, list[tuple[int, int, int]]]:
    """Pad ``dat`` with 0x01 to MAP_SIZE and extend the last entry to fill it.

    - ``dat`` == MAP_SIZE: returned unchanged.
    - ``dat`` <  MAP_SIZE: padded with 0x01 and the last entry extended so
      off+size == MAP_SIZE (as the Evolution samples do).
    - ``dat`` >  MAP_SIZE: returned unchanged when ``allow_oversize`` is set
      (the entries already tile it); otherwise an error is raised.
    """
    if len(dat) == MAP_SIZE:
        return dat, entries
    if len(dat) > MAP_SIZE:
        if allow_oversize:
            return dat, entries
        raise MapError(f"dat is {len(dat):#x} bytes, larger than the map size {MAP_SIZE:#x}")
    # Pad with 0x01 (the byte the Evolution samples use) up to MAP_SIZE.
    pad = MAP_SIZE - len(dat)
    new_dat = dat + bytes([PAD_BYTE]) * pad
    # Extend the entry that reaches the current end (highest offset) so
    # off+size == MAP_SIZE. Keep the hash row order unchanged.
    new_entries = list(entries)
    last_off = max(off for off, _sz, _h in entries)
    for k, (off, _sz, h) in enumerate(new_entries):
        if off == last_off:
            new_entries[k] = (off, MAP_SIZE - off, h)
            break
    return new_dat, new_entries


def check_size(end: int, allow_oversize: bool) -> None:
    """Refuse data larger than MAP_SIZE unless ``allow_oversize`` is set."""
    if end > MAP_SIZE and not allow_oversize:
        raise MapError(
            f"map data is {end:#x} bytes, larger than the Evolution map size {MAP_SIZE:#x}; "
            f"refusing to write an oversized map. Re-run with --allow-oversize to write it anyway "
            f"(experiments only)."
        )


# ---------------------------------------------------------------------------
# signatures
# ---------------------------------------------------------------------------
def make_sig(data: bytes) -> bytes:
    """Return the 40-byte map signature for ``data``.

    sig = HMAC-SHA1(K, HMAC-SHA1(K, data)) || HMAC-SHA1(K, data), K = 16
    zero bytes.
    """
    inner = hmac.new(ZERO_KEY, data, hashlib.sha1).digest()
    outer = hmac.new(ZERO_KEY, inner, hashlib.sha1).digest()
    return outer + inner


# ---------------------------------------------------------------------------
# map id: the index hashes carry it, so it is forged, not chosen
# ---------------------------------------------------------------------------
def find_leveldata(entries: list[tuple[int, int, int]], dat: bytes) -> int:
    """Index of the entry whose payload starts with `<LevelData`.

    That entry is `leveldata.xml`; its hash is CRC-32 of
    `\\levels\\<id>\\leveldata.xml`, which pins the map id.
    """
    for k, (off, _sz, _h) in enumerate(entries):
        if dat[off : off + len(LEVELDATA_MARKER)] == LEVELDATA_MARKER:
            return k
    raise MapError("no <LevelData entry in the index; cannot forge the map id")


def forge_map_id(fc2: bytes, ld_hash: int) -> str:
    """Forge the 31-character map id whose index hashes match the original.

    The CRC register after `\\levels\\<old id>` is recovered from the
    level-data entry's hash, then 11 free positions of a new id (16 hex
    chars from SHA-1 of `FC2_Save`, then `2008`, then '0'-'7') are solved
    over GF(2) to reach the same register; every other entry's hash then
    matches unchanged.
    """
    target = crcforge.state_before(ld_hash, LEVELDATA_SUFFIX)
    start = crcforge.fwd(0xFFFFFFFF, b"\\levels\\")
    # The 33 free bits have rank 31, so one prefix reaches half the registers; salted prefixes retry.
    for salt in range(64):
        prefix = hashlib.sha1(fc2 + (bytes([salt]) if salt else b"")).hexdigest()[:16]
        template = (prefix + "2008" + "0" * (ID_LEN - 20)).encode("ascii")
        new_id = crcforge.forge(start, template, list(range(20, ID_LEN)), target)
        if new_id is not None:
            return new_id.decode("ascii")
    raise MapError("could not forge a map id reaching the original CRC register")


# FC2_Save header: UTF-16BE description (42 chars at 0x14) and author (at 0x68), both read to their NUL;
# the u32 at 0x10 is not their length.
FC2_DESC_OFF = 0x14
FC2_DESC_LEN = 0x54  # 84 bytes = 42 UTF-16 chars
FC2_AUTH_OFF = 0x68


def fc2_save_meta(fc2: bytes) -> tuple[str, str]:
    """Read the description and author from the FC2_Save header.

    The description is the NUL-terminated UTF-16BE string in the 42-char field
    at 0x14; the author the NUL-terminated UTF-16BE string at 0x68. Returns
    ``(description, author)`` with any surrounding NULs stripped.
    """
    if len(fc2) < FC2_AUTH_OFF:
        raise MapError("FC2_Save is too short for its header")
    desc = _to_latin1(fc2[FC2_DESC_OFF : FC2_DESC_OFF + FC2_DESC_LEN].decode("utf-16-be", "replace").split("\x00")[0])
    auth = _to_latin1(fc2[FC2_AUTH_OFF:].decode("utf-16-be", "replace").split("\x00")[0])
    return desc, auth


def _to_latin1(s: str) -> str:
    """Replace code points above U+00FF (and lone surrogates) with '?'."""
    return "".join(c if ord(c) <= 0xFF else "?" for c in s)


def add_level_info(payload: bytes, name: str, author: str, description: str) -> bytes:
    """Insert `LocalizedName="<name>" Author="<author>" Description="<desc>"`
    at the start of `<LevelInfo`'s attributes (XML-escaped), as Evolution's
    levels have it. The Map Manager reads all three; an empty Description
    makes the editor refuse to save, so the caller supplies a fallback.
    """
    i = payload.find(b"<LevelInfo")
    if i < 0:
        raise MapError("no <LevelInfo> in the level data")
    quote = {chr(34): "&quot;"}
    attrs = (
        f' LocalizedName="{escape(name, quote)}"'
        f' Author="{escape(author, quote)}"'
        f' Description="{escape(description, quote)}"'
    )
    ins = attrs.encode("latin-1")
    end = i + len(b"<LevelInfo")
    return payload[:end] + ins + payload[end:]


def replace_entry(
    dat: bytes, entries: list[tuple[int, int, int]], idx: int, payload: bytes
) -> tuple[bytes, list[tuple[int, int, int]]]:
    """Splice ``payload`` in for entry ``idx`` and shift the later entries.

    The entries tile ``dat``; only ``idx`` changes size, so every entry after
    it moves by the size delta. Row order (hash order) is unchanged.
    """
    off, size, _h = entries[idx]
    delta = len(payload) - size
    new_dat = dat[:off] + payload + dat[off + size :]
    rows = []
    for k, (o, s, h) in enumerate(entries):
        if k == idx:
            rows.append((off, len(payload), h))
        elif o > off:
            rows.append((o + delta, s, h))
        else:
            rows.append((o, s, h))
    return new_dat, rows


# ---------------------------------------------------------------------------
# mission repair: a map saved by the fcmaps.net editor has its default mission
# (mission_mission0.xml) replaced by a text placeholder, which the Evolution
# editor cannot parse (it loads mission0 on open and crashes on the null node).
# ---------------------------------------------------------------------------
# The default mission file name, and the preferred replacement when it is broken
# (FFA: present in every sample, a standard mode, and carries the map's Environment).
MISSION0_FILE = "mission_mission0.xml"
PREFERRED_REPLACE = "mission_FFA.xml"
# The fcmaps.net map editor replaces a mission XML with a text note containing this.
FCMAPS_MARKER = b"fcmaps.net"


def _is_valid_mission(payload: bytes) -> bool:
    """A mission file is usable if, after whitespace, it starts with '<' and is
    not the fcmaps.net placeholder note."""
    s = payload.lstrip(b" \t\r\n")
    if not s.startswith(b"<"):
        return False
    if FCMAPS_MARKER in payload:
        return False
    return True


def _mission_files(ld_payload: bytes) -> list[bytes]:
    """The File="..." names in leveldata.xml's <Missions> block, in order."""
    m = re.search(rb"<Missions>(.*?)</Missions>", ld_payload, re.DOTALL)
    if not m:
        return []
    return re.findall(rb'File="([^"]+)"', m.group(1))


def _entry_index_by_name(entries: list[tuple[int, int, int]], map_id: str, name: str) -> int:
    """Index of the entry whose hash is CRC-32 of \\levels\\<map_id>\\<name>."""
    h = entry_key(map_id, name)
    for i, (_o, _s, hh) in enumerate(entries):
        if hh == h:
            return i
    return -1


def _drop_mission_line(ld_payload: bytes, file_name: bytes) -> bytes:
    """Remove the <Mission ... File="file_name" /> line (and its indent) from the
    <Missions> block. The element's data stays in the .dat, just unreferenced."""
    pat = rb"\r?\n[ \t]*<Mission\b[^>]*File=\"" + re.escape(file_name) + rb"\"[^>]*/>"
    new, n = re.subn(pat, b"", ld_payload, count=1)
    if n == 0:
        # no leading newline (mission directly after <Missions>): drop just the element
        pat = rb"[ \t]*<Mission\b[^>]*File=\"" + re.escape(file_name) + rb"\"[^>]*/>"
        new, n = re.subn(pat, b"", ld_payload, count=1)
    if n == 0:
        raise MapError(f"cannot find {file_name!r} in the mission list")
    return new


def sanitize_missions(
    dat: bytes, entries: list[tuple[int, int, int]], map_id: str, map_name: str
) -> tuple[bytes, list[tuple[int, int, int]], list[str]]:
    """Repair broken mission XMLs listed in leveldata.xml.

    A mission file that is not well-formed XML (does not start, after
    whitespace, with '<', or holds the fcmaps.net placeholder) is repaired:
    - mission0 (the default mission) is replaced by the best valid sibling
      (FFA first, then the first other valid mission in list order);
    - any other broken mission is dropped from leveldata.xml's <Missions>
      list (its data stays in the .dat, unreferenced).

    Returns ``(dat, entries, warnings)``; the warnings are one line each for
    the caller to print to stderr.
    """
    ld = find_leveldata(entries, dat)
    off, size, _h = entries[ld]
    ld_payload = dat[off : off + size]
    files = _mission_files(ld_payload)
    if not files:
        return dat, entries, []

    def payload_of(name: bytes) -> bytes | None:
        i = _entry_index_by_name(entries, map_id, name.decode("latin-1"))
        if i < 0:
            return None
        o, s, _hh = entries[i]
        return dat[o : o + s]

    valid = [f for f in files if (p := payload_of(f)) is not None and _is_valid_mission(p)]
    broken = [f for f in files if f not in valid]
    if not broken:
        return dat, entries, []

    warnings: list[str] = []
    # mission0: replace with the best valid sibling (FFA first, else first valid)
    m0 = MISSION0_FILE.encode("latin-1")
    if m0 in broken:
        pref = PREFERRED_REPLACE.encode("latin-1")
        replace = pref if pref in valid else (valid[0] if valid else None)
        if replace is None:
            raise MapError(
                f"{map_name}: {MISSION0_FILE} is broken and there is no valid sibling mission to replace it with"
            )
        i = _entry_index_by_name(entries, map_id, MISSION0_FILE)
        dat, entries = replace_entry(dat, entries, i, payload_of(replace))
        warnings.append(f"{map_name}: {MISSION0_FILE} is not valid XML; replaced with {replace.decode('latin-1')}")
    # the other broken missions: drop them from the list
    ld = find_leveldata(entries, dat)
    off, size, _h = entries[ld]
    new_ld = dat[off : off + size]
    for f in broken:
        if f == m0:
            continue
        new_ld = _drop_mission_line(new_ld, f)
        warnings.append(f"{map_name}: {f.decode('latin-1')} is not valid XML; dropped from the mission list")
    if new_ld != ld_payload:
        ld = find_leveldata(entries, dat)
        off, size, _h = entries[ld]
        dat, entries = replace_entry(dat, entries, ld, new_ld)
    return dat, entries, warnings


# ---------------------------------------------------------------------------
# Xbox save metadata
# ---------------------------------------------------------------------------
def save_folder_name(package: bytes) -> str:
    """The 12 upper-case hex save-folder name for a package (stable per package)."""
    return hashlib.sha1(package).hexdigest()[:12].upper()


def make_save_meta(name: str, map_id: str) -> bytes:
    """Return the 166-byte `SaveMeta.xbx`: UTF-16LE with BOM,
    "Name=" + name (upper-case, cut and space-padded to 40) + "1000" +
    the 31-character map id + "\\r\\n".
    """
    if len(map_id) != ID_LEN:
        raise MapError(f"map id is {len(map_id)} characters, expected {ID_LEN}")
    text = "Name=" + name.upper()[:40].ljust(40, " ") + "1000" + map_id + "\r\n"
    return b"\xff\xfe" + text.encode("utf-16-le")


def make_save_image() -> bytes:
    """Return a 4096-byte `SaveImage.xbx` (`XPR0` Xbox save-image header)."""
    out = bytearray(4096)
    out[0:4] = b"XPR0"
    return bytes(out)


# ---------------------------------------------------------------------------
# sector conversion: Predator v0x19 -> Evolution v0x17
# ---------------------------------------------------------------------------
def entry_key(map_id: str, name: str) -> int:
    """CRC-32 of ``\\levels\\<map_id>\\<name>`` (lower-case, backslash path).

    The index hash of one level entry; the map id is baked into every hash,
    so the forged id keeps them all valid.
    """
    return zlib.crc32(("\\levels\\" + map_id + "\\" + name.replace("/", "\\")).lower().encode()) & 0xFFFFFFFF


# --- the sector textures -----------------------------------------------------
# DDS pixel-format fields (the 128-byte header the game's .xbt files use)
DDS_RGBA_FLAGS = 0x41  # RGB | alpha
DDS_FOURCC_FLAGS = 0x4
DDS_MASKS_RGBA32 = (0xFF0000, 0xFF00, 0xFF, 0xFF000000)


def _decode_rgba(dds: bytes) -> tuple[int, int, list[int]]:
    """Decode a 32-bit RGBA or DXT1 DDS to 8-bit RGBA (``w * h * 4`` bytes,
    RGB order). Only the layouts the sample maps use (BGRA masks in order,
    fourCC DXT1) are accepted; anything else is an error.
    """
    if dds[:4] != b"DDS ":
        raise MapError("texture is not a DDS file")
    h, w = struct.unpack_from("<II", dds, 12)
    if w == 0 or h == 0:
        raise MapError("DDS texture has a zero size")
    flags = struct.unpack_from("<I", dds, 80)[0]
    if flags & DDS_FOURCC_FLAGS:
        if dds[84:88] != b"DXT1":
            raise MapError(f"unsupported DDS fourCC {dds[84:88]!r}")
        body = dds[128 : 128 + w * h // 2]
        if len(body) < w * h // 2:
            raise MapError("DXT1 DDS body is short")
        px = bytearray(w * h * 4)
        for by in range(0, h, 4):
            for bx in range(0, w, 4):
                k = (by // 4) * (w // 4) + bx // 4
                blk = body[k * 8 : k * 8 + 8]
                c0, c1 = blk[0] | blk[1] << 8, blk[2] | blk[3] << 8

                def _expand(c):
                    rr, gg, bb = c >> 11 & 0x1F, c >> 5 & 0x3F, c & 0x1F
                    return ((rr << 3) | (rr >> 2), (gg << 2) | (gg >> 4), (bb << 3) | (bb >> 2))

                e0, e1 = _expand(c0), _expand(c1)
                if c0 != c1:
                    # p2/p3 interpolated in 8-bit space (Pillow convention)
                    exp = [
                        e0,
                        e1,
                        ((2 * e0[0] + e1[0]) // 3, (2 * e0[1] + e1[1]) // 3, (2 * e0[2] + e1[2]) // 3),
                        ((e0[0] + 2 * e1[0]) // 3, (e0[1] + 2 * e1[1]) // 3, (e0[2] + 2 * e1[2]) // 3),
                    ]
                else:
                    # c0 == c1: the fourth palette entry is black
                    exp = [e0, e0, e0, (0, 0, 0)]
                for y in range(4):
                    for x in range(4):
                        # BC1 index layout: byte y holds row y, pixel x at bit 2x
                        i = blk[4 + y] >> (2 * x) & 3
                        o = (by + y) * w * 4 + (bx + x) * 4
                        px[o : o + 4] = exp[i] + (255,)  # DXT1 is opaque
        return w, h, list(px)
    if flags != DDS_RGBA_FLAGS:
        raise MapError(f"unsupported DDS pixel-format flags {flags:#x}")
    if struct.unpack_from("<I", dds, 88)[0] != 32:
        raise MapError("RGBA DDS is not 32-bit")
    masks = tuple(struct.unpack_from("<IIII", dds, 92))
    if masks != DDS_MASKS_RGBA32:
        raise MapError(f"unsupported RGBA32 masks {masks}")
    body = dds[128 : 128 + w * h * 4]
    if len(body) < w * h * 4:
        raise MapError("RGBA32 DDS body is short")
    # BGRA -> RGB, alpha forced opaque (the alpha mask is unused by the encoder)
    px = bytearray(w * h * 4)
    for i in range(w * h):
        px[i * 4 : i * 4 + 3] = bytes([body[i * 4 + 2], body[i * 4 + 1], body[i * 4]])
        px[i * 4 + 3] = 0xFF
    return w, h, list(px)


def _box_downsample(px: list[int], w: int, h: int) -> tuple[list[int], int, int]:
    """Halve a w x h RGBA image by 2x2 box average, each channel
    ``(a + b + c + d + 2) >> 2``."""
    out = bytearray((w // 2) * (h // 2) * 4)
    for y in range(h // 2):
        for x in range(w // 2):
            base = (y * 2 * w + x * 2) * 4
            o = (y * (w // 2) + x) * 4
            for c in range(4):
                s = px[base + c] + px[base + w * 4 + c] + px[base + 4 + c] + px[base + w * 4 + 4 + c]
                out[o + c] = (s + 2) >> 2
    return list(out), w // 2, h // 2


def _bc1_block(r, g, b) -> bytes:
    """Encode one 4x4 block (each of ``r``, ``g``, ``b`` 16 bytes) as the 8
    bytes of a DXT1 block: c0 the per-channel max, c1 the per-channel min,
    both 565, the pixels' 2-bit indices of the nearest of the four palette
    colours (smallest squared RGB distance, ties to the lowest index)."""
    c0 = (max(r), max(g), max(b))
    c1 = (min(r), min(g), min(b))

    def to565(v):  # 8 -> 5 / 6 bits, rounded
        return ((v[0] * 31 + 127) // 255) << 11 | ((v[1] * 63 + 127) // 255) << 5 | ((v[2] * 31 + 127) // 255)

    p0, p1 = to565(c0), to565(c1)
    if p0 < p1:
        p0, p1 = p1, p0

    def expand(c):
        rr, gg, bb = c >> 11 & 0x1F, c >> 5 & 0x3F, c & 0x1F
        return ((rr << 3) | (rr >> 2), (gg << 2) | (gg >> 4), (bb << 3) | (bb >> 2))

    e0, e1 = expand(p0), expand(p1)
    if p0 == p1:
        palette = [e0, e0, e0, e0]
    else:
        palette = [
            e0,
            e1,
            ((2 * e0[0] + e1[0]) // 3, (2 * e0[1] + e1[1]) // 3, (2 * e0[2] + e1[2]) // 3),
            ((e0[0] + 2 * e1[0]) // 3, (e0[1] + 2 * e1[1]) // 3, (e0[2] + 2 * e1[2]) // 3),
        ]
    # index bytes in the BC1 row-major layout: byte y holds row y, pixel x at
    # bit 2x (index = (byte >> 2x) & 3)
    out = [p0 & 0xFF, p0 >> 8, p1 & 0xFF, p1 >> 8]
    rowbytes = [0, 0, 0, 0]
    for y in range(4):
        for x in range(4):
            i = y * 4 + x
            best, bestd = 0, 1 << 32
            for j, (pr, pg, pb) in enumerate(palette):
                d = (r[i] - pr) * (r[i] - pr) + (g[i] - pg) * (g[i] - pg) + (b[i] - pb) * (b[i] - pb)
                if d < bestd:  # ties keep the lowest index
                    best, bestd = j, d
            rowbytes[y] |= best << (2 * x)
    out.extend(rowbytes)
    return bytes(out)


def dxt1_body(dds: bytes, size: int) -> bytes:
    """Decode a DDS texture (32-bit RGBA or DXT1), halve it by 2x2 box
    average until it is ``size x size``, and encode it as a DXT1 body
    (``size*size//2`` bytes, no header).

    Pure integer pipeline (the C port copies it exactly):
    - decode the source DDS (RGBA32 or DXT1) to 8-bit RGBA;
    - halve by 2x2 box average, each channel ``(a+b+c+d+2)>>2``, until the
      size matches (64->32, 128->64);
    - BC1 encode per 4x4 block: c0 = per-channel max, c1 = per-channel min
      of the block's RGB; to 565 with ``(v*31+127)/255`` and
      ``(v*63+127)/255``; if c0_565 < c1_565 swap; if equal, all indices 0;
      else the 4-colour palette from the expanded 565 values (expand with
      ``(v<<3)|(v>>2)``, ``(v<<2)|(v>>4)``; p2=(2*p0+p1)/3, p3=(p0+2*p1)/3
      integer), each pixel takes the index of the smallest squared RGB
      distance, ties to the lowest index.
    """
    w, h, px = _decode_rgba(dds)
    if w != h:
        raise MapError(f"texture is {w}x{h}, not square")
    while w > size:
        px, w, h = _box_downsample(px, w, h)
    if w != size:
        raise MapError(f"texture is {w}x{h}, cannot halve it to {size}x{size}")
    out = bytearray(size * size // 2)
    for by in range(0, size, 4):
        for bx in range(0, size, 4):
            r, g, b = [], [], []
            for y in range(4):
                for x in range(4):
                    o = (by + y) * size * 4 + (bx + x) * 4
                    r.append(px[o])
                    g.append(px[o + 1])
                    b.append(px[o + 2])
            k = (by // 4) * (size // 4) + bx // 4
            out[k * 8 : k * 8 + 8] = _bc1_block(r, g, b)
    return bytes(out)


# --- screenshot.xbt (the map preview the editor's list loads) -----------------
# The editor's list preview loader (sub_00052090) mounts each map then checks
# "\Levels\<id>\screenshot.xbt" (string 005D93EC); when it is missing it returns
# WITHOUT unmounting (loc_00052246), leaking one of the 32 archive slots per
# listed map. Every editor-saved map carries one, so the converter writes one
# like the editor's: a 32-byte header then 32768 bytes of DXT1 for a 256x256
# image, blocks in linear order (no swizzle).
#
# Header (32 bytes): `00 01 04 03`, then u32 LE width (256), height (256),
# data size (0x8000), 0x10, 1, 1, 0.
SCREENSHOT_HEADER = bytes([0x00, 0x01, 0x04, 0x03]) + struct.pack("<IIIIIII", 256, 256, 0x8000, 0x10, 1, 1, 0)
SCREENSHOT_SIZE = 32800  # 32-byte header + 32768 DXT1 bytes for 256x256


def _paeth(a, b, c):
    """The PNG Paeth predictor (the nearest of a, b, c to a+b-c)."""
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _png_decode(data: bytes) -> tuple[int, int, list[int]]:
    """Decode a PNG (8-bit, colour type 2 RGB or 6 RGBA, non-interlaced) to
    ``w x h`` RGBA (``w*h*4`` values, RGB order, alpha forced opaque for RGB).

    The five scanline filters (None/Sub/Up/Average/Paeth) are all applied. A
    bad signature, a non-8-bit depth, an unsupported colour type, interlacing,
    a truncated chunk or a short IDAT stream is an error.
    """
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise MapError("not a PNG file (bad signature)")
    ihdr = None
    idat = bytearray()
    off = 8
    n = len(data)
    while off + 8 <= n:
        ln = struct.unpack_from(">I", data, off)[0]
        typ = data[off + 4 : off + 8]
        if off + 12 + ln > n:
            raise MapError(f"PNG chunk {typ!r} runs past end of data")
        chunk = data[off + 8 : off + 8 + ln]
        if typ == b"IHDR":
            ihdr = chunk
        elif typ == b"IDAT":
            idat += chunk
        elif typ == b"IEND":
            break
        off += 12 + ln
    if ihdr is None:
        raise MapError("PNG has no IHDR chunk")
    w, h, bd, ct, comp, flt, inter = struct.unpack(">IIBBBBB", ihdr)
    if not (1 <= w <= 1024 and 1 <= h <= 1024):
        # untrusted package data: bound before any size math (matches the C port)
        raise MapError(f"PNG dimensions {w}x{h} outside 1..1024")
    if bd != 8:
        raise MapError(f"PNG bit depth {bd} not supported (need 8)")
    if ct not in (2, 6):
        raise MapError(f"PNG colour type {ct} not supported (need 2 RGB or 6 RGBA)")
    if comp != 0 or flt != 0 or inter != 0:
        raise MapError("PNG with non-default compression, filter or interlace is not supported")
    channels = 3 if ct == 2 else 4
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as e:
        raise MapError(f"PNG IDAT does not decompress: {e}")
    bpp = w * channels
    if len(raw) != h * (1 + bpp):
        raise MapError(f"PNG raw data is {len(raw)} bytes, expected {h * (1 + bpp)}")
    px = bytearray(w * h * 4)
    prev = bytearray(bpp)  # the previous scanline (RGB/RGBA), for Up/Average/Paeth
    for y in range(h):
        row = y * (1 + bpp)
        f = raw[row]
        cur = bytearray(raw[row + 1 : row + 1 + bpp])
        if f == 1:  # Sub
            for i in range(channels, bpp):
                cur[i] = (cur[i] + cur[i - channels]) & 0xFF
        elif f == 2:  # Up
            for i in range(bpp):
                cur[i] = (cur[i] + prev[i]) & 0xFF
        elif f == 3:  # Average
            for i in range(bpp):
                a = cur[i - channels] if i >= channels else 0
                cur[i] = (cur[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif f == 4:  # Paeth
            for i in range(bpp):
                a = cur[i - channels] if i >= channels else 0
                c = prev[i - channels] if i >= channels else 0
                cur[i] = (cur[i] + _paeth(a, prev[i], c)) & 0xFF
        elif f != 0:  # None (0) needs no work
            raise MapError(f"PNG scanline {y} has unknown filter {f}")
        o = y * w * 4
        if channels == 4:
            for i in range(w):
                px[o + i * 4 : o + i * 4 + 4] = cur[i * channels : i * channels + 4]
        else:
            for i in range(w):
                px[o + i * 4 : o + i * 4 + 3] = cur[i * channels : i * channels + 3]
                px[o + i * 4 + 3] = 0xFF
        prev = cur
    return w, h, list(px)


def _scale_rgba(px: list[int], w: int, h: int, tw: int, th: int) -> list[int]:
    """Scale a ``w x h`` RGBA image to ``tw x th`` by box (area) average.

    Each destination pixel averages the source pixels in the region it covers
    (``[x*tw/w, (x+1)*tw/w)``); a region smaller than one source pixel falls
    back to the single nearest pixel, so an exact 4x upscale of a 64x64
    thumbnail replicates each pixel into a 4x4 block. Each channel is
    ``(sum + count/2) // count`` (round to nearest).
    """
    out = bytearray(tw * th * 4)
    for y in range(th):
        y0 = y * h // th
        y1 = max(y0 + 1, (y + 1) * h // th)
        for x in range(tw):
            x0 = x * w // tw
            x1 = max(x0 + 1, (x + 1) * w // tw)
            s = [0, 0, 0, 0]
            count = 0
            for sy in range(y0, y1):
                base = sy * w * 4
                for sx in range(x0, x1):
                    o = base + sx * 4
                    s[0] += px[o]
                    s[1] += px[o + 1]
                    s[2] += px[o + 2]
                    s[3] += px[o + 3]
                    count += 1
            o = y * tw * 4 + x * 4
            for c in range(4):
                out[o + c] = (s[c] + count // 2) // count
    return list(out)


def _rgba_to_dxt1(px: list[int], w: int, h: int) -> bytes:
    """Encode a ``w x h`` RGBA image as a DXT1 body (``w*h//2`` bytes), 4x4
    blocks in linear row-major order (the same BC1 rules as ``dxt1_body``; the
    alpha channel is unused). ``w`` and ``h`` must be multiples of 4.
    """
    if w % 4 or h % 4:
        raise MapError(f"image is {w}x{h}, not a multiple of 4")
    out = bytearray(w * h // 2)
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            r, g, b = [], [], []
            for y in range(4):
                for x in range(4):
                    o = (by + y) * w * 4 + (bx + x) * 4
                    r.append(px[o])
                    g.append(px[o + 1])
                    b.append(px[o + 2])
            k = (by // 4) * (w // 4) + bx // 4
            out[k * 8 : k * 8 + 8] = _bc1_block(r, g, b)
    return bytes(out)


def fc2_screenshot_body(fc2: bytes | None) -> bytes | None:
    """The 32768-byte DXT1 body of the screenshot embedded in ``FC2_Save``
    (a 256x256 DXT1 DDS at 0x88: 128-byte header, then the body, linear,
    little-endian), or ``None`` when the DDS check (magic, 256x256, DXT1,
    FC2_Save long enough) does not pass.
    """
    off = 0x88  # the DDS in FC2_Save (the CRY region starts later)
    if fc2 is None or len(fc2) < off + 128 + 32768:
        return None
    d = fc2[off:]
    if d[:4] != b"DDS " or d[84:88] != b"DXT1":
        return None
    h, w = struct.unpack_from("<II", d, 12)
    if (w, h) != (256, 256):
        return None
    return fc2[off + 128 : off + 128 + 32768]


def make_screenshot(fc2: bytes | None, thumbnail: bytes | None) -> bytes:
    """Build the 32800-byte ``screenshot.xbt``: the map's own screenshot,
    embedded in ``FC2_Save`` at 0x88 (a 256x256 DXT1 DDS), copied verbatim
    behind the 32-byte header. When the DDS check fails, the STFS thumbnail
    (header field: size u32be @ 0x1712, data @ 0x171A) is decoded, scaled to
    256x256 and encoded as DXT1; when it is ``None`` or undecodable, a plain
    mid-grey picture is used and a note is printed to stderr.
    """
    body = fc2_screenshot_body(fc2)
    if body is not None:
        return SCREENSHOT_HEADER + body
    px = None
    if thumbnail is not None:
        try:
            w, h, decoded = _png_decode(thumbnail)
        except MapError as e:
            print(f"screenshot: thumbnail is not a usable PNG ({e}); using mid-grey", file=sys.stderr)
        else:
            px = _scale_rgba(decoded, w, h, 256, 256)
    if px is None:
        px = [128] * (256 * 256 * 4)  # mid-grey, opaque
    return SCREENSHOT_HEADER + _rgba_to_dxt1(px, 256, 256)


# --- the sd sectors ----------------------------------------------------------
# Predator sd (v0x19): 0x38 header, objects x72, 8 bytes, 65x65 cells x16, then
# 24-byte records x header+0x18, then the mesh (ni u16 indices + nv x 24-byte
# vertices, counts at header +0x0E/+0x10).
# Evolution sd (v0x17): 0x38 header (version 0x17, min/max height f32 at
# +0x20/+0x24), objects x72, 5 zero bytes, 33x33 cells x8 (s16 geomorph delta,
# u16 height /128 m, u32 layer word), the 24-byte records, DXT1 64x64 and
# 32x32 colour, the mesh, then (64, 64) + DXT1 64x64 light map.
def _geomorph_delta(H: list[list[int]], gx: int, gy: int, lx: int, ly: int) -> int:
    """The s16 delta of cell (lx, ly) of a 33x33 sector grid: the parent's
    height minus the cell's own, in 1/128 m (sub_0005DE70).

    The parent is the lowest-set-bit step (x + (x & m), y + (y & m) with
    m = (lx | ly) & -(lx | ly)), stepping back by 2m when it would leave the
    33x33 grid; (0, 0) has no parent and keeps 0.
    """
    v = lx | ly
    if v == 0:
        return 0
    m = v & -v
    px, py = lx + (lx & m), ly + (ly & m)
    if px > 32:
        px -= 2 * m
    if py > 32:
        py -= 2 * m

    def h(x: int, y: int) -> int:
        return H[min(max(y, 0), 128)][min(max(x, 0), 128)]

    return max(-32768, min(32767, h(gx - lx + px, gy - ly + py) - h(gx, gy)))


def convert_sector(sd: bytes, H: list[list[int]], sx: int, sy: int, diffuse: bytes, shadow: bytes) -> bytes:
    """Convert one Predator sd entry (v0x19) to Evolution's v0x17 layout.

    ``H`` is the 129x129 global 2 m height grid; (``sx``, ``sy``) the sector's
    position in the 4x4; ``diffuse`` the 64x64 32-bit colour DDS and ``shadow``
    the 128x128 DXT1 shadow DDS of the sector.
    """
    if sd[:4] != b"KTDS" or struct.unpack_from("<I", sd, 8)[0] != 0x19:
        raise MapError("sector is not a Predator v0x19 KTDS file")
    n = struct.unpack_from("<I", sd, 0x14)[0]
    ni, nv = struct.unpack_from("<HI", sd, 0xE)
    nr = struct.unpack_from("<H", sd, 0x18)[0]
    g = 0x38 + 72 * n + 8
    grid = g + 65 * 65 * 16
    recs = sd[grid : grid + 24 * nr]
    mesh = sd[grid + 24 * nr :]
    if len(mesh) != 2 * ni + 24 * nv:
        raise MapError(f"sector tail is {len(mesh)} bytes, mesh wants {2 * ni + 24 * nv}")

    hdr = bytearray(sd[:0x38])
    struct.pack_into("<I", hdr, 8, 0x17)
    body = bytearray()
    hs = []
    for ly in range(33):
        for lx in range(33):
            gx, gy = sx * 32 + lx, sy * 32 + ly
            cell = sd[g + 16 * (2 * ly * 65 + 2 * lx) : g + 16 * (2 * ly * 65 + 2 * lx) + 16]
            h = struct.unpack_from("<H", cell, 2)[0] & 0x7FFF
            body += struct.pack("<hH", _geomorph_delta(H, gx, gy, lx, ly), h) + cell[12:16]
            hs.append(h / 128)
    struct.pack_into("<ff", hdr, 0x20, min(hs), max(hs))

    col64 = dxt1_body(diffuse, 64)
    col32 = dxt1_body(diffuse, 32)
    light = dxt1_body(shadow, 64)
    return (
        bytes(hdr)
        + sd[0x38 : 0x38 + 72 * n]
        + bytes(5)
        + bytes(body)
        + recs
        + col64
        + col32
        + mesh
        + struct.pack("<II", 64, 64)
        + light
    )


# --- the ShortRange shadows --------------------------------------------------
def insert_shortrange_shadow(sr: bytes, shadow: bytes) -> bytes:
    """Splice the 128x128 DXT1 shadow inline: 'SHDW' + (128, 128) + the DDS
    body, after FLAO + 4 + 256 + 29 field bytes. ``shadow`` is the
    sector's 128x128 DXT1 shadow DDS.
    """
    if shadow[84:88] != b"DXT1":
        raise MapError("shadow is not a DXT1 DDS")
    w, h = struct.unpack_from("<II", shadow, 12)
    if (w, h) != (128, 128):
        raise MapError(f"shadow is {w}x{h}, expected 128x128")
    k = sr.find(b"FLAO")
    if k < 0:
        raise MapError("ShortRange has no FLAO block")
    if sr.find(b"SHDW") >= 0:
        raise MapError("ShortRange already has a SHDW block")
    at = k + 4 + 256 + 29
    if at > len(sr):
        raise MapError("ShortRange ends before the SHDW position")
    return sr[:at] + b"SHDW" + struct.pack("<II", 128, 128) + shadow[128:] + sr[at:]


# --- the 32-bit tables -------------------------------------------------------
def swap_u32(data: bytes, name: str, rec: int) -> bytes:
    """Swap every u32 of a big-endian table to little-endian.

    ``rec`` is the per-record byte size: 12 for zipline.dat (count, count x
    xyz), 16 for mountedweapon.dat (count, count x (xyz, type)); the count
    prefix plus the records must exactly fill the entry.
    """
    if len(data) % 4:
        raise MapError(f"{name}: {len(data)} bytes is not a multiple of 4")
    count = struct.unpack_from(">I", data)[0]
    if count * rec + 4 != len(data):
        raise MapError(f"{name}: {len(data)} bytes is not a {rec}-byte table ({count} records)")
    return struct.pack(f"<{len(data) // 4}I", *struct.unpack(f">{len(data) // 4}I", data))


# --- the one-pass sector rewrite ----------------------------------------------
# Evolution's sdat\\terrain.sdat is a 20-byte KNRT header (N = 4 sectors per
# side: 'KNRT', 0x14, 0x17, N*N, N*N), checked against evo-default-svA's file.
TERRAIN_SDAT = b"KNRT" + struct.pack("<IIII", 0x14, 0x17, 16, 16)


def convert_sectors(
    dat: bytes, entries: list[tuple[int, int, int]], map_id: str
) -> tuple[bytes, list[tuple[int, int, int]]]:
    """Rewrite the level's 16 sectors in Evolution's format, in one pass.

    - ``sdat/sd<N>.sdat``: Predator v0x19 -> Evolution v0x17 (``convert_sector``);
    - ``sdat/ShortRange<N>.sdat``: the inline SHDW shadow (``insert_shortrange_shadow``);
    - ``sdat/terrain.sdat``: the 20-byte KNRT header, written here;
    - ``zipline.dat`` / ``mountedweapon.dat``: every u32 swapped to little-endian;
    - the 32 ``*.xbt`` texture entries are dropped (their data is inlined above).

    The entries are re-tiled in their offset order and the rows keep their
    hash order. Returns ``(new_dat, new_entries)``.

    The 16 ``sdat/sd<N>.sdat`` entries must be Predator v0x19; the texture
    ``.xbt`` files 32-bit DDS (diffuse) and 128x128 DXT1 DDS (shadow); the
    32-bit tables must be big-endian count-prefixed.
    """
    ent = {h: dat[o : o + s] for o, s, h in entries}

    def get(name: str) -> bytes:
        h = entry_key(map_id, name)
        if h not in ent:
            raise MapError(f"no {name!r} entry in the level data")
        return ent[h]

    # The 129x129 global 2 m height grid: every second Predator cell of the
    # 16 65x65 grids (the sector edges duplicate, so all 16 write every cell).
    H = [[0] * 129 for _ in range(129)]
    for s in range(16):
        sd = get(f"sdat/sd{s}.sdat")
        if sd[:4] != b"KTDS" or struct.unpack_from("<I", sd, 8)[0] != 0x19:
            raise MapError(f"sd{s}.sdat is not a Predator v0x19 KTDS file")
        n = struct.unpack_from("<I", sd, 0x14)[0]
        g = 0x38 + 72 * n + 8
        sx, sy = s % 4, s // 4
        for ly in range(33):
            for lx in range(33):
                cell = sd[g + 16 * (2 * ly * 65 + 2 * lx) : g + 16 * (2 * ly * 65 + 2 * lx) + 16]
                H[sy * 32 + ly][sx * 32 + lx] = struct.unpack_from("<H", cell, 2)[0] & 0x7FFF

    new: dict[int, bytes] = {}
    drop: set[int] = set()
    for s in range(16):
        s_ = str(s)
        new[entry_key(map_id, f"sdat/sd{s_}.sdat")] = convert_sector(
            get(f"sdat/sd{s_}.sdat"),
            H,
            s % 4,
            s // 4,
            get(f"sdat/sd{s_}_diffuse_hi.xbt"),
            get(f"sdat/ShortRange{s_}_shadow_hi.xbt"),
        )
        new[entry_key(map_id, f"sdat/ShortRange{s_}.sdat")] = insert_shortrange_shadow(
            get(f"sdat/ShortRange{s_}.sdat"), get(f"sdat/ShortRange{s_}_shadow_hi.xbt")
        )
        drop.add(entry_key(map_id, f"sdat/sd{s_}_diffuse_hi.xbt"))
        drop.add(entry_key(map_id, f"sdat/ShortRange{s_}_shadow_hi.xbt"))
    terrain = get("sdat/terrain.sdat")
    if terrain[:4] != b"KNRT":
        raise MapError("sdat/terrain.sdat is not a KNRT file")
    new[entry_key(map_id, "sdat/terrain.sdat")] = TERRAIN_SDAT
    new[entry_key(map_id, "zipline.dat")] = swap_u32(get("zipline.dat"), "zipline.dat", 12)
    new[entry_key(map_id, "mountedweapon.dat")] = swap_u32(get("mountedweapon.dat"), "mountedweapon.dat", 16)

    # re-tile in offset order around the replacements and drops
    byoff = sorted(entries, key=lambda e: e[0])
    body = bytearray()
    placed: dict[int, tuple[int, int]] = {}
    for off, sz, h in byoff:
        if h in drop:
            continue
        payload = new.get(h, dat[off : off + sz])
        placed[h] = (len(body), len(payload))
        body += payload
    rows = [(placed[h][0], placed[h][1], h) for _o, _s, h in entries if h not in drop]
    return bytes(body), rows


# ---------------------------------------------------------------------------
# conversion
# ---------------------------------------------------------------------------
def convert(package: str, outdir: str, allow_oversize: bool = False) -> dict:
    """Convert one Predator STFS package to an Evolution user-map save folder.

    Returns a dict with the save folder, forged map id, display name, dat
    size, and written file paths.
    """
    info = stfs.summarize(package)
    shift = info["shift"]
    fc2 = None
    for e in info["entries"]:
        if e["name"] == FC2_SAVE_NAME:
            fc2 = stfs.read_file(info["data"], e, shift)
            break
    if fc2 is None:
        raise MapError(f"no {FC2_SAVE_NAME} file in package")

    display = _to_latin1(info["header"]["display_name"])
    # The description and author come from the FC2_Save header; the STFS
    # publisher (empty in every sample seen) is the author fallback, and
    # Evolution's own default is the description fallback when it is empty.
    fc2_desc, fc2_auth = fc2_save_meta(fc2)
    pub = _to_latin1(info["header"]["publisher"])
    author = (fc2_auth if fc2_auth.strip() else (pub if pub.strip() else ""))[:40]
    # the editor refuses to save a blank description
    description = (fc2_desc if fc2_desc.strip() else "Player Created Map")[:40]

    entries, end = parse_embedded_index(fc2)
    cry_off = find_cry(fc2)

    # Slice the .dat from the CRY region (the index tiles it from 0), then
    # give the level the name/author/description the game shows and re-lay the
    # entries out.
    dat = fc2[cry_off : cry_off + end]
    ld = find_leveldata(entries, dat)
    off, size, ld_hash = entries[ld]
    dat, entries = replace_entry(dat, entries, ld, add_level_info(dat[off : off + size], display, author, description))

    map_id = forge_map_id(fc2, ld_hash)
    dat, entries, warnings = sanitize_missions(dat, entries, map_id, display)
    for w in warnings:
        print(w, file=sys.stderr)
    dat, entries = convert_sectors(dat, entries, map_id)

    # screenshot.xbt: the preview the editor's list loads (sub_00052090). Added
    # before the size cap and the sigs. The picture is the map's own screenshot
    # embedded in FC2_Save at 0x88 (a 256x256 DXT1 DDS, copied verbatim); the
    # STFS thumbnail (size u32be @ 0x1712, data @ 0x171A) is only the fallback.
    # It is an exact 32800-byte entry laid in before the entry with the highest
    # offset, which fit_to_map_size then stretches to fill MAP_SIZE (as the
    # editor's .dat does) -- so the screenshot stays exactly 32800 bytes and no
    # filler entry is invented.
    pkg = info["data"]
    thumb_size = struct.unpack_from(">I", pkg, 0x1712)[0]
    thumbnail = pkg[0x171A : 0x171A + thumb_size] if thumb_size else None
    shot = make_screenshot(fc2, thumbnail)
    last_off = max(off for off, _sz, _h in entries)
    dat = dat[:last_off] + shot + dat[last_off:]
    entries = [(off + len(shot), sz, h) if off == last_off else (off, sz, h) for off, sz, h in entries] + [
        (last_off, len(shot), entry_key(map_id, "screenshot.xbt"))
    ]
    entries = sorted(entries, key=lambda e: e[2])

    check_size(len(dat), allow_oversize)
    dat, entries = fit_to_map_size(dat, entries, allow_oversize)
    fat = make_fat(entries)

    save = save_folder_name(info["data"])

    map_dir = os.path.join(outdir, save, map_id)
    os.makedirs(map_dir, exist_ok=True)

    files = {}
    for fn, buf in (
        (f"{map_id}.dat", dat),
        (f"{map_id}.fat", fat),
        (f"{map_id}.dat.sig", make_sig(dat)),
        (f"{map_id}.fat.sig", make_sig(fat)),
    ):
        path = os.path.join(map_dir, fn)
        with open(path, "wb") as f:
            f.write(buf)
        files[fn] = path
    for fn, buf in (("SaveMeta.xbx", make_save_meta(display, map_id)), ("SaveImage.xbx", make_save_image())):
        path = os.path.join(outdir, save, fn)
        with open(path, "wb") as f:
            f.write(buf)
        files[fn] = path

    return {
        "save": save,
        "map_id": map_id,
        "name": display,
        "dat_size": len(dat),
        "entries": len(entries),
        "files": files,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Convert a Predator STFS map package to an Evolution user-map save folder."
    )
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_conv = sub.add_parser("convert", help="convert one package to a map save folder")
    p_conv.add_argument("package", help="path to the Predator STFS package")
    p_conv.add_argument("outdir", help="output directory (a <save>/<id>/ folder is created inside)")
    p_conv.add_argument(
        "--allow-oversize",
        action="store_true",
        help="write the folder even if the map data exceeds the 0x1F0000 Evolution size (experiments only)",
    )
    args = ap.parse_args(argv)
    if args.cmd == "convert":
        try:
            result = convert(args.package, args.outdir, args.allow_oversize)
        except MapError as e:
            print(f"error: {e}", file=sys.stderr)
            return 1
        print(f"map name : {result['name']!r}")
        print(f"save     : {result['save']}")
        print(f"map id   : {result['map_id']}")
        print(f".dat     : {result['dat_size']} bytes ({result['entries']} FAT entries)")
        for fn, path in result["files"].items():
            print(f"  {fn:<16} -> {path}")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
