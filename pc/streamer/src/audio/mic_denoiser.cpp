#include "mic_denoiser.h"

#include <rnnoise.h>

#include <algorithm>
#include <cmath>

namespace rcs {

namespace {

// RNNoise works on floats in the int16 range, not -1..1: scaled down, speech reads as
// -90 dB and it mutes everything.
int16_t ToS16(float v) {
    return int16_t(std::lround(std::clamp(v, -32768.f, 32767.f)));
}

}  // namespace

MicDenoiser::MicDenoiser() {
    m_pending.reserve(kFrame);
    Reset();
}

MicDenoiser::~MicDenoiser() {
    if (m_state) rnnoise_destroy(m_state);
}

void MicDenoiser::Recreate() {
    if (m_state) rnnoise_destroy(m_state);
    m_state = nullptr;
    if (rnnoise_get_frame_size() != kFrame) return;  // another build of RNNoise: pass through
    m_state = rnnoise_create(nullptr);                // the built-in model
}

void MicDenoiser::Reset() {
    Recreate();
    m_pending.clear();
    m_ready.clear();
    m_readyPos = 0;
    m_dry.assign(size_t(kDelayFrames) * kFrame, 0.f);
    m_mix = 0;
    m_primed = false;
    m_flowing = false;
}

void MicDenoiser::ProcessFrame(const float* in, float* out, float target) {
    float wet[kFrame];
    if (m_state)
        rnnoise_process_frame(m_state, wet, in);
    else
        std::fill_n(wet, kFrame, NAN);  // lost below: let the input through
    bool finite = true;
    for (int i = 0; i < kFrame && finite; i++) finite = std::isfinite(wet[i]);

    // The untouched signal, as late as RNNoise's output.
    float dry[kFrame];
    std::copy_n(m_dry.begin(), kFrame, dry);
    std::copy(m_dry.begin() + kFrame, m_dry.end(), m_dry.begin());
    std::copy_n(in, kFrame, m_dry.end() - kFrame);

    if (!finite) {
        // Never seen, but a broken state would keep producing garbage: start it over and
        // let this frame through as it was.
        std::copy_n(dry, kFrame, wet);
        Recreate();
    }

    constexpr float step = 1.f / kFadeSamples;
    for (int i = 0; i < kFrame; i++) {
        if (m_mix < target)
            m_mix = std::min(target, m_mix + step);
        else if (m_mix > target)
            m_mix = std::max(target, m_mix - step);
        out[i] = dry[i] + (wet[i] - dry[i]) * m_mix;
    }
}

void MicDenoiser::Process(int16_t* pcm, int frames, bool enabled) {
    if (!pcm || frames <= 0 || !m_state) return;
    const float target = enabled ? 1.f : 0.f;
    if (!m_primed) {
        m_mix = target;
        m_primed = true;
    }

    // Take all the input first (the output overwrites it), a frame at a time.
    float out[kFrame];
    for (int i = 0; i < frames; i++) {
        m_pending.push_back(float(pcm[i]));
        if (int(m_pending.size()) < kFrame) continue;
        ProcessFrame(m_pending.data(), out, target);
        m_ready.insert(m_ready.end(), out, out + kFrame);
        m_pending.clear();
    }

    // Hand back as many samples as came in. Whole frames come straight back out. Calls of
    // other sizes leave part of a frame waiting, so their output starts only once enough is
    // processed that it never runs dry midway (silence until then, once).
    const int available = int(m_ready.size() - m_readyPos);
    if (!m_flowing)
        m_flowing = available >= frames + (frames % kFrame ? kFrame - 1 : 0);
    else if (available < frames)
        m_flowing = false;  // the calls got bigger: build up again rather than leave holes
    if (!m_flowing) {
        std::fill_n(pcm, frames, int16_t(0));
        return;
    }
    for (int i = 0; i < frames; i++) pcm[i] = ToS16(m_ready[m_readyPos++]);
    if (m_readyPos == m_ready.size()) {
        m_ready.clear();
        m_readyPos = 0;
    } else if (m_readyPos >= size_t(kFrame)) {
        m_ready.erase(m_ready.begin(), m_ready.begin() + ptrdiff_t(m_readyPos));
        m_readyPos = 0;
    }
}

}  // namespace rcs
