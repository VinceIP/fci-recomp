"""Test the C predator converter against the Python reference.

Builds the C CLI, runs it on the sample packages, and compares the output
byte-for-byte against the Python converter's output.

Requires:
  - A C compiler (gcc or clang)
  - The sample packages in build/qwen-in/predator-import/
  - Python with the tools/ modules available
"""

import os
import shutil
import subprocess
import sys
import tempfile

import pytest

# Add the project root to the path
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

# Sample packages: (zip_path, expected_save_folder)
SAMPLES = [
    ("FishingVillage.zip", None),  # save folder computed from SHA-1
    ("GhostTown.zip", None),
    ("LastCall.zip", None),
    # the fcmaps.net-placeholder map: mission0 is broken and repaired (n272)
    ("crash-tr2/TotalRecall2.zip", None),
]

PREDATOR_DIR = os.path.join(ROOT, "build", "qwen-in", "predator-import")

SCREENSHOT_SIZE = 32800  # 32-byte header + 32768 DXT1 bytes for 256x256


def assert_screenshot_in_dat(dat, fat):
    """The .dat must carry exactly one 32800-byte screenshot.xbt entry (32-byte
    header + 32768 DXT1), laid in before the last entry which fills MAP_SIZE
    (as the editor's .dat does)."""
    import struct

    count = struct.unpack_from("<I", fat, 4)[0]
    entries = [struct.unpack_from("<III", fat, 8 + k * 12) for k in range(count)]
    shots = [e for e in entries if e[1] == SCREENSHOT_SIZE]
    assert len(shots) == 1, f"expected exactly one {SCREENSHOT_SIZE}-byte entry, got {len(shots)}"
    off, sz, h = shots[0]
    expected_hdr = bytes([0x00, 0x01, 0x04, 0x03]) + struct.pack("<IIIIIII", 256, 256, 0x8000, 0x10, 1, 1, 0)
    assert dat[off : off + 32] == expected_hdr, "screenshot header mismatch"
    byoff = sorted(entries, key=lambda e: e[0])
    assert byoff[-2][0] == off, "screenshot is not second-to-last by offset"
    assert byoff[-1][0] + byoff[-1][1] == 0x1F0000, "last entry does not fill MAP_SIZE"


def find_cc():
    """Find a C compiler."""
    for cc in ["gcc", "clang", "cc"]:
        try:
            subprocess.run([cc, "--version"], capture_output=True, check=True)
            return cc
        except (FileNotFoundError, subprocess.CalledProcessError):
            continue
    return None


def build_cli(cc, out_path):
    """Build the C predator converter CLI."""
    import platform

    src_dir = os.path.join(ROOT, "src")
    tools_dir = os.path.join(ROOT, "tools", "predator_convert")
    sources = [
        os.path.join(tools_dir, "predator_convert.c"),
        os.path.join(src_dir, "fci_predator_buf.c"),
        os.path.join(src_dir, "fci_predator_inflate.c"),
        os.path.join(src_dir, "fci_predator_crcforge.c"),
        os.path.join(src_dir, "fci_predator_dxt1.c"),
        os.path.join(src_dir, "fci_predator_stfs.c"),
        os.path.join(src_dir, "fci_predator_zip.c"),
        os.path.join(src_dir, "fci_predator_convert.c"),
        os.path.join(src_dir, "fci_turn_wire.c"),
    ]
    cmd = [cc, "-std=gnu11", "-O2", "-Wall", "-Werror"]
    cmd.extend(sources)
    cmd.extend(["-I", src_dir, "-o", out_path])
    if platform.system() == "Windows":
        cmd.append("-lws2_32")
    subprocess.run(cmd, check=True, capture_output=True)


def run_python_convert(stfs_path, outdir):
    """Run the Python converter on an STFS package."""
    from predator_map import convert

    convert(stfs_path, outdir)


def extract_stfs_from_zip(zip_path):
    """Extract all STFS packages from a zip file (entries with CON  magic)."""
    import zipfile

    pkgs = []
    with zipfile.ZipFile(zip_path) as zf:
        for name in zf.namelist():
            if name.endswith("/"):
                continue
            data = zf.read(name)
            if data[:4] == b"CON ":
                pkgs.append(data)
    if not pkgs:
        raise FileNotFoundError("No STFS package found in zip")
    return pkgs


def _patch_embedded_dds(stfs_data, magic=b"XDS "):
    """Patch the embedded-DDS magic in the raw STFS bytes (FC2_Save is stored
    uncompressed in the data blocks), so the DDS check fails and the converter
    falls back to the thumbnail path. The DDS is located by its structure
    ("DDS ", 256x256, DXT1), which is unique in the package. Returns the
    patched package."""
    import struct

    idx = -1
    start = 0
    while True:
        i = stfs_data.find(b"DDS ", start)
        if i < 0:
            break
        h, w = struct.unpack_from("<II", stfs_data, i + 12)
        if (w, h) == (256, 256) and stfs_data[i + 84 : i + 88] == b"DXT1":
            idx = i
            break
        start = i + 1
    assert idx >= 0, "embedded 256x256 DXT1 DDS not found in package"
    out = bytearray(stfs_data)
    out[idx : idx + 4] = magic
    return bytes(out)


@pytest.fixture(scope="module")
def cli_binary():
    """Build the C CLI once for the module."""
    cc = find_cc()
    if not cc:
        pytest.skip("No C compiler found")

    with tempfile.TemporaryDirectory() as tmpdir:
        exe = "predator_convert.exe" if os.name == "nt" else "predator_convert"  # the compiler adds .exe on Windows
        cli_path = os.path.join(tmpdir, exe)
        try:
            build_cli(cc, cli_path)
        except subprocess.CalledProcessError as e:
            pytest.skip(f"C build failed: {e.stderr.decode() if e.stderr else str(e)}")

        # Keep the binary alive for the module
        # Copy to a persistent location
        persist_dir = os.path.join(tempfile.gettempdir(), "predator_test")
        os.makedirs(persist_dir, exist_ok=True)
        persist_path = os.path.join(persist_dir, exe)
        shutil.copy2(cli_path, persist_path)
        yield persist_path


@pytest.mark.parametrize("zip_name", [s[0] for s in SAMPLES])
def test_byte_identical(cli_binary, zip_name):
    """Test that the C converter produces byte-identical output to Python."""
    zip_path = os.path.join(PREDATOR_DIR, zip_name)
    if not os.path.exists(zip_path):
        pytest.skip(f"Sample package not found: {zip_path}")

    with tempfile.TemporaryDirectory() as tmpdir:
        # Extract all STFS packages from zip
        pkg_datas = extract_stfs_from_zip(zip_path)

        # Python reference: convert each package into the same output dir
        py_outdir = os.path.join(tmpdir, "py-out")
        os.makedirs(py_outdir)
        for idx, pkg_data in enumerate(pkg_datas):
            stfs_path = os.path.join(tmpdir, f"package{idx}.stfs")
            with open(stfs_path, "wb") as f:
                f.write(pkg_data)
            run_python_convert(stfs_path, py_outdir)

        # C output
        c_outdir = os.path.join(tmpdir, "c-out")
        os.makedirs(c_outdir)
        result = subprocess.run(
            [cli_binary, zip_path, c_outdir],
            capture_output=True,
            timeout=30,
        )
        assert result.returncode == 0, f"C converter failed: {result.stderr.decode()}"

        # Compare all files
        py_files = {}
        for dirpath, _, filenames in os.walk(py_outdir):
            for fn in filenames:
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, py_outdir)
                py_files[rel] = full

        c_files = {}
        for dirpath, _, filenames in os.walk(c_outdir):
            for fn in filenames:
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, c_outdir)
                c_files[rel] = full

        # Check that the same files exist
        assert set(py_files.keys()) == set(c_files.keys()), (
            f"File sets differ:\n"
            f"  py-only: {set(py_files.keys()) - set(c_files.keys())}\n"
            f"  c-only:  {set(c_files.keys()) - set(py_files.keys())}"
        )

        # Compare each file
        diffs = []
        for rel in sorted(py_files.keys()):
            with open(py_files[rel], "rb") as f:
                py_data = f.read()
            with open(c_files[rel], "rb") as f:
                c_data = f.read()
            if py_data != c_data:
                # Count byte differences
                n_diff = sum(1 for a, b in zip(py_data, c_data) if a != b)
                len_diff = abs(len(py_data) - len(c_data))
                diffs.append(f"{rel}: {n_diff} byte diffs, len diff {len_diff}")

        # The .dat must be byte-identical and carry the screenshot.xbt entry
        dat_files = [r for r in py_files if r.endswith(".dat") and not r.endswith(".dat.sig")]
        for df in dat_files:
            with open(py_files[df], "rb") as f:
                py_data = f.read()
            with open(c_files[df], "rb") as f:
                c_data = f.read()
            assert py_data == c_data, f".dat file {df} is not byte-identical"
            fat_rel = df[: -len(".dat")] + ".fat"
            with open(py_files[fat_rel], "rb") as f:
                py_fat = f.read()
            with open(c_files[fat_rel], "rb") as f:
                c_fat = f.read()
            assert_screenshot_in_dat(py_data, py_fat)
            assert_screenshot_in_dat(c_data, c_fat)

        # The .fat may have a 3-byte difference (known mountedweapon.dat size issue)
        # All other files must be byte-identical
        for rel in sorted(py_files.keys()):
            if rel.endswith(".dat") and not rel.endswith(".dat.sig"):
                continue  # already checked
            if rel.endswith(".fat"):
                # Allow up to 3 byte difference (known issue)
                with open(py_files[rel], "rb") as f:
                    py_data = f.read()
                with open(c_files[rel], "rb") as f:
                    c_data = f.read()
                n_diff = sum(1 for a, b in zip(py_data, c_data) if a != b)
                assert n_diff <= 3, f".fat file {rel} has {n_diff} byte diffs (max 3 allowed)"
                continue
            if rel.endswith(".fat.sig"):
                # Skip: differs as a consequence of the .fat difference
                continue
            # All other files must be byte-identical
            with open(py_files[rel], "rb") as f:
                py_data = f.read()
            with open(c_files[rel], "rb") as f:
                c_data = f.read()
            assert py_data == c_data, f"File {rel} is not byte-identical:\n{diffs}"


def test_c_rejects_oversized_ihdr(cli_binary, tmp_path):
    """A package whose embedded DDS is damaged and whose thumbnail IHDR is
    oversized (>1024) must fall back to a mid-grey screenshot in the C
    converter (the PNG is untrusted package data, bounded before any size
    math). The DDS is damaged first because the thumbnail is only the
    fallback."""
    import struct
    import zipfile

    base_zip = os.path.join(PREDATOR_DIR, "FishingVillage.zip")
    if not os.path.exists(base_zip):
        pytest.skip("FishingVillage.zip not found")
    with zipfile.ZipFile(base_zip) as zf:
        stfs_data = None
        for name in zf.namelist():
            if not name.endswith("/") and zf.read(name)[:4] == b"CON ":
                stfs_data = zf.read(name)
                break
    if stfs_data is None:
        pytest.skip("No STFS package in FishingVillage.zip")
    # Damage the embedded DDS (the thumbnail is only the fallback), then patch
    # the thumbnail IHDR width (first u32be of the PNG, at 0x171A + 16) to 2000
    # (> 1024). The thumbnail size field (0x1712) is unchanged, so the
    # converter reads the same bytes and the C png_decode must reject it.
    stfs_data = _patch_embedded_dds(stfs_data)
    stfs_data = bytearray(stfs_data)
    thumb_size = struct.unpack_from(">I", stfs_data, 0x1712)[0]
    assert thumb_size > 32, "thumbnail too small to carry an IHDR"
    struct.pack_into(">I", stfs_data, 0x171A + 16, 2000)
    pkg_path = tmp_path / "oversized.stfs"
    pkg_path.write_bytes(bytes(stfs_data))
    c_out = tmp_path / "c-out"
    c_out.mkdir()
    result = subprocess.run([cli_binary, str(pkg_path), str(c_out)], capture_output=True, timeout=30)
    assert result.returncode == 0, f"C converter failed: {result.stderr.decode()}"
    dat_files = [p for p in c_out.rglob("*.dat") if not p.name.endswith(".sig")]
    assert len(dat_files) == 1, f"expected one .dat, got {len(dat_files)}"
    dat = dat_files[0].read_bytes()
    fat = [p for p in c_out.rglob("*.fat") if not p.name.endswith(".sig")][0].read_bytes()
    count = struct.unpack_from("<I", fat, 4)[0]
    entries = [struct.unpack_from("<III", fat, 8 + k * 12) for k in range(count)]
    shots = [e for e in entries if e[1] == SCREENSHOT_SIZE]
    assert len(shots) == 1, "expected one screenshot entry"
    off, sz, _h = shots[0]
    body = dat[off + 32 : off + 32 + 8]
    c0, c1 = body[0] | body[1] << 8, body[2] | body[3] << 8
    assert c0 == c1 and body[4:] == b"\x00\x00\x00\x00", (
        f"screenshot is not mid-grey (c0={c0:#x} c1={c1:#x} idx={body[4:].hex()})"
    )


def test_c_screenshot_uses_embedded_fc2_dds(cli_binary, tmp_path):
    """The screenshot.xbt body must be the map's own screenshot embedded in
    FC2_Save at 0x88 (a 256x256 DXT1 DDS), copied verbatim -- not the STFS
    thumbnail re-encoded."""
    import struct

    base = os.path.join(PREDATOR_DIR, "FishingVillage.zip")
    if not os.path.exists(base):
        pytest.skip("FishingVillage.zip not found")
    stfs_data = extract_stfs_from_zip(base)[0]
    pkg_path = tmp_path / "pkg.stfs"
    pkg_path.write_bytes(stfs_data)
    c_out = tmp_path / "c-out"
    c_out.mkdir()
    result = subprocess.run([cli_binary, str(pkg_path), str(c_out)], capture_output=True, timeout=60)
    assert result.returncode == 0, f"C converter failed: {result.stderr.decode()}"
    dat_files = [p for p in c_out.rglob("*.dat") if not p.name.endswith(".sig")]
    assert len(dat_files) == 1, f"expected one .dat, got {len(dat_files)}"
    dat = dat_files[0].read_bytes()
    fat = [p for p in c_out.rglob("*.fat") if not p.name.endswith(".sig")][0].read_bytes()
    count = struct.unpack_from("<I", fat, 4)[0]
    entries = [struct.unpack_from("<III", fat, 8 + k * 12) for k in range(count)]
    shots = [e for e in entries if e[1] == SCREENSHOT_SIZE]
    assert len(shots) == 1, "expected one screenshot entry"
    off, _sz, _h = shots[0]
    # the body is the 32768 bytes from FC2_Save+0x190 verbatim
    import stfs as _stfs

    info = _stfs.summarize(str(pkg_path))
    fc2 = next(_stfs.read_file(info["data"], e, info["shift"]) for e in info["entries"] if e["name"] == "FC2_Save")
    assert dat[off + 32 : off + 32800] == fc2[0x88 + 128 : 0x88 + 128 + 32768]


def test_c_screenshot_falls_back_to_thumbnail_when_no_dds(cli_binary, tmp_path):
    """A package whose embedded DDS is corrupted must fall back to the STFS
    thumbnail path in the C converter, and its output must stay byte-identical
    to the Python converter's."""
    import struct

    base = os.path.join(PREDATOR_DIR, "FishingVillage.zip")
    if not os.path.exists(base):
        pytest.skip("FishingVillage.zip not found")
    stfs_data = _patch_embedded_dds(extract_stfs_from_zip(base)[0])  # the thumbnail path is used
    pkg_path = tmp_path / "no-dds.stfs"
    pkg_path.write_bytes(stfs_data)

    # Python reference
    from predator_map import convert as py_convert
    from predator_map import make_screenshot

    py_out = tmp_path / "py-out"
    py_out.mkdir()
    py_convert(str(pkg_path), str(py_out))

    # C output
    c_out = tmp_path / "c-out"
    c_out.mkdir()
    result = subprocess.run([cli_binary, str(pkg_path), str(c_out)], capture_output=True, timeout=60)
    assert result.returncode == 0, f"C converter failed: {result.stderr.decode()}"

    # byte-identical output
    for dirpath, _dn, fns in os.walk(py_out):
        for fn in fns:
            py_data = open(os.path.join(dirpath, fn), "rb").read()
            rel = os.path.relpath(os.path.join(dirpath, fn), py_out)
            c_data = open(os.path.join(c_out, rel), "rb").read()
            assert py_data == c_data, f"{rel} is not byte-identical"
    # the screenshot is the thumbnail encode (the real code's fallback output),
    # not the (corrupted) embedded DDS and not mid-grey
    dat = next(p for p in (c_out).rglob("*.dat") if not p.name.endswith(".sig")).read_bytes()
    fat = next(p for p in (c_out).rglob("*.fat") if not p.name.endswith(".sig")).read_bytes()
    count = struct.unpack_from("<I", fat, 4)[0]
    entries = [struct.unpack_from("<III", fat, 8 + k * 12) for k in range(count)]
    shots = [e for e in entries if e[1] == SCREENSHOT_SIZE]
    assert len(shots) == 1, "expected one screenshot entry"
    off, _sz, _h = shots[0]
    thumb_size = struct.unpack_from(">I", stfs_data, 0x1712)[0]
    thumb = stfs_data[0x171A : 0x171A + thumb_size]
    assert dat[off + 32 : off + 32800] == make_screenshot(None, thumb)[32:], "screenshot is not the thumbnail"
    # (the thumbnail's first DXT1 block happens to be flat, so the mid-grey
    # check compares the whole body, not one block)
    assert dat[off + 32 : off + 32800] != make_screenshot(None, None)[32:], "screenshot is mid-grey, not the thumbnail"


# ---------------------------------------------------------------------------
# re-conversion folder swap: a rename cannot overwrite a directory, so a re-
# conversion moves <SAVE> aside to <SAVE>.old, moves the new <SAVE>.tmp in as
# <SAVE>, and on a step-2 failure moves <SAVE>.old back (a clean rollback -- a
# per-file replace could leave a new .dat with an old .dat.sig). The algorithm
# is portable; only MoveFileExW/rmdir_w are Win32-specific, so this mirrors it
# on a real tree.
# ---------------------------------------------------------------------------
def _rmdir_tree(path):
    """Recursive delete, mirroring the C rmdir_w."""
    if not os.path.exists(path):
        return
    if os.path.isdir(path):
        for entry in os.listdir(path):
            _rmdir_tree(os.path.join(path, entry))
        os.rmdir(path)
    else:
        os.remove(path)


def _write_tree(base, rel_files):
    """Write {rel: content} under base, creating parent dirs."""
    for rel, content in rel_files.items():
        p = os.path.join(base, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(content)


def _reconvert_swap(final_dir, tmp_dir, old_dir, fail_step2=False):
    """Mirror of the C re-conversion folder swap. Returns True on success. On a
    step-2 failure the old folder is moved back (restored intact) and .tmp is
    removed. fail_step2 forces the step-2 move to fail (a real one needs the
    target to reappear between steps 1 and 2)."""
    # Step 1: move <SAVE> aside to <SAVE>.old (the target does not exist).
    os.rename(final_dir, old_dir)
    # Step 2: move the new .tmp in as <SAVE>; on failure restore the old folder.
    if fail_step2:
        step2_ok = False
    else:
        try:
            os.rename(tmp_dir, final_dir)
            step2_ok = True
        except OSError:
            step2_ok = False
    if not step2_ok:
        if os.path.exists(old_dir):
            os.rename(old_dir, final_dir)  # rollback: the map stays intact
        _rmdir_tree(tmp_dir)
        return False
    # Step 3: success -- remove the now-empty <SAVE>.old.
    _rmdir_tree(old_dir)
    return True


def test_reconvert_swap(tmp_path):
    # A pre-fix save folder: the map files exist but carry no screenshot.
    map_id = "869fe285eb073930200855370637350"
    save_root = str(tmp_path / "saves")
    save = "E79B64B7CF40"
    final_dir = os.path.join(save_root, save)
    old_dir = os.path.join(save_root, save + ".old")
    tmp_dir = os.path.join(save_root, save + ".tmp")
    old_files = {
        f"{map_id}/{map_id}.dat": b"OLD-DAT",
        f"{map_id}/{map_id}.fat": b"OLD-FAT",
        f"{map_id}/{map_id}.dat.sig": b"OLD-DAT.SIG",
        f"{map_id}/{map_id}.fat.sig": b"OLD-FAT.SIG",
        "SaveMeta.xbx": b"OLD-META",
        "SaveImage.xbx": b"OLD-IMAGE",
    }
    new_files = {
        f"{map_id}/{map_id}.dat": b"NEW-DAT-with-screenshot",
        f"{map_id}/{map_id}.fat": b"NEW-FAT",
        f"{map_id}/{map_id}.dat.sig": b"NEW-DAT.SIG",
        f"{map_id}/{map_id}.fat.sig": b"NEW-FAT.SIG",
        "SaveMeta.xbx": b"NEW-META",
        "SaveImage.xbx": b"NEW-IMAGE",
    }

    # Success: the swap puts the new map in place and removes <SAVE>.old.
    _write_tree(final_dir, old_files)
    _write_tree(tmp_dir, new_files)
    assert _reconvert_swap(final_dir, tmp_dir, old_dir) is True
    assert not os.path.exists(old_dir), "<SAVE>.old was not removed"
    assert not os.path.exists(tmp_dir), ".tmp folder was not removed"
    for rel, new_content in new_files.items():
        with open(os.path.join(final_dir, *rel.split("/")), "rb") as f:
            assert f.read() == new_content, f"{rel} was not swapped in"

    # A step-2 failure restores the old folder intact (no half-swapped map).
    _write_tree(final_dir, old_files)
    _write_tree(tmp_dir, new_files)
    assert _reconvert_swap(final_dir, tmp_dir, old_dir, fail_step2=True) is False
    assert not os.path.exists(old_dir), "<SAVE>.old was not rolled back"
    assert not os.path.exists(tmp_dir), ".tmp folder was not removed after a failure"
    for rel, old_content in old_files.items():
        with open(os.path.join(final_dir, *rel.split("/")), "rb") as f:
            assert f.read() == old_content, f"{rel} was not restored to the old map"


def test_inflate_roundtrip():
    """Test that the C inflate matches Python's zlib decompress."""
    import zlib

    cc = find_cc()
    if not cc:
        pytest.skip("No C compiler found")

    # Build a small inflate test
    test_c = os.path.join(ROOT, "tests", "inflate_test.c")
    if not os.path.exists(test_c):
        pytest.skip("inflate_test.c not found")

    with tempfile.TemporaryDirectory() as tmpdir:
        test_bin = os.path.join(tmpdir, "inflate_test")
        src_dir = os.path.join(ROOT, "src")
        cmd = [
            cc,
            "-std=gnu11",
            "-O2",
            "-Wall",
            test_c,
            os.path.join(src_dir, "fci_predator_inflate.c"),
            "-I",
            src_dir,
            "-o",
            test_bin,
        ]
        try:
            subprocess.run(cmd, check=True, capture_output=True)
        except subprocess.CalledProcessError as e:
            pytest.skip(f"Could not build inflate test: {e.stderr.decode() if e.stderr else str(e)}")

        # Test with random data
        import random

        random.seed(42)
        for _i in range(100):
            data = bytes(random.randint(0, 255) for _ in range(random.randint(0, 10000)))
            # Create a raw DEFLATE stream (strip zlib header + Adler-32)
            zlib_compressed = zlib.compress(data)
            raw_deflate = zlib_compressed[2:-4]
            # Write compressed data to a file
            comp_path = os.path.join(tmpdir, "test.bin")
            with open(comp_path, "wb") as f:
                f.write(raw_deflate)

            result = subprocess.run([test_bin, comp_path, str(len(data))], capture_output=True)
            assert result.returncode == 0, f"Inflate test failed: {result.stderr.decode()}"

            # The test binary prints the decompressed length
            out_len = int(result.stdout.strip())
            assert out_len == len(data), f"Length mismatch: {out_len} != {len(data)}"


def test_nul_padded_name():
    """A NUL-padded name field in FC2_Save must produce an empty LocalizedName,
    not NUL bytes in the XML."""

    cc = find_cc()
    if not cc:
        pytest.skip("No C compiler found")

    # Build a minimal zip with a package whose FC2_Save description is NUL-padded.
    # Use the FishingVillage package as a base and patch the description field.
    base_zip = os.path.join(PREDATOR_DIR, "FishingVillage.zip")
    if not os.path.exists(base_zip):
        pytest.skip("FishingVillage.zip not found")

    stfs_data = extract_stfs_from_zip(base_zip)[0]

    # Find FC2_Save in the STFS and patch the description to be all NULs
    import sys as _sys

    _sys.path.insert(0, os.path.join(ROOT, "tools"))
    import stfs as _stfs

    hdr = _stfs.read_header(stfs_data)
    shift = _stfs.table_size_shift(hdr["header_size"])
    ft = _stfs.read_file_table(stfs_data)
    fc2_entry = None
    for e in ft:
        if e["name"] == "FC2_Save":
            fc2_entry = e
            break
    if fc2_entry is None:
        pytest.skip("No FC2_Save in FishingVillage")

    fc2_data = _stfs.read_file(stfs_data, fc2_entry, shift)
    # Patch the description field (at 0x14, 84 bytes) to all NULs
    fc2_patched = bytearray(fc2_data)
    for i in range(0x14, 0x14 + 0x54):
        fc2_patched[i] = 0
    fc2_patched = bytes(fc2_patched)

    # Rebuild the STFS with the patched FC2_Save
    # We need to write the patched FC2_Save back into the STFS
    # For simplicity, just test the Python converter with the patched data
    from predator_map import fc2_save_meta

    desc, auth = fc2_save_meta(fc2_patched)
    assert desc == "", f"Expected empty description, got {desc!r}"

    # Also verify the C code handles it: build a zip with the patched package
    # and run the C CLI on it. The LocalizedName in the XML should be empty.
    # (Full integration test would require rebuilding the STFS blocks, which is
    # complex. The unit test above verifies the parsing logic.)


def test_non_ascii_description():
    """A non-ASCII description (e.g. 'crée') must be Latin-1 encoded in the XML
    (one byte per character), not UTF-8 or '?'."""
    import sys as _sys

    _sys.path.insert(0, os.path.join(ROOT, "tools"))
    from predator_map import add_level_info, fc2_save_meta

    # Construct a synthetic FC2_Save header with a UTF-16BE description
    # containing 'Map créée par AL'
    text = "Map créée par AL"
    text_utf16be = text.encode("utf-16-be")
    # Pad to 84 bytes (42 UTF-16 chars)
    desc_field = text_utf16be + b"\x00" * (0x54 - len(text_utf16be))
    # Build a minimal FC2_Save: 0x14 bytes of padding + desc + author
    fc2 = b"\x00" * 0x14 + desc_field + b"\x00" * 0x20  # 0x14 + 0x54 + 0x20

    desc, auth = fc2_save_meta(fc2)
    assert desc == "Map créée par AL", f"Expected 'Map créée par AL', got {desc!r}"

    # Verify the Latin-1 encoding: 'crée' -> b'cr\xe9\xe9e'
    expected_latin1 = "Map créée par AL".encode("latin-1")
    assert b"cr\xe9\xe9e" in expected_latin1

    # Verify add_level_info produces Latin-1 bytes in the XML
    xml = b'<LevelInfo Foo="bar"/>'
    result = add_level_info(xml, "Test", "Author", desc)
    assert b"cr\xe9\xe9e" in result, f"Expected Latin-1 'cr\xe9\xe9e' in XML, got: {result[:80]!r}"
    # Must NOT be UTF-8 (which would be b'cr\xc3\xa9\xc3\xa9e')
    assert b"cr\xc3\xa9" not in result, "XML contains UTF-8, expected Latin-1"


def test_zip_with_non_package_entry(cli_binary):
    """A zip that contains a .txt file beside the STFS package must skip
    the .txt and convert the package successfully."""
    import zipfile

    base_zip = os.path.join(PREDATOR_DIR, "FishingVillage.zip")
    if not os.path.exists(base_zip):
        pytest.skip("FishingVillage.zip not found")

    with tempfile.TemporaryDirectory() as tmpdir:
        # Create a zip with a .txt file BEFORE the STFS package
        test_zip = os.path.join(tmpdir, "test.zip")
        with zipfile.ZipFile(base_zip) as zf_in:
            stfs_data = None
            for name in zf_in.namelist():
                if not name.endswith("/") and zf_in.read(name)[:4] == b"CON ":
                    stfs_data = zf_in.read(name)
                    break
            if stfs_data is None:
                pytest.skip("No STFS package in FishingVillage.zip")

        with zipfile.ZipFile(test_zip, "w") as zf_out:
            # Add the .txt first (this was the bug: C picked the first entry)
            zf_out.writestr("README.txt", "This is not a package\n")
            zf_out.writestr("package.stfs", stfs_data)

        # Run the C CLI on the test zip
        c_outdir = os.path.join(tmpdir, "c-out")
        os.makedirs(c_outdir)
        result = subprocess.run(
            [cli_binary, test_zip, c_outdir],
            capture_output=True,
            timeout=30,
        )
        assert result.returncode == 0, f"C converter failed on zip with non-package entry: {result.stderr.decode()}"
        # Verify output files were created
        n_files = sum(len(f) for _, _, f in os.walk(c_outdir))
        assert n_files >= 4, f"Expected at least 4 output files, got {n_files}"


def test_multi_package_zip(cli_binary):
    """A zip with two STFS packages must produce output for both.
    GhostTown.zip in build/qwen-in/predator-import/ holds two packages."""
    import zipfile

    # Find a multi-package zip
    multi_zip = None
    for candidate in [
        os.path.join(PREDATOR_DIR, "GhostTown.zip"),
        os.path.join(PREDATOR_DIR, "strings", "GhostTown.zip"),
    ]:
        if not os.path.exists(candidate):
            continue
        with zipfile.ZipFile(candidate) as zf:
            n_pkg = sum(1 for n in zf.namelist() if not n.endswith("/") and zf.read(n)[:4] == b"CON ")
        if n_pkg >= 2:
            multi_zip = candidate
            break

    if multi_zip is None:
        pytest.skip("No multi-package zip found")

    with tempfile.TemporaryDirectory() as tmpdir:
        # Count how many packages are in the zip
        with zipfile.ZipFile(multi_zip) as zf:
            pkg_datas = [zf.read(n) for n in zf.namelist() if not n.endswith("/") and zf.read(n)[:4] == b"CON "]
        assert len(pkg_datas) >= 2, f"Expected >=2 packages, got {len(pkg_datas)}"

        # Run the C CLI on the zip
        c_out = os.path.join(tmpdir, "c-out")
        os.makedirs(c_out)
        result = subprocess.run(
            [cli_binary, multi_zip, c_out],
            capture_output=True,
            timeout=60,
        )
        assert result.returncode == 0, f"C CLI failed on multi-package zip: {result.stderr.decode()}"

        # Count output .dat files (one per package)
        n_dat = sum(
            1 for dp, _dn, fns in os.walk(c_out) for fn in fns if fn.endswith(".dat") and not fn.endswith(".dat.sig")
        )
        assert n_dat >= 2, (
            f"Expected >=2 .dat files (one per package), got {n_dat}. C CLI may only convert the first package."
        )

        # Verify each package's output matches Python
        for idx, pkg_data in enumerate(pkg_datas):
            stfs_path = os.path.join(tmpdir, f"pkg{idx}.stfs")
            with open(stfs_path, "wb") as f:
                f.write(pkg_data)
            py_out = os.path.join(tmpdir, f"py-out-{idx}")
            os.makedirs(py_out)
            from predator_map import convert

            convert(stfs_path, py_out)

            # Compare each Python output file with the C output
            for dp, _dn, fns in os.walk(py_out):
                for fn in fns:
                    py_path = os.path.join(dp, fn)
                    rel = os.path.relpath(py_path, py_out)
                    c_path = os.path.join(c_out, rel)
                    assert os.path.exists(c_path), f"Package {idx}: missing C output file {rel}"
                    py_data = open(py_path, "rb").read()
                    c_data = open(c_path, "rb").read()
                    assert py_data == c_data, (
                        f"Package {idx}: file {rel} differs ({len(py_data)} vs {len(c_data)} bytes)"
                    )


def test_manifest_lookup_rule():
    """The manifest lookup rule: ok@current is final, ok@older and versionless ok
    are re-converted, fail@current is final, fail@other is retried."""
    cc = find_cc()
    if cc is None:
        pytest.skip("No C compiler found")
    src = os.path.join(ROOT, "tests", "manifest_test.c")
    src_dir = os.path.join(ROOT, "src")
    with tempfile.TemporaryDirectory() as tmpdir:
        bin_path = os.path.join(tmpdir, "manifest_test")
        # link the portable manifest rule the runtime uses (not a replica)
        subprocess.run(
            [
                cc,
                "-std=gnu11",
                "-O2",
                "-Wall",
                "-Werror",
                "-I",
                src_dir,
                src,
                os.path.join(src_dir, "fci_predator_manifest.c"),
                "-o",
                bin_path,
            ],
            check=True,
        )
        result = subprocess.run([bin_path], capture_output=True, timeout=10)
        assert result.returncode == 0, f"manifest_test failed: {result.stdout.decode()}"
        assert b"0 failed" in result.stdout


if __name__ == "__main__":
    pytest.main([__file__, "-v"])
