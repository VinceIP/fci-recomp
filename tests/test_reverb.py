"""Unit test for the DirectSound HLE's I3DL2 reverb (src/xbr/audio/reverb.cpp), run natively.
tests/reverb_test.cpp drives it with impulses and prints the measures checked here: decay time, energy,
HF damping, level, the reflections' delay, and silence when the preset is off.

    pytest tests/test_reverb.py
"""

import math

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()
FLAGS = ["-x", "c++", "-std=c++17", "-O2", "-Wall", "-Werror"]


@pytest.fixture(scope="module")
def measures(tmp_path_factory) -> dict:
    exe = tmp_path_factory.mktemp("reverb") / "reverb_test.exe"
    sources = [REPO / "src" / "xbr" / "audio" / "reverb.cpp", REPO / "tests" / "reverb_test.cpp"]
    build, run = cc_helper.build_run(sources, exe, includes=[REPO / "src" / "xbr"], flags=FLAGS, timeout=60)
    assert build.returncode == 0, build.stderr
    assert run.returncode == 0, run.stderr
    return {k: float(v) for k, v in (line.split() for line in run.stdout.splitlines())}


pytestmark = pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")


def test_one_pole(measures):
    assert measures["onepole_gain"] == pytest.approx(0.25, abs=0.005)
    assert measures["onepole_unity"] == 0


@pytest.mark.parametrize("t", ["0.50", "1.49", "3.00"])
def test_decay_time(measures, t):
    assert measures[f"rt60_{t}"] == pytest.approx(float(t), rel=0.15)


@pytest.mark.parametrize("t", ["0.50", "1.49", "3.00"])
def test_energy_follows_decay(measures, t):
    # 0 mB: the tail's energy is the input's whatever the decay, within 2 dB
    db = 10 * math.log10(measures[f"energy_{t}"])
    assert abs(db) < 2.0


def test_hf_ratio_damps_highs(measures):
    assert measures["hf_share_ratio"] < 0.7


def test_level(measures):
    assert measures["level_db"] == pytest.approx(-16.13, abs=0.05)


def test_reflections_delay(measures):
    assert measures["first_reflection"] == measures["first_reflection_expected"]


def test_forest_bounded(measures):
    assert measures["forest_finite"] == 1
    assert 0 < measures["forest_peak"] < 1


def test_off_is_silent(measures):
    assert measures["off_first"] == -1
    assert measures["off_after_tail"] == -1
    assert measures["silent"] == 1
