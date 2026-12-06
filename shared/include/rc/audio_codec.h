// Opus encode/decode helpers and a PCM jitter buffer with gentle drift
// correction, shared by the streamer (PC audio out, mic in) and the headset.
#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;

namespace rc {

struct AudioEncoderConfig {
    int sampleRate = 48000;
    int channels = 2;
    int bitrate = 128000;
    bool lowDelay = true;
    bool voice = false;       // true: sets OPUS_SIGNAL_VOICE; when !lowDelay uses OPUS_APPLICATION_VOIP
    int complexity = 8;       // 0..10
    bool inbandFec = false;   // only set when !lowDelay (CELT-only ignores FEC)
    int packetLossPerc = 0;   // 0..100 (must be 0 for lowDelay CELT so pitch prefilter stays full strength)
};

class AudioEncoder {
   public:
    ~AudioEncoder();
    // May be called again to reconfigure; the previous encoder is released first.
    bool Init(const AudioEncoderConfig& cfg);
    // Legacy form: complexity 10 for mono / 8 for stereo, in-band FEC (5% loss) only when !lowDelay.
    bool Init(int sampleRate, int channels, int bitrate, bool lowDelay);
    // `pcm` holds frameSamples * channels interleaved int16. Returns encoded size or <0.
    int Encode(const int16_t* pcm, int frameSamples, uint8_t* out, int capacity);
    int Channels() const { return m_channels; }

   private:
    OpusEncoder* m_enc = nullptr;
    int m_channels = 2;
};

class AudioDecoder {
   public:
    ~AudioDecoder();
    bool Init(int sampleRate, int channels);
    // Returns decoded samples per channel, or <0 on error. Pass data=nullptr for PLC.
    int Decode(const uint8_t* data, int size, int16_t* pcm, int maxFrameSamples);
    // Recovers the frame *before* `nextPacket` from its in-band FEC (falls back to PLC
    // inside libopus when the packet carries none). `frameSamples` must be the lost
    // frame's exact duration. Returns samples per channel, or <0 on error.
    int DecodeFec(const uint8_t* nextPacket, int nextSize, int16_t* pcm, int frameSamples);
    int Channels() const { return m_channels; }

   private:
    OpusDecoder* m_dec = nullptr;
    int m_channels = 2;
};

// Interleaved int16 FIFO that keeps its fill level around a target latency. The target
// adapts: every underrun (the network delivered late) raises it by 20 ms, up to half of
// maxMs; after 15 s without one it comes down again by 10 ms, to targetMs at the least.
//
// Clock drift is absorbed by a smoothly slewed fractional resampler (at most +/-0.5%,
// bit-exact passthrough while the fill level is within +/-25% of target). Underruns
// fade out, restarts fade in, and overflow drops crossfade across the splice, so none
// of the buffer's corrections produce clicks.
class JitterBuffer {
   public:
    void Configure(int channels, int sampleRate, int targetMs, int maxMs);
    int TargetMs();
    void Push(const int16_t* pcm, int frames);
    // Always fills `frames` frames (silence on underrun). Returns frames of real audio.
    int Pop(int16_t* out, int frames);
    int BufferedFrames();
    void Clear();

   private:
    static constexpr int kFadeFrames = 64;

    void ResetPlaybackLocked();
    // Frame `offset` frames past the read head, with any pending overflow crossfade applied.
    float FrameSample(size_t offset, int ch) const;
    void Consume();

    std::mutex m_mutex;
    std::vector<int16_t> m_data;
    size_t m_read = 0;
    size_t m_size = 0;  // frames buffered
    int m_channels = 2;
    int m_sampleRate = 48000;
    int m_target = 2400;     // frames, current
    int m_minTarget = 2400;  // frames, as configured
    int m_max = 9600;
    bool m_priming = true;
    bool m_started = false;  // has played audio since Configure / Clear
    int64_t m_calmSinceNs = 0;

    // Fractional resampler.
    double m_fracPos = 0.0;  // 0 <= m_fracPos < 1, between m_prevFrame and the read head
    double m_rate = 1.0;     // input frames consumed per output frame, slewed
    bool m_havePrev = false;
    std::vector<float> m_prevFrame;  // per channel, last frame consumed
    std::vector<float> m_lastOut;    // per channel, last sample written
    // Fades.
    int m_fadeInPos = kFadeFrames;   // < kFadeFrames: ramping up after a (re)start
    int m_fadeOutPos = kFadeFrames;  // < kFadeFrames: ramping m_fadeOutFrom down to 0
    std::vector<float> m_fadeOutFrom;
    // Overflow crossfade: the audio that would have played, blended into the new head.
    std::vector<float> m_xfade;  // kFadeFrames * channels
    int m_xfadeLen = 0;
    int m_xfadePos = 0;  // frames consumed since the splice
};

}  // namespace rc
