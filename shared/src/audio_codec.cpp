#include "rc/audio_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "opus.h"
#include "rc/platform.h"

namespace rc {

AudioEncoder::~AudioEncoder() {
    if (m_enc) opus_encoder_destroy(m_enc);
}

bool AudioEncoder::Init(const AudioEncoderConfig& cfg) {
    if (m_enc) {
        opus_encoder_destroy(m_enc);
        m_enc = nullptr;
    }
    int err = 0;
    m_channels = cfg.channels;
    const int application = cfg.lowDelay ? OPUS_APPLICATION_RESTRICTED_LOWDELAY
                                         : (cfg.voice ? OPUS_APPLICATION_VOIP : OPUS_APPLICATION_AUDIO);
    m_enc = opus_encoder_create(cfg.sampleRate, cfg.channels, application, &err);
    if (err != OPUS_OK || !m_enc) {
        RC_LOGE("opus_encoder_create failed: %d", err);
        m_enc = nullptr;
        return false;
    }
    opus_encoder_ctl(m_enc, OPUS_SET_BITRATE(cfg.bitrate));
    opus_encoder_ctl(m_enc, OPUS_SET_COMPLEXITY(std::clamp(cfg.complexity, 0, 10)));
    opus_encoder_ctl(m_enc, OPUS_SET_SIGNAL(cfg.voice ? OPUS_SIGNAL_VOICE : OPUS_SIGNAL_AUTO));
    opus_encoder_ctl(m_enc, OPUS_SET_INBAND_FEC(cfg.inbandFec && !cfg.lowDelay ? 1 : 0));
    opus_encoder_ctl(m_enc, OPUS_SET_PACKET_LOSS_PERC(std::clamp(cfg.packetLossPerc, 0, 100)));
    return true;
}

bool AudioEncoder::Init(int sampleRate, int channels, int bitrate, bool lowDelay) {
    AudioEncoderConfig cfg;
    cfg.sampleRate = sampleRate;
    cfg.channels = channels;
    cfg.bitrate = bitrate;
    cfg.lowDelay = lowDelay;
    cfg.voice = false;
    cfg.complexity = channels == 1 ? 10 : 8;
    cfg.inbandFec = !lowDelay;
    cfg.packetLossPerc = lowDelay ? 0 : 5;
    return Init(cfg);
}

int AudioEncoder::Encode(const int16_t* pcm, int frameSamples, uint8_t* out, int capacity) {
    if (!m_enc) return -1;
    return opus_encode(m_enc, pcm, frameSamples, out, capacity);
}

AudioDecoder::~AudioDecoder() {
    if (m_dec) opus_decoder_destroy(m_dec);
}

bool AudioDecoder::Init(int sampleRate, int channels) {
    int err = 0;
    // Again with the same format: start over without reallocating.
    opus_int32 rate = 0;
    if (m_dec && channels == m_channels && opus_decoder_ctl(m_dec, OPUS_GET_SAMPLE_RATE(&rate)) == OPUS_OK && rate == sampleRate)
        return opus_decoder_ctl(m_dec, OPUS_RESET_STATE) == OPUS_OK;
    if (m_dec) opus_decoder_destroy(m_dec);
    m_channels = channels;
    m_dec = opus_decoder_create(sampleRate, channels, &err);
    if (err != OPUS_OK || !m_dec) {
        RC_LOGE("opus_decoder_create failed: %d", err);
        m_dec = nullptr;
        return false;
    }
    return true;
}

int AudioDecoder::Decode(const uint8_t* data, int size, int16_t* pcm, int maxFrameSamples) {
    if (!m_dec) return -1;
    return opus_decode(m_dec, data, size, pcm, maxFrameSamples, 0);
}

int AudioDecoder::DecodeFec(const uint8_t* nextPacket, int nextSize, int16_t* pcm, int frameSamples) {
    if (!m_dec) return -1;
    return opus_decode(m_dec, nextPacket, nextSize, pcm, frameSamples, 1);
}

// --- JitterBuffer -------------------------------------------------------------------

namespace {
constexpr double kMaxRateDev = 0.005;  // +/-0.5% at most: well below audible pitch change
constexpr double kSettleRate = 1e-4;   // drift used to walk the read phase back onto a sample

inline int16_t ToPcm16(float v) {
    const long r = std::lround(v);
    return int16_t(std::clamp<long>(r, -32768, 32767));
}

inline double SmoothStep(double x) {
    x = std::clamp(x, 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}
}  // namespace

void JitterBuffer::ResetPlaybackLocked() {
    m_havePrev = false;
    m_fracPos = 0.0;
    m_rate = 1.0;
    m_fadeInPos = kFadeFrames;
    m_xfadeLen = 0;
    m_xfadePos = 0;
}

void JitterBuffer::Configure(int channels, int sampleRate, int targetMs, int maxMs) {
    std::lock_guard lock(m_mutex);
    m_channels = channels;
    m_sampleRate = sampleRate;
    m_target = sampleRate * targetMs / 1000;
    m_max = sampleRate * maxMs / 1000;
    m_minTarget = m_target;
    m_started = false;
    m_calmSinceNs = NowNs();
    m_data.assign(size_t(m_max * 2) * channels, 0);
    m_read = 0;
    m_size = 0;
    m_priming = true;
    m_prevFrame.assign(size_t(channels), 0.0f);
    m_lastOut.assign(size_t(channels), 0.0f);
    m_fadeOutFrom.assign(size_t(channels), 0.0f);
    m_xfade.assign(size_t(kFadeFrames) * channels, 0.0f);
    m_fadeOutPos = kFadeFrames;
    ResetPlaybackLocked();
}

void JitterBuffer::Clear() {
    std::lock_guard lock(m_mutex);
    m_read = 0;
    m_size = 0;
    m_priming = true;
    m_started = false;
    std::fill(m_lastOut.begin(), m_lastOut.end(), 0.0f);
    m_fadeOutPos = kFadeFrames;
    ResetPlaybackLocked();
}

int JitterBuffer::TargetMs() {
    std::lock_guard lock(m_mutex);
    return m_target * 1000 / m_sampleRate;
}

int JitterBuffer::BufferedFrames() {
    std::lock_guard lock(m_mutex);
    return int(m_size);
}

float JitterBuffer::FrameSample(size_t offset, int ch) const {
    const size_t capacity = m_data.size() / m_channels;
    const float raw = float(m_data[((m_read + offset) % capacity) * m_channels + ch]);
    const int k = m_xfadePos + int(offset);
    if (k >= m_xfadeLen) return raw;
    const float g = float(k + 1) / float(m_xfadeLen + 1);
    return m_xfade[size_t(k) * m_channels + ch] * (1.0f - g) + raw * g;
}

void JitterBuffer::Consume() {
    const size_t capacity = m_data.size() / m_channels;
    m_read = (m_read + 1) % capacity;
    m_size--;
    if (m_xfadePos < m_xfadeLen) m_xfadePos++;
}

void JitterBuffer::Push(const int16_t* pcm, int frames) {
    std::lock_guard lock(m_mutex);
    if (m_data.empty() || frames <= 0) return;
    const size_t capacity = m_data.size() / m_channels;
    // Overflow: drop the oldest audio to bound latency.
    if (m_size + frames > size_t(m_max)) {
        const size_t drop = m_size + frames - size_t(m_target);
        const size_t d = std::min(drop, m_size);
        // Remember what would have played next and crossfade it into the new head.
        // In place is safe: entry k reads entry m_xfadePos + k >= k.
        const int n = m_havePrev ? int(std::min<size_t>(kFadeFrames, m_size)) : 0;
        for (int k = 0; k < n; k++)
            for (int c = 0; c < m_channels; c++) m_xfade[size_t(k) * m_channels + c] = FrameSample(size_t(k), c);
        m_read = (m_read + d) % capacity;
        m_size -= d;
        m_xfadeLen = n;
        m_xfadePos = 0;
    }
    const size_t room = capacity - m_size;
    if (size_t(frames) > room) {  // cannot happen with capacity = 2 * max, but stay safe
        pcm += (size_t(frames) - room) * m_channels;
        frames = int(room);
    }
    size_t write = (m_read + m_size) % capacity;
    for (int i = 0; i < frames; i++) {
        std::memcpy(&m_data[write * m_channels], pcm + size_t(i) * m_channels, sizeof(int16_t) * m_channels);
        write = (write + 1) % capacity;
    }
    m_size += frames;
    if (m_priming && m_size >= size_t(m_target)) m_priming = false;
}

int JitterBuffer::Pop(int16_t* out, int frames) {
    std::lock_guard lock(m_mutex);
    if (m_target > m_minTarget && NowNs() - m_calmSinceNs > 15'000'000'000LL) {
        m_target = std::max(m_minTarget, m_target - m_sampleRate / 100);
        m_calmSinceNs = NowNs();
    }
    if (m_data.empty()) {
        std::memset(out, 0, sizeof(int16_t) * frames * m_channels);
        return 0;
    }

    // Drift correction target from the fill level: unity inside +/-25% of target,
    // easing out to +/-0.5% at +/-75%.
    double desired = 1.0;
    if (!m_priming) {
        const double t = double(m_target);
        const double fill = double(m_size);
        if (fill > 1.25 * t)
            desired = 1.0 + kMaxRateDev * SmoothStep((fill - 1.25 * t) / (0.5 * t));
        else if (fill < 0.75 * t)
            desired = 1.0 - kMaxRateDev * SmoothStep((0.75 * t - fill) / (0.5 * t));
    }
    // Full swing in ~100 ms, so the pitch glides rather than steps.
    const double slew = kMaxRateDev / (0.1 * m_sampleRate);

    int real = 0;
    for (int i = 0; i < frames; i++) {
        int16_t* o = out + size_t(i) * m_channels;
        if (!m_priming && !m_havePrev && m_size > 0) {
            // (Re)start: take the first frame as the interpolation anchor and fade in.
            for (int c = 0; c < m_channels; c++) m_prevFrame[c] = FrameSample(0, c);
            Consume();
            m_havePrev = true;
            m_fracPos = 0.0;
            m_rate = 1.0;
            m_fadeInPos = 0;
        }

        bool fromBuffer = false;
        if (!m_priming && m_havePrev && m_size > 0) {
            fromBuffer = true;
            m_started = true;
            const bool settling = desired == 1.0 && std::abs(m_rate - 1.0) <= kSettleRate;
            if (settling) {
                // Back near unity but between samples: keep drifting (inaudibly) in the
                // same direction until the phase lands on a sample, then lock to 1.0.
                if (m_fracPos == 0.0)
                    m_rate = 1.0;
                else if (m_rate > 1.0)
                    m_rate = 1.0 + kSettleRate;
                else if (m_rate < 1.0)
                    m_rate = 1.0 - kSettleRate;
                else
                    m_rate = m_fracPos >= 0.5 ? 1.0 + kSettleRate : 1.0 - kSettleRate;
            } else if (m_rate < desired) {
                // Slew the resampling ratio toward the target.
                m_rate = std::min(desired, m_rate + slew);
            } else if (m_rate > desired) {
                m_rate = std::max(desired, m_rate - slew);
            }

            const float g = m_fadeInPos < kFadeFrames ? float(m_fadeInPos + 1) / float(kFadeFrames + 1) : 1.0f;
            if (m_fadeInPos < kFadeFrames) m_fadeInPos++;
            const float frac = float(m_fracPos);
            for (int c = 0; c < m_channels; c++) {
                float s = m_prevFrame[c];
                if (m_fracPos != 0.0) s += frac * (FrameSample(0, c) - s);
                m_lastOut[c] = s * g;
            }
            real++;

            m_fracPos += m_rate;
            while (m_fracPos >= 1.0) {
                if (m_size == 0) break;  // next frame underruns; it resets the phase
                for (int c = 0; c < m_channels; c++) m_prevFrame[c] = FrameSample(0, c);
                Consume();
                m_fracPos -= 1.0;
            }
            if (m_fracPos >= 1.0) m_fracPos = 0.0;
            if (settling && m_rate != 1.0 && m_fracPos < 2.0 * kSettleRate) {
                m_fracPos = 0.0;
                m_rate = 1.0;
            }
        } else if (!m_priming) {
            // Ran dry: fade from the last sample instead of stepping to zero.
            for (int c = 0; c < m_channels; c++) m_fadeOutFrom[c] = m_lastOut[c];
            m_fadeOutPos = 0;
            m_priming = true;
            // Audio arrived too late for this buffer: hold more from now on.
            if (m_started) {
                m_target = std::min(m_target + m_sampleRate / 50, m_max / 2);
                m_calmSinceNs = NowNs();
            }
            ResetPlaybackLocked();
        }

        if (!fromBuffer) std::fill(m_lastOut.begin(), m_lastOut.end(), 0.0f);
        if (m_fadeOutPos < kFadeFrames) {
            const float g = 1.0f - float(m_fadeOutPos + 1) / float(kFadeFrames);
            for (int c = 0; c < m_channels; c++) m_lastOut[c] += m_fadeOutFrom[c] * g;
            m_fadeOutPos++;
        }
        for (int c = 0; c < m_channels; c++) o[c] = ToPcm16(m_lastOut[c]);
    }
    return real;
}

}  // namespace rc
