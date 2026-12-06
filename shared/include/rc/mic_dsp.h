// Microphone-path DSP shared by the streamer and the headset. Header-only, stdlib only:
//  - MicPreprocessor: 80 Hz high-pass, click-free gain, soft limiter.
//  - MicResampler: any rate / channel count / int16-or-float capture to mono int16.
//  - SpscRing: lock-free single-producer single-consumer FIFO for capture threads.
//  - AudioReorderBuffer: puts UDP-reordered Opus packets back in order, PLC on real loss.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rc {

namespace mic_detail {

constexpr double kPi = 3.14159265358979323846;

// 2nd-order Butterworth biquad (RBJ cookbook, Q = 1/sqrt(2)), Direct Form II Transposed.
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;

    void SetHighPass(double cutoffHz, double sampleRate) { Design(cutoffHz, sampleRate, true); }
    void SetLowPass(double cutoffHz, double sampleRate) { Design(cutoffHz, sampleRate, false); }
    void SetPassthrough() {
        b0 = 1;
        b1 = b2 = a1 = a2 = 0;
        Reset();
    }
    void Reset() { z1 = z2 = 0; }

    double Process(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

   private:
    void Design(double cutoffHz, double sampleRate, bool highPass) {
        const double fc = std::clamp(cutoffHz, 1.0, 0.49 * sampleRate);
        const double w0 = 2.0 * kPi * fc / sampleRate;
        const double cw = std::cos(w0);
        const double alpha = std::sin(w0) / (2.0 * 0.70710678118654752);
        const double a0 = 1.0 + alpha;
        if (highPass) {
            b0 = (1.0 + cw) * 0.5 / a0;
            b1 = -(1.0 + cw) / a0;
        } else {
            b0 = (1.0 - cw) * 0.5 / a0;
            b1 = (1.0 - cw) / a0;
        }
        b2 = b0;
        a1 = -2.0 * cw / a0;
        a2 = (1.0 - alpha) / a0;
        Reset();
    }
};

inline int16_t ToPcm16(double v) {
    const long r = std::lround(v);
    return int16_t(std::clamp<long>(r, -32768, 32767));
}

}  // namespace mic_detail

// High-pass (DC, breath pops, fan rumble) -> smoothed gain -> soft limiter, in place.
class MicPreprocessor {
   public:
    MicPreprocessor() { Reset(); }

    void Reset(int sampleRate = 48000) {
        m_sampleRate = sampleRate > 0 ? sampleRate : 48000;
        m_hpf.SetHighPass(80.0, m_sampleRate);
        m_gainCoef = 1.0 - std::exp(-1.0 / (0.01 * m_sampleRate));  // ~10 ms
        m_gain = 0.0;
        m_gainValid = false;
    }

    // `targetGain` is linear (1 = unity, 0 = mute); the applied gain glides toward it.
    void Process(int16_t* samples, int count, float targetGain) {
        const double target = std::max(0.0, double(targetGain));
        if (!m_gainValid) {
            m_gain = target;
            m_gainValid = true;
        }
        for (int i = 0; i < count; i++) {
            m_gain += m_gainCoef * (target - m_gain);
            const double x = m_hpf.Process(double(samples[i]) * (1.0 / 32768.0));
            samples[i] = mic_detail::ToPcm16(SoftLimit(x * m_gain) * 32768.0);
        }
    }

    double CurrentGain() const { return m_gain; }

    // Identity below 0.85 FS; above, a tanh knee that approaches (never reaches) 0.995 FS
    // with matching slope at the knee, so hot input rounds off instead of hard-clipping.
    static double SoftLimit(double x) {
        constexpr double kKnee = 0.85;
        constexpr double kRoom = 0.995 - kKnee;
        const double a = std::abs(x);
        if (a <= kKnee) return x;
        const double y = kKnee + kRoom * std::tanh((a - kKnee) / kRoom);
        return x < 0 ? -y : y;
    }

   private:
    int m_sampleRate = 48000;
    mic_detail::Biquad m_hpf;
    double m_gainCoef = 0.0;
    double m_gain = 0.0;
    bool m_gainValid = false;
};

// Converts captured audio (any rate, interleaved channels, int16 or float32) to mono
// int16 at outputRate. Catmull-Rom interpolation with a Butterworth anti-alias /
// anti-imaging low-pass at 0.45 * min(inputRate, outputRate).
class MicResampler {
   public:
    void Configure(int inputRate, int inputChannels, bool inputFloat, int outputRate = 48000) {
        m_inRate = inputRate > 0 ? inputRate : 48000;
        m_outRate = outputRate > 0 ? outputRate : 48000;
        m_channels = std::max(1, inputChannels);
        m_float = inputFloat;
        m_step = double(m_inRate) / double(m_outRate);
        const double cutoff = 0.45 * double(std::min(m_inRate, m_outRate));
        m_preFilter.SetPassthrough();
        m_postFilter.SetPassthrough();
        if (m_inRate > m_outRate)
            m_preFilter.SetLowPass(cutoff, m_inRate);  // anti-alias before decimating
        else if (m_inRate < m_outRate)
            m_postFilter.SetLowPass(cutoff, m_outRate);  // remove images after interpolating
        m_usePre = m_inRate > m_outRate;
        m_usePost = m_inRate < m_outRate;
        Reset();
    }

    void Reset() {
        m_preFilter.Reset();
        m_postFilter.Reset();
        m_hist.clear();
        m_hist.push_back(0.0f);  // x[-1] for the first Catmull-Rom segment
        m_pos = 1.0;
    }

    // Appends the converted samples to `out`.
    void Process(const void* input, int frames, std::vector<int16_t>& out) {
        if (!input || frames <= 0) return;
        if (m_inRate == m_outRate && m_channels == 1 && !m_float) {
            const auto* p = static_cast<const int16_t*>(input);
            out.insert(out.end(), p, p + frames);
            return;
        }
        if (m_inRate == m_outRate) {
            out.reserve(out.size() + size_t(frames));
            for (int i = 0; i < frames; i++) out.push_back(mic_detail::ToPcm16(Mono(input, i) * 32768.0));
            return;
        }
        m_hist.reserve(m_hist.size() + size_t(frames));
        for (int i = 0; i < frames; i++) {
            double v = Mono(input, i);
            if (m_usePre) v = m_preFilter.Process(v);
            m_hist.push_back(float(v));
        }
        out.reserve(out.size() + size_t(double(frames) / m_step) + 2);
        // m_pos indexes m_hist; segment [i, i+1] needs i-1 and i+2.
        while (m_pos + 2.0 < double(m_hist.size())) {
            const size_t i = size_t(m_pos);
            const double t = m_pos - double(i);
            const double y0 = m_hist[i - 1], y1 = m_hist[i], y2 = m_hist[i + 1], y3 = m_hist[i + 2];
            double y = y1 + 0.5 * t * (y2 - y0 + t * (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3 + t * (3.0 * (y1 - y2) + y3 - y0)));
            if (m_usePost) y = m_postFilter.Process(y);
            out.push_back(mic_detail::ToPcm16(y * 32768.0));
            m_pos += m_step;
        }
        // Keep x[i-1] onward for the next call.
        const size_t keepFrom = size_t(m_pos) - 1;
        if (keepFrom > 0) {
            m_hist.erase(m_hist.begin(), m_hist.begin() + std::ptrdiff_t(keepFrom));
            m_pos -= double(keepFrom);
        }
    }

   private:
    double Mono(const void* input, int frame) const {
        double sum = 0.0;
        if (m_float) {
            const float* p = static_cast<const float*>(input) + size_t(frame) * m_channels;
            for (int c = 0; c < m_channels; c++) sum += p[c];
        } else {
            const int16_t* p = static_cast<const int16_t*>(input) + size_t(frame) * m_channels;
            for (int c = 0; c < m_channels; c++) sum += double(p[c]) * (1.0 / 32768.0);
        }
        return sum / m_channels;
    }

    int m_inRate = 48000;
    int m_outRate = 48000;
    int m_channels = 1;
    bool m_float = false;
    double m_step = 1.0;
    bool m_usePre = false;
    bool m_usePost = false;
    mic_detail::Biquad m_preFilter;
    mic_detail::Biquad m_postFilter;
    std::vector<float> m_hist{0.0f};
    double m_pos = 1.0;
};

// Lock-free single-producer / single-consumer ring. Write() from one thread and Read()
// from one other thread only; Clear() only while neither is running.
template <typename T>
class SpscRing {
   public:
    explicit SpscRing(size_t capacityPow2 = 16384) {
        size_t cap = 1;
        while (cap < capacityPow2) cap <<= 1;
        m_buf.assign(cap, T{});
        m_mask = cap - 1;
    }

    void Clear() {
        m_head.store(0, std::memory_order_relaxed);
        m_tail.store(0, std::memory_order_relaxed);
        m_dropped.store(0, std::memory_order_relaxed);
    }

    // Returns the number written; the remainder (ring full) is counted in Dropped().
    size_t Write(const T* src, size_t count) {
        const size_t head = m_head.load(std::memory_order_relaxed);
        const size_t tail = m_tail.load(std::memory_order_acquire);
        const size_t room = m_buf.size() - (head - tail);
        const size_t n = std::min(count, room);
        const size_t at = head & m_mask;
        const size_t first = std::min(n, m_buf.size() - at);
        std::copy(src, src + first, m_buf.data() + at);
        std::copy(src + first, src + n, m_buf.data());
        m_head.store(head + n, std::memory_order_release);
        if (n < count) m_dropped.fetch_add(count - n, std::memory_order_relaxed);
        return n;
    }

    size_t Read(T* dst, size_t maxCount) {
        const size_t tail = m_tail.load(std::memory_order_relaxed);
        const size_t head = m_head.load(std::memory_order_acquire);
        const size_t n = std::min(maxCount, head - tail);
        const size_t at = tail & m_mask;
        const size_t first = std::min(n, m_buf.size() - at);
        std::copy(m_buf.data() + at, m_buf.data() + at + first, dst);
        std::copy(m_buf.data(), m_buf.data() + (n - first), dst + first);
        m_tail.store(tail + n, std::memory_order_release);
        return n;
    }

    size_t Available() const {
        return m_head.load(std::memory_order_acquire) - m_tail.load(std::memory_order_acquire);
    }
    size_t Dropped() const { return m_dropped.load(std::memory_order_relaxed); }
    size_t Capacity() const { return m_buf.size(); }

   private:
    std::vector<T> m_buf;
    size_t m_mask = 0;
    alignas(64) std::atomic<size_t> m_head{0};  // written by the producer
    alignas(64) std::atomic<size_t> m_tail{0};  // written by the consumer
    alignas(64) std::atomic<size_t> m_dropped{0};
};

struct ReorderedAudioPacket {
    bool isPlc = false;  // true: nothing arrived for this slot, conceal it
    uint32_t sequence = 0;
    uint16_t frameSamples = 480;
    std::vector<uint8_t> opus;
};

// Restores sequence order for audio packets. In-order packets pass straight through
// (no added latency). A packet from the future is held until the gap fills or the held
// span reaches maxHoldPackets, at which point the missing slot is declared lost (PLC).
// Not thread-safe; feed it from the receive thread.
class AudioReorderBuffer {
   public:
    explicit AudioReorderBuffer(uint32_t maxHoldPackets = 2, uint32_t maxPlcBurst = 5)
        : m_maxHold(std::max<uint32_t>(1, maxHoldPackets)), m_maxPlcBurst(maxPlcBurst) {}

    void Reset() {
        m_started = false;
        m_nextSeq = 0;
        m_plcRun = 0;
        m_held.clear();
    }

    void Push(uint32_t sequence, uint16_t frameSamples, const uint8_t* opusData, size_t opusSize,
              std::vector<ReorderedAudioPacket>& ready) {
        m_lastFrameSamples = frameSamples;
        if (!m_started) {
            m_started = true;
            Emit(sequence, frameSamples, opusData, opusSize, ready);
            m_nextSeq = sequence + 1;
            return;
        }
        const int32_t diff = int32_t(sequence - m_nextSeq);
        if (diff <= -500 || diff > 100) {  // sender restarted or a long outage: resync
            m_held.clear();
            m_plcRun = 0;
            Emit(sequence, frameSamples, opusData, opusSize, ready);
            m_nextSeq = sequence + 1;
            return;
        }
        if (diff < 0) return;  // duplicate, or too late (already concealed)
        if (diff == 0) {
            Emit(sequence, frameSamples, opusData, opusSize, ready);
            m_nextSeq++;
            Drain(ready);
            return;
        }
        for (const auto& h : m_held)
            if (h.sequence == sequence) return;  // duplicate of a held packet
        ReorderedAudioPacket p;
        p.sequence = sequence;
        p.frameSamples = frameSamples;
        if (opusData && opusSize) p.opus.assign(opusData, opusData + opusSize);
        m_held.push_back(std::move(p));

        while (!m_held.empty() && uint32_t(HighestHeldDiff()) >= m_maxHold) {
            if (m_plcRun < m_maxPlcBurst) {
                ReorderedAudioPacket plc;
                plc.isPlc = true;
                plc.sequence = m_nextSeq;
                plc.frameSamples = m_lastFrameSamples;
                ready.push_back(std::move(plc));
                m_plcRun++;
                m_nextSeq++;
            } else {
                m_nextSeq = m_held[LowestHeldIndex()].sequence;  // too much missing: skip ahead
            }
            Drain(ready);
        }
    }

    uint32_t NextSequence() const { return m_nextSeq; }
    size_t HeldCount() const { return m_held.size(); }

   private:
    void Emit(uint32_t sequence, uint16_t frameSamples, const uint8_t* data, size_t size,
              std::vector<ReorderedAudioPacket>& ready) {
        ReorderedAudioPacket p;
        p.sequence = sequence;
        p.frameSamples = frameSamples;
        if (data && size) p.opus.assign(data, data + size);
        ready.push_back(std::move(p));
        m_plcRun = 0;
    }

    void Drain(std::vector<ReorderedAudioPacket>& ready) {
        for (bool found = true; found;) {
            found = false;
            for (size_t i = 0; i < m_held.size(); i++) {
                if (m_held[i].sequence != m_nextSeq) continue;
                ready.push_back(std::move(m_held[i]));
                m_held.erase(m_held.begin() + std::ptrdiff_t(i));
                m_nextSeq++;
                m_plcRun = 0;
                found = true;
                break;
            }
        }
        // Anything now behind the read point can never be played.
        m_held.erase(std::remove_if(m_held.begin(), m_held.end(),
                                    [&](const ReorderedAudioPacket& h) { return int32_t(h.sequence - m_nextSeq) < 0; }),
                     m_held.end());
    }

    int32_t HighestHeldDiff() const {
        int32_t best = 0;
        for (const auto& h : m_held) best = std::max(best, int32_t(h.sequence - m_nextSeq));
        return best;
    }

    size_t LowestHeldIndex() const {
        size_t best = 0;
        for (size_t i = 1; i < m_held.size(); i++)
            if (int32_t(m_held[i].sequence - m_nextSeq) < int32_t(m_held[best].sequence - m_nextSeq)) best = i;
        return best;
    }

    uint32_t m_maxHold;
    uint32_t m_maxPlcBurst;
    bool m_started = false;
    uint32_t m_nextSeq = 0;
    uint32_t m_plcRun = 0;
    uint16_t m_lastFrameSamples = 480;
    std::vector<ReorderedAudioPacket> m_held;
};

}  // namespace rc
