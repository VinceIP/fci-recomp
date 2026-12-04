"""Reference test for the generated Tessendorf ocean (src/fci_ocean.c).

Compiles the shipping source with the host compiler (cc_helper, as the other *_c.py tests do)
and runs the driver's self-checks, then re-implements the maths of src/fci_ocean.h in numpy
and compares a full frame per channel. The reference is bit-for-bit the header's spec:
splitmix64 + Box-Muller for h0, the Phillips spectrum, the floored looping omega, and the
numpy FFT convention (forward e^{-2 pi i}, inverse e^{+2 pi i} scaled by 1/N).

    pytest tests/test_ocean_c.py
"""

from pathlib import Path
import subprocess

import numpy as np

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()

MASK64 = (1 << 64) - 1
FLAGS = cc_helper.FLAGS + ["-lm"]  # the ocean uses libm


def splitmix64(seed: int):
    """The reference SplitMix64 (src/fci_ocean.h): successive 64-bit outputs from seed."""
    state = seed
    while True:
        state = (state + 0x9E3779B97F4A7C15) & MASK64
        z = state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
        yield (z ^ (z >> 31)) & MASK64


def f32(v: float) -> float:
    """The float32 the C side receives, so both sides use the identical parameter."""
    return float(np.float32(v))


def reference_frame(p: dict, t: float) -> dict:
    """The frame of src/fci_ocean.h, in numpy (double), at time t."""
    n = p["n"]
    t = f32(t)
    kk = np.where(np.arange(n) < n // 2, np.arange(n), np.arange(n) - n)
    k1 = 2.0 * np.pi * kk / f32(p["patch_m"])
    kx, ky = np.meshgrid(k1, k1)  # [j, i], i fastest
    k = np.hypot(kx, ky)
    wd = kx * np.cos(f32(p["wind_dir"])) + ky * np.sin(f32(p["wind_dir"]))
    L = f32(p["wind_ms"]) ** 2 / 9.81

    ph = np.zeros((n, n))
    m = k > 0.0
    ph[m] = (
        f32(p["amp"])
        * np.exp(-1.0 / (k[m] * L) ** 2)
        / k[m] ** 4
        * wd[m] ** 2
        * np.exp(-((k[m] * f32(p["small_m"])) ** 2))
    )
    ph[m] = np.where(wd[m] < 0.0, 0.07 * ph[m], ph[m])

    gen = splitmix64(p["seed"])
    h0 = np.zeros((n, n), complex)
    for j in range(n):
        for i in range(n):
            z1 = next(gen)
            z2 = next(gen)
            u1 = ((z1 >> 11) + 0.5) * 2.0**-53
            u2 = (z2 >> 11) * 2.0**-53
            r = np.sqrt(-2.0 * np.log(u1))
            th = 2.0 * np.pi * u2
            h0[j, i] = (r * np.cos(th) + 1j * r * np.sin(th)) * np.sqrt(ph[j, i] / 2.0)

    w0 = 2.0 * np.pi / f32(p["period_s"])
    om = np.where(m, np.floor(np.sqrt(9.81 * k) / w0) * w0, 0.0)
    # h0(-k): the index (n - i) % n in FFT order is a flip, not a shift
    neg = (-np.arange(n)) % n
    hkt = h0 * np.exp(1j * om * t) + np.conj(h0[np.ix_(neg, neg)]) * np.exp(-1j * om * t)

    h = np.fft.ifft2(hkt)
    realness = np.max(np.abs(h.imag)) / np.max(np.abs(h.real))
    ks = np.where(m, k, 1.0)
    lam = f32(p["chop"])
    ax = np.fft.ifft2((kx**2 / ks) * hkt).real
    by = np.fft.ifft2((ky**2 / ks) * hkt).real
    cxy = np.fft.ifft2((kx * ky / ks) * hkt).real
    j = (1.0 + lam * ax) * (1.0 + lam * by) - (lam * cxy) ** 2
    return {
        "h": h.real,
        "dhdx": np.fft.ifft2(1j * kx * hkt).real,
        "dhdy": np.fft.ifft2(1j * ky * hkt).real,
        "J": j,
        "realness": realness,
    }


def c_frame(exe: Path, p: dict, t: float) -> np.ndarray:
    """Run the driver's frame dump and read back the n*n x 4 floats (x fastest)."""
    vals = (
        p["patch_m"],
        p["wind_ms"],
        p["wind_dir"],
        p["amp"],
        p["small_m"],
        p["chop"],
        p["period_s"],
    )
    args = [str(exe), "frame", str(p["n"]), *(f"{f32(v)!r}" for v in vals), str(p["seed"]), repr(t)]
    r = subprocess.run(args, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, "the ocean driver failed:\n" + r.stdout + r.stderr
    lines = r.stdout.splitlines()
    assert lines[0].startswith("frame ")
    vals = np.array([float(x) for line in lines[1:] for x in line.split()])
    return vals.reshape(p["n"], p["n"], 4)


def test_ocean_c(tmp_path: Path) -> None:
    exe = tmp_path / "ocean_test.exe"
    build, run = cc_helper.build_run(
        [REPO / "src" / "fci_ocean.c", REPO / "tests" / "ocean_test.c"], exe, cc=CC, flags=FLAGS
    )
    assert build.returncode == 0, "the ocean check failed to compile:\n" + build.stderr
    assert run.returncode == 0, "the ocean self-checks failed:\n" + run.stdout + run.stderr

    for name in ("mem-exact", "mem-small", "bad-n", "bad-param", "finite", "nonzero", "loop"):
        line = next((ln for ln in run.stdout.splitlines() if f" {name}" in ln), None)
        assert line is not None and line.startswith("ok"), f"self-check {name} failed:\n" + run.stdout
    assert "7 checks, 0 failed" in run.stdout

    p = {
        "n": 64,
        "patch_m": 64.0,
        "wind_ms": 8.0,
        "wind_dir": 0.5,
        "amp": 1.0,
        "small_m": 0.05,
        "chop": 1.0,
        "period_s": 10.0,
        "seed": 0xDEADBEEF1234,
    }
    for t in (0.0, 0.37, 2.5):
        ref = reference_frame(p, t)
        got = c_frame(exe, p, t)
        assert ref["realness"] < 1e-6, f"the IFFT is not real at t={t}: {ref['realness']:.3e}"
        for ch, name in enumerate(("dhdx", "dhdy", "h", "J")):
            r, g = ref[name], got[..., ch]
            scale = np.max(np.abs(r))
            diff = np.max(np.abs(r - g))
            assert diff < 1e-5 * scale, f"channel {name} at t={t}: max diff {diff:.3e}, scale {scale:.3e}"


def test_ocean_sanity(tmp_path: Path) -> None:
    """The reported numbers: n=128, patch 64 m, wind 8 m/s, Hs ~ 0.5 m, chop 1.0."""
    exe = tmp_path / "ocean_test.exe"
    build, _ = cc_helper.build_run(
        [REPO / "src" / "fci_ocean.c", REPO / "tests" / "ocean_test.c"], exe, cc=CC, flags=FLAGS
    )
    assert build.returncode == 0, "the ocean check failed to compile:\n" + build.stderr

    p = {
        "n": 128,
        "patch_m": 64.0,
        "wind_ms": 8.0,
        "wind_dir": 0.5,
        "amp": 1.0,
        "small_m": 0.05,
        "chop": 1.0,
        "period_s": 10.0,
        "seed": 0x0CEA11,
    }
    # amp scales the spectrum linearly, so sigma_h scales as sqrt(amp): solve for Hs = 0.5
    sigma1 = np.std(reference_frame(p, 0.37)["h"])
    p["amp"] = (0.125 / sigma1) ** 2

    # a single time slice is a random sample of the sea state: use the RMS over several
    # times for the reported Hs (each time slice matches C and numpy to 1e-5 anyway)
    hs = 4.0 * np.sqrt(np.mean([np.mean(reference_frame(p, t)["h"] ** 2) for t in (0.0, 0.37, 2.5, 5.9)]))
    assert abs(hs - 0.5) < 0.03, f"the significant wave height is {hs:.3f}, want ~0.5"

    ref = reference_frame(p, 0.37)
    got = c_frame(exe, p, 0.37)
    h, dx, dy, j = got[..., 2], got[..., 0], got[..., 1], got[..., 3]
    for name, r, g in (("h", ref["h"], h), ("dhdx", ref["dhdx"], dx), ("dhdy", ref["dhdy"], dy)):
        scale = np.max(np.abs(r))
        assert np.max(np.abs(r - g)) < 1e-5 * scale, f"sanity channel {name} disagrees"
    share = float(np.mean(j < 1.0))
    print(
        f"ocean sanity: amp={p['amp']:.4g}  Hs={hs:.3f} m  h std={float(np.std(h)):.4f} m  "
        f"slope std dx={float(np.std(dx)):.4f} dy={float(np.std(dy)):.4f}  J<1 share={share:.4f}"
    )
