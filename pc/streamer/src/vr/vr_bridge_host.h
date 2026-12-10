// Streamer side of the VR bridge: owns the shared memory, the shared eye
// textures and the events that the SteamVR driver / OpenXR runtime use.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

#include "../gpu.h"
#include "vr_bridge.h"

namespace rcs {

class VrBridgeHost {
   public:
    using HapticHandler = std::function<void(const rcvr::HapticEvent&)>;

    bool Start();
    void Stop();

    // Applies a headset display configuration. Recreates textures when the
    // resolution changes. Returns true if SteamVR needs a restart to apply.
    bool Configure(const rcvr::DisplayConfig& config);
    // Takes effect when SteamVR next creates its controller devices.
    void SetTouchControllers(bool touch);
    void SetControllerProfiles(const std::string& left, const std::string& right);
    void SetHeadsetConnected(bool connected);
    void PublishTracking(const rcvr::TrackingSnapshot& snapshot);
    void PublishBody(const rcvr::BodySnapshot& snapshot);
    void PublishHand(int hand, const rcvr::HandSnapshot& snapshot);
    void Recenter();
    // Moves the driver's vsync by about half of shiftNs (+ = later), and learns the rate at
    // which the two clocks drift apart, from the headset's reports twice a second.
    void ShiftVsync(int64_t shiftNs);
    // Moves the driver's vsync later by slipNs, a little with every vsync (rc::kVrPhaseSlipRate):
    // the headset has frames waiting and shows them without getting new ones as fast, until
    // none wait, instead of skipping one.
    void SlipVsync(int64_t slipNs);
    // Clears learned clock drift and pending shift/slip when a VR stream starts or resumes.
    void ResetPhase();
    // While SteamVR runs on our driver: how long a pose published at `atNs` waits until the
    // driver picks one up for its next frame (1 ms before its vsync), 0 to one period.
    bool PoseWaitNs(int64_t atNs, int64_t& waitNs, int64_t& periodNs) const;

    void SetHapticHandler(HapticHandler h);

    rcvr::Shared* Shared() const { return m_shared; }
#ifdef _WIN32
    HANDLE FrameEvent() const { return m_frameEvent; }
    ID3D11Device* Device() const { return m_device.Get(); }
    LUID AdapterLuid() const { return m_gpu.luid; }
#endif
    UINT VendorId() const { return m_gpu.vendorId; }
    // Shared texture for a slot (same device as Device()).
#ifdef _WIN32
    ComPtr<ID3D11Texture2D> SlotTexture(int slot) const {
        std::lock_guard lock(m_mutex);
        return m_textures[slot];
    }
#endif
    uint32_t TextureGeneration() const { return m_generation; }

    rcvr::ProducerKind ActiveProducer() const;
    std::string ApplicationName() const;
    bool HasConfig() const { return m_hasConfig; }
    // The size SteamVR renders each eye at, from its frames; false while it sends none.
    bool SteamVrEyeSize(uint32_t& width, uint32_t& height) const;
    rcvr::DisplayConfig LastConfig() const;

   private:
    void HeartbeatLoop();
    bool CreateTextures(uint32_t width, uint32_t height);
    void RecoverFromDeadProducer();

#ifdef _WIN32
    HANDLE m_mapping = nullptr;
    HANDLE m_frameEvent = nullptr;
    HANDLE m_trackingEvent = nullptr;
#endif
    rcvr::Shared* m_shared = nullptr;

#ifdef _WIN32
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11Texture2D> m_textures[rcvr::kFrameSlots];
    HANDLE m_textureHandles[rcvr::kFrameSlots] = {};
#endif
    GpuInfo m_gpu;
    uint32_t m_generation = 0;
    bool m_hasConfig = false;

    std::thread m_thread;
    std::atomic<bool> m_running{false};
    mutable std::mutex m_mutex;
    HapticHandler m_onHaptic;
    LONG m_hapticsRead = 0;
    int64_t m_epochBaseNs = 0;
    std::atomic<double> m_pendingShiftNs{0};  // for the heartbeat loop, which owns the phase
    std::atomic<double> m_driftNsPerS{0};
    std::atomic<double> m_pendingSlipNs{0};  // what is left of a slip
};

}  // namespace rcs
