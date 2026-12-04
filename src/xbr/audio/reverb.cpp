// I3DL2 reverb for the DirectSound HLE: the parameters' meaning follows the public I3DL2 guideline
// (IASIG, 1999); the structure is a textbook tapped delay plus feedback delay network (Jot).
#include "audio/reverb.h"

#include <cmath>
#include <cstring>

#include "audio/audio.h"

namespace audio {
namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kTapAt[6] = {0.0f, 0.13f, 0.29f, 0.47f, 0.68f, 0.91f};
constexpr float kTapWeight[6] = {1.0f, 0.85f, 0.72f, 0.61f, 0.52f, 0.44f};
constexpr uint32_t kApLen[Reverb::kDiffusers] = {142, 107, 379, 277};
constexpr uint32_t kLineLen[Reverb::kLines] = {1427, 1601, 1777, 1973, 2099, 2269, 2591, 2851};

float Db(int32_t mb) { return mb <= -10000 ? 0.0f : std::pow(10.0f, float(mb) / 2000.0f); }
float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
// tails decay into denormals, which are slow on x86
float Flush(float v) { return std::fabs(v) < 1e-15f ? 0.0f : v; }

}  // namespace

float OnePoleFor(float gain, float f, float rate) {
    if (!(gain < 0.9999f)) return 0.0f;
    gain = Clamp(gain, 1e-4f, 1.0f);
    float c = std::cos(2 * kPi * Clamp(f, 10.0f, rate * 0.49f) / rate);
    float a2 = gain * gain - 1, b = 2 * (1 - gain * gain * c);
    // the root inside the unit circle of a2 a^2 + b a + a2 = 0 (the roots are reciprocal)
    float a = (-b + std::sqrt(std::fmax(b * b - 4 * a2 * a2, 0.0f))) / (2 * a2);
    return Clamp(a, 0.0f, 0.9999f);
}

Reverb::Reverb() {
    std::memset(pre_, 0, sizeof pre_);
    std::memset(line_, 0, sizeof line_);
    std::memset(ap_, 0, sizeof ap_);
}

void Reverb::Set(const I3dl2Listener& p) {
    const float rate = float(kRate);
    float decay = Clamp(p.decay_time, 0.1f, 20.0f);
    bool off = p.room <= -10000 || (p.reflections <= -10000 && p.reverb <= -10000);
    if (off && !off_) quiet_ = uint32_t((decay + 0.5f) * rate);
    off_ = off;
    in_gain_ = Db(p.room);
    float hf = Clamp(p.hf_reference, 20.0f, 20000.0f);
    in_lp_ = OnePoleFor(Db(p.room_hf), hf, rate);

    float refl = Clamp(p.reflections_delay, 0.0f, 0.3f), rev = Clamp(p.reverb_delay, 0.0f, 0.1f);
    float spread = std::fmax(rev, 0.01f), norm = 0;
    for (float w : kTapWeight) norm += w * w;
    for (int i = 0; i < 6; i++) {
        tap_[i] = uint32_t((refl + spread * kTapAt[i]) * rate);
        tap_gain_[i] = Db(p.reflections) * kTapWeight[i] / std::sqrt(norm);
    }
    late_tap_ = uint32_t((refl + rev) * rate);
    ap_coef_ = 0.6f * Clamp(p.diffusion, 0.0f, 100.0f) / 100.0f;
    for (int i = 0; i < kDiffusers; i++) ap_len_[i] = kApLen[i];

    // lower modal density: longer, sparser lines
    float stretch = 2.0f - Clamp(p.density, 0.0f, 100.0f) / 100.0f;
    float hf_decay = Clamp(decay * Clamp(p.decay_hf_ratio, 0.1f, 2.0f), 0.1f, 20.0f);
    float total = 0, loss = 0;
    for (int i = 0; i < kLines; i++) {
        len_[i] = uint32_t(float(kLineLen[i]) * stretch);
        g_[i] = std::pow(10.0f, -3.0f * float(len_[i]) / (decay * rate));
        float g_hf = std::pow(10.0f, -3.0f * float(len_[i]) / (hf_decay * rate));
        lp_[i] = OnePoleFor(g_hf / g_[i], hf, rate);
        total += float(len_[i]);
        loss += g_[i] / kLines;
    }
    // the network's output power per sample after an impulse is about loss / (sum of lengths), loss the mean line
    // gain (fitted); scaled to 6 ln 10 / (decay * rate), the tail's energy at 0 mB is the input's at any decay time
    late_gain_ = Db(p.reverb) * std::sqrt(6.0f * std::log(10.0f) * total / (decay * rate * loss));
}

void Reverb::Process(const float* in, float* out, uint32_t frames) {
    if (off_) {
        if (quiet_ == 0) return;
        if (quiet_ <= frames) {
            // the tail has died: clear what is left so the next preset starts from silence
            quiet_ = 0;
            std::memset(pre_, 0, sizeof pre_);
            std::memset(line_, 0, sizeof line_);
            std::memset(ap_, 0, sizeof ap_);
            for (float& s : lp_state_) s = 0;
            in_state_ = 0;
            return;
        }
        quiet_ -= frames;
    }
    const float h = 1.0f / std::sqrt(float(kLines));
    for (uint32_t n = 0; n < frames; n++) {
        in_state_ = Flush((1 - in_lp_) * in[n] * in_gain_ + in_lp_ * in_state_);
        pre_[pre_pos_] = in_state_;
        float l = 0, r = 0;
        for (int i = 0; i < 6; i++) {
            float e = pre_[(pre_pos_ - tap_[i]) & kPreMask] * tap_gain_[i];
            (i & 1 ? r : l) += e;
        }
        // diffusers: Schroeder all-passes
        float s = pre_[(pre_pos_ - late_tap_) & kPreMask];
        for (int k = 0; k < kDiffusers; k++) {
            float d = ap_[k][(ap_pos_ - ap_len_[k]) & kApMask];
            float v = Flush(s + ap_coef_ * d);
            ap_[k][ap_pos_] = v;
            s = d - ap_coef_ * v;
        }
        // network: per-line loss and low-pass, then an 8-point Hadamard mix
        float f[kLines];
        for (int i = 0; i < kLines; i++) {
            float o = line_[i][(line_pos_ - len_[i]) & kLineMask] * g_[i];
            f[i] = lp_state_[i] = Flush((1 - lp_[i]) * o + lp_[i] * lp_state_[i]);
        }
        float m[kLines];
        std::memcpy(m, f, sizeof m);
        for (int span = 1; span < kLines; span <<= 1)
            for (int i = 0; i < kLines; i += span << 1)
                for (int j = i; j < i + span; j++) {
                    float a = m[j], b = m[j + span];
                    m[j] = a + b;
                    m[j + span] = a - b;
                }
        for (int i = 0; i < kLines; i++) line_[i][line_pos_] = m[i] * h + (i & 1 ? -s : s) * h;
        // two orthogonal Hadamard rows for left and right
        float ll = 0, rr = 0;
        for (int i = 0; i < kLines; i++) {
            ll += i & 1 ? -f[i] : f[i];
            rr += i & 2 ? -f[i] : f[i];
        }
        out[n * 2] += l + ll * h * late_gain_;
        out[n * 2 + 1] += r + rr * h * late_gain_;
        pre_pos_ = (pre_pos_ + 1) & kPreMask;
        line_pos_ = (line_pos_ + 1) & kLineMask;
        ap_pos_ = (ap_pos_ + 1) & kApMask;
    }
}

}  // namespace audio
