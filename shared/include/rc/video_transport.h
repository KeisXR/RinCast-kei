// Splits encoded video frames into datagrams (with optional XOR parity FEC)
// and reassembles them on the other side.
//
// A "frame payload" is [uint16 metadataSize][metadata bytes][bitstream]. The
// metadata is VrFrameMetadata for the VR stream and DesktopFrameMetadata for
// monitor streams.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "rc/connection.h"
#include "rc/protocol.h"

namespace rc {

class VideoPacketizer {
   public:
    explicit VideoPacketizer(Connection* connection) : m_connection(connection) {}

    // fecPercent: 0 disables FEC; otherwise one parity packet per
    // round(100 / fecPercent) data fragments (clamped to [2, 64]).
    void SetFecPercent(int fecPercent) { m_fecPercent = fecPercent; }
    // Spreads each frame's datagrams at this rate instead of sending them in one burst,
    // which shallow internet queues drop. Blocks the caller. 0 = no pacing (LAN).
    // maxBurstNs: how far ahead of its paced time a datagram may leave. The default
    // (1.5 ms) suits internet paths and waits with coarse ~1 ms sleeps; a sub-ms value
    // (LAN micro-pacing) waits precisely, spinning for the last stretch.
    void SetPacingKbps(uint32_t kbps, int64_t maxBurstNs = kDefaultPacingBurstNs) {
        m_pacingKbps = kbps;
        m_pacingBurstNs = maxBurstNs < 0 ? 0 : maxBurstNs;
    }
    static constexpr int64_t kDefaultPacingBurstNs = 1'500'000;

    // Sends one frame. Returns number of datagrams sent.
    size_t SendFrame(uint8_t streamId, VideoCodec codec, uint8_t frameFlags, uint32_t frameIndex,
                     const void* metadata, uint16_t metadataSize, const uint8_t* bitstream, size_t bitstreamSize);

   private:
    Connection* m_connection;
    int m_fecPercent = 5;
    uint32_t m_pacingKbps = 0;
    int64_t m_pacingBurstNs = kDefaultPacingBurstNs;
    std::vector<uint8_t> m_head;    // [uint16 metadataSize][metadata], reused across frames
    std::vector<uint8_t> m_parity;  // XOR of the current FEC group, reused across frames
};

struct ReceivedFrame {
    uint8_t streamId;
    VideoCodec codec;
    uint8_t flags;
    uint32_t frameIndex;
    std::vector<uint8_t> metadata;
    std::vector<uint8_t> bitstream;
    int64_t firstFragmentNs;
    int64_t completeNs;
};

struct ReassemblyStats {
    uint32_t fragmentsReceived = 0;
    uint32_t fragmentsRecovered = 0;
    uint32_t fragmentsLost = 0;
    uint32_t framesComplete = 0;
    uint32_t framesLost = 0;
    uint64_t bytesReceived = 0;
    double spreadMsSum = 0;
};

class VideoReassembler {
   public:
    using FrameHandler = std::function<void(ReceivedFrame&& frame)>;

    explicit VideoReassembler(FrameHandler handler) : m_handler(std::move(handler)) {}

    void HandleFragment(const uint8_t* payload, size_t size);
    void HandleParity(const uint8_t* payload, size_t size);

    // Drops frames that have been pending for too long. Returns true if a frame
    // was lost since the last call (=> caller should request a keyframe).
    bool Expire(int64_t nowNs, int64_t timeoutNs);

    // Returns and resets the accumulated statistics.
    ReassemblyStats TakeStats();
    uint32_t LastCompleteFrame() const { return m_lastComplete; }
    void Reset();

   private:
    struct Assembly {
        uint8_t streamId = 0;
        VideoCodec codec = VideoCodec::HEVC;
        uint8_t flags = 0;
        uint16_t fragmentCount = 0;
        uint8_t fecGroupSize = 0;
        uint16_t groupCount = 0;     // FEC groups (0 without FEC)
        uint32_t frameSize = 0;
        // Bytes per full fragment, 0 until known: any non-last fragment, a parity packet
        // or the last fragment (frameSize - lastSize is a multiple of it) reveals it.
        size_t fragmentPayload = 0;
        // The whole frame payload, fragment i at i * fragmentPayload. Allocated once (one
        // allocation per frame instead of one per datagram) and moved out on completion.
        std::vector<uint8_t> buffer;
        std::vector<uint8_t> present;        // per fragment: 1 = in buffer
        std::vector<uint8_t> parity;         // groupCount * fragmentPayload, allocated on first parity
        std::vector<uint8_t> parityPresent;  // per group
        uint16_t received = 0;
        int64_t firstNs = 0;

        size_t FragmentOffset(size_t i) const { return i * fragmentPayload; }
        size_t FragmentSize(size_t i) const {
            return i + 1 < fragmentCount ? fragmentPayload : frameSize - (size_t(fragmentCount) - 1) * fragmentPayload;
        }
    };

    static constexpr int64_t kReorderGraceNs = 12'000'000;
    static constexpr size_t kMaxCompletedHold = 2;

    // Creates the assembly on first sight; nullptr if the header contradicts it (or is absurd).
    Assembly* Find(uint32_t frameIndex, uint8_t streamId, uint16_t fragmentCount, uint8_t fecGroupSize,
                   uint32_t frameSize);
    static bool SetFragmentPayload(Assembly& a, size_t payload);
    void TryRecover(Assembly& a, uint16_t group);
    void TryComplete(uint32_t frameIndex);
    void FlushReady(std::unique_lock<std::mutex>& lock, int64_t nowNs);
    bool HasFreshOlderPending(uint32_t frameIndex, int64_t nowNs) const;

    FrameHandler m_handler;
    std::map<uint32_t, Assembly> m_pending;
    std::map<uint32_t, ReceivedFrame> m_completed;
    uint32_t m_lastComplete = 0;
    uint32_t m_countedFrame = 0;
    bool m_hasComplete = false;
    bool m_hasCounted = false;
    bool m_lostSinceExpire = false;
    ReassemblyStats m_stats;
    std::mutex m_mutex;
};

}  // namespace rc
