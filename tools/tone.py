"""tone.py -- per-channel tone similarity for picture-content texture matching.

NCC is invariant to gain and offset, so a darkened (or brightened) copy of a texture scores
~1.0 against its source: the guest's near-black floor decal matches FC1's bright rusty metal.
This gate rejects such pairs. Per channel, on 64x64 RGB thumbs of level 0, the means must be
within a ratio either way (with a small floor so near-black channels compare sanely) and the
standard deviations within a ratio. Both tools (fc1_texpack, predator_texpack) import tone_ok
and tone_means.
"""

from __future__ import annotations

import numpy as np
from PIL import Image

TONESIZE = 64  # the thumb edge for the tone comparison


def _rgb64(rgba: np.ndarray) -> np.ndarray:
    # the RGB channels only (level 0), resized to 64x64: a gain/offset change is invisible to
    # NCC, so the tone is read off the raw channel statistics, not the centred correlation
    return np.asarray(Image.fromarray(rgba[..., :3], "RGB").resize((TONESIZE, TONESIZE), Image.LANCZOS), np.float64)


def tone_stats(rgba: np.ndarray) -> list:
    """Per-channel (R, G, B) (mean, std) on the 64x64 RGB thumb, in 0-255 units."""
    t = _rgb64(rgba)
    return [(float(t[..., c].mean()), float(t[..., c].std())) for c in range(3)]


def tone_means(rgba: np.ndarray) -> tuple:
    """Per-channel (R, G, B) means on the 64x64 RGB thumb, for the manifest."""
    return tuple(m for m, _ in tone_stats(rgba))


def tone_ok(
    a: np.ndarray,
    b: np.ndarray,
    mean_ratio: float = 1.35,
    std_ratio: float = 1.6,
    mean_floor: float = 8.0,
    std_floor: float = 1.0,
) -> bool:
    """True if the two images' per-channel tones agree: the means within mean_ratio either way
    (mean_floor keeps a near-black channel comparable to a dim one) and the stds within
    std_ratio (std_floor keeps two flat channels comparable). A gain or offset change -- a
    darkened copy -- moves the means out of ratio, so it is rejected."""
    sa, sb = tone_stats(a), tone_stats(b)
    for (ma, xa), (mb, xb) in zip(sa, sb):
        if max(ma, mb) > mean_ratio * (min(ma, mb) + mean_floor):
            return False
        if max(xa, xb) > std_ratio * (min(xa, xb) + std_floor):
            return False
    return True
