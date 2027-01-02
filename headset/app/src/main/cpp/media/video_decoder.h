// Hardware video decoding into a GL_TEXTURE_EXTERNAL_OES texture, without copies:
//   Android: MediaCodec -> AImageReader -> AHardwareBuffer -> EGLImage (video_decoder.cpp)
//   Linux (Steam Frame): V4L2 stateful decoder -> dmabuf -> EGLImage (video_decoder_v4l2.cpp)
// What both share is in video_decoder_common.cpp.
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "../gfx/gl.h"
#include "rc/protocol.h"
#include "vr_queue_policy.h"

namespace rv {

// What the headset can decode, told to the PC so it picks a codec and size that work.
struct DecoderCaps {
    bool h264 = true, hevc = true, hevc10 = false, av1 = false, av110 = false;
    int maxWidth = 4096, maxHeight = 4096;
};

struct DecodedFrameInfo {
    uint32_t frameIndex = 0;
    std::vector<uint8_t> metadata;   // VrFrameMetadata / DesktopFrameMetadata
    int64_t receivedNs = 0;          // all fragments arrived
    int64_t decodedNs = 0;           // decoder output
    int waiting = 0;                 // pictures decoded after this one, still waiting when it was taken
};

class VideoDecoder {
   public:
    ~VideoDecoder();
    static DecoderCaps Capabilities();

    // fps: the stream's frame rate, which the decoder books its share of the hardware for.
    // vrStream: the VR stream, which has the decoder to itself (desktop streams are stopped):
    // it books more of the hardware, and keeps fewer decoded pictures waiting.
    bool Init(rc::VideoCodec codec, int width, int height, float fps, bool vrStream = false);
    void Shutdown();

    // Network thread. Frames before the first keyframe are dropped. `recovery`: the PC
    // built this frame only from frames we decoded (kVideoRecovery), so it can end a
    // wait after a loss just like a keyframe.
    void Submit(uint32_t frameIndex, bool keyframe, bool recovery, std::vector<uint8_t>&& bitstream,
                std::vector<uint8_t>&& metadata, int64_t receivedNs);
    // Newest frame of the unbroken chain handed to the decoder (reported to the PC).
    uint32_t LastGoodFrame();

    // GL thread: latches the newest decoded image into the external texture.
    // Returns true when a new frame was latched; `info` describes it.
    bool Latch(DecodedFrameInfo& info);
    GLuint Texture() const { return m_texture; }
    // Visible part of the texture: {offsetU, offsetV, scaleU, scaleV} (texture space, row 0 at v = 0).
    const float* Crop() const { return m_crop; }
#ifdef __ANDROID__
    bool HasFrame() const { return m_image != nullptr; }
#else
    bool HasFrame() const { return m_shown >= 0; }
#endif
    int Width() const { return m_width; }
    int Height() const { return m_height; }
    rc::VideoCodec Codec() const { return m_codec; }

    // Statistics (thread-safe).
    double AverageDecodeMs();
    // The slowest decode since the last call.
    double TakeMaxDecodeMs() {
        std::lock_guard lock(m_statsMutex);
        return std::exchange(m_decodeMsMax, 0.0);
    }
    bool NeedsKeyframe() { return m_needKeyframe.exchange(false); }
    bool Failed() const { return m_failed; }
    // For explaining a missing picture: did the decoder start, and has it produced anything.
    bool Started() const { return m_configured; }
    uint32_t DecodedFrames() const { return m_decoded; }
    // Decoded pictures never shown: skipped to catch up, or more waiting than a display can take.
    uint32_t SkippedFrames() const { return m_skipped; }
    // Until then (rc::NowNs), Latch skips no waiting picture to catch up: whoever calls has
    // another way to let them run out, or a reason to keep one waiting.
    void HoldCatchUp(int64_t untilNs) { m_catchUpHeldUntilNs = untilNs; }
    // Desired steady-state waiting queue depth (0 or 1 for VR) so HandOver/Latch never drop
    // down below what the caller intentionally keeps waiting.
    void SetTargetQueue(int wanted) { m_targetQueue.store(std::clamp(wanted, 0, 2), std::memory_order_relaxed); }
    // Immediately releases the oldest waiting decoded pictures down to `keep`.
    void DropExcess(size_t keep);

   private:
    bool Configure(const std::vector<uint8_t>& keyframe);
    void InputLoop();
    void OutputLoop();
    static const char* CodecName(rc::VideoCodec c);

    rc::VideoCodec m_codec = rc::VideoCodec::HEVC;
    int m_width = 0, m_height = 0;
    float m_fps = 90;
    bool m_vrStream = false;
#ifdef __ANDROID__
    void ReleaseImage(AImage* image, EGLImageKHR egl);
    bool StartCodec(const std::vector<uint8_t>& keyframe, int32_t operatingRate);
    AMediaCodec* m_codecHandle = nullptr;
    AImageReader* m_reader = nullptr;
    ANativeWindow* m_window = nullptr;
#else
    // V4L2: OUTPUT buffers carry the bitstream in, CAPTURE buffers the pictures out. Each picture
    // buffer is exported as a dmabuf and imported into EGL once (per-frame imports crash the
    // Frame's kernel), then handed between driver, ready and shown.
    struct Plane {
        void* data = nullptr;
        size_t length = 0;
    };
    struct Picture {
        int fd = -1;  // dmabuf
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        uint32_t frameIndex = 0;
    };
    bool SetUpCapture();
    void QueuePicture(int index);
    int m_device = -1;
    std::vector<Plane> m_bitstream;  // OUTPUT buffers, mmap'd
    std::vector<bool> m_bitstreamFree;
    std::vector<Picture> m_pictures;  // CAPTURE buffers
    uint32_t m_captureFormat = 0, m_captureWidth = 0, m_captureHeight = 0, m_captureStride = 0;
    uint32_t m_captureUvOffset = 0;
    std::atomic<bool> m_captureReady{false};
    std::mutex m_pictureMutex;
    std::deque<int> m_ready;  // decoded, not latched yet (newest last)
    int m_shown = -1;         // bound to the texture now
    int m_retiredPicture = -1;  // shown the frame before: the GPU may still read it
#endif
    std::atomic<bool> m_configured{false};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_needKeyframe{false};
    std::atomic<uint32_t> m_decoded{0};
    std::atomic<uint32_t> m_skipped{0};
    std::atomic<int64_t> m_catchUpHeldUntilNs{0};
    std::atomic<int> m_targetQueue{0};
    void Warn(const char* what);  // at most every 5 s per reason

    struct Pending {
        uint32_t frameIndex;
        bool keyframe;
        std::vector<uint8_t> data;
        int64_t receivedNs;
    };
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Pending> m_queue;
    std::map<int64_t, DecodedFrameInfo> m_infos;  // by pts (us) == frameIndex
    std::thread m_inputThread;
    std::thread m_outputThread;
    bool m_hadKeyframe = false;     // the decoder has been started from a keyframe
    int64_t m_startupUntilNs = 0;   // brief input queue allowance for VR codec startup
    bool m_seenKeyframe = false;    // the chain since then is unbroken
    uint32_t m_lastFrameIndex = 0;  // last frame accepted into the chain
    std::atomic<uint32_t> m_lastQueued{0};  // last frame actually given to MediaCodec

    // GL side
    GLuint m_texture = 0;
    float m_crop[4] = {0, 0, 1, 1};
#ifdef __ANDROID__
    AImage* m_image = nullptr;
    // Owned by this image (destroyed with it); EGL_NO_IMAGE_KHR when the cache below owns it.
    EGLImageKHR m_eglImage = EGL_NO_IMAGE_KHR;
    std::deque<std::pair<AImage*, EGLImageKHR>> m_retired;
    // One EGLImage per decoder output buffer, made once and reused while the image reader cycles
    // through its buffers (as SurfaceTexture does), instead of one made and destroyed per frame.
    // Each entry holds a reference on its buffer, so the pointer can't be reused for another one.
    struct CachedImage {
        AHardwareBuffer* buffer = nullptr;  // acquired
        uint64_t id = 0;                    // AHardwareBuffer_getId
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        uint64_t lastUse = 0;  // m_latchSerial when last shown
    };
    std::vector<CachedImage> m_eglCache;
    uint64_t m_latchSerial = 0;
    // The EGLImage to show `hb` with; `cached`: owned by m_eglCache rather than the caller.
    EGLImageKHR ImageFor(AHardwareBuffer* hb, bool& cached);
    void DropCachedImage(size_t i);
    void ClearImageCache();
    // Decoded pictures still in the decoder, oldest first (see HandOver).
    void HandOver();
    std::mutex m_heldMutex;
    std::deque<size_t> m_held;
    int64_t m_behindSinceNs = 0;    // a newer picture was waiting at every display since
    VrQueueCatchUpWindow m_vrCatchUp;
    int64_t m_inReaderSinceNs = 0;  // handed to the reader, not taken yet
    int64_t m_ptsStepUs = 1;        // synthetic presentationTimeUs step so MediaCodec sees realistic timestamps
#endif

    std::mutex m_statsMutex;
    double m_decodeMsSum = 0, m_decodeMsMax = 0;
    int m_decodeCount = 0;
    std::map<int64_t, int64_t> m_inputTimes;  // pts -> queued time
};

}  // namespace rv
