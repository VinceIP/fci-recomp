"""tools/predator_map.py: embedded-index parse, 12-byte .fat writer, size rule, sig,
SaveMeta layout, the forged map id, and the LevelInfo attributes.

The 12-byte .fat writer is proven byte-identical against the three Evolution
samples in build/qwen-in/ (test_fat_writer_reproduces_evolution_samples), and
the full converter is checked against a real Predator package when present.
"""

import hashlib
import hmac
from pathlib import Path
import struct
import sys
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import pytest  # noqa: E402

import crcforge  # noqa: E402
import predator_map  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_stfs import build_package as build_stfs_package  # noqa: E402


# ---------------------------------------------------------------------------
# helpers: build a synthetic FC2_Save with a valid 16-byte index
# ---------------------------------------------------------------------------
def make_index(entries):
    """Build the 16-byte DAT2 index bytes from (offset, size, hash) rows.

    ``entries`` must be in hash-ascending order and tile from 0.
    """
    out = bytearray()
    out += b"DAT2"
    out += struct.pack("<I", len(entries))
    for off, sz, h in entries:
        out += struct.pack("<IIII", off, sz, sz, h)  # size repeated
    return bytes(out)


def make_fc2_save(desc, author, index, cry):
    """Build a synthetic FC2_Save matching the real header layout:

    version at 0x00, the description in the 42-char (0x54-byte) UTF-16BE field
    at 0x14, the author's gamertag (UTF-16BE, NUL-terminated) at 0x68, then the
    DAT2 index and the CRY region.
    """
    out = bytearray()
    out += struct.pack(">I", 1)  # version at 0x00
    out += b"\x00" * 0x10  # pad to 0x14
    d = desc.encode("utf-16-be")
    out += d + b"\x00" * (0x54 - len(d))  # description field: 0x54 bytes (42 chars)
    out += author.encode("utf-16-be") + b"\x00\x00"  # author at 0x68, NUL-terminated
    out += index
    out += cry
    return bytes(out)


def build_pkg(tmp_path, fc2, title_id=0x555307DC, display="Test Map"):
    data = build_stfs_package("FC2_Save", fc2, title_id, display)
    p = tmp_path / "P20080150000000000000001"
    p.write_bytes(data)
    return p


def _forgeable_under(fc2: bytes, h: int) -> bool:
    try:
        predator_map.forge_map_id(fc2, h)
        return True
    except predator_map.MapError:
        return False


def settle_fc2(rows, dat, ld_idx=1, desc="Player Created Map", author=""):
    """Rebuild the FC2_Save until the ld entry's hash is one the id forge can reach.

    The free-bit system has rank 31 (11 chars x 3 bits), so exactly half the
    hashes are reachable for a given package; the hash is inside the package
    (it feeds the SHA-1 prefix), so adjust it until both agree. The scan is
    fixed, so the result is deterministic.
    """
    rows = list(rows)
    for _ in range(16):
        fc2 = make_fc2_save(desc, author, make_index(rows), dat)
        if _forgeable_under(fc2, rows[ld_idx][2]):
            return fc2
        o, s, h = rows[ld_idx]
        for d in range(1, 256):
            if _forgeable_under(fc2, h ^ d):
                rows[ld_idx] = (o, s, h ^ d)
                break
    raise AssertionError("could not settle on a forgeable leveldata hash")


def tiling_entries(chunks):
    """chunks: list of payload bytes -> (offset, size, hash) rows in hash order.

    Assigns a distinct ascending hash to each chunk (by index) and lays the
    chunks out back-to-back from 0. Returns (entries, dat).
    """
    rows = []
    dat = bytearray()
    for i, buf in enumerate(chunks):
        rows.append((len(dat), len(buf), 0x1000 + i))  # hash ascending by index
        dat += buf
    return rows, bytes(dat)


def path_hash(map_id: str, file_name: str) -> int:
    """The index hash: CRC-32 (zlib) of the lower-case full path."""
    return zlib.crc32(b"\\levels\\" + map_id.encode() + b"\\" + file_name.encode()) & 0xFFFFFFFF


# ---------------------------------------------------------------------------
# signature
# ---------------------------------------------------------------------------
def test_sig_is_double_hmac_sha1_zero_key():
    data = b"test payload"
    sig = predator_map.make_sig(data)
    assert len(sig) == 40
    K = b"\x00" * 16
    inner = hmac.new(K, data, hashlib.sha1).digest()
    outer = hmac.new(K, inner, hashlib.sha1).digest()
    assert sig == outer + inner


def test_sig_differs_per_input():
    assert predator_map.make_sig(b"a") != predator_map.make_sig(b"b")


def test_sig_matches_evolution_sample():
    sample = Path("build/qwen-in/b89/evolution/SyslinkMaps/aac01e6240c7805a101126205924374")
    dat = sample / "aac01e6240c7805a101126205924374.dat"
    sig = sample / "aac01e6240c7805a101126205924374.dat.sig"
    if not dat.exists():
        return
    assert predator_map.make_sig(dat.read_bytes()) == sig.read_bytes()


# ---------------------------------------------------------------------------
# 12-byte .fat writer: proven byte-identical against the Evolution samples
# ---------------------------------------------------------------------------
def test_fat_writer_reproduces_evolution_samples():
    base = Path("build/qwen-in/b89/evolution/SyslinkMaps")
    if not base.exists():
        return  # samples not present
    checked = 0
    for d in sorted(base.iterdir()):
        if not d.is_dir():
            continue
        fat = (d / f"{d.name}.fat").read_bytes()
        entries = predator_map.parse_fat(fat)
        assert predator_map.make_fat(entries) == fat, f"writer did not reproduce {d.name}.fat"
        checked += 1
    assert checked >= 3, f"expected at least 3 Evolution samples, found {checked}"


def test_parse_fat_roundtrip():
    entries = [(0, 10, 0xA), (10, 20, 0xB), (30, 5, 0xC)]
    raw = predator_map.make_fat(entries)
    assert predator_map.parse_fat(raw) == entries


def test_parse_fat_rejects_bad_magic():
    try:
        predator_map.parse_fat(b"XXXX" + struct.pack("<I", 0))
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for a bad magic")


# ---------------------------------------------------------------------------
# import manifest: converter-versioned "ok" lines (re-convert pre-fix maps)
# ---------------------------------------------------------------------------
# The drop-folder import (src/fci_predator_import.c) records each package in a
# manifest. An "ok" line carries the converter version ("ok@<v>"), like "fail@<v>".
# A map imported by an older converter (or the old versionless "ok") is re-converted, unless
# the player deleted it, so it gains a screenshot.xbt; a current-version "ok" is final. The C lookup is
# unit-tested in tests/manifest_test.c; this mirrors the same rule in Python and
# checks the round-trip: an old-format line triggers one re-conversion, and the
# line it writes is then skipped on the next launch.
_MANIFEST_VERSION = 3  # must match FCI_PRED_CONVERTER_VERSION in fci_predator_convert.h


def _manifest_lookup(line: str, hash_hex: str) -> int:
    """Mirror of fci_predator_import.c:manifest_lookup for one line.
    Returns 1=ok(final), 2=fail(final), 0=not found (re-convert/retry)."""
    if not line.startswith(hash_hex + " "):
        return 0
    p = line[41:]
    if p.startswith("ok"):
        if p[2:3] in (" ", "\n"):
            return 0  # old-format "ok" (no version): re-convert
        if p[2:3] == "@":
            return 1 if int(p[3:].split(None, 1)[0]) == _MANIFEST_VERSION else 0
        return 0
    if p.startswith("fail@"):
        return 2 if int(p[5:].split(None, 1)[0]) == _MANIFEST_VERSION else 0
    return 0


def _manifest_ok_line(hash_hex: str, save_folder: str, source: str) -> str:
    """The line the C import writes on success (manifest_append, status=ok)."""
    return f"{hash_hex} ok@{_MANIFEST_VERSION} {save_folder} {source}\n"


def test_manifest_old_format_triggers_one_reconversion():
    hash_hex = "0123456789abcdef0123456789abcdef01234567"
    # A pre-fix import leaves a versionless "ok" line (the old format).
    old_line = f"{hash_hex} ok E79B64B7CF40 /drop/FishingVillage.zip\n"
    # Launch 1: the old-format line is not final -> the package is re-converted.
    assert _manifest_lookup(old_line, hash_hex) == 0
    # The re-conversion writes a versioned "ok" line for the current converter.
    new_line = _manifest_ok_line(hash_hex, "E79B64B7CF40", "/drop/FishingVillage.zip")
    assert "ok@3" in new_line
    # Launch 2: the current-version line is final -> the package is skipped.
    assert _manifest_lookup(new_line, hash_hex) == 1
    # An older converter's "ok@1"/"ok@2" is also re-converted (not final).
    assert _manifest_lookup(f"{hash_hex} ok@1 E79B64B7CF40 /drop/x.zip\n", hash_hex) == 0
    assert _manifest_lookup(f"{hash_hex} ok@2 E79B64B7CF40 /drop/x.zip\n", hash_hex) == 0
    # A current-version failure is final (not retried on every launch).
    assert _manifest_lookup(f"{hash_hex} fail@3 bad_output_path /drop/x.zip\n", hash_hex) == 2


# ---------------------------------------------------------------------------
# embedded index parse (16-byte entries)
# ---------------------------------------------------------------------------
def test_parse_embedded_index_valid():
    rows, dat = tiling_entries([b"CRY\x01" + b"x" * 50, b"chunk2", b"chunk3"])
    fc2 = make_fc2_save("M", "", make_index(rows), dat)
    entries, end = predator_map.parse_embedded_index(fc2)
    assert end == len(dat)
    # hashes ascending, tiling from 0
    hashes = [h for (_o, _s, h) in entries]
    assert hashes == sorted(hashes)
    byoff = sorted(entries, key=lambda e: e[0])
    prev = 0
    for off, sz, _h in byoff:
        assert off == prev
        prev = off + sz


def test_parse_embedded_index_rejects_size_mismatch():
    rows, dat = tiling_entries([b"CRY\x01abc", b"def"])
    # corrupt: make the third field differ from the second in the first entry
    idx = bytearray(make_index(rows))
    # first entry starts at offset 8; fields are off(4) size(4) size(4) hash(4)
    idx[8 + 4] ^= 0xFF  # flip a byte of the first size field's partner
    fc2 = make_fc2_save("M", "", bytes(idx), dat)
    try:
        predator_map.parse_embedded_index(fc2)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for a size-field mismatch")


def test_parse_embedded_index_rejects_non_ascending_hashes():
    # two chunks but hashes out of order
    rows = [(0, 3, 0xB), (3, 3, 0xA)]
    dat = b"CRY"
    fc2 = make_fc2_save("M", "", make_index(rows), dat)
    try:
        predator_map.parse_embedded_index(fc2)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for non-ascending hashes")


def test_parse_embedded_index_rejects_tiling_gap():
    # gap: second entry starts at 5, not 3
    rows = [(0, 3, 0xA), (5, 3, 0xB)]
    dat = b"CRYxxxx"
    fc2 = make_fc2_save("M", "", make_index(rows), dat)
    try:
        predator_map.parse_embedded_index(fc2)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for a tiling gap")


def test_parse_embedded_index_rejects_end_past_cry():
    rows, _ = tiling_entries([b"CRY\x01" + b"x" * 50])
    fc2 = make_fc2_save("M", "", make_index(rows), b"CRY\x01" + b"x" * 5)  # too short
    try:
        predator_map.parse_embedded_index(fc2)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError when the index end is past the CRY region")


# ---------------------------------------------------------------------------
# size rule (0x1F0000 cap)
# ---------------------------------------------------------------------------
def test_fit_pads_small_dat_with_0x01_and_extends_last_entry():
    # a dat smaller than MAP_SIZE: pad with 0x01, extend the highest-offset entry
    rows, dat = tiling_entries([b"CRY\x01" + b"a" * 100, b"bb"])
    new_dat, new_entries = predator_map.fit_to_map_size(dat, rows)
    assert len(new_dat) == predator_map.MAP_SIZE
    assert new_dat[len(dat) :] == bytes([predator_map.PAD_BYTE]) * (predator_map.MAP_SIZE - len(dat))
    # the extended entry (highest offset) now reaches MAP_SIZE
    byoff = sorted(new_entries, key=lambda e: e[0])
    assert byoff[-1][0] + byoff[-1][1] == predator_map.MAP_SIZE
    # hashes unchanged and still ascending
    hashes = [h for (_o, _s, h) in new_entries]
    assert hashes == sorted(hashes)


def test_fit_unchanged_at_map_size():
    rows = [(0, predator_map.MAP_SIZE, 0xA)]
    dat = b"\x00" * predator_map.MAP_SIZE
    new_dat, new_entries = predator_map.fit_to_map_size(dat, rows)
    assert new_dat is dat and new_entries == rows


def test_fit_refuses_oversize_by_default():
    rows = [(0, predator_map.MAP_SIZE + 1, 0xA)]
    dat = b"\x00" * (predator_map.MAP_SIZE + 1)
    try:
        predator_map.fit_to_map_size(dat, rows)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for an oversized dat")


def test_fit_allows_oversize_when_flagged():
    rows = [(0, predator_map.MAP_SIZE + 1, 0xA)]
    dat = b"\x00" * (predator_map.MAP_SIZE + 1)
    new_dat, new_entries = predator_map.fit_to_map_size(dat, rows, allow_oversize=True)
    assert new_dat is dat and new_entries == rows


def test_check_size_refuses_oversize():
    try:
        predator_map.check_size(predator_map.MAP_SIZE + 1, allow_oversize=False)
    except predator_map.MapError as e:
        assert hex(predator_map.MAP_SIZE) in str(e)
        return
    raise AssertionError("expected MapError for an oversized end")


def test_check_size_allows_when_flagged():
    predator_map.check_size(predator_map.MAP_SIZE + 1, allow_oversize=True)  # no raise


# ---------------------------------------------------------------------------
# SaveMeta.xbx and the save folder name
# ---------------------------------------------------------------------------
def test_save_meta_bytes():
    # 166 bytes: BOM + "Name=" + name (upper, cut, padded to 40) + "1000" + 31-char id + CRLF
    map_id = "869fe285eb073930200855370637350"
    meta = predator_map.make_save_meta("Fishing Village", map_id)
    assert len(meta) == 166
    expected = "Name=" + "FISHING VILLAGE".ljust(40, " ") + "1000" + map_id + "\r\n"
    assert meta == b"\xff\xfe" + expected.encode("utf-16-le")


def test_save_meta_cuts_long_name():
    map_id = "0" * 31
    meta = predator_map.make_save_meta("X" * 60, map_id)
    assert len(meta) == 166
    text = meta[2:].decode("utf-16-le")
    assert text == "Name=" + "X" * 40 + "1000" + map_id + "\r\n"


def test_save_meta_rejects_bad_id_length():
    try:
        predator_map.make_save_meta("Map", "abc")
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for a short map id")


def test_save_folder_name_is_12_upper_hex_from_package():
    package = b"some STFS package bytes"
    save = predator_map.save_folder_name(package)
    assert len(save) == 12
    assert save == save.upper()
    int(save, 16)  # all hex
    assert save == hashlib.sha1(package).hexdigest()[:12].upper()
    # stable: a rerun over the same bytes gives the same name
    assert save == predator_map.save_folder_name(package)


# ---------------------------------------------------------------------------
# the forged map id (the index hashes carry it)
# ---------------------------------------------------------------------------
def test_forge_map_id_reproduces_hashes():
    # a made-up old id defines the original hashes; the forged id must keep them
    old_id = "0000000000000000000000000000008"
    assert len(old_id) == 31
    ld_hash = path_hash(old_id, "leveldata.xml")
    fc2 = b"fake FC2_Save payload"
    new_id = predator_map.forge_map_id(fc2, ld_hash)
    # shape: 16 hex from SHA-1 of FC2_Save, then "2008", then 11 of '0'-'7'
    assert len(new_id) == 31
    assert new_id[:16] == hashlib.sha1(fc2).hexdigest()[:16]
    assert new_id[16:20] == "2008"
    assert set(new_id[20:]) <= set("01234567")
    # leveldata.xml keeps its original hash
    assert path_hash(new_id, "leveldata.xml") == ld_hash
    # a second file name: the forged id gives the same hash as the old id
    for name in ("mission_ffa.xml", "brush.lst", "mountedweapon.dat"):
        assert path_hash(new_id, name) == path_hash(old_id, name)


def test_forge_map_id_is_deterministic():
    old_id = "0000000000000000000000000000008"
    ld_hash = path_hash(old_id, "leveldata.xml")
    fc2 = b"fake FC2_Save payload"
    one = predator_map.forge_map_id(fc2, ld_hash)
    assert one == predator_map.forge_map_id(fc2, ld_hash)
    # a different FC2_Save gives a different id prefix (same register target)
    other = predator_map.forge_map_id(b"different FC2_Save", ld_hash)
    assert other[:16] != one[:16]
    assert path_hash(other, "leveldata.xml") == ld_hash


def test_find_leveldata_entry():
    ld = b"<LevelData><LevelInfo /></LevelData>"
    rows, dat = tiling_entries([b"CRY\x01" + b"a" * 10, ld, b"bb"])
    assert predator_map.find_leveldata(rows, dat) == 1


def test_find_leveldata_missing_raises():
    rows, dat = tiling_entries([b"CRY\x01" + b"a" * 10, b"not level data"])
    try:
        predator_map.find_leveldata(rows, dat)
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError when no entry starts with <LevelData")


def test_forge_map_id_matches_real_predator_package():
    pkg = Path("build/qwen-in/b89/predator/Fishing Village/P20080150402230420525054")
    if not pkg.exists():
        return  # package not present
    import stfs

    info = stfs.summarize(str(pkg))
    fc2 = stfs.read_file(info["data"], [e for e in info["entries"] if e["name"] == "FC2_Save"][0], info["shift"])
    entries, end = predator_map.parse_embedded_index(fc2)
    cry = predator_map.find_cry(fc2)
    dat = fc2[cry : cry + end]
    ld = predator_map.find_leveldata(entries, dat)
    _off, _sz, ld_hash = entries[ld]
    # the original hash is 0x256266EA (Predator entry 8, research n248)
    assert ld_hash == 0x256266EA
    new_id = predator_map.forge_map_id(fc2, ld_hash)
    assert path_hash(new_id, "leveldata.xml") == ld_hash


# ---------------------------------------------------------------------------
# LevelInfo attributes
# ---------------------------------------------------------------------------
def test_add_level_info_inserts_attributes():
    payload = b'<LevelData><LevelInfo TemplateName="MET" /></LevelData>'
    out = predator_map.add_level_info(payload, 'Fish "Village"', "A & B", "A nice map")
    # attributes inserted at the start, XML-escaped, everything else untouched
    expected = (
        b'<LevelData><LevelInfo LocalizedName="Fish &quot;Village&quot;"'
        b' Author="A &amp; B" Description="A nice map" TemplateName="MET" /></LevelData>'
    )
    assert out == expected


def test_add_level_info_escapes_description():
    payload = b"<LevelData><LevelInfo /></LevelData>"
    out = predator_map.add_level_info(payload, "N", "A", 'Say "hi" & bye')
    assert b'Description="Say &quot;hi&quot; &amp; bye"' in out


def test_add_level_info_no_tag_raises():
    try:
        predator_map.add_level_info(b"<LevelData></LevelData>", "N", "A", "D")
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError when <LevelInfo> is absent")


# ---------------------------------------------------------------------------
# the FC2_Save header: description (0x14) and author (0x68)
# ---------------------------------------------------------------------------
def _fc2_header(desc, author):
    """A minimal FC2_Save header: version, the 42-char description field at
    0x14, the author at 0x68, then a NUL tail (no index/CRY needed)."""
    out = bytearray()
    out += struct.pack(">I", 1)
    out += b"\x00" * 0x10
    d = desc.encode("utf-16-be")
    out += d + b"\x00" * (0x54 - len(d))
    out += author.encode("utf-16-be") + b"\x00\x00"
    out += b"\x00" * 0x20
    return bytes(out)


def test_fc2_save_meta_reads_desc_and_author():
    fc2 = _fc2_header("Player Created Map", "HypnoToadTrance")
    assert predator_map.fc2_save_meta(fc2) == ("Player Created Map", "HypnoToadTrance")


def test_fc2_save_meta_strips_trailing_nuls_and_space():
    # the real "deserted town " sample keeps its trailing space; a long author
    # is read to its NUL, not to a fixed width
    fc2 = _fc2_header("deserted town ", "ARIES5150")
    assert predator_map.fc2_save_meta(fc2) == ("deserted town ", "ARIES5150")


def test_fc2_save_meta_empty_author():
    fc2 = _fc2_header("budblazer", "")
    assert predator_map.fc2_save_meta(fc2) == ("budblazer", "")


def test_fc2_save_meta_ignores_the_0x10_field():
    # the 0x10 u32 is not a length (15/11/15/15 on the samples); the fields are
    # read to their NUL, so a non-matching 0x10 must not truncate them
    fc2 = bytearray(_fc2_header("FCMAPS OUT WITH A BANG 2008", "FROGM4N"))
    struct.pack_into(">I", fc2, 0x10, 3)  # smaller than both strings
    assert predator_map.fc2_save_meta(bytes(fc2)) == ("FCMAPS OUT WITH A BANG 2008", "FROGM4N")


def test_fc2_save_meta_matches_real_samples():
    samples = {
        "P20080150402230420525054": ("Player Created Map", "HypnoToadTrance"),
        "P20080151111122265412794": ("budblazer", "budblazer"),
        "P20080640519511906116060": ("deserted town ", "ARIES5150"),
        "P20080660722232006826212": ("FCMAPS OUT WITH A BANG 2008", "FROGM4N"),
    }
    for pid, (desc, auth) in samples.items():
        path = f"build/qwen-in/b89/predator-out/{pid}/FC2_Save"
        if not Path(path).exists():
            continue  # samples not present
        assert predator_map.fc2_save_meta(Path(path).read_bytes()) == (desc, auth), path


def test_replace_entry_shifts_later_entries():
    rows, dat = tiling_entries([b"aaaa", b"bb", b"cccc"])
    new_payload = b"bb-GROWN"
    new_dat, new_rows = predator_map.replace_entry(dat, rows, 1, new_payload)
    assert new_dat == b"aaaabb-GROWNcccc"
    # offsets shifted by the growth, sizes and hashes kept, row order kept
    assert new_rows == [(0, 4, rows[0][2]), (4, 8, rows[1][2]), (12, 4, rows[2][2])]
    # still tiles
    byoff = sorted(new_rows, key=lambda e: e[0])
    prev = 0
    for off, sz, _h in byoff:
        assert off == prev
        prev = off + sz
    assert prev == len(new_dat)


# ---------------------------------------------------------------------------
# synthetic sector data (Predator v0x19) for the sector conversion
# ---------------------------------------------------------------------------
# A flat converted sector is 13,389 bytes: 0x38 header + 5 + 33*33*8 grid
# (8,712) + 2,048 + 512 DXT1 colour + 8 + 2,048 DXT1 light (no objects,
# records or mesh), as Evolution's own.
FLAT_EVO_SECTOR_SIZE = 0x38 + 5 + 33 * 33 * 8 + 2048 + 512 + 8 + 2048


def make_dds(w, h, body, dxt1=False):
    """A 128-byte DDS header (the game's exact layout) plus ``body``.

    ``dxt1``: a w x h DXT1 file (fourCC 'DXT1' at +84); else a 32-bit file
    with the D3D masks R=0xFF0000 G=0xFF00 B=0xFF A=0xFF000000 (body bytes
    are BGRA). The pixel format struct starts at +76, like the .xbt files.
    """
    out = bytearray(128)
    out[0:4] = b"DDS "
    struct.pack_into("<I", out, 4, 124)
    struct.pack_into("<I", out, 8, 0x1007)  # height | width | pitch
    struct.pack_into("<I", out, 12, h)
    struct.pack_into("<I", out, 16, w)
    struct.pack_into("<I", out, 76, 0x20)  # pixel format size
    if dxt1:
        struct.pack_into("<I", out, 80, 0x4)  # fourCC flag
        out[84:88] = b"DXT1"
        struct.pack_into("<I", out, 108, 0x1000)  # caps: texture
    else:
        struct.pack_into("<I", out, 20, w * 4)  # pitch
        struct.pack_into("<I", out, 80, 0x41)  # RGB | alpha
        struct.pack_into("<I", out, 88, 32)
        struct.pack_into("<I", out, 92, 0xFF0000)
        struct.pack_into("<I", out, 96, 0xFF00)
        struct.pack_into("<I", out, 100, 0xFF)
        struct.pack_into("<I", out, 104, 0xFF000000)
        struct.pack_into("<I", out, 108, 0x1002)  # caps: texture | complex
    return bytes(out) + body


def predator_cells(H, sx, sy):
    """The 65x65 x 16-byte cells of sector (sx, sy): every cell takes the
    height of its 2 m grid point (even cells are the ones the conversion
    reads), u16 0x0080, height at +2, four zero s16, layer word at +12."""
    out = bytearray()
    for cy in range(65):
        for cx in range(65):
            h = H[sy * 32 + cy // 2][sx * 32 + cx // 2]
            out += struct.pack("<HH4hI", 0x0080, h & 0x7FFF, 0, 0, 0, 0, 0x000000FF)
    return bytes(out)


def build_sd_sector(sector, H, nobj=1, nr=2, ni=0, nv=0, hmin=0.0, hmax=1.0):
    """One Predator v0x19 sd entry: 0x38 header, nobj x 72, 8 zero bytes,
    the 65x65 cells over ``H`` (129x129, 1/128 m), nr x 24 records, mesh
    (ni u16 + nv x 24; ni and nv sit at +0x0E/+0x10 of the header)."""
    hdr = bytearray()
    hdr += b"KTDS"
    hdr += struct.pack("<IIII", 0x38, 0x19, sector, nv)
    hdr += struct.pack("<II", nobj, 0x400000 | nr)
    hdr += struct.pack("<5f", 0.0, hmin, hmax, 0.0078125, 0.015625)
    hdr += struct.pack("<2f", 0.015625, 0.0224609375)
    struct.pack_into("<H", hdr, 0xE, ni)
    assert len(hdr) == 0x38
    rec = b"\x11\x22\x33\x44" * 6  # one 24-byte record (type, xyz, f32, u32)
    recs = rec * nr
    mesh = struct.pack(f"<{ni}H", *range(ni)) + bytes(24 * nv)
    return bytes(hdr) + b"\xab" * (72 * nobj) + b"\x00" * 8 + predator_cells(H, sector % 4, sector // 4) + recs + mesh


def build_shortrange(n_patches=1):
    """A Predator ShortRange entry: 32-byte header, n_patches x 276, FLAO +
    256 + 29 field bytes, 8 more bytes, and 16 wall bytes. No SHDW block."""
    hdr = struct.pack("<I3fIIII", 0x01020000, 0.0, 0.0, 4.0, 16, 16, n_patches, 1)
    patch = struct.pack("<II2fI", 0, 0, 1.0, 2.0, 1) + b"\x55" * 256
    return hdr + patch * n_patches + b"FLAO" + b"\x77" * (256 + 29) + b"\x88" * 8 + b"\x99" * 16


def sector_entries(H):
    """The 66 sector-related level entries of a synthetic map, in name order:
    16 sd, 16 ShortRange, 16 diffuse and 16 shadow .xbt, terrain.sdat, the
    two 32-bit tables. Heights in ``H`` (129x129, 1/128 m)."""
    out = []
    for s in range(16):
        out.append((f"sdat/sd{s}.sdat", build_sd_sector(s, H)))
        out.append((f"sdat/ShortRange{s}.sdat", build_shortrange()))
    diff = make_dds(64, 64, bytes((i * 7 + 3) % 256 for i in range(64 * 64 * 4)))
    for s in range(16):
        out.append((f"sdat/sd{s}_diffuse_hi.xbt", diff))
    shadow = make_dds(128, 128, bytes((i * 11 + 5) % 256 for i in range(128 * 128 // 2)), dxt1=True)
    for s in range(16):
        out.append((f"sdat/ShortRange{s}_shadow_hi.xbt", shadow))
    out.append(("sdat/terrain.sdat", b"KNRT" + struct.pack("<IIII", 0x14, 0x19, 16, 16) + b"\x00" * 4096))
    zipline = struct.pack(">I", 2) + struct.pack(">3f", 1.5, 2.5, 3.5) * 2
    mounted = struct.pack(">I", 1) + struct.pack(">3fI", 4.5, 5.5, 6.5, 42)
    out.append(("zipline.dat", zipline))
    out.append(("mountedweapon.dat", mounted))
    return out


def sector_heights():
    """A 129x129 2 m height grid (1/128 m) with a known pattern."""
    return [[(gx * 3 + gy * 5) % 64 + 1600 for gx in range(129)] for gy in range(129)]


def flat_heights(h=1536):
    """A flat 129x129 grid (12.0 m)."""
    return [[h] * 129 for _ in range(129)]


# ---------------------------------------------------------------------------
# the sector conversion
# ---------------------------------------------------------------------------
def test_flat_sector_converts_to_evolution_size():
    H = flat_heights()
    sd = build_sd_sector(0, H, nobj=0, nr=0, ni=0, nv=0)
    diffuse = make_dds(64, 64, b"\x00" * 16384)
    shadow = make_dds(128, 128, b"\x00" * 8192, dxt1=True)
    out = predator_map.convert_sector(sd, H, 0, 0, diffuse, shadow)
    assert len(out) == FLAT_EVO_SECTOR_SIZE == 13389
    assert out[:4] == b"KTDS"
    assert struct.unpack_from("<I", out, 8)[0] == 0x17  # version down from 0x19
    assert out[0x38 : 0x38 + 5] == b"\x00" * 5  # the 5-byte separator
    # the grid: 33x33 x 8, all zero delta, height 1536, layer word 0x000000FF
    g = 0x38 + 5
    assert out[g : g + 8] == struct.pack("<hHI", 0, 1536, 0x000000FF)
    # the header min/max are the sector's heights in metres
    assert struct.unpack_from("<ff", out, 0x20) == (12.0, 12.0)
    # the DXT1 blocks are the right sizes and the light map dims are (64, 64)
    assert struct.unpack_from("<II", out, len(out) - 2056) == (64, 64)


def test_sector_layout_objects_records_mesh():
    H = sector_heights()
    sd = build_sd_sector(3, H, nobj=2, nr=3, ni=5, nv=4)
    out = predator_map.convert_sector(
        sd,
        H,
        3 % 4,
        3 // 4,
        make_dds(64, 64, bytes((i * 7 + 3) % 256 for i in range(16384))),
        make_dds(128, 128, bytes((i * 11 + 5) % 256 for i in range(8192)), dxt1=True),
    )
    # objects verbatim after the header
    assert out[0x38 : 0x38 + 144] == b"\xab" * 144
    g = 0x38 + 144 + 5
    # grid from the known heights of sector (3, 0)
    for ly in (0, 16, 32):
        for lx in (0, 16, 32):
            cell = out[g + 8 * (ly * 33 + lx) : g + 8 * (ly * 33 + lx) + 8]
            d, h, layer = struct.unpack("<hHI", cell)
            assert h == H[ly][3 * 32 + lx]
            assert layer == 0x000000FF
    # the 24-byte records and the mesh follow the grid, in order
    recs = out[g + 33 * 33 * 8 : g + 33 * 33 * 8 + 72]
    assert recs == b"\x11\x22\x33\x44" * 18  # 3 x 24-byte records
    mesh = out[g + 33 * 33 * 8 + 72 + 2048 + 512 : g + 33 * 33 * 8 + 72 + 2048 + 512 + 10 + 96]
    assert mesh == struct.pack("<5H", 0, 1, 2, 3, 4) + b"\x00" * 96
    assert len(out) == FLAT_EVO_SECTOR_SIZE + 144 + 72 + 10 + 96


def test_geomorph_delta_hand_checked_3x3():
    # a 3x3 corner of the grid: h(x, y) = 10 + 10x + 10y (1/128 m)
    H = [[0] * 129 for _ in range(129)]
    for gy in range(3):
        for gx in range(3):
            H[gy][gx] = 10 + 10 * gx + 10 * gy
    # (0, 0) has no parent; (1, 0) parents to (2, 0): 30 - 20
    assert predator_map._geomorph_delta(H, 0, 0, 0, 0) == 0
    assert predator_map._geomorph_delta(H, 1, 0, 1, 0) == 10
    # (0, 1) parents to (0, 2): 30 - 20; (1, 1) to (2, 2): 50 - 30
    assert predator_map._geomorph_delta(H, 0, 1, 0, 1) == 10
    assert predator_map._geomorph_delta(H, 1, 1, 1, 1) == 20
    # a real cell of the converted grid carries the delta, not the file's s16
    Hf = [[(10 + 10 * (gx % 3) + 10 * (gy % 3)) for gx in range(129)] for gy in range(129)]
    sd = build_sd_sector(0, Hf, nobj=0, nr=0, ni=0, nv=0)
    diffuse = make_dds(64, 64, b"\x00" * 16384)
    shadow = make_dds(128, 128, b"\x00" * 8192, dxt1=True)
    out = predator_map.convert_sector(sd, Hf, 0, 0, diffuse, shadow)
    g = 0x38 + 5
    d, h, _layer = struct.unpack("<hHI", out[g + 8 : g + 16])  # cell (1, 0)
    assert (d, h) == (10, 20)


def test_shortrange_shadow_insertion_offset():
    sr = build_shortrange(n_patches=2)
    shadow = make_dds(128, 128, (bytes(range(1, 256)) + b"\x00") * 32, dxt1=True)
    out = predator_map.insert_shortrange_shadow(sr, shadow)
    k = sr.find(b"FLAO")
    at = k + 4 + 256 + 29  # FLAO + 4 + 256 + 29 field bytes
    assert out[:at] == sr[:at]
    assert out[at : at + 4] == b"SHDW"
    assert struct.unpack_from("<II", out, at + 4) == (128, 128)
    assert out[at + 12 : at + 12 + 8192] == shadow[128:]
    assert out[at + 12 + 8192 :] == sr[at:]
    assert len(out) == len(sr) + 4 + 8 + 8192


def test_shortrange_shadow_rejects_bad_input():
    sr = build_shortrange()
    bad = bytearray(make_dds(64, 64, b"\x00" * 16384, dxt1=True))
    bad[12:16] = struct.pack("<I", 64)  # not 128 wide
    try:
        predator_map.insert_shortrange_shadow(sr, bytes(bad))
    except predator_map.MapError:
        pass
    else:
        raise AssertionError("expected MapError for a non-128x128 shadow")
    # an entry that already has a SHDW block is refused
    sr2 = b"FLAO" + b"\x00" * 285 + b"SHDW" + b"\x00" * 16
    try:
        predator_map.insert_shortrange_shadow(sr2, make_dds(128, 128, b"\x00" * 8192, dxt1=True))
    except predator_map.MapError:
        pass
    else:
        raise AssertionError("expected MapError for an existing SHDW block")


def test_terrain_sdat_header_bytes():
    # 'KNRT', 0x14, 0x17, N*N, N*N with N = 4: the evo-default-svA bytes
    assert predator_map.TERRAIN_SDAT == b"KNRT" + struct.pack("<IIII", 0x14, 0x17, 16, 16)
    assert len(predator_map.TERRAIN_SDAT) == 20


def test_swap_u32_and_size_assert():
    zipline = struct.pack(">I", 2) + struct.pack(">3f", 1.5, 2.5, 3.5) * 2
    out = predator_map.swap_u32(zipline, "zipline.dat", 12)
    assert out == struct.pack("<I", 2) + struct.pack("<3f", 1.5, 2.5, 3.5) * 2
    mounted = struct.pack(">I", 1) + struct.pack(">3fI", 4.5, 5.5, 6.5, 42)
    expected = struct.pack("<I", 1) + struct.pack("<3fI", 4.5, 5.5, 6.5, 42)
    assert predator_map.swap_u32(mounted, "mountedweapon.dat", 16) == expected
    # the count prefix plus the records must exactly fill the entry
    bad = (struct.pack(">I", 1) + b"\x00" * 8, struct.pack(">I", 2) + b"\x00" * 16, b"\x00" * 6)
    for data in bad:
        try:
            predator_map.swap_u32(data, "zipline.dat", 12)
        except predator_map.MapError:
            pass
        else:
            raise AssertionError(f"expected MapError for a {len(data)}-byte table with 12-byte records")


def test_dxt1_body_resizes_and_encodes():
    # a 64x64 32-bit DDS becomes a 2,048-byte DXT1 body at 64 and 512 at 32
    dds = make_dds(64, 64, bytes((i * 7 + 3) % 256 for i in range(64 * 64 * 4)))
    assert len(predator_map.dxt1_body(dds, 64)) == 2048
    assert len(predator_map.dxt1_body(dds, 32)) == 512
    # a 128x128 DXT1 shadow becomes a 2,048-byte body at 64
    shadow = make_dds(128, 128, bytes((i * 11 + 5) % 256 for i in range(8192)), dxt1=True)
    assert len(predator_map.dxt1_body(shadow, 64)) == 2048


def decode_dxt1(body, w, h):
    """Decode a DXT1 body to w x h RGB (the test's own decoder, same integer
    rules as the encoder's palette: p2/p3 in 8-bit space)."""
    px = bytearray(w * h * 3)
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            k = (by // 4) * (w // 4) + bx // 4
            blk = body[k * 8 : k * 8 + 8]
            c0, c1 = blk[0] | blk[1] << 8, blk[2] | blk[3] << 8

            def expand(c):
                r, g, b = c >> 11 & 0x1F, c >> 5 & 0x3F, c & 0x1F
                return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))

            e0, e1 = expand(c0), expand(c1)
            if c0 != c1:
                exp = [
                    e0,
                    e1,
                    ((2 * e0[0] + e1[0]) // 3, (2 * e0[1] + e1[1]) // 3, (2 * e0[2] + e1[2]) // 3),
                    ((e0[0] + 2 * e1[0]) // 3, (e0[1] + 2 * e1[1]) // 3, (e0[2] + 2 * e1[2]) // 3),
                ]
            else:
                exp = [e0, e0, e0, (0, 0, 0)]
            for y in range(4):
                for x in range(4):
                    # BC1 index layout: byte y holds row y, pixel x at bit 2x
                    i = blk[4 + y] >> (2 * x) & 3
                    o = (by + y) * w * 3 + (bx + x) * 3
                    px[o : o + 3] = bytes(exp[i])
    return list(px)


def test_dxt1_body_constant_source_is_flat():
    # a constant 64x64 source: every block has c0 == c1 and all-zero indices
    dds = make_dds(64, 64, bytes([200, 100, 50, 255] * 64 * 64))  # BGRA (50,100,200)
    body = predator_map.dxt1_body(dds, 64)
    first = body[:8]
    for k in range(16):
        assert body[k * 8 : k * 8 + 8] == first
    c0, c1 = first[0] | first[1] << 8, first[2] | first[3] << 8
    assert c0 == c1
    assert first[4:] == b"\x00\x00\x00\x00"
    # the 565 rounding of (50, 100, 200)
    assert c0 == ((50 * 31 + 127) // 255) << 11 | ((100 * 63 + 127) // 255) << 5 | ((200 * 31 + 127) // 255)


def test_dxt1_body_box_average():
    # the halving is a 2x2 box average, (a+b+c+d+2)>>2 per channel: a 64x64
    # source whose top-left 2x2 is known gives a known first output pixel at 32
    px = bytearray(64 * 64 * 4)
    for i in range(64 * 64):
        px[i * 4 : i * 4 + 3] = b"\x80\x80\x80"
        px[i * 4 + 3] = 255
    for x, y, v in ((0, 0, 0), (1, 0, 255), (0, 1, 100), (1, 1, 200)):
        o = (y * 64 + x) * 4
        px[o : o + 3] = bytes([v, v, v])
    dds = make_dds(64, 64, bytes(px))
    body = predator_map.dxt1_body(dds, 32)
    out = decode_dxt1(body, 32, 32)
    # average of (0, 255, 100, 200) per channel: (0+255+100+200+2)>>2 = 139;
    # the 565 palette round-trip shifts it by at most 1
    assert all(abs(v - 139) <= 1 for v in out[0:3]), out[0:3]


def test_dxt1_body_roundtrip_within_encoder_bound():
    # encode a 64x64 gradient and a 128x128 DXT1 shadow, decode the output:
    # the range-fit error stays within max <= 12, mean <= 4 per channel
    def bound(body, w, h, src):
        got = decode_dxt1(body, w, h)
        diffs = [abs(g - s) for g, s in zip(got, src)]
        return max(diffs), sum(diffs) / len(diffs)

    grad = bytearray()
    for y in range(64):
        for x in range(64):
            grad += bytes([x * 4 % 256, y * 4 % 256, (x + y) * 2 % 256, 255])
    dds = make_dds(64, 64, bytes(grad))
    src = []
    for i in range(64 * 64):
        src += [grad[i * 4 + 2], grad[i * 4 + 1], grad[i * 4]]  # BGRA -> RGB
    m, mean = bound(predator_map.dxt1_body(dds, 64), 64, 64, src)
    assert m <= 12 and mean <= 4.0, (m, mean)

    # 128 DXT1 source: a smooth gradient encoded with the same encoder, so
    # the DXT1 decode path is exercised on data a range-fit can bound
    grad128 = bytearray()
    for y in range(128):
        for x in range(128):
            grad128 += bytes([x + y, 255 - x - y, 128 + x - y, 255])
    shadow = make_dds(128, 128, predator_map.dxt1_body(make_dds(128, 128, bytes(grad128)), 128), dxt1=True)
    w128, h128, px128 = predator_map._decode_rgba(shadow)
    avg, w, h = predator_map._box_downsample(px128, w128, h128)
    src64 = [avg[i + c] for i in range(0, len(avg), 4) for c in range(3)]
    m, mean = bound(predator_map.dxt1_body(shadow, 64), 64, 64, src64)
    assert m <= 12 and mean <= 4.0, (m, mean)


def test_dxt1_body_rejects_unsupported_input():
    for bad in (b"not a dds file at all", make_dds(64, 64, b"\x00" * 100), make_dds(64, 32, bytes(16384))):
        try:
            predator_map.dxt1_body(bad, 32)
        except predator_map.MapError:
            pass
        else:
            raise AssertionError(f"expected MapError for {bad[:8]!r}")


# ---------------------------------------------------------------------------
# screenshot.xbt (the map preview the editor's list loads)
# ---------------------------------------------------------------------------
def _sample_thumb(path):
    """The STFS thumbnail PNG of a package (size u32be @ 0x1712, data @ 0x171A)."""
    d = Path(path).read_bytes()
    size = struct.unpack_from(">I", d, 0x1712)[0]
    return d[0x171A : 0x171A + size] if size else None


def test_screenshot_header_bytes_exact():
    # 32-byte header then 32768 DXT1 bytes = 32800 total; the header is
    # `00 01 04 03` + u32 LE 256, 256, 0x8000, 0x10, 1, 1, 0.
    shot = predator_map.make_screenshot(None, None)
    assert len(shot) == 32800 == predator_map.SCREENSHOT_SIZE
    expected = bytes([0x00, 0x01, 0x04, 0x03]) + struct.pack("<IIIIIII", 256, 256, 0x8000, 0x10, 1, 1, 0)
    assert shot[:32] == expected == predator_map.SCREENSHOT_HEADER
    assert len(shot) - 32 == 32768  # DXT1 for 256x256


def _sample_fc2(path):
    """The FC2_Save of a package (the file the embedded screenshot lives in)."""
    import stfs

    info = stfs.summarize(path)
    return next(stfs.read_file(info["data"], e, info["shift"]) for e in info["entries"] if e["name"] == "FC2_Save")


def test_fc2_screenshot_body_reads_embedded_dds():
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    fc2 = _sample_fc2(pkg)
    body = predator_map.fc2_screenshot_body(fc2)
    # the DDS at FC2_Save+0x88: 128-byte header, then the 32768-byte DXT1 body
    assert body == fc2[0x88 + 128 : 0x88 + 128 + 32768]


def test_fc2_screenshot_body_rejects_bad_dds():
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    fc2 = _sample_fc2(pkg)
    good = predator_map.fc2_screenshot_body(fc2)
    assert good is not None
    # a bad magic, a wrong size, a wrong fourcc, or a short FC2_Save
    for name, patch in (
        ("magic", lambda b: b.__setitem__(0x88, 0x58)),
        ("width", lambda b: struct.pack_into("<I", b, 0x88 + 16, 128)),
        ("fourcc", lambda b: b.__setitem__(0x88 + 84, 0x35)),
    ):
        bad = bytearray(fc2)
        patch(bad)
        assert predator_map.fc2_screenshot_body(bytes(bad)) is None, name
    assert predator_map.fc2_screenshot_body(fc2[: 0x88 + 128 + 32767]) is None, "too short"


def test_png_decode_matches_known_pixels():
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    w, h, px = predator_map._png_decode(_sample_thumb(pkg))
    assert (w, h) == (64, 64)

    def get(x, y):
        o = (y * w + x) * 4
        return tuple(px[o : o + 4])

    # known pixels (checked against an independent decode)
    assert get(32, 32) == (249, 179, 87, 255)
    assert get(10, 20) == (28, 12, 7, 255)
    assert get(0, 0) == (127, 127, 127, 0)


def test_png_decode_rejects_unsupported():
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    thumb = _sample_thumb(pkg)
    # a bad signature
    try:
        predator_map._png_decode(b"\x89PNG\r\n\x1a\n" + b"\x00" * 40)
    except predator_map.MapError:
        pass
    else:
        raise AssertionError("expected MapError for a PNG with no IHDR")
    # an unsupported colour type (the IHDR colour-type byte is at offset 25)
    for ct in (0, 4):  # grayscale, RGBA-16-ish
        bad = bytearray(thumb)
        bad[25] = ct
        try:
            predator_map._png_decode(bytes(bad))
        except predator_map.MapError:
            pass
        else:
            raise AssertionError(f"expected MapError for colour type {ct}")
    # a non-8-bit depth (bit-depth byte at offset 24)
    bad = bytearray(thumb)
    bad[24] = 16
    try:
        predator_map._png_decode(bytes(bad))
    except predator_map.MapError:
        pass
    else:
        raise AssertionError("expected MapError for a 16-bit PNG")


def test_png_decode_rejects_oversized_ihdr(capsys):
    """An IHDR width/height outside 1..1024 is rejected before any size math
    (the PNG is untrusted package data); make_screenshot falls back to grey."""
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    thumb = _sample_thumb(pkg)
    # width is the first u32be of the IHDR (at offset 16 of the PNG)
    for big in (2000, 0x7FFFFFFF):
        bad = bytearray(thumb)
        struct.pack_into(">I", bad, 16, big)
        try:
            predator_map._png_decode(bytes(bad))
        except predator_map.MapError:
            pass
        else:
            raise AssertionError(f"expected MapError for width {big}")
    # an oversized thumbnail falls back to mid-grey (and says so on stderr)
    bad = bytearray(thumb)
    struct.pack_into(">I", bad, 16, 2000)
    shot = predator_map.make_screenshot(None, bytes(bad))
    assert len(shot) == 32800
    assert shot[:32] == predator_map.SCREENSHOT_HEADER
    assert "mid-grey" in capsys.readouterr().err


def test_scale_rgba_exact_4x_replicates():
    # a 64x64 source scaled to 256x256 (an exact 4x) replicates each pixel
    # into a 4x4 block
    w = h = 64
    px = []
    for y in range(h):
        for x in range(w):
            px += [(x * 4) % 256, (y * 4) % 256, (x + y) % 256, 255]
    scaled = predator_map._scale_rgba(px, w, h, 256, 256)
    assert len(scaled) == 256 * 256 * 4
    # source pixel (10, 20) -> dest block (40..43, 80..83)
    so = (20 * 64 + 10) * 4
    expect = tuple(px[so : so + 4])
    for dy in range(4):
        for dx in range(4):
            o = ((80 + dy) * 256 + (40 + dx)) * 4
            assert tuple(scaled[o : o + 4]) == expect


def test_screenshot_fallback_is_mid_grey(capsys):
    # no FC2_Save and no thumbnail -> a plain mid-grey picture
    shot = predator_map.make_screenshot(None, None)
    assert len(shot) == 32800
    body = shot[32:]
    # decode the first DXT1 block: a flat mid-grey gives c0 == c1, all-zero indices
    first = body[:8]
    c0, c1 = first[0] | first[1] << 8, first[2] | first[3] << 8
    assert c0 == c1 and first[4:] == b"\x00\x00\x00\x00"
    # the 565 of (128, 128, 128)
    assert c0 == ((128 * 31 + 127) // 255) << 11 | ((128 * 63 + 127) // 255) << 5 | ((128 * 31 + 127) // 255)
    # an undecodable thumbnail also falls back (and says so on stderr)
    predator_map.make_screenshot(None, b"this is not a png at all")
    assert "mid-grey" in capsys.readouterr().err


def test_screenshot_prefers_the_embedded_fc2_dds():
    # the body is the 32768 bytes from FC2_Save+0x190 verbatim (no re-encode)
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    fc2 = _sample_fc2(pkg)
    shot = predator_map.make_screenshot(fc2, _sample_thumb(pkg))
    assert shot == predator_map.SCREENSHOT_HEADER + fc2[0x88 + 128 : 0x88 + 128 + 32768]


def test_screenshot_falls_back_to_thumbnail_when_no_dds():
    # a corrupted embedded DDS falls back to the thumbnail path (not mid-grey)
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    fc2 = bytearray(_sample_fc2(pkg))
    fc2[0x88] = 0x58  # "XDS " -- the DDS check fails
    thumb = _sample_thumb(pkg)
    shot = predator_map.make_screenshot(bytes(fc2), thumb)
    assert shot == predator_map.make_screenshot(None, thumb)
    assert shot[32:] != predator_map.make_screenshot(None, None)[32:]  # not mid-grey


def test_screenshot_body_carries_the_thumbnail():
    pkg = "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054"
    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present")
    thumb = _sample_thumb(pkg)
    shot = predator_map.make_screenshot(None, thumb)
    body = shot[32:]
    decoded = decode_dxt1(body, 256, 256)
    # the source pixel (32, 32) = (249, 179, 87) maps to dest (128..131, 128..131);
    # the DXT1 round-trip stays within a few levels per channel
    o = (128 * 256 + 128) * 3
    got = decoded[o : o + 3]
    assert all(abs(g - s) <= 8 for g, s in zip(got, (249, 179, 87))), got


def test_convert_real_samples_carry_screenshot(tmp_path):
    samples = [
        "build/qwen-in/predator-import/FishingVillage/Fishing Village/P20080150402230420525054",
        "build/qwen-in/predator-import/GhostTown/GHOST TOWN/P20080151111122265412794",
        "build/qwen-in/predator-import/LastCall/Last Call/P20080660722232006826212",
    ]
    for i, pkg in enumerate(samples):
        if not Path(pkg).exists():
            pytest.skip("sample Predator maps not present")
        result = predator_map.convert(pkg, str(tmp_path / f"out{i}"))
        save, mid = result["save"], result["map_id"]
        dest = tmp_path / f"out{i}" / save / mid
        dat = (dest / f"{mid}.dat").read_bytes()
        fat = predator_map.parse_fat((dest / f"{mid}.fat").read_bytes())
        # tiling and hash order hold with the new screenshot entry
        byoff = sorted(fat, key=lambda e: e[0])
        prev = 0
        for off, sz, _h in byoff:
            assert off == prev
            prev = off + sz
        assert prev == len(dat) == predator_map.MAP_SIZE
        assert [h for (_o, _s, h) in fat] == sorted(h for (_o, _s, h) in fat)
        # the screenshot entry is present, exactly 32800 bytes, with the header,
        # and is the second-to-last entry by offset
        sk = predator_map.entry_key(mid, "screenshot.xbt")
        found = [e for e in fat if e[2] == sk]
        assert len(found) == 1
        off, sz, _h = found[0]
        assert sz == 32800
        assert dat[off : off + 32] == predator_map.SCREENSHOT_HEADER
        # the body is the map's own screenshot from FC2_Save, copied verbatim
        fc2 = _sample_fc2(pkg)
        assert dat[off + 32 : off + 32800] == fc2[0x88 + 128 : 0x88 + 128 + 32768]
        assert byoff[-2][0] == off
        # no invented padding entry
        assert not [e for e in fat if e[2] == predator_map.entry_key(mid, "pad")]
        # the last entry by offset is a real file, stretched to end at MAP_SIZE
        loff, lsz, lh = byoff[-1]
        assert lh != sk
        assert loff + lsz == predator_map.MAP_SIZE
        # sigs cover the new .dat and .fat
        assert (dest / f"{mid}.dat.sig").read_bytes() == predator_map.make_sig(dat)
        assert (dest / f"{mid}.fat.sig").read_bytes() == predator_map.make_sig((dest / f"{mid}.fat").read_bytes())


# ---------------------------------------------------------------------------
# full conversion (synthetic, small -> padded to MAP_SIZE)
# ---------------------------------------------------------------------------
def sector_map_pkg(tmp_path, display="Fishing Village", H=None, extra=b"", desc="Player Created Map", author=""):
    """A synthetic package with a <LevelInfo> to grow and the 16 sectors.

    The sector entries carry their real index hashes (CRC-32 of
    \\levels\\<map_id>\\<name>), so they are tiled in hash order; the ld entry
    gets room to move first (settle_fc2 keeps it ascending by flipping low
    bits) because the map id is forged from its hash. ``extra`` is one more
    filler entry (used to push the level data over MAP_SIZE).
    """
    H = H if H is not None else flat_heights()
    c1 = b"CRY\x01" + b"a" * 100
    ld = b'<LevelData><LevelInfo TemplateName="MET" /></LevelData>'
    sectors = sector_entries(H)
    if extra:
        sectors = sectors + [("filler.bin", extra)]
    rows, dat = tiling_entries([c1, ld] + [payload for _name, payload in sectors])
    fc2 = settle_fc2(rows, dat, ld_idx=1, desc=desc, author=author)
    entries, end = predator_map.parse_embedded_index(fc2)
    map_id = predator_map.forge_map_id(fc2, entries[1][2])
    # re-assign the sector hashes and tile them in ascending hash order
    keyed = sorted((predator_map.entry_key(map_id, name), payload) for name, payload in sectors)
    rows2 = list(entries[:2])
    off = len(c1) + len(ld)
    for crc, payload in keyed:
        rows2.append((off, len(payload), crc))
        off += len(payload)
    assert [h for _o, _s, h in rows2] == sorted(h for _o, _s, h in rows2)
    # the FC2_Save header (version, the 42-char description field at 0x14, the
    # author at 0x68) is prepended to the rebuilt index + CRY, as in make_fc2_save
    d = desc.encode("utf-16-be")
    header = (
        struct.pack(">I", 1) + b"\x00" * 0x10 + d + b"\x00" * (0x54 - len(d)) + author.encode("utf-16-be") + b"\x00\x00"
    )
    fc2 = header + make_index(rows2) + c1 + ld + b"".join(p for _c, p in keyed)
    return build_pkg(tmp_path, fc2, display=display)


def test_convert_writes_save_folder_layout(tmp_path):
    pkg = sector_map_pkg(tmp_path)
    out = tmp_path / "out"
    result = predator_map.convert(str(pkg), str(out))
    save, mid = result["save"], result["map_id"]
    dest = out / save
    # the six files, in the <save>/<id>/ layout
    for fn in ("SaveMeta.xbx", "SaveImage.xbx"):
        assert (dest / fn).exists(), f"missing {fn}"
    for fn in (f"{mid}.dat", f"{mid}.fat", f"{mid}.dat.sig", f"{mid}.fat.sig"):
        assert (dest / mid / fn).exists(), f"missing {fn}"
    assert result["name"] == "Fishing Village"
    # SaveMeta is byte-exact for the display name and the forged id
    meta = (dest / "SaveMeta.xbx").read_bytes()
    expected = "Name=" + "FISHING VILLAGE".ljust(40, " ") + "1000" + mid + "\r\n"
    assert meta == b"\xff\xfe" + expected.encode("utf-16-le")
    # the .dat is padded to MAP_SIZE and the fat tiles it
    new_dat = (dest / mid / f"{mid}.dat").read_bytes()
    assert len(new_dat) == predator_map.MAP_SIZE
    fat = (dest / mid / f"{mid}.fat").read_bytes()
    entries = predator_map.parse_fat(fat)
    byoff = sorted(entries, key=lambda e: e[0])
    prev = 0
    for off, sz, _h in byoff:
        assert off == prev
        prev = off + sz
    assert prev == predator_map.MAP_SIZE
    # rows are in hash order and the hashes are the CRC of the path under the new id
    hashes = [h for (_o, _s, h) in entries]
    assert hashes == sorted(hashes)
    # the leveldata entry's hash matches its path under the forged id
    assert path_hash(mid, "leveldata.xml") in hashes
    # LevelInfo got the attributes: name from the STFS display name, the
    # description/author from the FC2_Save header (defaults here)
    assert (
        b'<LevelInfo LocalizedName="Fishing Village" Author="" Description="Player Created Map" TemplateName="MET" />'
    ) in new_dat
    # sigs are correct
    assert (dest / mid / f"{mid}.dat.sig").read_bytes() == predator_map.make_sig(new_dat)
    assert (dest / mid / f"{mid}.fat.sig").read_bytes() == predator_map.make_sig(fat)


def test_convert_rerun_gives_same_names(tmp_path):
    pkg = sector_map_pkg(tmp_path)
    r1 = predator_map.convert(str(pkg), str(tmp_path / "out1"))
    r2 = predator_map.convert(str(pkg), str(tmp_path / "out2"))
    assert r1["save"] == r2["save"]
    assert r1["map_id"] == r2["map_id"]
    # and the folders agree byte for byte
    root1, root2 = tmp_path / "out1", tmp_path / "out2"
    for p1 in r1["files"].values():
        rel = Path(p1).relative_to(root1)
        assert (root2 / rel).read_bytes() == Path(p1).read_bytes()


def test_convert_uses_publisher_for_author(tmp_path):
    # the STFS publisher is empty in build_stfs_package, so Author is empty;
    # a non-empty publisher fills it
    pkg = sector_map_pkg(tmp_path, display="Last Call")
    result = predator_map.convert(str(pkg), str(tmp_path / "out"))
    dat = (tmp_path / "out" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert b'<LevelInfo LocalizedName="Last Call" Author=""' in dat

    data = bytearray(pkg.read_bytes())
    pub = "THE CREW".encode("utf-16-be")
    data[0x1611 : 0x1611 + len(pub)] = pub
    p2 = tmp_path / "P20080150000000000000003"
    p2.write_bytes(bytes(data))
    result = predator_map.convert(str(p2), str(tmp_path / "out2"))
    dat = (tmp_path / "out2" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert b'<LevelInfo LocalizedName="Last Call" Author="THE CREW"' in dat


def test_convert_writes_fc2_desc_and_author(tmp_path):
    # the description and author come from the FC2_Save header, not the STFS
    pkg = sector_map_pkg(tmp_path, display="GHOST TOWN", desc="budblazer", author="budblazer")
    result = predator_map.convert(str(pkg), str(tmp_path / "out"))
    dat = (tmp_path / "out" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert (b'<LevelInfo LocalizedName="GHOST TOWN" Author="budblazer" Description="budblazer"') in dat


def test_convert_description_falls_back_to_default(tmp_path):
    # an empty FC2_Save description becomes Evolution's own default
    pkg = sector_map_pkg(tmp_path, display="Last Call", desc="", author="FROGM4N")
    result = predator_map.convert(str(pkg), str(tmp_path / "out"))
    dat = (tmp_path / "out" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert (b'<LevelInfo LocalizedName="Last Call" Author="FROGM4N" Description="Player Created Map"') in dat


def test_convert_author_prefers_fc2_over_publisher(tmp_path):
    # a non-empty FC2_Save author wins over the STFS publisher
    pkg = sector_map_pkg(tmp_path, display="Last Call", desc="d", author="FROGM4N")
    data = bytearray(pkg.read_bytes())
    pub = "THE CREW".encode("utf-16-be")
    data[0x1611 : 0x1611 + len(pub)] = pub
    p2 = tmp_path / "P20080150000000000000009"
    p2.write_bytes(bytes(data))
    result = predator_map.convert(str(p2), str(tmp_path / "out"))
    dat = (tmp_path / "out" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert b'Author="FROGM4N"' in dat
    assert b'Author="THE CREW"' not in dat


def test_convert_cuts_long_desc_and_author_to_40(tmp_path):
    # the description field is 42 chars (0x54 bytes); the author field is
    # variable-length. Both are cut to 40 (the SaveMeta name width) on write.
    long_desc = "x" * 42  # fills the description field, exceeds the 40 cap
    long_author = "y" * 60  # variable-length field, exceeds the 40 cap
    pkg = sector_map_pkg(tmp_path, display="Long", desc=long_desc, author=long_author)
    result = predator_map.convert(str(pkg), str(tmp_path / "out"))
    dat = (tmp_path / "out" / result["save"] / result["map_id"] / f"{result['map_id']}.dat").read_bytes()
    assert b'Author="' + b"y" * 40 + b'"' in dat
    assert b'Description="' + b"x" * 40 + b'"' in dat
    # and nothing longer leaked in
    assert b"y" * 41 not in dat
    assert b"x" * 41 not in dat


def test_convert_oversize_fails_without_flag(tmp_path):
    # a map whose level data exceeds MAP_SIZE even after the sector conversion
    pkg = sector_map_pkg(tmp_path, extra=b"a" * 1_800_000)
    try:
        predator_map.convert(str(pkg), str(tmp_path / "out"))
    except predator_map.MapError as e:
        assert "allow-oversize" in str(e)
        return
    raise AssertionError("expected MapError for an oversized map without the flag")


def test_convert_oversize_writes_with_flag(tmp_path):
    pkg = sector_map_pkg(tmp_path, extra=b"a" * 1_800_000)
    result = predator_map.convert(str(pkg), str(tmp_path / "out"), allow_oversize=True)
    dest = tmp_path / "out" / result["save"] / result["map_id"]
    dat = (dest / f"{result['map_id']}.dat").read_bytes()
    # the .dat is the level data (filler inside) plus padding, over MAP_SIZE
    assert len(dat) > predator_map.MAP_SIZE
    assert b'<LevelInfo LocalizedName="Fishing Village" Author=""' in dat
    assert result["dat_size"] == len(dat)


def test_convert_no_fc2_save_raises(tmp_path):
    data = build_stfs_package("OtherFile", b"payload", 0x555307DC, "X")
    p = tmp_path / "P20080150000000000000002"
    p.write_bytes(data)
    try:
        predator_map.convert(str(p), str(tmp_path / "out"))
    except predator_map.MapError:
        return
    raise AssertionError("expected MapError for a package without FC2_Save")


def test_convert_real_predator_package(tmp_path):
    pkg = Path("build/qwen-in/b89/predator/Fishing Village/P20080150402230420525054")
    if not pkg.exists():
        return  # package not present
    result = predator_map.convert(str(pkg), str(tmp_path / "out"), allow_oversize=True)
    save, mid = result["save"], result["map_id"]
    dest = tmp_path / "out" / save / mid
    dat = (dest / f"{mid}.dat").read_bytes()
    fat = predator_map.parse_fat((dest / f"{mid}.fat").read_bytes())
    # the index still tiles the (grown) .dat and the rows are in hash order
    byoff = sorted(fat, key=lambda e: e[0])
    prev = 0
    for off, sz, _h in byoff:
        assert off == prev
        prev = off + sz
    assert prev == len(dat)
    hashes = [h for (_o, _s, h) in fat]
    assert hashes == sorted(hashes)
    # the leveldata entry (0x256266EA, Predator entry 8) matches its new path
    assert path_hash(mid, "leveldata.xml") in hashes
    # LevelInfo got the STFS display name and the FC2_Save description/author
    assert (
        b'<LevelInfo LocalizedName="Fishing Village" Author="HypnoToadTrance" Description="Player Created Map"'
    ) in dat
    # sigs verify
    assert (dest / f"{mid}.dat.sig").read_bytes() == predator_map.make_sig(dat)
    assert (dest / f"{mid}.fat.sig").read_bytes() == predator_map.make_sig((dest / f"{mid}.fat").read_bytes())


def test_convert_cli(tmp_path, capsys):
    pkg = sector_map_pkg(tmp_path)
    out = tmp_path / "out"
    rc = predator_map.main(["convert", str(pkg), str(out)])
    assert rc == 0
    captured = capsys.readouterr().out
    # the CLI prints the save folder and the id
    lines = captured.splitlines()
    save = [line.split(":")[1].strip() for line in lines if line.startswith("save")][0]
    mid = [line.split(":")[1].strip() for line in lines if line.startswith("map id")][0]
    assert len(save) == 12 and len(mid) == 31
    dat = (out / save / mid / f"{mid}.dat").read_bytes()
    assert len(dat) == predator_map.MAP_SIZE
    assert b"<LevelData>" in dat
    assert "Fishing Village" in captured


def test_convert_cli_oversize_reports_error(tmp_path, capsys):
    pkg = sector_map_pkg(tmp_path, extra=b"a" * 1_800_000)
    rc = predator_map.main(["convert", str(pkg), str(tmp_path / "out")])
    assert rc == 1
    assert "allow-oversize" in capsys.readouterr().err


def test_forge_map_id_retries_unreachable_registers():
    # one prefix reaches only half the registers (rank 31 of 33 bits); the salted retry covers the rest
    fc2 = b"FC2 test payload"
    start = crcforge.fwd(0xFFFFFFFF, b"\\levels\\")
    prefix = hashlib.sha1(fc2).hexdigest()[:16]
    template = (prefix + "2008" + "0" * 11).encode("ascii")
    misses = 0
    for k in range(40):
        ld_hash = path_hash(f"old{k:028d}", "leveldata.xml")
        target = crcforge.state_before(ld_hash, predator_map.LEVELDATA_SUFFIX)
        if crcforge.forge(start, template, list(range(20, 31)), target) is None:
            misses += 1
        new_id = predator_map.forge_map_id(fc2, ld_hash)
        assert path_hash(new_id, "leveldata.xml") == ld_hash
    assert misses > 0


# ---------------------------------------------------------------------------
# mission repair (the fcmaps.net placeholder, research n272)
# ---------------------------------------------------------------------------
import zipfile  # noqa: E402

# the fcmaps.net map editor replaces a mission XML with this text note
_FCMAPS_PLACEHOLDER = b" [This map has been modified with the fcmaps.net map editor] " + b"\x00" * 46000


def _sample_dat(pkg: str):
    """Load (dat, entries, map_id) for a sample package (zip or bare STFS)."""
    import pytest

    import stfs

    if not Path(pkg).exists():
        pytest.skip("sample Predator map not present (players' maps are not in the repository)")

    p = Path(pkg)
    data = p.read_bytes()
    if data[:4] != b"CON ":
        with zipfile.ZipFile(p) as z:
            for n in z.namelist():
                if n.endswith("/"):
                    continue
                b = z.read(n)
                if b[:4] == b"CON ":
                    data = b
                    break
    import os
    import tempfile

    with tempfile.NamedTemporaryFile(delete=False, suffix=".stfs") as tf:
        tf.write(data)
        tmp = tf.name
    try:
        info = stfs.summarize(tmp)
        fc2 = stfs.read_file(info["data"], [e for e in info["entries"] if e["name"] == "FC2_Save"][0], info["shift"])
    finally:
        os.unlink(tmp)
    entries, end = predator_map.parse_embedded_index(fc2)
    cry = predator_map.find_cry(fc2)
    dat = fc2[cry : cry + end]
    ld = predator_map.find_leveldata(entries, dat)
    _o, _s, ld_hash = entries[ld]
    dat, entries = predator_map.replace_entry(
        dat, entries, ld, predator_map.add_level_info(dat[_o : _o + _s], "N", "A", "D")
    )
    map_id = predator_map.forge_map_id(fc2, ld_hash)
    return dat, entries, map_id


def _set_mission_payload(dat, entries, map_id, name, payload):
    """Return (dat, entries) with the entry for `name` replaced by `payload`."""
    import zlib

    h = zlib.crc32(("\\levels\\%s\\%s" % (map_id, name)).lower().encode()) & 0xFFFFFFFF
    for i, (_o, _s, hh) in enumerate(entries):
        if hh == h:
            return predator_map.replace_entry(dat, entries, i, payload)
    raise AssertionError(f"no entry for {name}")


def _mission_list(ld_payload: bytes):
    import re

    m = re.search(rb"<Missions>(.*?)</Missions>", ld_payload, re.DOTALL)
    return re.findall(rb'File="([^"]+)"', m.group(1))


_FISHING = "build/qwen-in/predator-import/FishingVillage.zip"


def test_sanitize_clean_is_noop():
    dat, entries, map_id = _sample_dat(_FISHING)
    new_dat, new_entries, warnings = predator_map.sanitize_missions(dat, entries, map_id, "TEST")
    assert warnings == []
    assert new_dat == dat
    assert new_entries == entries


def test_sanitize_broken_mission0_replaced_with_ffa():
    dat, entries, map_id = _sample_dat(_FISHING)
    # grab FFA's payload before breaking mission0
    import zlib

    ffa_h = zlib.crc32(("\\levels\\%s\\mission_FFA.xml" % map_id).lower().encode()) & 0xFFFFFFFF
    ffa_payload = None
    for o, s, h in entries:
        if h == ffa_h:
            ffa_payload = dat[o : o + s]
    assert ffa_payload is not None
    # break mission0 with the fcmaps.net placeholder
    dat, entries = _set_mission_payload(dat, entries, map_id, "mission_mission0.xml", _FCMAPS_PLACEHOLDER)
    new_dat, new_entries, warnings = predator_map.sanitize_missions(dat, entries, map_id, "TEST")
    assert len(warnings) == 1
    assert "mission_mission0.xml" in warnings[0] and "replaced" in warnings[0]
    # mission0 now carries FFA's payload
    m0_h = zlib.crc32(("\\levels\\%s\\mission_mission0.xml" % map_id).lower().encode()) & 0xFFFFFFFF
    for o, s, h in new_entries:
        if h == m0_h:
            assert new_dat[o : o + s] == ffa_payload
            return
    raise AssertionError("mission0 entry missing after repair")


def test_sanitize_broken_nondefault_mission_dropped():
    dat, entries, map_id = _sample_dat(_FISHING)
    # break TDM (a non-default mission) with the placeholder
    dat, entries = _set_mission_payload(dat, entries, map_id, "Mission_TDM.xml", _FCMAPS_PLACEHOLDER)
    new_dat, new_entries, warnings = predator_map.sanitize_missions(dat, entries, map_id, "TEST")
    assert len(warnings) == 1
    assert "Mission_TDM.xml" in warnings[0] and "dropped" in warnings[0]
    # the leveldata <Missions> list no longer references TDM
    ld = predator_map.find_leveldata(new_entries, new_dat)
    _o, _s, _h = new_entries[ld]
    files = _mission_list(new_dat[_o : _o + _s])
    assert b"Mission_TDM.xml" not in files
    # the other missions remain
    assert b"mission_mission0.xml" in files
    assert b"mission_FFA.xml" in files
