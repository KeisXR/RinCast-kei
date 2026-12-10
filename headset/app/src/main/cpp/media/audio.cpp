#include "audio.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#ifndef __ANDROID__
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

#include "rc/platform.h"
#include "rc/protocol.h"

namespace rv {

#ifdef __ANDROID__

bool AudioPlayer::Start() {
    std::lock_guard streamLock(m_streamMutex);
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard streamLock(m_streamMutex);
    StopLocked();
}

void AudioPlayer::PollRestart() {
    if (!m_restart.exchange(false)) return;
    std::lock_guard streamLock(m_streamMutex);
    if (m_started.load()) StartLocked();
}

bool AudioPlayer::StartLocked() {
    StopLocked();
    for (int ch = 0; ch < kMaxAudioChannels; ++ch) {
        std::lock_guard lock(m_channels[ch].mutex);
        if (!m_channels[ch].decoder.Init(rc::kAudioSampleRate, 2)) {
            if (ch == 0) return false;
            m_channels[ch].initialized = false;
            m_channels[ch].active = false;
            continue;
        }
        m_channels[ch].jitter.Configure(2, rc::kAudioSampleRate, 30, 150);
        m_channels[ch].initialized = true;
        m_channels[ch].active = (ch == 0);
        m_channels[ch].lastSeq = 0;
    }
    AAudioStreamBuilder* b = nullptr;
    AAudio_createStreamBuilder(&b);
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, rc::kAudioSampleRate);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MOVIE);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
        RC_LOGE("AAudio output open failed: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    AAudioStream_setBufferSizeInFrames(m_stream, AAudioStream_getFramesPerBurst(m_stream) * 2);
    AAudioStream_requestStart(m_stream);
    m_started = true;
    return true;
}

void AudioPlayer::StopLocked() {
    m_started = false;
    if (m_stream) {
        AAudioStream_requestStop(m_stream);
        AAudioStream_close(m_stream);
        m_stream = nullptr;
    }
}

aaudio_data_callback_result_t AudioPlayer::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    auto* self = static_cast<AudioPlayer*>(user);
    self->Mix(static_cast<int16_t*>(audio), frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    if (error == AAUDIO_ERROR_DISCONNECTED) static_cast<AudioPlayer*>(user)->m_restart = true;
}

#else  // PulseAudio (PipeWire on SteamOS): a thread writes 10 ms blocks; the server paces it.

namespace {

pa_simple* OpenPulse(pa_stream_direction_t direction, int channels, const char* stream, uint32_t latencyMs) {
    pa_sample_spec spec{};
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = rc::kAudioSampleRate;
    spec.channels = uint8_t(channels);
    pa_buffer_attr attr{};
    const uint32_t bytes = uint32_t(rc::kAudioSampleRate / 1000 * latencyMs * channels * 2);
    attr.maxlength = uint32_t(-1);
    attr.tlength = direction == PA_STREAM_PLAYBACK ? bytes : uint32_t(-1);
    attr.prebuf = uint32_t(-1);
    attr.minreq = uint32_t(-1);
    attr.fragsize = direction == PA_STREAM_RECORD ? bytes : uint32_t(-1);
    int error = 0;
    pa_simple* s = pa_simple_new(nullptr, "RinCast", direction, nullptr, stream, &spec, nullptr, &attr, &error);
    if (!s) RC_LOGW("PulseAudio: couldn't open \"%s\": %s", stream, pa_strerror(error));
    return s;
}

}  // namespace

bool AudioPlayer::Start() {
    std::lock_guard streamLock(m_streamMutex);
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard streamLock(m_streamMutex);
    StopLocked();
}

void AudioPlayer::PollRestart() {
    if (!m_restart.exchange(false)) return;
    std::lock_guard streamLock(m_streamMutex);
    if (m_running) StartLocked();
}

bool AudioPlayer::StartLocked() {
    StopLocked();
    for (int ch = 0; ch < kMaxAudioChannels; ++ch) {
        std::lock_guard lock(m_channels[ch].mutex);
        if (!m_channels[ch].decoder.Init(rc::kAudioSampleRate, 2)) {
            if (ch == 0) return false;
            m_channels[ch].initialized = false;
            m_channels[ch].active = false;
            continue;
        }
        m_channels[ch].jitter.Configure(2, rc::kAudioSampleRate, 30, 150);
        m_channels[ch].initialized = true;
        m_channels[ch].active = (ch == 0);
        m_channels[ch].lastSeq = 0;
    }
    m_stream = OpenPulse(PA_STREAM_PLAYBACK, 2, "PC audio", 20);
    if (!m_stream) return false;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void AudioPlayer::StopLocked() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_stream) {
        pa_simple_free(static_cast<pa_simple*>(m_stream));
        m_stream = nullptr;
    }
}

void AudioPlayer::Run() {
    constexpr int kFrames = 480;  // 10 ms
    int16_t out[kFrames * 2];
    while (m_running) {
        Mix(out, kFrames);
        int error = 0;
        if (pa_simple_write(static_cast<pa_simple*>(m_stream), out, sizeof(out), &error) < 0) {
            RC_LOGW("PulseAudio: playback stopped: %s", pa_strerror(error));
            m_restart = true;  // reopened with the next packet
            break;
        }
    }
}

#endif

void AudioPlayer::Mix(int16_t* out, int32_t frames) {
    constexpr int32_t kChunk = 256;
    int16_t scratch[kChunk * 2];
    int32_t done = 0;
    while (done < frames) {
        const int32_t n = std::min<int32_t>(kChunk, frames - done);
        int16_t* dst = out + done * 2;
        if (m_channels[0].active.load(std::memory_order_acquire) &&
            m_channels[0].initialized.load(std::memory_order_acquire)) {
            m_channels[0].jitter.Pop(dst, n);
            const float g0 = m_channels[0].muted ? 0.f : m_channels[0].volume.load();
            ScaleStereoPcm16(dst, n, g0);
        } else {
            std::memset(dst, 0, size_t(n) * 2 * sizeof(int16_t));
        }
        for (int ch = 1; ch < kMaxAudioChannels; ++ch) {
            if (!m_channels[ch].active.load(std::memory_order_acquire) ||
                !m_channels[ch].initialized.load(std::memory_order_acquire))
                continue;
            // Always drain the companion jitter buffer so muting doesn't build latency.
            m_channels[ch].jitter.Pop(scratch, n);
            const float g = m_channels[ch].muted ? 0.f : m_channels[ch].volume.load();
            MixStereoPcm16(dst, scratch, n, g);
        }
        done += n;
    }
}

void AudioPlayer::SetChannelVolume(int channel, float v) {
    if (channel < 0 || channel >= kMaxAudioChannels) return;
    m_channels[channel].volume = std::clamp(v, 0.f, 1.f);
}

void AudioPlayer::SetChannelMuted(int channel, bool muted) {
    if (channel < 0 || channel >= kMaxAudioChannels) return;
    m_channels[channel].muted = muted;
}

void AudioPlayer::ResetChannel(int channel) {
    if (channel < 0 || channel >= kMaxAudioChannels) return;
    std::lock_guard lock(m_channels[channel].mutex);
    m_channels[channel].active = false;
    m_channels[channel].lastSeq = 0;
    m_channels[channel].jitter.Clear();
}

int AudioPlayer::BufferedMs() {
    std::lock_guard lock(m_channels[0].mutex);
    return m_channels[0].jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate);
}

void AudioPlayer::PushPacket(int channel, const uint8_t* data, size_t size) {
    if (channel < 0 || channel >= kMaxAudioChannels) return;
    if (size < sizeof(rc::AudioPacketHeader)) return;
    rc::AudioPacketHeader h;
    std::memcpy(&h, data, sizeof(h));
    int16_t pcm[5760 * 2];
    Channel& c = m_channels[channel];
    std::lock_guard lock(c.mutex);
    if (!c.initialized) return;
    c.active = true;
    // Too late (a newer packet was already played): playing it now would scramble the
    // sound. A big jump back means the PC restarted its stream.
    const int32_t ahead = int32_t(h.sequence - c.lastSeq);
    if (c.lastSeq && ahead <= 0 && ahead > -500) return;
    if (c.lastSeq && h.sequence > c.lastSeq + 1 && h.sequence - c.lastSeq < 5) {
        // Packet loss concealment for short gaps.
        for (uint32_t s = c.lastSeq + 1; s < h.sequence; s++) {
            const int n = c.decoder.Decode(nullptr, 0, pcm, h.frameSamples);
            if (n > 0) c.jitter.Push(pcm, n);
        }
    }
    c.lastSeq = h.sequence;
    const int n = c.decoder.Decode(data + sizeof(h), int(size - sizeof(h)), pcm, 5760);
    if (n > 0) c.jitter.Push(pcm, n);
}

// ---------------------------------------------------------------------------

#ifdef __ANDROID__

// What "100%" on the microphone volume slider sends. The voice-communication preset has the
// headset boost the voice itself (Quest's automatic gain), and passed through unchanged it
// came out far too loud in games and voice chat. Half (-6 dB) is 100%; 200% is the old level.
constexpr float kMicReference = 0.5f;

bool MicCapture::Start(PacketSink sink) {
    Stop();
    m_sink = std::move(sink);
    if (!InitEncoder() || !OpenStream()) return false;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void MicCapture::Stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    CloseStream();
    m_restart = false;
    m_pending.clear();
}

bool MicCapture::OpenStream() {
    AAudioStreamBuilder* b = nullptr;
    AAudio_createStreamBuilder(&b);
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, rc::kAudioSampleRate);
    AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
        RC_LOGW("Microphone unavailable: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    // Set before the stream starts: the callback reads them without a lock.
    m_rate = AAudioStream_getSampleRate(m_stream);
    m_channels = std::max(1, int(AAudioStream_getChannelCount(m_stream)));
    m_float = AAudioStream_getFormat(m_stream) == AAUDIO_FORMAT_PCM_FLOAT;
    m_ring.Clear();
    m_pending.clear();
    m_resampler.Configure(m_rate, 1, true, rc::kAudioSampleRate);
    m_resampler.Reset();
    m_preproc.Reset(rc::kAudioSampleRate);
    RC_LOGI("Microphone: %d Hz, %d channel(s), %s, burst %d frames, performance mode %d, input preset %d%s", m_rate,
            m_channels, m_float ? "float" : "16-bit", int(AAudioStream_getFramesPerBurst(m_stream)),
            int(AAudioStream_getPerformanceMode(m_stream)), int(AAudioStream_getInputPreset(m_stream)),
            m_rate != int(rc::kAudioSampleRate) || m_channels != 1 ? ", converting to 48 kHz mono" : "");
    const aaudio_result_t started = AAudioStream_requestStart(m_stream);
    if (started != AAUDIO_OK) {
        RC_LOGW("Microphone didn't start: %s", AAudio_convertResultToText(started));
        CloseStream();
        return false;
    }
    return true;
}

void MicCapture::CloseStream() {
    if (m_stream) {
        AAudioStream_requestStop(m_stream);
        AAudioStream_close(m_stream);
        m_stream = nullptr;
    }
}

aaudio_data_callback_result_t MicCapture::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    auto* self = static_cast<MicCapture*>(user);
    const int ch = self->m_channels;
    constexpr int32_t kChunk = 512;
    float tmp[kChunk];
    // Mono float in -1 .. 1: the channels averaged, 16-bit scaled down.
    const float scale = (self->m_float ? 1.f : 1.f / 32768.f) / float(ch);
    for (int32_t done = 0; done < frames;) {
        const int32_t n = std::min(kChunk, frames - done);
        if (self->m_float) {
            const float* in = static_cast<const float*>(audio) + size_t(done) * size_t(ch);
            for (int32_t i = 0; i < n; i++) {
                float sum = 0;
                for (int c = 0; c < ch; c++) sum += in[size_t(i) * size_t(ch) + size_t(c)];
                tmp[i] = sum * scale;
            }
        } else {
            const int16_t* in = static_cast<const int16_t*>(audio) + size_t(done) * size_t(ch);
            for (int32_t i = 0; i < n; i++) {
                int sum = 0;
                for (int c = 0; c < ch; c++) sum += in[size_t(i) * size_t(ch) + size_t(c)];
                tmp[i] = float(sum) * scale;
            }
        }
        self->m_ring.Write(tmp, size_t(n));  // a full ring drops the newest (counted by Dropped())
        done += n;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void MicCapture::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    // The stream can't be closed from here; the encode thread reopens it.
    if (error == AAUDIO_ERROR_DISCONNECTED) static_cast<MicCapture*>(user)->m_restart = true;
}

void MicCapture::Run() {
    constexpr size_t kChunk = 512;
    float tmp[kChunk];
    bool reopenFailed = false;
    while (m_running) {
        if (m_restart.exchange(false)) {
            CloseStream();
            if (OpenStream()) {
                RC_LOGI("Microphone reopened after the input device changed");
                reopenFailed = false;
            } else {
                if (!reopenFailed) RC_LOGW("Microphone: couldn't reopen; retrying");
                reopenFailed = true;
                m_restart = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
        }
        const size_t n = m_ring.Read(tmp, kChunk);
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        m_resampler.Process(tmp, int(n), m_pending);
        ProcessAndSend();
    }
}

#else  // PulseAudio: asked for 48 kHz mono 16-bit, so no conversion is needed

constexpr float kMicReference = 1.f;  // no voice preset boosting it here

bool MicCapture::Start(PacketSink sink) {
    Stop();
    m_sink = std::move(sink);
    if (!InitEncoder()) return false;
    m_stream = OpenPulse(PA_STREAM_RECORD, 1, "Microphone", 10);
    if (!m_stream) return false;
    m_rate = int(rc::kAudioSampleRate);
    m_channels = 1;
    m_float = false;
    m_resampler.Configure(m_rate, 1, false, rc::kAudioSampleRate);
    m_resampler.Reset();
    m_preproc.Reset(rc::kAudioSampleRate);
    m_pending.clear();
    RC_LOGI("Microphone: 48 kHz mono through PulseAudio");
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void MicCapture::Stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_stream) {
        pa_simple_free(static_cast<pa_simple*>(m_stream));
        m_stream = nullptr;
    }
    m_pending.clear();
}

void MicCapture::Run() {
    int16_t in[kFrame];
    while (m_running) {
        int error = 0;
        if (pa_simple_read(static_cast<pa_simple*>(m_stream), in, sizeof(in), &error) < 0) {
            RC_LOGW("PulseAudio: microphone stopped: %s", pa_strerror(error));
            m_running = false;  // Running() turns false, so the next Start reopens it
            break;
        }
        m_pending.insert(m_pending.end(), in, in + kFrame);
        ProcessAndSend();
    }
}

#endif

bool MicCapture::InitEncoder() {
    rc::AudioEncoderConfig cfg{};
    cfg.sampleRate = rc::kAudioSampleRate;
    cfg.channels = 1;
    cfg.bitrate = 96000;  // transparent mono voice at 10 ms CELT, 120 bytes a packet
    cfg.lowDelay = true;
    cfg.voice = true;
    cfg.complexity = 10;
    cfg.inbandFec = false;
    cfg.packetLossPerc = 0;  // anything above 0 weakens CELT's pitch prefilter
    return m_encoder.Init(cfg);
}

void MicCapture::ProcessAndSend() {
    constexpr int kMaxPayload = 1000;
    uint8_t packet[sizeof(rc::AudioPacketHeader) + kMaxPayload];
    size_t done = 0;
    while (m_pending.size() - done >= size_t(kFrame)) {
        int16_t* frame = m_pending.data() + done;
        // Muted still sends: the gain ramps down to silence (no pop), which Opus codes in a
        // few bytes, and unmuting ramps back up from fresh audio.
        const float targetGain = m_muted.load() ? 0.f : m_gain.load() * kMicReference;
        m_preproc.Process(frame, kFrame, targetGain);
        rc::AudioPacketHeader h{};
        h.stream = uint8_t(rc::AudioStream::MicToPc);
        h.channels = 1;
        h.frameSamples = kFrame;
        h.sequence = ++m_seq;
        h.timestampNs = uint64_t(rc::NowNs());
        const int n = m_encoder.Encode(frame, kFrame, packet + sizeof(h), kMaxPayload);
        if (n > 0 && m_sink) {
            std::memcpy(packet, &h, sizeof(h));
            m_sink(packet, sizeof(h) + size_t(n));
        }
        done += size_t(kFrame);
    }
    if (done) m_pending.erase(m_pending.begin(), m_pending.begin() + std::ptrdiff_t(done));
}

}  // namespace rv
