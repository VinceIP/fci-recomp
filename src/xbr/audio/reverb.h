#pragma once
#include <cstdint>

namespace audio {

// DSI3DL2LISTENER as the title passes it to IDirectSound_SetI3DL2Listener (levels in mB, times in s)
struct I3dl2Listener {
    int32_t room, room_hf;
    float room_rolloff, decay_time, decay_hf_ratio;
    int32_t reflections;
    float reflections_delay;
    int32_t reverb;
    float reverb_delay, diffusion, density, hf_reference;
};

// The Xbox's I3DL2 reverb (the DSP image's I3DL2 effect) on the host: a mono send in, a stereo tail out.
// Early reflections from a tapped delay, late reverb from an 8-line feedback delay network whose per-line
// gains and low-passes give decay_time below hf_reference and decay_time * decay_hf_ratio at it.
class Reverb {
public:
    Reverb();
    void Set(const I3dl2Listener& p);
    bool Silent() const { return off_ && quiet_ == 0; }
    // adds the wet signal for frames mono input samples to out (interleaved stereo)
    void Process(const float* in, float* out, uint32_t frames);

    static constexpr int kLines = 8, kDiffusers = 4;

private:
    static constexpr uint32_t kPreMask = (1u << 15) - 1, kLineMask = (1u << 13) - 1, kApMask = (1u << 9) - 1;
    float pre_[kPreMask + 1];
    float line_[kLines][kLineMask + 1];
    float ap_[kDiffusers][kApMask + 1];
    uint32_t pre_pos_ = 0, line_pos_ = 0, ap_pos_ = 0;
    // settings
    bool off_ = true;
    uint32_t quiet_ = 0;  // frames left until the tail has died after off_
    float in_gain_ = 0, in_lp_ = 0, in_state_ = 0;
    uint32_t tap_[6] = {};
    float tap_gain_[6] = {};
    uint32_t late_tap_ = 0;
    float ap_coef_ = 0;
    uint32_t ap_len_[kDiffusers] = {};
    uint32_t len_[kLines] = {};
    float g_[kLines] = {}, lp_[kLines] = {}, lp_state_[kLines] = {};
    float late_gain_ = 0;
};

// the one-pole low-pass coefficient a (y = (1 - a) x + a y') whose gain at f Hz is gain (0..1]
float OnePoleFor(float gain, float f, float rate);

}  // namespace audio
