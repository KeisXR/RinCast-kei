#include "rc/video_transport.h"

#include <algorithm>
#include <cstring>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64))
#include <intrin.h>
#endif

#include "rc/platform.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace rc {

namespace {
inline bool FrameNewer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }

// dst[i] ^= src[i], a machine word at a time (memcpy keeps it alignment-safe; compilers vectorize it).
inline void XorInto(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t a, b;
        std::memcpy(&a, dst + i, 8);
        std::memcpy(&b, src + i, 8);
        a ^= b;
        std::memcpy(dst + i, &a, 8);
    }
    for (; i < n; i++) dst[i] ^= src[i];
}

inline void CpuRelax() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
    __yield();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield");
#endif
}

#ifdef _WIN32
bool WaitHighResNs(int64_t waitNs) {
    if (waitNs <= 0) return false;
    struct WaitTimer {
        HANDLE handle = nullptr;
        bool highResolution = false;
        WaitTimer() {
            handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            highResolution = handle != nullptr;
        }
        ~WaitTimer() {
            if (handle) CloseHandle(handle);
        }
    };
    static thread_local WaitTimer timer;
    if (!timer.handle || !timer.highResolution) return false;
    LARGE_INTEGER due;
    due.QuadPart = -std::max<int64_t>(1, waitNs / 100);
    if (!SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) return false;
    WaitForSingleObject(timer.handle, DWORD(waitNs / 1'000'000 + 50));
    return true;
}
#endif

// Holds a datagram until at most burstNs ahead of its paced time `due`.
void PaceUntil(int64_t due, int64_t burstNs) {
    const int64_t target = due - burstNs;
    if (burstNs >= 1'000'000) {
        // Coarse (internet/desktop paths): loop until within burstNs of `due`.
        for (;;) {
            const int64_t ahead = target - NowNs();
            if (ahead <= 0) return;
#ifdef _WIN32
            if (WaitHighResNs(ahead)) continue;
#endif
            SleepMs(1);
        }
    }
    // Fine (LAN micro-pacing, gaps of ~10 us): wait cleanly with a high-res timer while
    // far ahead, yield for tens of microseconds, and spin only for the final stretch.
    for (;;) {
        const int64_t ahead = target - NowNs();
        if (ahead <= 0) return;
#ifdef _WIN32
        if (ahead > 500'000 && WaitHighResNs(ahead - 350'000)) continue;
#else
        if (ahead > 2'000'000) {
            SleepMs(1);
            continue;
        }
#endif
        if (ahead > 50'000) {
            std::this_thread::yield();
        } else {
            CpuRelax();
        }
    }
}
}  // namespace

size_t VideoPacketizer::SendFrame(uint8_t streamId, VideoCodec codec, uint8_t frameFlags, uint32_t frameIndex,
                                  const void* metadata, uint16_t metadataSize, const uint8_t* bitstream,
                                  size_t bitstreamSize) {
    // The frame payload is [uint16 metadataSize][metadata][bitstream]. Only the small head
    // is copied; datagrams point straight into the bitstream wherever they can.
    m_head.resize(2 + size_t(metadataSize));
    std::memcpy(m_head.data(), &metadataSize, 2);
    if (metadataSize) std::memcpy(m_head.data() + 2, metadata, metadataSize);
    const size_t headSize = m_head.size();

    const size_t fragPayload = m_connection->MaxPayload() - sizeof(VideoFragmentHeader);
    const size_t total = headSize + bitstreamSize;
    const size_t count = (total + fragPayload - 1) / fragPayload;
    if (count > 0xFFFF) {
        RC_LOGE("Video frame too large (%zu bytes)", total);
        return 0;
    }

    // Bytes [offset, offset + len) of the frame payload: in place if inside the bitstream,
    // else gathered into scratch (only fragments that overlap the head).
    uint8_t scratch[kMaxDatagram];
    auto bytesAt = [&](size_t offset, size_t len) -> const uint8_t* {
        if (offset >= headSize) return bitstream + (offset - headSize);
        const size_t fromHead = std::min(len, headSize - offset);
        std::memcpy(scratch, m_head.data() + offset, fromHead);
        if (len > fromHead) std::memcpy(scratch + fromHead, bitstream, len - fromHead);
        return scratch;
    };

    uint8_t group = 0;
    if (m_fecPercent > 0) group = uint8_t(std::clamp(100 / m_fecPercent, 2, 64));

    VideoFragmentHeader h{};
    h.streamId = streamId;
    h.codec = uint8_t(codec);
    h.frameFlags = frameFlags;
    h.fecGroupSize = group;
    h.frameIndex = frameIndex;
    h.fragmentCount = uint16_t(count);
    h.frameSize = uint32_t(total);

    if (group) m_parity.assign(fragPayload, 0);  // keeps its capacity: no allocation per frame
    size_t sent = 0;
    const size_t lastSize = total - (count - 1) * fragPayload;
    const int64_t paceStart = m_pacingKbps ? NowNs() : 0;
    const double nsPerByte = m_pacingKbps ? 8e6 / m_pacingKbps : 0;

    for (size_t i = 0; i < count; i++) {
        const size_t offset = i * fragPayload;
        const size_t len = std::min(fragPayload, total - offset);
        h.fragmentIndex = uint16_t(i);
        if (m_pacingKbps) PaceUntil(paceStart + int64_t(double(offset) * nsPerByte), m_pacingBurstNs);
        const uint8_t* data = bytesAt(offset, len);
        m_connection->Send2(PacketType::Video, &h, sizeof(h), data, len);
        sent++;
        if (group) {
            XorInto(m_parity.data(), data, len);
            const bool groupEnd = ((i + 1) % group == 0) || (i + 1 == count);
            if (groupEnd) {
                VideoParityHeader ph{};
                ph.streamId = streamId;
                ph.fecGroupSize = group;
                ph.groupIndex = uint16_t(i / group);
                ph.frameIndex = frameIndex;
                ph.fragmentCount = uint16_t(count);
                ph.lastFragmentSize = uint16_t(lastSize);
                ph.frameSize = uint32_t(total);
                // Only send parity when the group has more than one member.
                const size_t groupMembers = i - size_t(ph.groupIndex) * group + 1;
                if (groupMembers > 1) {
                    m_connection->Send2(PacketType::VideoParity, &ph, sizeof(ph), m_parity.data(), fragPayload);
                    sent++;
                }
                std::fill(m_parity.begin(), m_parity.end(), uint8_t(0));
            }
        }
    }
    return sent;
}

void VideoReassembler::Reset() {
    std::lock_guard lock(m_mutex);
    m_pending.clear();
    m_completed.clear();
    m_hasComplete = false;
    m_hasCounted = false;
    m_lastComplete = 0;
    m_countedFrame = 0;
}

ReassemblyStats VideoReassembler::TakeStats() {
    std::lock_guard lock(m_mutex);
    ReassemblyStats s = m_stats;
    m_stats = {};
    return s;
}

VideoReassembler::Assembly* VideoReassembler::Find(uint32_t frameIndex, uint8_t streamId, uint16_t fragmentCount,
                                                   uint8_t fecGroupSize, uint32_t frameSize) {
    // Every fragment carries at least one byte and at most a datagram.
    if (fragmentCount == 0 || frameSize < fragmentCount || frameSize > size_t(fragmentCount) * kMaxDatagram)
        return nullptr;
    if (m_completed.count(frameIndex)) return nullptr;
    if (m_pending.find(frameIndex) == m_pending.end() && m_pending.size() >= 32) return nullptr;
    auto [it, inserted] = m_pending.try_emplace(frameIndex);
    Assembly& a = it->second;
    if (inserted) {
        a.streamId = streamId;
        a.fragmentCount = fragmentCount;
        a.fecGroupSize = fecGroupSize;
        a.groupCount = fecGroupSize ? uint16_t((size_t(fragmentCount) + fecGroupSize - 1) / fecGroupSize) : 0;
        a.frameSize = frameSize;
        a.buffer.resize(frameSize);
        a.present.assign(fragmentCount, 0);
        a.firstNs = NowNs();
    } else if (a.fragmentCount != fragmentCount || a.frameSize != frameSize || a.fecGroupSize != fecGroupSize) {
        return nullptr;  // contradicts what earlier datagrams of this frame said
    }
    return &a;
}

bool VideoReassembler::SetFragmentPayload(Assembly& a, size_t payload) {
    if (a.fragmentPayload) return a.fragmentPayload == payload;
    if (payload == 0 || payload > kMaxDatagram) return false;
    // The last fragment holds 1..payload bytes: anything else would place data outside the frame.
    const size_t full = (size_t(a.fragmentCount) - 1) * payload;
    if (full >= a.frameSize || a.frameSize - full > payload) return false;
    a.fragmentPayload = payload;
    return true;
}

void VideoReassembler::HandleFragment(const uint8_t* payload, size_t size) {
    if (size < sizeof(VideoFragmentHeader)) return;
    VideoFragmentHeader h;
    std::memcpy(&h, payload, sizeof(h));
    const uint8_t* data = payload + sizeof(h);
    const size_t len = size - sizeof(h);
    if (h.fragmentCount == 0 || h.fragmentIndex >= h.fragmentCount) return;

    std::unique_lock lock(m_mutex);
    if (m_hasComplete && !FrameNewer(h.frameIndex, m_lastComplete)) return;  // stale
    if (m_completed.count(h.frameIndex)) return;
    m_stats.fragmentsReceived++;
    m_stats.bytesReceived += size;

    Assembly* ap = Find(h.frameIndex, h.streamId, h.fragmentCount, h.fecGroupSize, h.frameSize);
    if (!ap) return;
    Assembly& a = *ap;
    // Not only for a new assembly: a parity packet may have created it (reordering).
    a.codec = VideoCodec(h.codec);
    a.flags = h.frameFlags;
    if (a.present[h.fragmentIndex]) return;
    // Where a fragment goes depends on the full fragment size. Any non-last fragment is
    // one; the last one, even when it arrives first, gives it away too: everything
    // before it is (fragmentCount - 1) full fragments.
    if (h.fragmentIndex + 1 < h.fragmentCount) {
        if (!SetFragmentPayload(a, len)) return;
    } else if (h.fragmentCount > 1 && !a.fragmentPayload) {
        const size_t before = len < a.frameSize ? a.frameSize - len : 0;
        if (before == 0 || before % (size_t(h.fragmentCount) - 1) != 0) return;
        if (!SetFragmentPayload(a, before / (size_t(h.fragmentCount) - 1))) return;
    }
    if (len != a.FragmentSize(h.fragmentIndex)) return;
    std::memcpy(a.buffer.data() + a.FragmentOffset(h.fragmentIndex), data, len);
    a.present[h.fragmentIndex] = 1;
    a.received++;
    if (a.fecGroupSize) TryRecover(a, uint16_t(h.fragmentIndex / a.fecGroupSize));
    TryComplete(h.frameIndex);
    if (!m_completed.empty()) FlushReady(lock, NowNs());
}

void VideoReassembler::HandleParity(const uint8_t* payload, size_t size) {
    if (size < sizeof(VideoParityHeader)) return;
    VideoParityHeader h;
    std::memcpy(&h, payload, sizeof(h));
    const uint8_t* data = payload + sizeof(h);
    const size_t len = size - sizeof(h);
    if (h.fecGroupSize == 0 || h.fragmentCount < 2) return;  // never sent for these
    std::unique_lock lock(m_mutex);
    if (m_hasComplete && !FrameNewer(h.frameIndex, m_lastComplete)) return;
    if (m_completed.count(h.frameIndex)) return;
    Assembly* ap = Find(h.frameIndex, h.streamId, h.fragmentCount, h.fecGroupSize, h.frameSize);
    if (!ap) return;
    Assembly& a = *ap;
    // Parity is always one full fragment long.
    if (h.groupIndex >= a.groupCount || !SetFragmentPayload(a, len)) return;
    if (a.FragmentSize(size_t(a.fragmentCount) - 1) != h.lastFragmentSize) return;
    if (a.parity.empty()) {
        a.parity.resize(size_t(a.groupCount) * a.fragmentPayload);
        a.parityPresent.assign(a.groupCount, 0);
    }
    if (a.parityPresent[h.groupIndex]) return;
    std::memcpy(a.parity.data() + size_t(h.groupIndex) * a.fragmentPayload, data, len);
    a.parityPresent[h.groupIndex] = 1;
    TryRecover(a, h.groupIndex);
    TryComplete(h.frameIndex);
    if (!m_completed.empty()) FlushReady(lock, NowNs());
}

void VideoReassembler::TryRecover(Assembly& a, uint16_t group) {
    if (!a.fecGroupSize || group >= a.groupCount || a.parityPresent.empty() || !a.parityPresent[group]) return;
    const size_t first = size_t(group) * a.fecGroupSize;
    const size_t last = std::min<size_t>(first + a.fecGroupSize, a.fragmentCount);
    int missing = -1;
    for (size_t i = first; i < last; i++) {
        if (!a.present[i]) {
            if (missing >= 0) return;  // more than one missing: can't recover
            missing = int(i);
        }
    }
    if (missing < 0) return;
    // parity = XOR of the group's fragments, each zero-padded to a full fragment. The
    // missing one is parity XOR the others; only its own length matters (a short last
    // fragment's padding is zeros, which XOR leaves alone).
    const size_t missLen = a.FragmentSize(size_t(missing));
    uint8_t* dst = a.buffer.data() + a.FragmentOffset(size_t(missing));
    std::memcpy(dst, a.parity.data() + size_t(group) * a.fragmentPayload, missLen);
    for (size_t i = first; i < last; i++) {
        if (int(i) == missing) continue;
        XorInto(dst, a.buffer.data() + a.FragmentOffset(i), std::min(a.FragmentSize(i), missLen));
    }
    a.present[size_t(missing)] = 1;
    a.received++;
    m_stats.fragmentsRecovered++;
}

void VideoReassembler::TryComplete(uint32_t frameIndex) {
    auto it = m_pending.find(frameIndex);
    if (it == m_pending.end()) return;
    auto& a = it->second;
    if (a.received != a.fragmentCount || a.fragmentCount == 0) return;
    // Codec/flags are only known from data fragments; a frame fully rebuilt from parity
    // alone (single fragment groups never have parity) can't happen, so this is safe.

    std::vector<uint8_t> frame = std::move(a.buffer);
    if (frame.size() < 2) {
        m_pending.erase(it);
        return;
    }
    uint16_t metaSize;
    std::memcpy(&metaSize, frame.data(), 2);
    if (2u + metaSize > frame.size()) {
        m_pending.erase(it);
        return;
    }

    ReceivedFrame out;
    out.streamId = a.streamId;
    out.codec = a.codec;
    out.flags = a.flags;
    out.frameIndex = frameIndex;
    out.metadata.assign(frame.begin() + 2, frame.begin() + 2 + metaSize);
    // The bitstream is the rest of the buffer: shift it down in place and hand the buffer
    // over (no second frame-sized allocation and copy).
    frame.erase(frame.begin(), frame.begin() + 2 + metaSize);
    out.bitstream = std::move(frame);
    out.firstFragmentNs = a.firstNs;
    out.completeNs = NowNs();
    m_stats.spreadMsSum += NsToMs(out.completeNs - out.firstFragmentNs);
    m_pending.erase(it);

    m_completed[frameIndex] = std::move(out);
}

bool VideoReassembler::HasFreshOlderPending(uint32_t frameIndex, int64_t nowNs) const {
    for (const auto& [pendingIdx, asmEntry] : m_pending) {
        if (FrameNewer(frameIndex, pendingIdx) && nowNs - asmEntry.firstNs <= kReorderGraceNs) return true;
    }
    return false;
}

void VideoReassembler::FlushReady(std::unique_lock<std::mutex>& lock, int64_t nowNs) {
    std::vector<ReceivedFrame> ready;
    while (!m_completed.empty()) {
        auto oldestIt = m_completed.begin();
        for (auto it = std::next(oldestIt); it != m_completed.end(); ++it) {
            if (FrameNewer(oldestIt->first, it->first)) oldestIt = it;
        }
        const uint32_t frameIndex = oldestIt->first;
        const bool resetChain = (oldestIt->second.flags & (kVideoKeyframe | kVideoRecovery)) != 0;
        const bool inOrder = m_hasComplete && frameIndex == m_lastComplete + 1;
        const bool force = m_completed.size() > kMaxCompletedHold;
        if (!resetChain && !inOrder && !force && HasFreshOlderPending(frameIndex, nowNs)) break;

        // Drop any older incomplete frames now that we are advancing past them; missing
        // fragments are recorded here, while frame-loss count is computed monotonically below
        // via m_countedFrame so partial frames are never double-counted with Expire().
        for (auto p = m_pending.begin(); p != m_pending.end();) {
            if (!FrameNewer(p->first, frameIndex)) {
                if (FrameNewer(frameIndex, p->first)) {
                    m_stats.fragmentsLost += p->second.fragmentCount - p->second.received;
                    m_lostSinceExpire = true;
                }
                p = m_pending.erase(p);
            } else {
                ++p;
            }
        }
        if (m_hasCounted) {
            if (FrameNewer(frameIndex, m_countedFrame + 1)) {
                m_stats.framesLost += frameIndex - m_countedFrame - 1;
                m_lostSinceExpire = true;
            }
            if (FrameNewer(frameIndex, m_countedFrame)) m_countedFrame = frameIndex;
        } else {
            m_countedFrame = frameIndex;
            m_hasCounted = true;
        }
        // The decoder can ask immediately on a gap. If the answer arrived
        // before periodic feedback, don't ask again for the same loss.
        if (resetChain) m_lostSinceExpire = false;
        m_lastComplete = frameIndex;
        m_hasComplete = true;
        m_stats.framesComplete++;
        oldestIt->second.completeNs = nowNs;
        ready.push_back(std::move(oldestIt->second));
        m_completed.erase(oldestIt);
    }
    if (ready.empty()) return;
    auto handler = m_handler;
    lock.unlock();
    for (auto& f : ready) handler(std::move(f));
    lock.lock();
}

bool VideoReassembler::Expire(int64_t nowNs, int64_t timeoutNs) {
    std::unique_lock lock(m_mutex);
    if (!m_completed.empty()) FlushReady(lock, nowNs);
    std::vector<uint32_t> expired;
    for (auto p = m_pending.begin(); p != m_pending.end();) {
        if (nowNs - p->second.firstNs > timeoutNs) {
            expired.push_back(p->first);
            m_stats.fragmentsLost += p->second.fragmentCount - p->second.received;
            m_lostSinceExpire = true;
            p = m_pending.erase(p);
        } else {
            ++p;
        }
    }
    std::sort(expired.begin(), expired.end(), [](uint32_t a, uint32_t b) { return FrameNewer(b, a); });
    for (uint32_t frameIndex : expired) {
        if (!m_hasCounted) {
            m_stats.framesLost++;
            m_countedFrame = frameIndex;
            m_hasCounted = true;
        } else if (FrameNewer(frameIndex, m_countedFrame)) {
            m_stats.framesLost += frameIndex - m_countedFrame;
            m_countedFrame = frameIndex;
        }
    }
    const bool lost = m_lostSinceExpire;
    m_lostSinceExpire = false;
    return lost;
}

}  // namespace rc
