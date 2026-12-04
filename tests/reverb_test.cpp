// Driver for tests/test_reverb.py: runs src/xbr/audio/reverb.cpp natively and prints "name value" lines.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "audio/audio.h"
#include "audio/reverb.h"

using audio::I3dl2Listener;
using audio::Reverb;

namespace {

constexpr int kRate = int(audio::kRate);
constexpr int kLen = kRate * 4;
float g_in[kLen], g_out[kLen * 2];
Reverb g_rev;  // large: not on the stack

// Forest, as Training sets it (measured with RECOMP_FCI_AUDIO_TRACE)
I3dl2Listener Forest() { return {-1000, -3300, 0, 1.49f, 0.54f, -2560, 0.162f, -613, 0.088f, 79, 100, 5000}; }

void Impulse(const I3dl2Listener& p) {
    g_rev = Reverb();
    g_rev.Set(p);
    std::memset(g_in, 0, sizeof g_in);
    std::memset(g_out, 0, sizeof g_out);
    g_in[0] = 1;
    g_rev.Process(g_in, g_out, kLen);
}

// RT60 from the Schroeder backward integral of the left+right energy, fitted from -5 to -25 dB
double Rt60(int from) {
    static double edc[kLen];
    double sum = 0;
    for (int i = kLen - 1; i >= from; i--) {
        sum += double(g_out[i * 2]) * g_out[i * 2] + double(g_out[i * 2 + 1]) * g_out[i * 2 + 1];
        edc[i] = sum;
    }
    int a = -1, b = -1;
    for (int i = from; i < kLen; i++) {
        double db = 10 * std::log10(edc[i] / edc[from] + 1e-30);
        if (a < 0 && db <= -5) a = i;
        if (b < 0 && db <= -25) b = i;
    }
    if (a < 0 || b < 0) return -1;
    return 60.0 * (b - a) / 20.0 / kRate;
}

double Energy(int from) {
    double e = 0;
    for (int i = from; i < kLen; i++)
        e += double(g_out[i * 2]) * g_out[i * 2] + double(g_out[i * 2 + 1]) * g_out[i * 2 + 1];
    return e / 2;  // per channel
}

int FirstNonZero() {
    for (int i = 0; i < kLen; i++)
        if (g_out[i * 2] != 0 || g_out[i * 2 + 1] != 0) return i;
    return -1;
}

}  // namespace

int main() {
    // the low-pass coefficient gives the asked gain at the asked frequency
    float a = audio::OnePoleFor(0.25f, 5000, kRate);
    double w = 2 * 3.14159265358979 * 5000 / kRate;
    double mag = (1 - a) / std::sqrt(1 - 2 * a * std::cos(w) + a * a);
    std::printf("onepole_gain %.4f\n", mag);
    std::printf("onepole_unity %.4f\n", audio::OnePoleFor(1.0f, 5000, kRate));

    // decay time: flat (no HF loss), late only
    I3dl2Listener flat = Forest();
    flat.room = 0, flat.room_hf = 0, flat.decay_hf_ratio = 1.0f, flat.reflections = -10000, flat.reverb = 0;
    for (float t : {0.5f, 1.49f, 3.0f}) {
        flat.decay_time = t;
        Impulse(flat);
        std::printf("rt60_%.2f %.3f\n", t, Rt60(int((flat.reflections_delay + flat.reverb_delay) * kRate)));
        // energy relative to the input's, 1 at 0 mB whatever the decay
        std::printf("energy_%.2f %.3f\n", t, Energy(0));
    }

    // HF decays faster with a ratio below 1: compare the high band's share of late energy
    flat.decay_time = 1.49f;
    double share[2];
    for (int k = 0; k < 2; k++) {
        flat.decay_hf_ratio = k ? 0.3f : 1.0f;
        Impulse(flat);
        double hi = 0, all = 0;
        for (int i = kRate / 2 + 1; i < kLen; i++) {
            double d = g_out[i * 2] - g_out[(i - 1) * 2];  // a first difference: a high pass
            hi += d * d;
            all += double(g_out[i * 2]) * g_out[i * 2];
        }
        share[k] = hi / all;
    }
    std::printf("hf_share_ratio %.3f\n", share[1] / share[0]);

    // level: -1000 room and -613 reverb lower the energy by 16.13 dB
    I3dl2Listener lvl = flat;
    lvl.decay_hf_ratio = 1.0f;
    Impulse(lvl);
    double e0 = Energy(0);
    lvl.room = -1000, lvl.reverb = -613;
    Impulse(lvl);
    std::printf("level_db %.2f\n", 10 * std::log10(Energy(0) / e0));

    // reflections arrive at the reflections delay
    I3dl2Listener refl = Forest();
    refl.reverb = -10000;
    Impulse(refl);
    std::printf("first_reflection %d\n", FirstNonZero());
    std::printf("first_reflection_expected %d\n", int(refl.reflections_delay * kRate));

    // a full preset gives a finite, bounded tail
    Impulse(Forest());
    float peak = 0;
    bool finite = true;
    for (int i = 0; i < kLen * 2; i++) {
        peak = std::fmax(peak, std::fabs(g_out[i]));
        finite &= std::isfinite(g_out[i]);
    }
    std::printf("forest_finite %d\n", finite ? 1 : 0);
    std::printf("forest_peak %.4f\n", peak);

    // off: no output at all, and after on then off the tail ends in silence
    I3dl2Listener off = Forest();
    off.room = -10000;
    Impulse(off);
    std::printf("off_first %d\n", FirstNonZero());
    g_rev = Reverb();
    g_rev.Set(Forest());
    std::memset(g_in, 0, sizeof g_in);
    std::memset(g_out, 0, sizeof g_out);
    g_in[0] = 1;
    g_rev.Process(g_in, g_out, kRate / 10);
    g_rev.Set(off);
    for (int i = 0; i < 40; i++) g_rev.Process(g_in + kRate / 10, g_out, kRate / 10);  // 4 s more
    std::memset(g_out, 0, sizeof g_out);
    g_rev.Process(g_in + kRate / 10, g_out, kRate / 10);
    std::printf("off_after_tail %d\n", FirstNonZero());
    std::printf("silent %d\n", g_rev.Silent() ? 1 : 0);
    return 0;
}
