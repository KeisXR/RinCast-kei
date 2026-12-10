#include "video_decoder.h"

#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <media/NdkMediaFormat.h>

#include <dlfcn.h>

#include <cstring>
#include <string>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "rc/platform.h"

namespace rv {

namespace {

PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pGetNativeClientBuffer = nullptr;
PFNEGLCREATEIMAGEKHRPROC pCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTargetTexture = nullptr;
// AHardwareBuffer_getId is API 31 (minSdk is 29): looked up at run time. Without it EGLImages
// are made per frame, as before.
using GetBufferIdProc = int (*)(const AHardwareBuffer*, uint64_t*);
GetBufferIdProc pGetBufferId = nullptr;

// EGLImages kept: cover full decoder + ImageReader buffer pools (typically 16-24 buffers)
// without LRU eviction thrashing.
constexpr size_t kMaxCachedImages = 32;
// Not shown for this many frames: the buffer left the reader's set (the stream changed size,
// the decoder reallocated). Let it go rather than keep its memory alive.
constexpr uint64_t kCachedImageIdleFrames = 240;

void LoadEglProcs() {
    if (pCreateImage) return;
    for (const char* lib : {"libnativewindow.so", "libandroid.so"}) {
        if (void* h = dlopen(lib, RTLD_NOW)) {  // never closed: the library stays loaded anyway
            pGetBufferId = reinterpret_cast<GetBufferIdProc>(dlsym(h, "AHardwareBuffer_getId"));
            if (pGetBufferId) break;
        }
    }
    pGetNativeClientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    pCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    pDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    pImageTargetTexture =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
}

const char* Mime(rc::VideoCodec c) {
    switch (c) {
        case rc::VideoCodec::H264: return "video/avc";
        case rc::VideoCodec::HEVC: return "video/hevc";
        case rc::VideoCodec::AV1: return "video/av01";
    }
    return "video/hevc";
}

// Splits an Annex-B stream into NAL units (start code included).
std::vector<std::pair<size_t, size_t>> SplitNals(const std::vector<uint8_t>& d) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < d.size(); i++) {
        if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && d[i + 3] == 1))) {
            starts.push_back(i);
            i += 2;
        }
    }
    std::vector<std::pair<size_t, size_t>> nals;
    for (size_t k = 0; k < starts.size(); k++)
        nals.push_back({starts[k], (k + 1 < starts.size() ? starts[k + 1] : d.size()) - starts[k]});
    return nals;
}

int NalType(const std::vector<uint8_t>& d, size_t start, rc::VideoCodec codec) {
    size_t p = start;
    while (p < d.size() && d[p] == 0) p++;
    p++;  // the 0x01
    if (p >= d.size()) return -1;
    return codec == rc::VideoCodec::H264 ? (d[p] & 0x1F) : ((d[p] >> 1) & 0x3F);
}

}  // namespace

VideoDecoder::~VideoDecoder() { Shutdown(); }

DecoderCaps VideoDecoder::Capabilities() {
    // Quest, PICO and Android XR headsets decode H.264 and HEVC (10-bit too) up to 8K wide in
    // hardware; AV1 only where a decoder for it exists.
    DecoderCaps caps;
    caps.hevc10 = true;
    // Only a hardware AV1 decoder counts. Android's own software one (c2.android.*, OMX.google.*)
    // exists on headsets without AV1 hardware (Quest 1 and 2) and is far too slow for a stream.
    if (AMediaCodec* av1 = AMediaCodec_createDecoderByType("video/av01")) {
        char* name = nullptr;
        AMediaCodec_getName(av1, &name);
        const bool software = name && (!strncmp(name, "c2.android.", 11) || !strncmp(name, "OMX.google.", 11));
        caps.av1 = caps.av110 = !software;
        RC_LOGI("AV1 decoder: %s%s", name ? name : "?", software ? " (software, not used)" : "");
        if (name) AMediaCodec_releaseName(av1, name);
        AMediaCodec_delete(av1);
    }
    // The Quest 1's Snapdragon 835 decodes up to 4K; later chips up to 8K.
    char device[PROP_VALUE_MAX] = {};
    __system_property_get("ro.product.device", device);
    const bool quest1 = !strcmp(device, "monterey");
    caps.maxWidth = quest1 ? 4096 : 8192;
    caps.maxHeight = quest1 ? 2160 : 4096;
    return caps;
}

bool VideoDecoder::Init(rc::VideoCodec codec, int width, int height, float fps, bool vrStream) {
    LoadEglProcs();
    m_codec = codec;
    m_width = width;
    m_height = height;
    m_fps = fps > 1 ? fps : 90;
    m_ptsStepUs = std::max<int64_t>(1000, int64_t(1e6 / double(m_fps) + 0.5));
    m_vrStream = vrStream;
    const media_status_t st = AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_PRIVATE,
                                                        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 8, &m_reader);
    if (st != AMEDIA_OK) {
        RC_LOGE("Decoder %s %dx%d: AImageReader_newWithUsage failed (%d)", Mime(codec), width, height, st);
        m_failed = true;
        return false;
    }
    AImageReader_getWindow(m_reader, &m_window);
    glGenTextures(1, &m_texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    m_running = true;
    m_inputThread = std::thread([this] { InputLoop(); });
    return true;
}

void VideoDecoder::Shutdown() {
    if (m_running.exchange(false)) {
        m_cv.notify_all();
        if (m_inputThread.joinable()) m_inputThread.join();
        if (m_outputThread.joinable()) m_outputThread.join();
    }
    if (m_codecHandle) {
        AMediaCodec_stop(m_codecHandle);
        AMediaCodec_delete(m_codecHandle);
        m_codecHandle = nullptr;
    }
    ReleaseImage(m_image, m_eglImage);
    m_image = nullptr;
    m_eglImage = EGL_NO_IMAGE_KHR;
    for (auto& [img, egl] : m_retired) ReleaseImage(img, egl);
    m_retired.clear();
    ClearImageCache();  // after the images: nothing shows a cached EGLImage any more
    m_held.clear();  // the decoder's own buffers, gone with it
    m_behindSinceNs = m_inReaderSinceNs = 0;
    m_vrCatchUp.Reset();
    if (m_reader) {
        AImageReader_delete(m_reader);
        m_reader = nullptr;
    }
    if (m_texture) {
        glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
}

bool VideoDecoder::Configure(const std::vector<uint8_t>& keyframe) {
    // Twice the stream's frame rate for desktop streams so each frame decodes in half a frame's
    // time without pegging VPU clocks unnecessarily. For VR (where the VR stream owns the decoder
    // alone and high-bitrate decode spikes stall the frame pacer), restore the 4x boost first and
    // fall back to 2x -> 1x -> default operating rate (critical at 144-207 Hz or tight MBPS caps).
    const int32_t nominal = std::max<int32_t>(1, int32_t(m_fps + 0.5f));
    const int32_t conservative = std::max<int32_t>(nominal, int32_t(m_fps * 2 + 0.5f));
    int32_t rates[4] = {};
    int rateCount = 0;
    auto pushRate = [&](int32_t r) {
        for (int i = 0; i < rateCount; i++)
            if (rates[i] == r) return;
        rates[rateCount++] = r;
    };
    if (m_vrStream) {
        const int32_t boosted = int32_t(std::clamp(m_fps * 4.0f + 0.5f, 240.0f, 480.0f));
        if (boosted > conservative) pushRate(boosted);
    }
    pushRate(conservative);
    pushRate(nominal);
    pushRate(0);  // omit OPERATING_RATE so the codec picks its highest supported clock

    for (int i = 0; i < rateCount; i++) {
        const int32_t rate = rates[i];
        if (!StartCodec(keyframe, rate)) continue;  // deleted again: the next rate starts from scratch
        m_configured = true;
        m_failed = false;  // a later keyframe got it going after all
        m_outputThread = std::thread([this] { OutputLoop(); });
        if (rate > 0) {
            const char* why = (m_vrStream && rate > conservative) ? ", boosted for VR"
                              : i > 0                             ? ", higher rate was refused"
                                                                  : "";
            RC_LOGI("Decoder %s %dx%d started (operating rate %d%s)", Mime(m_codec), m_width, m_height, int(rate), why);
        } else {
            RC_LOGI("Decoder %s %dx%d started (default operating rate; explicit rates refused)", Mime(m_codec), m_width,
                    m_height);
        }
        return true;
    }
    m_failed = true;
    return false;
}

// Creates, configures and starts the decoder at `operatingRate` (<= 0 omits OPERATING_RATE).
// On failure the decoder is deleted again (m_codecHandle null), so the caller can try once more from scratch.
bool VideoDecoder::StartCodec(const std::vector<uint8_t>& keyframe, int32_t operatingRate) {
    m_codecHandle = AMediaCodec_createDecoderByType(Mime(m_codec));
    if (!m_codecHandle) {
        RC_LOGE("No decoder for %s", Mime(m_codec));
        return false;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, Mime(m_codec));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, m_width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, m_height);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH, m_width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, m_height);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, m_width * m_height);
    // Latency over everything else.
    AMediaFormat_setInt32(fmt, "low-latency", 1);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_PRIORITY, 0);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, int32_t(m_fps + 0.5f));
    if (operatingRate > 0) AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_OPERATING_RATE, operatingRate);
    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);
    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);

    // Parameter sets as codec-specific data (they are also repeated inline).
    if (m_codec != rc::VideoCodec::AV1) {
        std::vector<uint8_t> csd0, csd1;
        for (auto [off, len] : SplitNals(keyframe)) {
            const int t = NalType(keyframe, off, m_codec);
            if (m_codec == rc::VideoCodec::H264) {
                if (t == 7) csd0.insert(csd0.end(), keyframe.begin() + off, keyframe.begin() + off + len);
                if (t == 8) csd1.insert(csd1.end(), keyframe.begin() + off, keyframe.begin() + off + len);
            } else if (t == 32 || t == 33 || t == 34) {
                csd0.insert(csd0.end(), keyframe.begin() + off, keyframe.begin() + off + len);
            }
        }
        if (!csd0.empty()) AMediaFormat_setBuffer(fmt, "csd-0", csd0.data(), csd0.size());
        if (!csd1.empty()) AMediaFormat_setBuffer(fmt, "csd-1", csd1.data(), csd1.size());
    }
    media_status_t st = AMediaCodec_configure(m_codecHandle, fmt, m_window, nullptr, 0);
    AMediaFormat_delete(fmt);
    const media_status_t started = st == AMEDIA_OK ? AMediaCodec_start(m_codecHandle) : st;
    if (st != AMEDIA_OK || started != AMEDIA_OK) {
        // A headset has only so much decoding hardware; another stream still being decoded
        // can be what's in the way (an "insufficient resource" error, -10000 and below).
        RC_LOGE("Decoder %s %dx%d at operating rate %d: %s failed (%d)", Mime(m_codec), m_width, m_height,
                int(operatingRate), st != AMEDIA_OK ? "configure" : "start", st != AMEDIA_OK ? st : started);
        // Deleting releases the decoder and lets go of the image reader's window, so a new one
        // can connect to it.
        AMediaCodec_delete(m_codecHandle);
        m_codecHandle = nullptr;
        return false;
    }
    return true;
}

void VideoDecoder::InputLoop() {
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort
    while (m_running) {
        Pending p;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(20), [&] { return !m_running || !m_queue.empty(); });
            if (!m_running) break;
            if (m_queue.empty()) continue;
            p = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (!m_configured) {
            if (!p.keyframe) continue;
            if (!Configure(p.data)) {
                std::lock_guard lock(m_mutex);
                m_seenKeyframe = false;
                m_needKeyframe = true;
                continue;
            }
        }
        ssize_t index = -1;
        for (int attempt = 0; attempt < 50 && m_running && index < 0; attempt++)
            index = AMediaCodec_dequeueInputBuffer(m_codecHandle, 2000);
        if (index < 0) {
            Warn("no free input buffer for 100 ms, the decoder is falling behind");
            // This frame never reaches the decoder, so the chain breaks here.
            std::lock_guard lock(m_mutex);
            m_queue.clear();
            m_seenKeyframe = false;
            m_lastFrameIndex = m_lastQueued;
            m_needKeyframe = true;
            continue;
        }
        size_t capacity = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(m_codecHandle, size_t(index), &capacity);
        if (!buf || p.data.size() > capacity) {
            Warn(!buf ? "getInputBuffer returned null" : "encoded frame exceeded decoder input capacity");
            AMediaCodec_queueInputBuffer(m_codecHandle, size_t(index), 0, 0, 0, 0);
            std::lock_guard lock(m_mutex);
            m_queue.clear();
            m_seenKeyframe = false;
            m_lastFrameIndex = m_lastQueued;
            m_needKeyframe = true;
            continue;
        }
        std::memcpy(buf, p.data.data(), p.data.size());
        {
            std::lock_guard lock(m_statsMutex);
            m_inputTimes[int64_t(p.frameIndex)] = rc::NowNs();
            while (m_inputTimes.size() > 64) m_inputTimes.erase(m_inputTimes.begin());
        }
        const uint64_t ptsUs = uint64_t(p.frameIndex) * uint64_t(m_ptsStepUs);
        if (AMediaCodec_queueInputBuffer(m_codecHandle, size_t(index), 0, p.data.size(), ptsUs, 0) != AMEDIA_OK) {
            Warn("queueInputBuffer failed");
            std::lock_guard lock(m_mutex);
            m_queue.clear();
            m_seenKeyframe = false;
            m_lastFrameIndex = m_lastQueued;
            m_needKeyframe = true;
            continue;
        }
        m_lastQueued = p.frameIndex;
    }
}

void VideoDecoder::OutputLoop() {
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort
    while (m_running) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(m_codecHandle, &info, 10000);
        if (index >= 0) {
            const int64_t now = rc::NowNs();
            const int64_t frameKey = info.presentationTimeUs / m_ptsStepUs;
            {
                std::lock_guard lock(m_statsMutex);
                auto it = m_inputTimes.find(frameKey);
                if (it != m_inputTimes.end()) {
                    m_decodeMsSum += rc::NsToMs(now - it->second);
                    m_decodeMsMax = std::max(m_decodeMsMax, rc::NsToMs(now - it->second));
                    m_decodeCount++;
                    m_inputTimes.erase(it);
                }
            }
            {
                std::lock_guard lock(m_mutex);
                auto it = m_infos.find(frameKey);
                if (it != m_infos.end()) it->second.decodedNs = now;
            }
            if (info.size == 0) AMediaCodec_releaseOutputBuffer(m_codecHandle, size_t(index), false);
            if (!m_decoded++) RC_LOGI("Decoder %s %dx%d: first frame decoded", Mime(m_codec), m_width, m_height);
        } else if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* f = AMediaCodec_getOutputFormat(m_codecHandle);
            RC_LOGI("Decoder output format: %s", AMediaFormat_toString(f));
            AMediaFormat_delete(f);
        } else if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER && index != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            Warn("dequeueOutputBuffer returned an error");
            rc::SleepMs(5);
        }
        std::lock_guard lock(m_heldMutex);
        if (index >= 0 && info.size != 0) m_held.push_back(size_t(index));
        HandOver();
    }
}

// Decoded pictures go to the image reader one at a time, in order, each once the one before
// was taken. The reader keeps only the newest picture not yet taken: handed over as decoded,
// two finished between the same two displays (one a little late, the next on time) lost the
// late one, and the display before repeated its picture. A skip and a stutter together,
// several times a second on Wi-Fi. Now the newer one waits in the decoder for the next display.
// That keeps the stream a frame behind until a display comes without a new picture; Latch
// skips one to catch up when that lasts. Called with m_heldMutex held.
void VideoDecoder::HandOver() {
    const int64_t now = rc::NowNs();
    const size_t target = m_vrStream ? size_t(std::max(0, m_targetQueue.load(std::memory_order_relaxed))) : 0;
    const size_t maxHeld = (m_vrStream && target == 0 && now >= m_catchUpHeldUntilNs) ? 1 : std::max<size_t>(2, target + 1);
    // Always trim oldest excess buffers from m_held even while waiting on AImageReader, so
    // MediaCodec never starves for output buffers during a hitch or Wi-Fi burst.
    while (m_held.size() > maxHeld) {
        AMediaCodec_releaseOutputBuffer(m_codecHandle, m_held.front(), false);
        m_held.pop_front();
        m_skipped++;
    }
    // A picture handed over but never taken (the reader dropped it): don't wait for it forever.
    if (m_inReaderSinceNs && now - m_inReaderSinceNs > 100'000'000LL) m_inReaderSinceNs = 0;
    if (m_inReaderSinceNs || m_held.empty()) return;
    const size_t front = m_held.front();
    m_held.pop_front();
    if (AMediaCodec_releaseOutputBuffer(m_codecHandle, front, true) == AMEDIA_OK)
        m_inReaderSinceNs = now;
    else
        m_skipped++;
}

void VideoDecoder::DropExcess(size_t keep) {
    std::lock_guard lock(m_heldMutex);
    if (!m_codecHandle) return;
    const int64_t now = rc::NowNs();
    const size_t maxHeld = MaxHeldForTotal(keep, m_inReaderSinceNs, now);
    while (m_held.size() > maxHeld) {
        AMediaCodec_releaseOutputBuffer(m_codecHandle, m_held.front(), false);
        m_held.pop_front();
        m_skipped++;
    }
    if (m_held.size() <= maxHeld) {
        m_behindSinceNs = 0;
        m_vrCatchUp.Reset();
    }
}

void VideoDecoder::ReleaseImage(AImage* image, EGLImageKHR egl) {
    if (egl != EGL_NO_IMAGE_KHR && pDestroyImage) pDestroyImage(eglGetCurrentDisplay(), egl);
    if (image) AImage_delete(image);
}

// Why reusing an EGLImage per buffer is safe. The image reader cycles a fixed set of gralloc
// buffers: the decoder writes into one, the reader hands it out as an AImage, AImage_delete
// gives it back. An EGLImage names the buffer's memory, not a copy of it, so one made once shows
// whatever was last written there, as long as the texture is bound to it again (Latch does,
// every frame). It is only ever sampled while its AImage is held (shown, or one of the two
// retired ones the GPU may still read), so the decoder never writes into a buffer while it is
// shown: exactly as with per-frame EGLImages, and as SurfaceTexture caches one per buffer slot.
// Holding a reference (AHardwareBuffer_acquire) keeps the buffer's memory, not the reader's slot:
// the decoder still gets it back on AImage_delete, so nothing starves. The reference also means
// the pointer can't be reused for another buffer while cached; the id (AHardwareBuffer_getId,
// unique per allocation) is checked as well. Without getId: one made per frame, as before.
EGLImageKHR VideoDecoder::ImageFor(AHardwareBuffer* hb, bool& cached) {
    cached = false;
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLint attribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    uint64_t id = 0;
    if (!pGetBufferId || pGetBufferId(hb, &id) != 0 || display == EGL_NO_DISPLAY)
        return pCreateImage(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, pGetNativeClientBuffer(hb), attribs);

    // Buffers the reader no longer cycles through (shown last long ago) go.
    for (size_t i = m_eglCache.size(); i-- > 0;)
        if (m_latchSerial - m_eglCache[i].lastUse > kCachedImageIdleFrames) DropCachedImage(i);
    for (size_t i = 0; i < m_eglCache.size(); i++) {
        CachedImage& e = m_eglCache[i];
        if (e.buffer != hb) continue;
        if (e.id == id && e.display == display) {
            e.lastUse = m_latchSerial;
            cached = true;
            return e.image;
        }
        DropCachedImage(i);  // can't happen while referenced, but never show a stale image
        break;
    }
    EGLImageKHR egl =
        pCreateImage(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, pGetNativeClientBuffer(hb), attribs);
    if (egl == EGL_NO_IMAGE_KHR) return egl;
    if (m_eglCache.size() >= kMaxCachedImages) {
        size_t oldest = 0;
        for (size_t i = 1; i < m_eglCache.size(); i++)
            if (m_eglCache[i].lastUse < m_eglCache[oldest].lastUse) oldest = i;
        // The shown image and the two retired ones were used in the last three frames: never
        // destroyed here. With more buffers than that cycling, this one is made per frame.
        if (m_latchSerial - m_eglCache[oldest].lastUse < 3) return egl;
        DropCachedImage(oldest);
    }
    AHardwareBuffer_acquire(hb);
    m_eglCache.push_back({hb, id, display, egl, m_latchSerial});
    cached = true;
    return egl;
}

void VideoDecoder::DropCachedImage(size_t i) {
    CachedImage& e = m_eglCache[i];
    if (e.image != EGL_NO_IMAGE_KHR && pDestroyImage) pDestroyImage(e.display, e.image);
    if (e.buffer) AHardwareBuffer_release(e.buffer);
    m_eglCache.erase(m_eglCache.begin() + ptrdiff_t(i));
}

void VideoDecoder::ClearImageCache() {
    while (!m_eglCache.empty()) DropCachedImage(m_eglCache.size() - 1);
    m_latchSerial = 0;
}

bool VideoDecoder::Latch(DecodedFrameInfo& out) {
    if (!m_reader) return false;
    AImage* image = nullptr;
    if (AImageReader_acquireLatestImage(m_reader, &image) != AMEDIA_OK || !image) {
        std::lock_guard lock(m_heldMutex);
        m_behindSinceNs = 0;
        m_vrCatchUp.Reset();
        return false;
    }
    int waiting = 0;
    {
        // Room in the reader again: the next picture the decoder holds goes in (see HandOver).
        std::lock_guard lock(m_heldMutex);
        m_inReaderSinceNs = 0;
        // A newer picture already decoded while this one is shown: the stream runs a frame
        // behind. When that persists (500 ms for desktop; persistent latch window for VR where it
        // adds latency), skip down to the target depth to catch up, unless HoldCatchUp defers it.
        const int64_t now = rc::NowNs();
        const size_t target = m_vrStream ? size_t(std::max(0, m_targetQueue.load(std::memory_order_relaxed))) : 0;
        waiting = int(m_held.size());
        if (m_vrStream) {
            if (m_vrCatchUp.Update(now, m_held.size(), target, now >= m_catchUpHeldUntilNs)) {
                while (m_held.size() > target) {
                    AMediaCodec_releaseOutputBuffer(m_codecHandle, m_held.front(), false);
                    m_held.pop_front();
                    m_skipped++;
                }
            }
        } else {
            if (m_held.empty()) {
                m_behindSinceNs = 0;
            } else if (!m_behindSinceNs) {
                m_behindSinceNs = now;
            } else if (now - m_behindSinceNs > 500'000'000LL && now >= m_catchUpHeldUntilNs) {
                for (size_t index : m_held) AMediaCodec_releaseOutputBuffer(m_codecHandle, index, false);
                m_skipped += uint32_t(m_held.size());
                m_held.clear();
                m_behindSinceNs = 0;
            }
        }
        HandOver();
    }
    AHardwareBuffer* hb = nullptr;
    AImage_getHardwareBuffer(image, &hb);
    if (!hb || !pCreateImage) {
        Warn("a decoded picture has no hardware buffer to show");
        AImage_delete(image);
        return false;
    }
    m_latchSerial++;
    bool cached = false;
    EGLImageKHR egl = ImageFor(hb, cached);
    if (egl == EGL_NO_IMAGE_KHR) {
        Warn("couldn't turn a decoded picture into a texture");
        AImage_delete(image);
        return false;
    }
    // Bound again every frame, a cached image too: that is what makes the driver see what the
    // decoder wrote into the buffer since (SurfaceTexture does the same).
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_texture);
    pImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, egl);

    // Hardware decoders pad their buffers (e.g. 1080 -> 1088 rows, or the width to the
    // GPU's alignment). The texture covers the whole buffer, so sample only the
    // visible crop rectangle. Edges that border padding are pulled in by half a
    // texel so bilinear filtering never blends in the padding.
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(hb, &desc);
    AImageCropRect crop{0, 0, int32_t(desc.width), int32_t(desc.height)};
    if (AImage_getCropRect(image, &crop) != AMEDIA_OK || crop.right <= crop.left || crop.bottom <= crop.top)
        crop = {0, 0, int32_t(desc.width), int32_t(desc.height)};
    if (desc.width && desc.height) {
        const float W = float(desc.width), H = float(desc.height);
        const float x0 = (crop.left + (crop.left > 0 ? 0.5f : 0.f)) / W;
        const float y0 = (crop.top + (crop.top > 0 ? 0.5f : 0.f)) / H;
        const float x1 = (crop.right - (uint32_t(crop.right) < desc.width ? 0.5f : 0.f)) / W;
        const float y1 = (crop.bottom - (uint32_t(crop.bottom) < desc.height ? 0.5f : 0.f)) / H;
        const float next[4] = {x0, y0, x1 - x0, y1 - y0};
        if (std::memcmp(next, m_crop, sizeof(next)) != 0) {
            RC_LOGI("Decoder output %ux%u, visible %d,%d-%d,%d", desc.width, desc.height, crop.left, crop.top,
                    crop.right, crop.bottom);
            std::memcpy(m_crop, next, sizeof(next));
        }
    }

    // Keep the previous images alive for a couple of frames (GPU may still read them).
    if (m_image) m_retired.push_back({m_image, m_eglImage});
    while (m_retired.size() > 2) {
        ReleaseImage(m_retired.front().first, m_retired.front().second);
        m_retired.pop_front();
    }
    m_image = image;
    m_eglImage = cached ? EGL_NO_IMAGE_KHR : egl;  // a cached one is the cache's to destroy

    int64_t ts = 0;
    AImage_getTimestamp(image, &ts);
    const int64_t frameKey = (ts / 1000) / m_ptsStepUs;
    std::lock_guard lock(m_mutex);
    auto it = m_infos.find(frameKey);
    if (it != m_infos.end()) {
        out = it->second;
        m_infos.erase(m_infos.begin(), std::next(it));
    } else {
        out = {};
        out.frameIndex = uint32_t(frameKey);
    }
    out.waiting = waiting;
    return true;
}

}  // namespace rv
