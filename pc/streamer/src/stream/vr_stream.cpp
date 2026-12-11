#include "vr_stream.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "motion_estimator.h"
#include "rc/motion_field.h"

#include <avrt.h>

#include "../vr/vr_bridge_host.h"
#include "rc/platform.h"

namespace rcs {

namespace {

// Rotates a direction seen from `now` into what it was seen as from `before`.
void HeadTurn(const rcvr::BridgePose& before, const rcvr::BridgePose& now, float m[9]) {
    const float* a = before.orientation;  // x, y, z, w; conjugated below
    const float* b = now.orientation;
    const float ax = -a[0], ay = -a[1], az = -a[2], aw = a[3];
    const float x = aw * b[0] + ax * b[3] + ay * b[2] - az * b[1];
    const float y = aw * b[1] - ax * b[2] + ay * b[3] + az * b[0];
    const float z = aw * b[2] + ax * b[1] - ay * b[0] + az * b[3];
    const float w = aw * b[3] - ax * b[0] - ay * b[1] - az * b[2];
    m[0] = 1 - 2 * (y * y + z * z);
    m[1] = 2 * (x * y - z * w);
    m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);
    m[4] = 1 - 2 * (x * x + z * z);
    m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);
    m[7] = 2 * (y * z + x * w);
    m[8] = 1 - 2 * (x * x + y * y);
}

void AppendMotion(const MotionEstimator& motion, const std::vector<float>& field, uint64_t previousTimestampNs,
                  std::vector<int8_t>& grid, std::vector<uint8_t>& out) {
    grid.resize(field.size());
    for (size_t i = 0; i < field.size(); i++)
        grid[i] = int8_t(std::clamp<long>(std::lround(field[i] / rc::kMotionUnitPixels), -127, 127));
    rc::MotionHeader h{};
    h.gridWidth = uint16_t(motion.GridWidth());
    h.gridHeight = uint16_t(motion.GridHeight());
    h.blockSize = uint16_t(MotionEstimator::kBlockSize);
    h.previousTimestampNs = previousTimestampNs;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&h);
    out.insert(out.end(), bytes, bytes + sizeof(h));
    rc::EncodeMotionRuns(grid.data(), field.size() / 2, out);
}

// For what can go wrong on every frame: each reason at most once every 5 seconds, with how
// often it happened since it was last logged.
void WarnEvery5s(const char* reason) {
    static std::mutex mutex;
    static std::map<const char*, std::pair<int64_t, uint32_t>> seen;  // last logged, count since
    std::lock_guard lock(mutex);
    auto& [last, count] = seen[reason];
    count++;
    const int64_t now = rc::NowNs();
    if (last && now - last < 5'000'000'000LL) return;
    RC_LOGW("%s (%u times)", reason, count);
    last = now;
    count = 0;
}

// Raises process CPU priority (HIGH) and WDDM GPU scheduling priority while VR streaming is
// active, restoring previous levels on exit so desktop/idle behaviour is unchanged.
class ScopedVrPriority {
   public:
    ScopedVrPriority() {
        m_prevCpu = GetPriorityClass(GetCurrentProcess());
        const BOOL cpuOk = SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

        using GetGpuPrioFn = LONG(WINAPI*)(HANDLE, UINT*);
        using SetGpuPrioFn = LONG(WINAPI*)(HANDLE, UINT);
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
            auto getFn = reinterpret_cast<GetGpuPrioFn>(GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"));
            m_setGpuFn = reinterpret_cast<SetGpuPrioFn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
            if (getFn) getFn(GetCurrentProcess(), &m_prevGpu);
            if (m_setGpuFn) {
                // D3DKMT_SCHEDULINGPRIORITYCLASS: 2=NORMAL, 3=ABOVE_NORMAL, 4=HIGH
                UINT target = 4;
                m_gpuStatus = m_setGpuFn(GetCurrentProcess(), target);
                if (m_gpuStatus < 0) {
                    target = 3;
                    m_gpuStatus = m_setGpuFn(GetCurrentProcess(), target);
                }
                if (m_gpuStatus >= 0) {
                    m_appliedGpu = target;
                    m_gpuChanged = (target != m_prevGpu);
                }
            }
        }
        RC_LOGI("VR: active priority cpu=%s (was 0x%lx), wddmGpu=%u (was %u, status 0x%08lx)",
                cpuOk ? "HIGH" : "unchanged", static_cast<unsigned long>(m_prevCpu), m_appliedGpu, m_prevGpu,
                static_cast<unsigned long>(m_gpuStatus));
    }

    ~ScopedVrPriority() {
        if (m_gpuChanged && m_setGpuFn) m_setGpuFn(GetCurrentProcess(), m_prevGpu);
        if (m_prevCpu) SetPriorityClass(GetCurrentProcess(), m_prevCpu);
    }

   private:
    DWORD m_prevCpu = 0;
    UINT m_prevGpu = 2;
    UINT m_appliedGpu = 2;
    LONG m_gpuStatus = -1;
    bool m_gpuChanged = false;
    LONG(WINAPI* m_setGpuFn)(HANDLE, UINT) = nullptr;
};

}  // namespace

// The full-density square follows the eyes, but only moves once they look clearly elsewhere:
// while it stays put, the encoder can keep referring to the frames before. Without a recent
// gaze, it sits where each eye's lens is sharpest.
void VrStream::PlaceFovea(const float fovTan[2][4], float start[2][2]) {
    rc::GazePayload g;
    int64_t at;
    {
        std::lock_guard lock(m_gazeMutex);
        g = m_gaze;
        at = m_gazeNs;
    }
    const bool fresh = at && rc::NowNs() - at < 250'000'000LL;
    const float F = m_config.foveaSize;
    for (int eye = 0; eye < 2; eye++) {
        const float* t = fovTan[eye];  // left, right, up, down
        // The eye's own gaze, or the other one's while it blinks.
        const int from = (g.flags & (1 << eye)) ? eye : (g.flags & (1 << (1 - eye))) ? 1 - eye : -1;
        float u = t[0] / (t[0] + t[1]), v = t[2] / (t[2] + t[3]);  // straight ahead
        if (fresh && from >= 0 && g.gaze[from][2] < -0.2f) {
            const float* d = g.gaze[from];
            u = (d[0] / -d[2] + t[0]) / (t[0] + t[1]);
            v = (t[2] - d[1] / -d[2]) / (t[2] + t[3]);
        }
        const float x = std::clamp(u - F / 2, 0.f, 1.f - F), y = std::clamp(v - F / 2, 0.f, 1.f - F);
        float* s = m_foveaStart[eye];
        if (!m_foveaPlaced || std::fabs(x - s[0]) > 0.04f || std::fabs(y - s[1]) > 0.04f) {
            s[0] = x;
            s[1] = y;
        }
        start[eye][0] = s[0];
        start[eye][1] = s[1];
    }
    m_foveaPlaced = true;
}

VrStream::VrStream(rc::Connection* connection, VrBridgeHost* bridge, const VrStreamConfig& config,
                   StateHandler onState)
    : m_connection(connection),
      m_bridge(bridge),
      m_config(config),
      m_sender(connection, rc::kVrStreamId, config.codec, config.bitrateKbps, config.fecPercent, config.adaptive),
      m_onState(std::move(onState)),
      m_activeMaxKbps(config.bitrateKbps) {
    if (config.startBitrateKbps) m_sender.StartAt(config.startBitrateKbps);
}

VrStream::~VrStream() { Stop(); }


bool VrStream::Start() {
    if (m_bridge) m_bridge->ResetPhase();
    m_running = true;
    m_sendThread = std::thread([this] { RunSender(); });
    m_encodeThread = std::thread([this] { RunEncoder(); });
    m_thread = std::thread([this] { Run(); });
    return true;
}

void VrStream::Stop() {
    m_running = false;
    // Under the locks: a thread between checking m_running and waiting would miss the wake-up.
    { std::lock_guard lock(m_jobMutex); }
    { std::lock_guard lock(m_sendMutex); }
    m_jobReady.notify_all();
    m_jobTaken.notify_all();
    m_sendCv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    if (m_encodeThread.joinable()) m_encodeThread.join();
    if (m_sendThread.joinable()) m_sendThread.join();
#ifdef _WIN32
    m_convFence.Reset();
#endif
}

static const char* ProducerName(rcvr::ProducerKind k) {
    switch (k) {
        case rcvr::ProducerKind::SteamVR: return "steamvr";
        case rcvr::ProducerKind::OpenXR: return "openxr";
        default: return "";
    }
}

void VrStream::LogFrameFlow(int64_t now) {
    if (!m_flowSinceNs) m_flowSinceNs = now;
    if (now - m_flowSinceNs < 10'000'000'000LL) return;
    const double secs = double(now - m_flowSinceNs) / 1e9;
    m_flowSinceNs = now;
    const uint32_t given = m_flowGiven.exchange(0), bridge = m_flowReplacedBridge.exchange(0),
                   queue = m_flowReplacedQueue.exchange(0), encoded = m_flowEncoded.exchange(0);
    const int64_t convertNs = m_flowConvertNs.exchange(0), encodeNs = m_flowEncodeNs.exchange(0),
                  heldNs = m_flowHeldNs.exchange(0);
    const uint64_t convGpuNs = m_flowConvGpuNs.exchange(0);
    const int64_t convWaitNs = m_flowConvWaitNs.exchange(0);
    const uint32_t convGpuCount = m_flowConvGpuCount.exchange(0), convPending = m_flowConvPending.exchange(0),
                   bitrateChanges = m_flowBitrateChanges.exchange(0), keyframes = m_flowKeyframes.exchange(0);
    std::vector<float> samples;
    {
        std::lock_guard lock(m_flowStatsMutex);
        samples.swap(m_flowEncodeSamples);
    }
    if (!given && samples.empty()) return;
    const uint32_t converted = given - bridge;
    RC_LOGI("VR frames: %.0f/s from the game, %.0f/s encoded; %.0f/s replaced before conversion, %.0f/s while "
            "the encoder was busy; conversion %.1f ms, encoding %.1f ms, held for the encoder %.1f ms",
            given / secs, encoded / secs, bridge / secs, queue / secs,
            converted ? double(convertNs) / converted / 1e6 : 0.0, encoded ? double(encodeNs) / encoded / 1e6 : 0.0,
            converted ? double(heldNs) / converted / 1e6 : 0.0);
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        const size_t n = samples.size();
        const float p50 = samples[n / 2];
        const float p95 = samples[std::min(n - 1, (n * 95) / 100)];
        const float pMax = samples.back();
        const double convGpuMs = convGpuCount ? double(convGpuNs) / double(convGpuCount) / 1e6 : 0.0;
        const double convWaitMs = encoded ? double(convWaitNs) / double(encoded) / 1e6 : 0.0;
        const double pendingPct = encoded ? 100.0 * double(convPending) / double(encoded) : 0.0;
        RC_LOGI("VR timing detail: encode p50 %.1f / p95 %.1f / max %.1f ms (keys %u, bitrateChanges %u); conv GPU %.2f "
                "ms (%u measured), convPendingAtEncStart %.0f%% (wait %.2f ms)",
                p50, p95, pMax, keyframes, bitrateChanges, convGpuMs, convGpuCount, pendingPct, convWaitMs);
    }
}

void VrStream::WaitForEncoder() {
    const int64_t start = rc::NowNs();
    std::unique_lock lock(m_jobMutex);
    // Keep 1-deep backpressure: if the pre-converted job slot is already occupied, hold the game's
    // frame in the bridge rather than overwriting it. When m_job is empty, convert the next frame
    // immediately so colour conversion overlaps the encoder's current frame.
    if (m_job) m_jobTaken.wait_for(lock, std::chrono::milliseconds(100), [this] { return !m_running || !m_job; });
    m_flowHeldNs += rc::NowNs() - start;
}

void VrStream::Run() {
    ScopedCoInit com;
    ScopedVrPriority prioGuard;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);  // highest MMCSS class
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);

    ID3D11Device* device = m_bridge->Device();
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    ComPtr<ID3D11Device5> dev5;
    ComPtr<ID3D11DeviceContext4> ctx4;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dev5))) && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) {
        dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_convFence));
    }
    struct ConvTimerSlot {
        ComPtr<ID3D11Query> disjoint, start, end;
        bool pending = false;
    } convTimers[4];
    for (auto& ts : convTimers) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        device->CreateQuery(&qd, &ts.disjoint);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        device->CreateQuery(&qd, &ts.start);
        device->CreateQuery(&qd, &ts.end);
    }
    size_t convTimerIdx = 0;
    size_t nextConverter = 0;
    rcvr::Shared* shared = m_bridge->Shared();
    // The conversion queues behind the game's GPU work otherwise; with a busy GPU it waits most
    // of a frame. A relative priority, within this process's class: no privilege needed.
    {
        static std::once_flag logged;
        ComPtr<IDXGIDevice> dxgi;
        const HRESULT hr = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ? dxgi->SetGPUThreadPriority(7) : E_NOINTERFACE;
        std::call_once(logged, [hr] { RC_LOGI("VR: GPU priority for conversion %s", SUCCEEDED(hr) ? "raised" : "unchanged (refused)"); });
    }

    // Three YUV targets: one the encoder reads, one waiting for it, one being converted into.
    // Foveated, each converts straight from the game's frame to the squeezed YUV (ConvertFoveated).
    ColorConverter converters[3];
    const bool foveated = m_config.foveatedEyeWidth && m_config.foveatedEyeHeight;
    uint32_t srcWidth = 0, srcHeight = 0;  // the frame from the game
    uint32_t encWidth = 0, encHeight = 0;  // what's encoded: smaller when foveated
    bool convertersReady = false;
    constexpr double kHalfRateBelowBpp = 0.03, kFullRateAboveBpp = 0.05;
    bool halfRate = false, skipNext = false;
    m_sender.SetPacing(m_config.pace);
    uint64_t lastFrameIndex = 0;
    LONG lastProducerPid = 0;
    int64_t lastFrameNs = 0;
    int64_t lastBgEncodeNs = 0;
    bool streaming = false;
    bool wasInactive = false;
    rcvr::ProducerKind lastProducer = rcvr::ProducerKind::None;
    std::string lastApp;
    MotionEstimator motion;
    bool motionReady = false;
    std::map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> motionViews;
    rcvr::BridgePose motionPose{};
    uint64_t motionPreviousTimestamp = 0;
    std::vector<float> motionField;
    std::vector<int8_t> motionGrid;

    m_onState("waiting", "", "");
    bool firstFrameLogged = false;
    int64_t lastWaitReportNs = rc::NowNs();
    uint32_t lastTexGen = m_bridge->TextureGeneration();
    while (m_running) {
        WaitForSingleObject(m_bridge->FrameEvent(), 50);
        const VrStreamMode mode = m_mode.load(std::memory_order_relaxed);
        const bool active = mode == VrStreamMode::Active;
        const bool background = mode == VrStreamMode::Background;
        const int64_t now = rc::NowNs();
        // No picture: say every 10 s what the bridge looks like, so a log shows whether the
        // driver never sent a frame or frames arrive and get dropped here.
        if (!streaming && now - lastWaitReportNs > 10'000'000'000LL) {
            lastWaitReportNs = now;
            RC_LOGW("VR: no frame sent for 10 s. Producer %s (pid %ld), latest slot %lld, slots %ld/%ld/%ld, "
                    "heartbeat %.1f s ago, encoder %s",
                    ProducerName(m_bridge->ActiveProducer()), long(shared->producerPid), (long long)shared->latestReadySlot,
                    long(shared->slots[0].state), long(shared->slots[1].state), long(shared->slots[2].state),
                    shared->producerHeartbeatNs ? double(rcvr::QpcNowNs() - shared->producerHeartbeatNs) / 1e9 : -1.0,
                    convertersReady ? "ready" : "not created");
        }
        if (streaming && active) LogFrameFlow(now);

        const rcvr::ProducerKind producer = m_bridge->ActiveProducer();
        const LONG producerPid = shared->producerPid;
        if (producerPid != lastProducerPid) {
            // Each producer starts its frame counter at zero. A SteamVR restart
            // must not leave us discarding its frames as older than the previous run.
            lastProducerPid = producerPid;
            lastFrameIndex = 0;
            motion.Reset();
            m_sender.RequestKeyframe();
        }
        const std::string app = m_bridge->ApplicationName();
        const bool fresh = now - lastFrameNs < 1'000'000'000LL;
        if (streaming && !fresh) {
            streaming = false;
            m_streaming = false;
            lastWaitReportNs = now;
            m_onState("waiting", ProducerName(producer), app);
        }
        if (producer != lastProducer || app != lastApp) {
            lastProducer = producer;
            lastApp = app;
            m_onState(streaming ? "running" : "waiting", ProducerName(producer), app);
        }

        const LONG64 initialLatest = shared->latestReadySlot;
        if (initialLatest < 0) continue;
        const int initialSlot = int(initialLatest & 0xFF);
        if (initialSlot >= rcvr::kFrameSlots) continue;
        {
            const rcvr::FrameSlot& initialFs = shared->slots[initialSlot];
            if ((initialFs.frameIndex <= lastFrameIndex && lastFrameIndex != 0) || initialFs.state != rcvr::kSlotReady)
                continue;
        }
        // Not before the encoder has room in the 1-deep pre-converted slot; excess frames wait in the bridge.
        if (streaming && !m_paused) WaitForEncoder();

        const LONG64 latest = shared->latestReadySlot;
        if (latest < 0) continue;
        const int slot = int(latest & 0xFF);
        if (slot >= rcvr::kFrameSlots) continue;
        rcvr::FrameSlot& fs = shared->slots[slot];
        if (fs.frameIndex <= lastFrameIndex && lastFrameIndex != 0) continue;
        if (InterlockedCompareExchange(&fs.state, rcvr::kSlotReading, rcvr::kSlotReady) != rcvr::kSlotReady) continue;
        // Frames the game finished that were replaced before this one was taken.
        if (lastFrameIndex && active) {
            const uint64_t given = fs.frameIndex - lastFrameIndex;
            m_flowGiven += uint32_t(given);
            m_flowReplacedBridge += uint32_t(given - 1);
        }

        if (mode == VrStreamMode::Paused) {
            wasInactive = true;
            lastBgEncodeNs = 0;
            lastFrameIndex = fs.frameIndex;
            lastFrameNs = rc::NowNs();
            InterlockedExchange(&fs.state, rcvr::kSlotFree);
            motion.Reset();
            if (!streaming) {
                streaming = true;
                m_streaming = true;
                m_onState("running", ProducerName(producer), app);
            }
            continue;
        }
        VrBackgroundConfig bg{};
        if (background) {
            wasInactive = true;
            bg = BackgroundConfig();
            const int64_t intervalNs = int64_t(1e9 / double(bg.fps));
            if (lastBgEncodeNs && now - lastBgEncodeNs < intervalNs) {
                lastFrameIndex = fs.frameIndex;
                lastFrameNs = now;
                InterlockedExchange(&fs.state, rcvr::kSlotFree);
                motion.Reset();
                if (!streaming) {
                    streaming = true;
                    m_streaming = true;
                    m_onState("running", ProducerName(producer), app);
                }
                continue;
            }
            lastBgEncodeNs = now;
        } else if (wasInactive) {
            wasInactive = false;
            lastBgEncodeNs = 0;
            m_bridge->ResetPhase();
        }

        ComPtr<ID3D11Texture2D> texRef = m_bridge->SlotTexture(slot);
        ID3D11Texture2D* tex = texRef.Get();
        if (!tex) {
            WarnEvery5s("VR frame dropped: the frame's texture isn't available");
            InterlockedExchange(&fs.state, rcvr::kSlotFree);
            continue;
        }
        const uint32_t texGen = m_bridge->TextureGeneration();
        if (texGen != lastTexGen) {
            lastTexGen = texGen;
            motionViews.clear();
            for (auto& c : converters) c.ResetInputCache();
        }
        D3D11_TEXTURE2D_DESC desc;
        tex->GetDesc(&desc);
        if (!firstFrameLogged) {
            firstFrameLogged = true;
            RC_LOGI("VR: first frame from %s (%ux%u, format %u)", ProducerName(producer), desc.Width, desc.Height,
                    unsigned(desc.Format));
        }
        const uint32_t newSrcW = desc.Width & ~1u;
        const uint32_t newSrcH = desc.Height & ~1u;
        if (!convertersReady || srcWidth != newSrcW || srcHeight != newSrcH) {
            srcWidth = newSrcW;
            srcHeight = newSrcH;
            const uint32_t newEncW = foveated ? m_config.foveatedEyeWidth * 2 : srcWidth;
            const uint32_t newEncH = foveated ? m_config.foveatedEyeHeight : srcHeight;
            if (!convertersReady || encWidth != newEncW || encHeight != newEncH) {
                encWidth = newEncW;
                encHeight = newEncH;
                convertersReady = false;
                bool ok = true;
                for (auto& c : converters) ok = ok && c.Init(device, encWidth, encHeight, m_config.tenBit, true);
                if (!ok) {
                    WarnEvery5s("VR frame dropped: the colour converter didn't start");
                    InterlockedExchange(&fs.state, rcvr::kSlotFree);
                    continue;
                }
                convertersReady = true;
            }
            motionViews.clear();
            motionReady = m_config.motionField && motion.Init(device, srcWidth, srcHeight);
            if (m_config.motionField && !motionReady) RC_LOGW("Frame generation: the motion estimator didn't start");
        }
        // On a narrow path a clean image at half the frames beats a smeared one at all of
        // them: the headset keeps reprojecting the last frame to the current head pose.
        // Background mode already decimates to bg.fps and pre-blurs according to bit density.
        float rateScale = 1.f;
        float preBlurPx = 0.f;
        if (background) {
            halfRate = false;
            skipNext = false;
            rateScale = std::clamp(m_config.fps / std::max(5.f, bg.fps), 1.f, 8.f);
            const uint32_t target = m_sender.TargetBitrateKbps();
            const float blurAmt = rc::VrBackdropAutoBlur(double(target), encWidth, encHeight, double(bg.fps), bg.blurScale);
            preBlurPx = rc::VrBackdropPcPreBlurPx(blurAmt);
        } else {
            if (!m_config.adaptive) {
                halfRate = false;
            } else {
                const uint32_t target = m_sender.TargetBitrateKbps();
                const uint32_t maxKbps = m_sender.MaxBitrateKbps();
                const double denom = double(encWidth) * encHeight * m_config.fps;
                const double bitsPerPixel = denom > 0 ? target * 1000.0 / denom : 1.0;
                const double maxBpp = denom > 0 && maxKbps > 0 ? maxKbps * 1000.0 / denom : 1.0;
                const double exitBpp = std::min(kFullRateAboveBpp, maxBpp * 0.92);
                const double enterBpp = std::min(kHalfRateBelowBpp, exitBpp * 0.85);
                if (bitsPerPixel < enterBpp && target < maxKbps) halfRate = true;
                else if (bitsPerPixel > exitBpp || (maxKbps > 0 && target >= maxKbps * 95 / 100)) halfRate = false;
            }
            skipNext = halfRate && !skipNext;
            if (skipNext) {
                lastFrameIndex = fs.frameIndex;
                InterlockedExchange(&fs.state, rcvr::kSlotFree);
                continue;
            }
            rateScale = halfRate ? 2.f : 1.f;
        }
        ComPtr<IDXGIKeyedMutex> mutex;
        tex->QueryInterface(IID_PPV_ARGS(&mutex));
        if (mutex && !rcvr::AcquireKeyed(mutex.Get(), 100)) {
            WarnEvery5s("VR frame dropped: the driver kept the frame locked for over 100 ms");
            InterlockedExchange(&fs.state, rcvr::kSlotFree);
            continue;
        }

        // A target neither the encoder nor the frame waiting for it uses (round-robin).
        ColorConverter* converter = nullptr;
        {
            std::lock_guard lock(m_jobMutex);
            for (size_t i = 0; i < std::size(converters); i++) {
                const size_t idx = (nextConverter + i) % std::size(converters);
                if (converters[idx].Output() != m_encoding && (!m_job || converters[idx].Output() != m_job->yuv.Get())) {
                    converter = &converters[idx];
                    nextConverter = (idx + 1) % std::size(converters);
                    break;
                }
            }
        }
        // Harvest finished GPU conversion timestamps 3 frames later without flushing or stalling.
        {
            ConvTimerSlot& old = convTimers[(convTimerIdx + 1) & 3];
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dis{};
            UINT64 t0 = 0, t1 = 0;
            if (old.pending && old.disjoint &&
                ctx->GetData(old.disjoint.Get(), &dis, sizeof(dis), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                if (!dis.Disjoint && dis.Frequency > 0 &&
                    ctx->GetData(old.start.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    ctx->GetData(old.end.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    t1 >= t0) {
                    m_flowConvGpuNs += uint64_t((double(t1 - t0) * 1e9) / double(dis.Frequency));
                    m_flowConvGpuCount++;
                }
                old.pending = false;
            }
        }
        const int64_t convertStart = rc::NowNs();
        float foveaStart[2][2] = {};
        if (foveated) PlaceFovea(fs.fovTan, foveaStart);
        ConvTimerSlot& curTimer = convTimers[convTimerIdx];
        const bool timingConv = !curTimer.pending && curTimer.disjoint && curTimer.start && curTimer.end;
        if (timingConv) {
            ctx->Begin(curTimer.disjoint.Get());
            ctx->End(curTimer.start.Get());
        }
        // Foveated: squeezed and converted in one pass, no RGB copy of the squeezed frame between.
        const bool converted =
            converter && (foveated ? converter->ConvertFoveated(ctx.Get(), tex, srcWidth / 2, srcHeight, m_config.foveaSize,
                                                                foveaStart, preBlurPx)
                                   : converter->Convert(ctx.Get(), tex, preBlurPx));
        if (timingConv) {
            ctx->End(curTimer.end.Get());
            ctx->End(curTimer.disjoint.Get());
            curTimer.pending = true;
            convTimerIdx = (convTimerIdx + 1) & 3;
        }
        uint64_t convFenceVal = 0;
        if (converted && m_convFence && ctx4) {
            convFenceVal = m_convFenceSeq.fetch_add(1, std::memory_order_relaxed) + 1;
            ctx4->Signal(m_convFence.Get(), convFenceVal);
        }
        bool motionValid = false;
        if (background) {
            motion.Reset();
        } else if (converted && motionReady) {
            ComPtr<ID3D11ShaderResourceView>& view = motionViews[tex];
            if (!view) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS   ? DXGI_FORMAT_R8G8B8A8_UNORM
                            : desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                                           : desc.Format;
                sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(tex, &sd, &view);
            }
            float turn[9];
            HeadTurn(motionPose, fs.renderPose, turn);
            if (view) motionValid = motion.Process(ctx.Get(), view.Get(), turn, fs.fovTan);
            motionPose = fs.renderPose;
        }
        if (mutex) mutex->ReleaseSync(0);
        // The encoder is on another thread: hand the GPU the conversion now.
        ctx->Flush();

        const rcvr::FrameSlot slotCopy = fs;
        InterlockedExchange(&fs.state, rcvr::kSlotFree);
        lastFrameIndex = slotCopy.frameIndex;
        lastFrameNs = rc::NowNs();
        if (!converted) {
            WarnEvery5s("VR frame dropped: colour conversion failed");
            continue;
        }

        EncodeJob job;
        job.yuv = converter->Output();
        job.yuvShared = converter->SharedHandle();
        job.format = converter->Format();
        job.convFenceVal = convFenceVal;
        job.width = encWidth;
        job.height = encHeight;
        job.srcWidth = srcWidth;
        job.srcHeight = srcHeight;
        job.rateScale = rateScale;
        job.background = background;
        job.foveated = foveated;
        std::memcpy(job.foveaStart, foveaStart, sizeof(foveaStart));
        job.frameIndex = slotCopy.frameIndex;
        job.headsetTargetNs = slotCopy.headsetTargetNs;
        job.submitPcNs = slotCopy.submitPcNs;
        std::memcpy(job.renderOrientation, slotCopy.renderPose.orientation, sizeof(job.renderOrientation));
        std::memcpy(job.renderPosition, slotCopy.renderPose.position, sizeof(job.renderPosition));
        std::memcpy(job.fovTan, slotCopy.fovTan, sizeof(job.fovTan));
        // Read now, before the next frame's estimate replaces it. This waits for the GPU, but
        // only with frame generation on.
        if (motionValid && motion.Read(ctx.Get(), motionField))
            AppendMotion(motion, motionField, motionPreviousTimestamp, motionGrid, job.motion);
        motionPreviousTimestamp = slotCopy.headsetTargetNs;
        const int64_t convertNs = rc::NowNs() - convertStart;
        m_flowConvertNs += convertNs;
        {
            std::lock_guard lock(m_jobMutex);
            // The encoder hasn't taken the one before: this newer frame replaces it.
            if (m_job) m_flowReplacedQueue++;
            m_job = std::move(job);
        }
        m_jobReady.notify_one();

        if (!streaming) {
            streaming = true;
            m_streaming = true;
            m_onState("running", ProducerName(m_bridge->ActiveProducer()), m_bridge->ApplicationName());
        }
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void VrStream::RunEncoder() {
    ScopedCoInit com;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);

    ID3D11Device* const sharedDevice = m_bridge->Device();
    ComPtr<ID3D11Device> encDevice;
    ComPtr<ID3D11Device1> encDevice1;
    if (auto adapter = AdapterByLuid(m_bridge->AdapterLuid())) {
        encDevice = CreateDevice(adapter.Get());
        if (encDevice) {
            ComPtr<IDXGIDevice> dxgi;
            if (SUCCEEDED(encDevice.As(&dxgi))) dxgi->SetGPUThreadPriority(7);
            if (FAILED(encDevice.As(&encDevice1))) encDevice1.Reset();
        }
    }
    bool splitDevice = encDevice != nullptr;
    ID3D11Device* encoderDevice = splitDevice ? encDevice.Get() : sharedDevice;
    RC_LOGI("VR: encoder D3D11 device is %s", splitDevice ? "dedicated" : "shared (fallback)");

    HANDLE fenceEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!fenceEvent) RC_LOGW("VR: CreateEventW for conversion fence failed (%lu)", GetLastError());
    struct EventGuard {
        HANDLE h = nullptr;
        ~EventGuard() {
            if (h) CloseHandle(h);
        }
    } fenceEventGuard{fenceEvent};

    rcvr::Shared* shared = m_bridge->Shared();
    std::unique_ptr<VideoEncoder> encoder;
    std::map<ID3D11Texture2D*, std::pair<std::shared_ptr<SharedTextureHandle>, ComPtr<ID3D11Texture2D>>> sharedInputs;
    uint32_t encWidth = 0, encHeight = 0;
    DXGI_FORMAT encFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t appliedKbps = 0;
    EncodedFrame out;
    std::vector<uint8_t> frameMeta;
    while (m_running) {
        EncodeJob job;
        {
            std::unique_lock lock(m_jobMutex);
            m_encoding = nullptr;
            m_jobReady.wait(lock, [this] { return !m_running || m_job.has_value(); });
            if (!m_running) break;
            job = std::move(*m_job);
            m_job.reset();
            m_encoding = job.yuv.Get();
        }
        m_jobTaken.notify_all();
        if (encoder && (encWidth != job.width || encHeight != job.height || encFormat != job.format)) {
            encoder.reset();
            sharedInputs.clear();
        }
        ID3D11Texture2D* encInput = job.yuv.Get();
        if (splitDevice) {
            ComPtr<ID3D11Texture2D> opened;
            if (job.yuvShared && job.yuvShared->handle) {
                auto it = sharedInputs.find(job.yuv.Get());
                if (it != sharedInputs.end() && it->second.first == job.yuvShared) {
                    opened = it->second.second;
                } else {
                    HRESULT openHr = E_FAIL;
                    if (job.yuvShared->ntHandle) {
                        if (encDevice1)
                            openHr = encDevice1->OpenSharedResource1(job.yuvShared->handle, IID_PPV_ARGS(&opened));
                    } else {
                        openHr = encDevice->OpenSharedResource(job.yuvShared->handle, IID_PPV_ARGS(&opened));
                    }
                    if (SUCCEEDED(openHr) && opened) {
                        sharedInputs[job.yuv.Get()] = {job.yuvShared, opened};
                    } else {
                        RC_LOGW("VR: OpenSharedResource%s failed (%s); falling back to shared encoder device",
                                job.yuvShared->ntHandle ? "1" : "", HResultString(openHr).c_str());
                        opened.Reset();
                    }
                }
            }
            if (opened) {
                encInput = opened.Get();
            } else {
                if (!job.yuvShared || !job.yuvShared->handle)
                    RC_LOGW("VR: converter YUV target is not shared; falling back to shared encoder device");
                splitDevice = false;
                encoderDevice = sharedDevice;
                encoder.reset();
                sharedInputs.clear();
                encInput = job.yuv.Get();
            }
        }
        if (!encoder) {
            encWidth = job.width;
            encHeight = job.height;
            encFormat = job.format;
            EncoderConfig ec;
            ec.codec = m_config.codec;
            ec.width = encWidth;
            ec.height = encHeight;
            ec.fps = m_config.fps;
            ec.bitrateKbps = m_sender.TargetBitrateKbps();
            ec.tenBit = m_config.tenBit;
            ec.inputFormat = encFormat;
            // The lens-based bit budget assumes a picture that isn't squeezed.
            ec.foveated = m_config.foveated && !job.foveated;
            ec.adaptiveQuant = m_config.adaptiveQuant;
            ec.twoPass = m_config.twoPass;
            encoder = CreateEncoder(encoderDevice, m_bridge->VendorId(), ec);
            appliedKbps = ec.bitrateKbps;
            m_sender.RequestKeyframe();
            if (!encoder) {
                {
                    std::lock_guard lock(m_jobMutex);
                    m_encoding = nullptr;
                }
                m_jobTaken.notify_all();
                WarnEvery5s("VR frame dropped: the encoder didn't start");
                rc::SleepMs(500);
                continue;
            }
        }

        // The encoder budgets bitrate / fps per frame, so decimated frames scale up proportionally
        // so the real wire bitrate matches target while each frame keeps full quality budget.
        const uint32_t target = m_sender.TargetBitrateKbps();
        const uint32_t maxEncKbps = std::max(m_config.bitrateKbps, 500000u) * 2u;
        const uint32_t encoderKbps =
            uint32_t(std::clamp<double>(double(target) * double(job.rateScale), 1000.0, double(maxEncKbps)));
        if (encoderKbps != appliedKbps) {
            encoder->SetBitrate(encoderKbps);
            appliedKbps = encoderKbps;
            m_flowBitrateChanges++;
        }
        if (!job.background && m_config.foveated && !job.foveated) encoder->SetFoveation(job.fovTan);
        const bool keyframe = m_sender.BeginFrame(*encoder);
        if (keyframe) m_flowKeyframes++;
        // Wait for colour conversion to retire on GPU before starting AMF/VCN so 3D-queue wait is
        // tracked separately and the cross-device YUV target is ready to read.
        int64_t convWaitNs = 0;
        if (m_convFence && job.convFenceVal && m_convFence->GetCompletedValue() < job.convFenceVal) {
            m_flowConvPending++;
            const int64_t waitStart = rc::NowNs();
            if (fenceEvent) {
                const int64_t waitDeadline = waitStart + 100'000'000LL;
                while (m_running && m_convFence->GetCompletedValue() < job.convFenceVal) {
                    ResetEvent(fenceEvent);
                    if (FAILED(m_convFence->SetEventOnCompletion(job.convFenceVal, fenceEvent))) break;
                    const int64_t remNs = waitDeadline - rc::NowNs();
                    if (remNs <= 0) {
                        WarnEvery5s("VR: GPU colour conversion fence timed out");
                        break;
                    }
                    const DWORD waitMs = DWORD(std::clamp<int64_t>((remNs + 999'999) / 1'000'000, 1, 25));
                    if (WaitForSingleObject(fenceEvent, waitMs) == WAIT_TIMEOUT && rc::NowNs() >= waitDeadline &&
                        m_convFence->GetCompletedValue() < job.convFenceVal) {
                        WarnEvery5s("VR: GPU colour conversion fence timed out");
                        break;
                    }
                }
            }
            convWaitNs = rc::NowNs() - waitStart;
            m_flowConvWaitNs += convWaitNs;
            if (!m_running) break;
        }
        const int64_t encStart = rc::NowNs();
        const bool encoded = encoder->Encode(encInput, keyframe, out);
        const int64_t encEnd = rc::NowNs();
        {
            std::lock_guard lock(m_jobMutex);
            m_encoding = nullptr;
        }
        m_jobTaken.notify_all();
        if (!encoded) {
            WarnEvery5s("VR frame dropped: encoding failed; restarting the encoder");
            encoder.reset();
            sharedInputs.clear();
            continue;
        }
        const bool recovery = m_sender.TakeRecovery();
        m_flowEncoded++;
        m_flowEncodeNs += encEnd - encStart;
        {
            std::lock_guard lock(m_flowStatsMutex);
            m_flowEncodeSamples.push_back(float(rc::NsToMs(encEnd - encStart)));
        }

        rc::VrFrameMetadata meta{};
        meta.trackingTimestampNs = job.headsetTargetNs;
        std::memcpy(meta.renderPose.orientation, job.renderOrientation, sizeof(job.renderOrientation));
        std::memcpy(meta.renderPose.position, job.renderPosition, sizeof(job.renderPosition));
        std::memcpy(meta.fovTan, job.fovTan, sizeof(meta.fovTan));
        meta.ipd = shared->config.ipd;
        meta.eyeWidth = job.srcWidth / 2;
        meta.eyeHeight = job.srcHeight;
        // job.submitPcNs is the CPU timestamp when SteamVR handed off the frame, before the
        // game/SteamVR GPU commands finished. Time spent waiting on m_convFence is 3D-queue
        // GPU completion wait (game + SteamVR + ~0.2 ms YUV convert), not encoder backlog;
        // attribute it to the game stage so encoderWait reflects actual encoder queueing.
        const int64_t gpuReadyPcNs =
            convWaitNs > 0 ? std::min(encStart, job.submitPcNs + convWaitNs) : job.submitPcNs;
        meta.pcSubmitNs = gpuReadyPcNs;
        meta.pcEncodeStartNs = encStart;
        meta.pcEncodeEndNs = encEnd;
        frameMeta.assign(reinterpret_cast<const uint8_t*>(&meta), reinterpret_cast<const uint8_t*>(&meta) + sizeof(meta));
        if (job.foveated) {
            rc::VrFoveationMetadata fm{};
            std::memcpy(fm.foveaStart, job.foveaStart, sizeof(fm.foveaStart));
            frameMeta.insert(frameMeta.end(), reinterpret_cast<const uint8_t*>(&fm), reinterpret_cast<const uint8_t*>(&fm) + sizeof(fm));
        }
        frameMeta.insert(frameMeta.end(), job.motion.begin(), job.motion.end());
        SendJob send;
        send.frame = std::move(out);
        send.meta = std::move(frameMeta);
        send.flags = rc::kVideoHasPose | (m_config.tenBit ? rc::kVideoHdr10 : 0);
        send.encodeMs = rc::NsToMs(encEnd - encStart);
        send.recovery = recovery;
        {
            // The one before still going out (a paced send): wait, a dropped frame would break
            // the ones referencing it.
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || !m_send; });
            if (!m_running) break;
            m_send = std::move(send);
        }
        m_sendCv.notify_all();
        out = {};
        frameMeta.clear();
    }
    encoder.reset();
    sharedInputs.clear();
    {
        std::lock_guard lock(m_jobMutex);
        m_encoding = nullptr;
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void VrStream::RunSender() {
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
    bool firstSent = false;
    while (m_running) {
        SendJob send;
        {
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || m_send.has_value(); });
            if (!m_running) break;
            send = std::move(*m_send);
            m_send.reset();
        }
        m_sendCv.notify_all();
        m_sender.Send(send.frame, send.meta.data(), uint16_t(send.meta.size()), send.flags, send.encodeMs, send.recovery);
        if (!firstSent) {
            firstSent = true;
            RC_LOGI("VR: frames are reaching the headset");
        }
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

}  // namespace rcs
