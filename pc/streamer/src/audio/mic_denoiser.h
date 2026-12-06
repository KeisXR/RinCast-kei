// Noise suppression for the headset microphone: RNNoise (a small recurrent network trained on
// speech against fans, keyboards, traffic...) on 48 kHz mono PCM, in 10 ms frames.
//
// RNNoise always runs so its state stays warm, and the untouched signal is delayed by the
// same amount RNNoise delays its output. Turning suppression on or off then only crossfades
// between two signals that line up sample for sample, over 10 ms: no pop, no click, no echo.
#pragma once

#include <cstdint>
#include <vector>

struct DenoiseState;  // rnnoise.h

namespace rcs {

class MicDenoiser {
   public:
    static constexpr int kFrame = 480;        // RNNoise's frame: 10 ms at 48 kHz
    static constexpr int kDelayFrames = 2;    // how many frames RNNoise's output lags its input
    static constexpr int kFadeSamples = 480;  // on/off crossfade

    MicDenoiser();
    ~MicDenoiser();
    MicDenoiser(const MicDenoiser&) = delete;
    MicDenoiser& operator=(const MicDenoiser&) = delete;

    // Starts over: a fresh RNNoise state, empty buffers. The next Process call takes its
    // `enabled` without a fade.
    void Reset();
    // Denoises `frames` mono samples in place (or passes them through, delayed alike, when
    // `enabled` is false). Any count works; multiples of 480 add no latency of their own.
    void Process(int16_t* pcm, int frames, bool enabled);

   private:
    void ProcessFrame(const float* in, float* out, float target);
    void Recreate();

    DenoiseState* m_state = nullptr;
    std::vector<float> m_pending;  // input not yet a whole frame
    std::vector<float> m_ready;    // output not yet handed back
    size_t m_readyPos = 0;
    std::vector<float> m_dry;      // kDelayFrames frames of input, oldest first
    float m_mix = 0;               // 0 = untouched, 1 = denoised
    bool m_primed = false;         // m_mix holds a real value (false after Reset)
    bool m_flowing = false;        // handing back processed audio (not the initial silence)
};

}  // namespace rcs
