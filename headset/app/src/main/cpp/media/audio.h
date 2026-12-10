// Headset audio: PC audio playback and microphone capture (Opus), through AAudio on Android and
// PulseAudio (PipeWire on SteamOS) on Linux.
#pragma once

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#include <atomic>
#include <thread>
#include <functional>
#include <mutex>
#include <vector>

#include "audio_mixer.h"
#include "rc/audio_codec.h"
#include "rc/mic_dsp.h"

namespace rv {

class AudioPlayer {
   public:
    ~AudioPlayer() { Stop(); }
    bool Start();
    void Stop();
    void PollRestart();
    bool Running() const {
#ifdef __ANDROID__
        return m_started.load();
#else
        return m_running;
#endif
    }
    // AudioPacketHeader + Opus payload from the network thread (channel 0 = primary, 1..3 = companions).
    void PushPacket(const uint8_t* data, size_t size) { PushPacket(0, data, size); }
    void PushPacket(int channel, const uint8_t* data, size_t size);
    void SetVolume(float v) { SetChannelVolume(0, v); }
    void SetChannelVolume(int channel, float v);
    void SetChannelMuted(int channel, bool muted);
    void ResetChannel(int channel);
    int BufferedMs();

   private:
    struct Channel {
        rc::AudioDecoder decoder;
        rc::JitterBuffer jitter;
        std::atomic<float> volume{1.f};
        std::atomic<bool> muted{false};
        std::atomic<bool> active{false};
        std::atomic<bool> initialized{false};
        uint32_t lastSeq = 0;
        std::mutex mutex;
    };
    bool StartLocked();
    void StopLocked();
    void Mix(int16_t* out, int32_t frames);
    std::mutex m_streamMutex;
#ifdef __ANDROID__
    static aaudio_data_callback_result_t Callback(AAudioStream*, void* user, void* audio, int32_t frames);
    static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error);
    AAudioStream* m_stream = nullptr;
    std::atomic<bool> m_started{false};
#else
    void Run();
    void* m_stream = nullptr;  // pa_simple
    std::thread m_thread;
    std::atomic<bool> m_running{false};
#endif
    Channel m_channels[kMaxAudioChannels];
    std::atomic<bool> m_restart{false};
};

class MicCapture {
   public:
    using PacketSink = std::function<void(const uint8_t* data, size_t size)>;
    ~MicCapture() { Stop(); }
    bool Start(PacketSink sink);
    void Stop();
    bool Running() const { return m_running.load(); }
    // Muting fades to silence and keeps sending (tiny) packets, so the PC's jitter buffer
    // never runs dry and grows its latency each time.
    void SetMuted(bool m) { m_muted = m; }
    // The microphone volume setting, 0 .. 2; 1 is kMicReference (audio.cpp) of what the microphone gives.
    void SetGain(float g) { m_gain = g; }

   private:
    static constexpr int kFrame = 480;  // 10 ms at 48 kHz
    bool InitEncoder();
    // Cleans up, encodes and sends every whole 10 ms frame waiting in m_pending.
    void ProcessAndSend();
    void Run();  // the encode thread
#ifdef __ANDROID__
    bool OpenStream();
    void CloseStream();
    // Real-time thread: only mixes down to mono float into m_ring. No locks, allocation,
    // encoding or network here.
    static aaudio_data_callback_result_t Callback(AAudioStream*, void* user, void* audio, int32_t frames);
    static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error);
    AAudioStream* m_stream = nullptr;
    rc::SpscRing<float> m_ring{16384};
    std::atomic<bool> m_restart{false};  // the input device went away; reopen on the encode thread
#else
    void* m_stream = nullptr;  // pa_simple
#endif
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    rc::AudioEncoder m_encoder;
    rc::MicResampler m_resampler;
    rc::MicPreprocessor m_preproc;
    PacketSink m_sink;
    std::vector<int16_t> m_pending;  // 48 kHz mono, waiting for a whole frame
    uint32_t m_seq = 0;
    // What the microphone actually delivers (Android may not grant the 48 kHz mono we
    // ask for); converted to 48 kHz mono before encoding.
    int m_rate = 48000;
    int m_channels = 1;
    bool m_float = false;
    std::atomic<bool> m_muted{false};
    std::atomic<float> m_gain{1.f};
};

}  // namespace rv
