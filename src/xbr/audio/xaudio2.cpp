// mixer output through XAudio2
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "core/log.h"

namespace audio {

// FCI: silence while a notice holds the game (fci_manual.c); the mixer is not run, so nothing advances
std::atomic<bool> g_held{false};

namespace {
// FCI: a critical error (the output device removed or changed) stops the engine for good; the output is made
// again on the new default device
struct EngineWatch final : IXAudio2EngineCallback {
    std::atomic<bool> failed{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { failed = true; }
};

// RECOMP_FCI_AUDIO_DUMP=<file.wav>: the mix as the player hears it (32-bit float), up to 10 minutes, so an
// audio change can be measured from a run
struct Dump {
    FILE* f = nullptr;
    uint32_t frames = 0;
    Dump() {
        const char* p = std::getenv("RECOMP_FCI_AUDIO_DUMP");
        if (p && *p && (f = std::fopen(p, "wb"))) Header();
    }
    void Header() {
        uint32_t data = frames * 8;
        uint8_t h[44];
        auto put = [&](int at, uint32_t v, int n) { std::memcpy(h + at, &v, n); };
        std::memcpy(h, "RIFF", 4), put(4, 36 + data, 4), std::memcpy(h + 8, "WAVEfmt ", 8), put(16, 16, 4);
        put(20, 3, 2), put(22, 2, 2), put(24, kRate, 4), put(28, kRate * 8, 4), put(32, 8, 2), put(34, 32, 2);
        std::memcpy(h + 36, "data", 4), put(40, data, 4);
        std::fseek(f, 0, SEEK_SET);
        std::fwrite(h, 1, sizeof h, f);
        std::fseek(f, 0, SEEK_END);
        std::fflush(f);
    }
    void Add(const float* b, uint32_t n) {
        if (!f || frames >= kRate * 600) return;
        std::fwrite(b, 8, n, f);
        frames += n;
        if (frames % kRate < n) Header();  // sizes kept current: the process may end at any time
    }
};

struct Output {
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;

    bool Open(EngineWatch& watch) {
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = kRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = kRate * 8;
        watch.failed = false;
        if (FAILED(XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(xa->RegisterForCallbacks(&watch)) ||
            FAILED(xa->CreateMasteringVoice(&master)) || FAILED(xa->CreateSourceVoice(&voice, &wf)) ||
            FAILED(voice->Start())) {
            Close();
            return false;
        }
        return true;
    }
    void Close() {
        if (voice) voice->DestroyVoice();
        if (master) master->DestroyVoice();
        if (xa) xa->Release();
        voice = nullptr;
        master = nullptr;
        xa = nullptr;
    }
};
}  // namespace

void StartOutput(std::function<void(float*, uint32_t)> render) {
    std::thread([render] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        EngineWatch watch;
        Output out;
        Dump dump;
        bool warned = false;
        constexpr uint32_t kFrames = kRate / 100, kSlots = 4;
        std::vector<float> bufs(kSlots * kFrames * 2);
        ULONGLONG retry = 0;
        for (uint32_t n = 0;;) {
            if (out.voice && watch.failed) {
                LOGW("audio: output device lost, reopening");
                out.Close();
            }
            if (!out.voice && GetTickCount64() >= retry) {
                if (!out.Open(watch)) {
                    if (!warned) LOGE("audio: XAudio2 unavailable, no sound (retrying)");
                    warned = true;
                    retry = GetTickCount64() + 1000;
                }
            }
            float* b = &bufs[(n % kSlots) * kFrames * 2];
            if (!out.voice) {  // no device: the mixer still runs at real time, its output dropped
                render(b, kFrames);
                dump.Add(b, kFrames);
                Sleep(10);
                continue;
            }
            XAUDIO2_VOICE_STATE st;
            out.voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (st.BuffersQueued >= 3) {
                Sleep(2);
                continue;
            }
            if (g_held)
                std::fill(b, b + kFrames * 2, 0.0f);
            else
                render(b, kFrames);
            dump.Add(b, kFrames);
            XAUDIO2_BUFFER xb{};
            xb.AudioBytes = kFrames * 8;
            xb.pAudioData = reinterpret_cast<const BYTE*>(b);
            if (FAILED(out.voice->SubmitSourceBuffer(&xb))) {
                out.Close();
                continue;
            }
            n++;  // only a submitted buffer takes a slot, XAudio2 still reads the queued ones
        }
    }).detach();
}

}  // namespace audio

extern "C" void fci_audio_hold(int on) { audio::g_held = on != 0; }
