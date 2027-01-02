// RinCast headset application.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../gfx/scene.h"
#include "desktop_buttons.h"
#include "desktop_input.h"
#include "multi_host.h"
#include "../gfx/hand_renderer.h"
#include "../gfx/sky.h"
#include "../gfx/ui_renderer.h"
#include "../media/audio.h"
#include "../media/music.h"
#include "../media/video_decoder.h"
#include "../net/cloud.h"
#include "../net/stream_client.h"
#include "../platform/assets.h"
#include "../platform/jni_bridge.h"
#include "../ui/window.h"
#include "../headsets/headset.h"
#include "../keyboard/keyboard.h"
#include "../xr/xr_context.h"
#include "../xr/xr_input.h"
#include "rc/motion_field.h"
#include "latency.h"
#include "settings.h"
#include "vr_frame_recovery.h"

struct android_app;

namespace rv {

enum class Mode { Home, Connecting, Desktop, LaunchingVr, Vr };

// The panel that opens just above the dock, one at a time.
enum class DockPopup { None, Audio, Shortcuts, Monitors };

struct MonitorInfo {
    int hostIndex = kPrimaryHost;
    std::string hostKey;
    std::string hostName;
    HostOs hostOs = HostOs::Unknown;
    std::string id;
    std::string name;
    int index = 0;
    int width = 0, height = 0;
    bool primary = false;
};

struct DesktopStreamInfo {
    int hostIndex = kPrimaryHost;
    uint16_t slot = 0;
    uint8_t streamId = 0;
    std::string hostKey;
    std::string hostName;
    HostOs hostOs = HostOs::Unknown;
    std::string monitorId;
    std::string name;
    int width = 0, height = 0;
    rc::VideoCodec codec = rc::VideoCodec::HEVC;
    float fps = 60;
};

struct GameInfo {
    std::string id;
    std::string name;
    bool hasImage = false;
    Texture image;
    bool imageRequested = false;
};

struct Notice {
    std::string text;
    std::string level;    // info | warning | error
    std::string action;   // optional control message to send when tapped
    float age = 0;
    float life = 6;       // seconds on screen
};

class App {
   public:
    explicit App(android_app* androidApp);
    ~App();
    void Run();

    // ---- used by the UI builders (screens.cpp) ----
    HeadsetSettings& Settings() { return m_settings; }
    kb::Keyboard& Kb() { return m_keyboard; }
    void SaveSettings();
    void ApplyStreamSettings();      // pushes streaming settings to the PC
    Mode CurrentMode() const { return m_mode; }
    Discovery& Lan() { return m_discovery; }
    Cloud& Account() { return m_cloud; }
    StreamClient& Client() { return m_client; }
    XrContext& Xr() { return m_xr; }
    Headset& Device() { return *m_headset; }
    XrInput& Input() { return m_input; }
    // Foveated encoding can follow the eyes.
    bool GazeSupported() { return m_headset->GazeSupported(m_xr) || m_input.GazeSupported(); }

    void ConnectLan(const DiscoveredPc& pc);
    void ConnectCloud(const CloudPc& pc);
    void Disconnect();  // requests a disconnect; handled at the start of the next frame
    void LaunchSteamVr();
    void LaunchGame(const std::string& id);
    void ExitVr(bool byUser = false);
    void StartScreenshotWatch();
    bool SendScreenshot(const std::string& path, const std::string& name);
    // Puts the windows back in the default arrangement (the Recenter button). A recenter by the
    // headset itself keeps the user's arrangement instead (FollowSpaceChange).
    void Recenter();
    // Applies the curve and distance settings to the screens where they are now.
    void UpdateScreenShape(float previousDistance, float previousCurvature);
    // Why the last connection failed, until retried or dismissed. While the connection is
    // being retried by itself, Reconnecting() is true.
    const std::string& ConnectionProblem() const { return m_problem; }
    bool Reconnecting() const { return m_retryUntil > m_time; }
    int ReconnectAttempt() const { return m_retryAttempt; }
    float GamesRequestedAgo() const { return float(m_time - m_gamesRequestedAt); }
    bool GamesAnswered() const { return m_gamesAnswered; }
    float Time() const { return float(m_time); }
    bool CanRetry() const { return m_haveLast; }
    void RetryConnection();
    void DismissProblem() { m_problem.clear(); m_retryUntil = 0; }
    void SetManualPc(const std::string& address);
    float TimeOnHomeWithoutPcs(bool noPcs);
    void ApplyAccessibility();
    void ToggleWindow(const std::string& id, bool show);
    void ToggleWindow(const std::string& id) { ToggleWindow(id, !IsVisible(id)); }
    // The performance overlay on or off, remembered (Settings().showStats).
    void ToggleStats();
    bool IsVisible(const std::string& id);
    // All monitors at once (the dock's Desktop button). Which ones are shown among them stays
    // as chosen (SetMonitorShown).
    void ShowMonitors(bool show);
    bool MonitorsVisible() const { return m_monitorsVisible; }
    // One monitor of a connected host: a hidden one isn't streamed at all, which saves the
    // bandwidth and the headset's decoder. Remembered per host.
    bool MonitorShown(const std::string& hostKey, const std::string& monitorId);
    bool MonitorShown(const std::string& monitorId) { return MonitorShown(PcKey(), monitorId); }
    void SetMonitorShown(const std::string& hostKey, const std::string& monitorId, bool shown);
    void SetMonitorShown(const std::string& monitorId, bool shown) { SetMonitorShown(PcKey(), monitorId, shown); }
    bool MonitorStreaming(const std::string& hostKey, const std::string& monitorId) const;
    bool MonitorStreaming(const std::string& monitorId) const;
    void ShowAllMonitors();
    // Smoothly brings one monitor (or its magnetically linked cluster) right in front of the gaze.
    void RecenterWindow(Window& w);
    void RecenterMonitor(const std::string& hostKey, const std::string& monitorId);
    // Forgets where connected hosts' monitors were put and arranges them as at first.
    void ResetMonitorLayout();
    // Companion hosts (e.g. a Mac shown alongside the primary Windows PC in Desktop mode).
    struct HostSummary {
        int hostIndex = kPrimaryHost;
        std::string hostKey;
        std::string serverId;
        std::string name;
        HostOs os = HostOs::Unknown;
        StreamClient::State state = StreamClient::State::Idle;
        std::string statusText;
        std::string problem;
        double rttMs = 0;
        bool audioMuted = false;
        std::vector<MonitorInfo> monitors;
    };
    void ConnectCompanionLan(const DiscoveredPc& pc, bool autoAdded = false);
    void ConnectCompanionCloud(const CloudPc& pc);
    void DisconnectCompanion(int hostIndex, bool forget = true);
    bool IsHostConnectedOrConnecting(const std::string& serverId) const;
    bool HasCompanions() const;
    std::vector<HostSummary> ConnectedHosts();
    int FocusedHost() const { return m_focusedHost; }
    void SetFocusedHost(int hostIndex);
    void CycleFocusedHost();
    HostOs FocusedHostOs() const { return HostOsOf(m_focusedHost); }
    std::string FocusedHostName() const { return HostNameOf(m_focusedHost); }
    HostOs HostOsOf(int hostIndex) const;
    std::string HostNameOf(int hostIndex) const;
    bool HostAudioMuted(int hostIndex) const;
    void SetHostAudioMuted(int hostIndex, bool muted);
    std::string HostKey(int hostIndex) const;
    // The panel above the dock: opening one closes the other; the same button closes it.
    // anchorX: where on the dock's canvas the button that opened it is (its centre, in px).
    DockPopup CurrentDockPopup() const { return m_dockPopup; }
    void ToggleDockPopup(DockPopup popup, float anchorX);
    bool MicMuted() const { return m_micMuted; }
    void SetMicMuted(bool muted);
    void SendKey(uint16_t vk, bool down);
    // Presses the keys in order and lets them go in reverse: modifiers first, e.g. {VK_CONTROL, 'C'}.
    void SendKeyChord(std::initializer_list<uint16_t> vks) { SendKeyChord(vks.begin(), vks.size()); }
    void SendKeyChord(const uint16_t* vks, size_t count);
    void SendText(const std::string& text, bool asKey);
    void PostNotice(const std::string& text, const std::string& level = "info", const std::string& action = {});
    void DismissNotice();
    void RunAction(const std::string& action);

    const json& ServerInfo() const { return m_serverInfo; }
    const json& ServerStats() const { return m_serverStats; }
    std::vector<GameInfo>& Games() { return m_games; }
    void RequestGames();
    void RequestGameImage(GameInfo& g);
    std::vector<MonitorInfo> Monitors() const;
    std::string VrStateText() const;
    bool VrRunning() const { return m_vrState == "running"; }
    const std::deque<Notice>& Notices() const { return m_notices; }
    struct Stats {
        double fps = 0, latencyMs = 0, decodeMs = 0, mbps = 0, rttMs = 0;
        double targetKbps = 0, pcEncodeMs = 0;  // PC side: the bitrate it aims at, and its encode time
        int pcFramesLost = 0;
        std::string codec;
        int width = 0, height = 0;
        double stageMs[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};  // -1: not measured
    };
    Stats CurrentStats() const { return m_stats; }
    // A USB cable to the PC: the setting, and what the headset says about it.
    const Platform::UsbNetwork& UsbNetwork() const { return m_usbNetwork; }
    void SetUsbCable(bool on);
    float WarpProgress() const { return m_warp; }
    float ModeTime() const { return m_modeTime; }
    // A picture of a sky, or an empty texture for those without one.
    const Texture& EnvironmentThumbnail(const std::string& key);

   private:
    struct CompanionHost {
        int hostIndex = 1;
        std::string serverId;
        std::string name;
        std::string addressHint;
        std::string os;
        StreamClient client;
        std::mutex netMutex;
        std::vector<json> controlQueue;
        json serverInfo = json::object();
        json serverStats = json::object();
        std::vector<MonitorInfo> monitors;
        bool initialized = false;
        bool wasConnected = false;
        bool desktopStartPending = false;
        bool desktopStreamsDirty = false;
        bool autoAdded = false;
        bool lastIsCloud = false;
        DiscoveredPc lastLan;
        CloudPc lastCloud;
        double retryUntil = 0, lastRetry = 0;
        std::string problem;
        bool audioMuted = false;
    };

    void Init();
    void Shutdown();
    void HandleAndroidEvents();
    void Frame();
    nlohmann::json StreamSettingsForPc();
    nlohmann::json CompanionSettingsForPc(const CompanionHost& c) const;
    void FollowDisplayRate();
    void UpdateInput(const FrameState& frame, float dt);
    // Lets go of every PC mouse button the lasers hold down, and ends a drag on a monitor.
    void ReleaseDesktopButtons();
    Pose KeyboardOpenPose(Window& keyboard);
    void UpdateTracking(const FrameState& frame);
    void UpdateBody(const FrameState& frame);
    void CreateVrSwapchain();
    void InvalidateVrPicture();
    void RestartVrDecoder();
    void CheckVrProgress(bool render);
    GLuint AcquireVrImage();
    bool ReleaseVrImage();
    bool VrBackdropActive() const;
    void SyncVrBackground();
    float TargetVrBackdropBlurPx() const;
    void StepVrBackdrop(float dt);
    void UpdateVrBackdrop();
    void ReadMotion(const std::vector<uint8_t>& metadata);
    void GenerateFrame(const FrameState& frame);
    void ProcessNetwork();
    void HandleControl(const json& m);
    void HandleCompanionControl(CompanionHost& c, const json& m);
    void OnVideoFrame(int hostIndex, rc::ReceivedFrame&& frame);
    void ConfigureDesktopStreams(int hostIndex, const json& streams);
    void ConfigureVrStream(const json& stream);
    // force: the dock goes in front of the user and every monitor around it, where it was saved
    // for this PC or in its default place. Otherwise only monitors not placed yet are placed.
    void LayoutMonitors(bool force);
    // The monitors' place relative to the dock, kept for each host (and saved with the settings).
    void CaptureMonitorLayouts(bool save);
    void OnWindowDragEnd(Window& w);
    void OnWindowClose(Window& w);
    void OnPhysicalMouseActivity();
    // Asks a host for the monitors that are shown, or stops its desktop when none is.
    void StartDesktopStreams(int hostIndex = kPrimaryHost);
    void TickCompanions(float dt);
    void DisconnectAllCompanions(bool forget);
    void SaveCompanionEntry(const SavedCompanion& entry);
    void ClearCompanionStreams(int hostIndex);
    void OnClipboardReceived(int fromHost, const std::string& text);
    void UpdateAudioChannels();
    CompanionHost* FindCompanion(int hostIndex);
    const CompanionHost* FindCompanion(int hostIndex) const;
    StreamClient* HostClient(int hostIndex);
    const StreamClient* HostClient(int hostIndex) const;
    void UpdateDockPopup();
    void SummonDock(int hand = -1);
    static Pose DefaultLayoutAnchor(const Pose& head);
    std::string PcKey() const;
    std::map<std::string, MonitorLayout>& SavedMonitors() { return m_settings.monitorLayouts[PcKey()]; }
    Window* MonitorWindow(const std::string& hostKey, const std::string& monitorId);
    void LayoutHome(bool force);
    void FollowSpaceChange(const Pose& before, const Pose& after);
    std::string MonitorKey(const DesktopStreamInfo& d) const;
    void RememberMonitors();
    void PlaceMonitors();
    void UpdateMode(float dt);
    void EnterMode(Mode m);
    void LatchVideo(const FrameState& frame, bool late);
    // A monitor's latest picture into its layer image, through the desktop adjustments.
    void BlitMonitor(uint16_t slot, VideoDecoder& dec);
    void RenderEyes(const FrameState& frame, float dt);
    void BuildLayers(const FrameState& frame, bool uiLayer);
    void SendHello();
    void CreateWindows();
    void DisconnectNow();
    void PollDebugProperties();
    bool VrFrameAvailable() const { return m_vrHasFrame; }

    android_app* m_android;
    Assets m_assets;
    HeadsetSettings m_settings;
    std::string m_settingsPath;

    XrContext m_xr;
    XrInput m_input;
    std::unique_ptr<Headset> m_headset;
    std::thread m_screenshotThread;  // polls the screenshots folders; joined at shutdown
    bool m_facePermissionAsked = false;
    bool m_gazePermissionAsked = false;
    void UpdateFace(const FrameState& frame);
    bool m_bodyPermissionAsked = false;
    SkyRenderer m_sky;
    UiRenderer m_ui;
    SceneRenderer m_scene;
    HandRenderer m_hands;
    TrackedArm m_passthroughArms[2];
    std::vector<XrVector3f> m_passthroughVertices;
    std::vector<uint32_t> m_passthroughIndices;
    WindowManager m_windows;
    Discovery m_discovery;
    Cloud m_cloud;
    StreamClient m_client;
    rc::crypto::IdentitySeed m_identitySeed{};
    std::array<std::unique_ptr<CompanionHost>, kMaxCompanions> m_companionSlots;
    AudioPlayer m_audio;
    MusicPlayer m_music;
    kb::Keyboard m_keyboard;
    MicCapture m_mic;
    bool m_micReleased = false;  // stopped in the background; taken again in front
    void ReleaseMicInBackground();

    bool m_initialized = false;
    std::atomic<bool> m_exit = false;
    std::atomic<bool> m_xrRunning{false};
    std::atomic<bool> m_autoSendScreenshots{true};
    // One screenshot at a time: the PC confirms each with screenshot.saved before the next.
    std::atomic<bool> m_shotSending = false;
    int64_t m_shotSendingSince = 0;
    bool m_disconnectRequested = false;
    Mode m_mode = Mode::Home;
    float m_modeTime = 0;
    float m_vrIdleS = 0;
    double m_time = 0;
    int64_t m_lastFrameNs = 0;
    Pose m_head;
    bool m_haveHead = false;
    int m_spaceGeneration = 0;
    int m_recenterGeneration = 0;
    Pose m_layoutAnchor;
    bool m_haveLayoutAnchor = false;

    // Network -> main thread
    std::mutex m_netMutex;
    std::vector<json> m_controlQueue;

    json m_serverInfo = json::object();
    json m_serverStats = json::object();
    std::vector<MonitorInfo> m_monitors;
    std::vector<GameInfo> m_games;
    std::map<std::string, Texture> m_envThumbnails;
    std::deque<Notice> m_notices;
    std::string m_vrState = "idle";
    std::string m_vrProducer, m_vrApp;
    // Set when the user leaves VR while its app keeps running on the PC: the vrState
    // updates that keep arriving must not yank them back in. Cleared when VR has been
    // inactive on the PC for a while, so the next app it starts still pulls the headset in.
    bool m_vrLeftByUser = false;  // the user left VR: stay on the desktop until they return
    // When the PC last reported VR as launching or running (m_time), to tell a VR app that
    // just started from the same one coming back after a stream restart.
    double m_vrLastActive = -1e9;
    // The display's rate when it stays off the one asked for (0: it's on it), for the PC to
    // render at, and since when it has been off (m_time).
    float m_displayHzForPc = 0;
    double m_displayOffSince = -1;
    double m_displayCheckAt = 0;

    // Video
    std::string m_problem;
    bool m_haveLast = false, m_lastIsCloud = false;
    DiscoveredPc m_lastLan;
    CloudPc m_lastCloud;
    double m_retryUntil = 0, m_lastRetry = 0;
    int m_retryAttempt = 0;
    double m_gamesRequestedAt = -100;
    bool m_gamesAnswered = false;
    double m_noPcsSince = -1;
    double m_storageNoticeAt = 0;      // app time to check storage once at (0/-1: done or n/a)
    bool m_requestedStorage = false;  // asked for the storage permission this session
    float m_abHeld = 0;
    float m_xyHeld = 0;     // X+Y on left hand, for the keyboard
    float m_gripsHeld = 0;  // both grips, for the keyboard
    float m_sticksHeld = 0;  // both thumbsticks held in, for the performance overlay
    std::string m_spokenProblem;
    Vec3 m_smoothDir[2];
    void ReconnectTick();
    std::mutex m_decoderMutex;
    std::map<uint16_t, std::shared_ptr<VideoDecoder>> m_decoders;
    std::map<uint16_t, DesktopStreamInfo> m_desktopStreams;
    std::map<uint16_t, XrSwapchainGl> m_monitorLayers;
    std::map<uint16_t, bool> m_monitorFresh;
    // The adjustments each monitor's layer image was last drawn with: a slider moved while the PC's
    // picture stands still draws it again from the frame it already has.
    std::map<uint16_t, DesktopPostProcess> m_monitorPost;
    bool m_monitorsVisible = true;
    // Where each monitor (MonitorKey) was last, for this run of the app (pinned state + session fallback).
    struct MonitorPlacement {
        Pose pose;
        float widthM = 1, aspect = 0.5625f;
        float curveRadius = 0;  // a linked cluster's radius scales with it (WindowManager::MoveCluster)
        bool pinned = false;
    };
    std::map<std::string, MonitorPlacement> m_monitorPlacements;
    bool m_monitorsLaidOut = false;
    std::set<std::string> m_placedMonitors;  // hostKey + "/" + monitorId placed this session
    bool m_desktopStartPending = false;      // waiting for the PC's monitor list to choose from
    bool m_desktopStreamsDirty = false;      // which monitors are shown changed: ask the PC next frame
    int m_focusedHost = kPrimaryHost;
    std::string m_lastInputMonitor;  // MonitorKey, independent of stream order
    bool m_primaryAudioMuted = false;
    std::string m_lastClipboardText;
    int m_lastClipboardHost = -1;
    double m_autoCompanionUntil = 0;
    double m_lastAutoCompanionCheck = 0;
    DockPopup m_dockPopup = DockPopup::None;
    float m_dockPopupAnchor = 0;             // px on the dock's canvas
    bool m_micMuted = false;                 // the dock's mute: the microphone stays open, nothing is sent
    int m_vrEyeWidth = 0, m_vrEyeHeight = 0;
    int m_vrCodedWidth = 0, m_vrCodedHeight = 0;
    float m_vrFps = 90.f;
    VrFrameRecovery m_vrRecovery;
    std::atomic<int64_t> m_vrLastInputNs{0};
    bool m_vrImageFailed = false;
    rc::VideoCodec m_vrCodec = rc::VideoCodec::HEVC;
    // Foveated encoding: the stream's frames are squeezed (see rc::VrFoveationMetadata);
    // m_vrEyeWidth x m_vrEyeHeight is the size they're stretched back to.
    bool m_vrFoveated = false;
    VideoFoveation m_vrFoveation;
    // Where the eyes look: the family's own eye tracking, or XR_EXT_eye_gaze_interaction.
    bool ReadGaze(XrTime time, rc::GazePayload& out);
    XrSwapchainGl m_vrSwapchain;
    // The performance overlay in a game: a compositor layer of its own (see Frame).
    void UpdateStatsLayer(Window* stats, bool active, float dt);
    XrSwapchainGl m_statsLayer;
    bool m_statsLayerActive = false;
    // Menus, curved keyboard, and monitor chrome pills as compositor layers, like the monitors:
    // drawn into the eye images they went through two resamplings and looked blurry/lagged next to them.
    void UpdateUiLayers(bool shouldRender, bool uiLayer);
    void LogUiProbe(const FrameState& frame, int64_t wokeNs, XrResult result);
    std::map<std::string, XrSwapchainGl> m_uiLayers;
    std::map<std::string, XrSwapchainGl> m_chromeLayers;
    int64_t m_statsDrawnNs = 0;
    bool m_vrUpscaleSetting = false;  // the setting m_vrSwapchain was made for
    bool m_vrUpscaled = false;        // m_vrSwapchain is sized for the upscaler
    bool m_vrHasFrame = false;
    bool m_vrKeptValid = false;       // m_scene holds the latest VR frame for backdrop redraws
    float m_vrBackdropBlend = 0.f;    // 0 = full VR, 1 = blurred/dimmed desktop backdrop
    float m_vrBackdropBlurSmooth = 0.f;
    float m_vrDrawnBlurPx = -1.f;
    float m_vrDrawnBrightness = -1.f;
    bool m_vrDrawnBackdrop = false;
    float m_vrNoPicture = 0;  // seconds the PC has said "running" without a picture we could show
    rc::VrFrameMetadata m_vrMeta{};
    std::vector<int8_t> m_motionGrid;
    int m_motionWidth = 0, m_motionHeight = 0, m_motionBlock = 0;
    int64_t m_motionFrameNs = 0;   // time between the two frames it compares
    double m_motionIntervalSmoothNs = 0;  // that interval, smoothed, for how far a generated frame may reach
    float m_lastGenCap = 0;
    bool m_motionMoves = false;    // something moves: generating a frame would change the picture
    bool m_motionConsistent = true;  // ...and as one motion, not rotation or deformation
    int m_motionGateMoving = 0, m_motionGateMean = 0, m_motionGateSpread = 0, m_motionGateFar = 0;
    bool m_vrLatched = false;      // this display got a new VR frame
    uint32_t m_generatedFrames = 0, m_generatedSkipped = 0;
    int64_t m_generatedLogNs = 0;
    uint32_t m_vrFrames = 0;

    // Tracking / latency
    double m_pipelineLatencyMs = 45;
    // The USB cable to the PC, as Android reports it, checked once a second.
    void UpdateUsbNetwork();
    Platform::UsbNetwork m_usbNetwork;
    int64_t m_usbCheckedNs = 0;
    // Steering the PC's frame timing so frames are decoded just before the late latch.
    void SteerVrTiming(const FrameState& frame);
    int64_t m_lateLatchNs = 0;
    // Where a VR frame's time on the headset goes, for the log: from waking for a display to
    // picking the game's picture up, from there to handing it to the compositor, and the GPU's
    // time drawing it.
    void TimeVrDraw(bool begin);
    void LogVrTiming(const FrameState& frame, int64_t wokeNs);
    int64_t m_vrLatchNs = 0;
    double m_timingWakeLeadNs = 0, m_timingLatchNs = 0, m_timingSubmitNs = 0, m_timingGpuNs = 0;
    int m_timingFrames = 0, m_timingGpuFrames = 0;
    // Where the stream's frames went in the same 5 s: displays, the ones with a new picture,
    // pictures decoded after the late latch, and the decoder's count when the window began.
    // Each controller's last tracked pose, kept for SteamVR while it sleeps (UpdateTracking).
    rc::Pose m_controllerPose[2] = {};
    bool m_haveControllerPose[2] = {false, false};
    // Each hand as the game last saw it in VR, sent again unchanged while on the desktop
    // (freezeHandsOnDesktop): the avatar's hands stay put instead of following the pointer.
    struct FrozenHand {
        bool valid = false;
        rc::ControllerState c{};
        bool hasAim = false;
        rc::Pose aim{};
        bool hasBones = false;
        rc::HandSkeletonPayload bones{};
        int64_t bonesNs = 0;  // when those bones were last sent
    };
    FrozenHand m_frozenHand[2];
    int m_flowDisplays = 0, m_flowShown = 0, m_flowLate = 0;
    uint32_t m_flowDecodedStart = 0;
    double m_flowDecodeMaxMs = 0;
    int64_t m_timingLogNs = 0;
    GLuint m_vrTimer = 0;
    bool m_vrTimerChecked = false, m_vrTimerRunning = false, m_vrTimerPending = false;
    uint32_t m_vrTimerSkip = 0;
    double m_latchLeadNs = 0;          // late latch -> display, averaged
    double m_phaseMarginNs = 3e6;      // how early a frame should be ready, from how much arrivals vary
    std::vector<double> m_phaseErrors;
    int64_t m_phaseSentNs = 0;
    // What covers the time arrivals vary by: the margin alone, with no picture waiting (0),
    // or, when no margin shorter than a frame would do, a picture waiting as well (1), which
    // is how it was before the PC could let waiting pictures run out (CatchUpVr).
    int m_queueWanted = 1;
    std::deque<std::pair<int64_t, float>> m_arrivalSpread;  // when measured; ns later than the average arrival
    void CatchUpVr(VideoDecoder& decoder, int waiting, const FrameState& frame);
    // The PC moves its frame timing later when asked ("slipNs"), and what it moves, SteamVR's
    // vsync, is what paces the game. An OpenXR game keeps its own time. On unless turned off
    // (debug.rincast.slip 0): with no picture kept waiting, each frame is shown a whole display
    // period sooner once arrivals are steady enough (SteerVrTiming).
    bool PcSlips() const {
        return m_debugSlip && m_serverInfo.value("vrPhaseSlip", false) && m_vrProducer == "steamvr";
    }
    bool PcDualPose() const {
        return m_debugPoseHold && m_debugPoseDual && m_serverInfo.value("vrPoseDual", false) && m_vrProducer == "steamvr";
    }
    int64_t m_behindSinceNs = 0;    // pictures have been waiting since: the 100 ms being looked at
    int m_behindLeast = 0;          // the fewest waiting in that time
    int m_behindLatches = 0, m_behindOver = 0;  // displays in that time, and those with more waiting than wanted
    int64_t m_slipUntilNs = 0;          // the PC is moving its frames later until then
    int64_t m_slipSteerGraceUntilNs = 0;  // unconditional settle grace so SteerVrTiming runs once post-slip
    int64_t m_slipCooldownUntilNs = 0;  // post-slip settle grace so SteerVrTiming re-centers before another 1-frame slip
    int64_t m_lastSlipEndNs = 0;        // when the most recent slip ended (to ignore smeared pose reports)
    int m_slipFrom = 0;             // how many waited when it was asked to
    int m_slipLeast = 0;            // the fewest waiting since
    int64_t m_slipRetryNs = 0;      // asking didn't help: not again before
    std::deque<int64_t> m_slips;    // when it was asked with no picture meant to wait, lately
    std::deque<int64_t> m_queuedSlips;  // when it was asked while one picture was meant to wait, lately
    int64_t m_queueKeptUntilNs = 0;  // pictures waited again right after running out: one stays until then
    // m_queueWanted just went from 1 to 0: the picture that was meant to wait is let run out
    // once, and that slip isn't a late frame (it doesn't count towards m_slips).
    bool m_queueDrainPending = false;
    // For the log: how long before the late latch each frame was decoded, how many newer
    // pictures waited when each was taken (0, 1, 2 or more), and how often the PC was asked.
    std::vector<float> m_flowSlackMs;
    int m_flowWaiting[3] = {0, 0, 0};
    int m_flowSlips = 0;
    std::map<uint64_t, int64_t> m_trackingSent;  // target time -> sample time
    std::mutex m_trackingSentMutex;              // written by whichever thread sends (SendPose)
    // Tracking can go out from a thread of its own, held back so it reaches the PC just before
    // SteamVR takes a pose (rc::msg::kVrPoseWait), and with the head and controllers located
    // again then: games render with a pose sampled that much later. UpdateTracking hands it
    // each frame's packet.
    struct HeldPose {
        rc::TrackingPayload t{};
        rc::GazePayload gaze{};
        bool hasGaze = false;
        rc::ControllerAimPayload aim{};  // validMask 0: none
        XrTime target = 0;
        bool relocateHead = false;
        bool relocateGrip[2] = {false, false};
        bool mustRelocate = false;
        int64_t sendAtNs = 0;
    };
    void PoseThread();
    void SendPose(HeldPose& p);  // either thread
    void OnPoseWait(const json& m);
    std::thread m_poseThread;
    std::mutex m_poseMutex;
    std::condition_variable m_poseCv;
    std::deque<HeldPose> m_poseQueue;
    bool m_poseThreadStop = false;
    double m_poseHoldNs = 0;       // how long poses are held back (main thread)
    double m_poseWakeLeadNs = 0;   // smoothed displayNs - wakeNs baseline for display-grid anchoring
    bool m_poseBridgeNext = false; // backward wrap across 0 needs an immediate backup pose once
    int64_t m_poseWaitNs = -1, m_poseWaitLowNs = 0, m_poseWaitAtNs = 0;  // the PC's last report
    int64_t m_poseWaitP10Ns = 0, m_poseWaitMedianNs = 0, m_poseWaitPeriodNs = 0;
    bool m_poseWaitHasP10 = false;

    // Input state
    struct HandState {
        DesktopButtons buttons;
        bool usingHand = false;
        bool trigger = false, secondary = false, stickClick = false;
        bool menu = false;
        bool detachSecondary = false;  // edge detector for B/Y one-hand cluster detach while gripping
        // A trigger press on a screen holds the cursor still until the ray clearly moves.
        bool pressHeld = false;
        int pressStream = 0;
        float pressTime = 0;
        Vec2 pressUv;
        Vec3 pressPoint;
        float secondaryHeld = 0;  // B or Y, to tell a press from the A+B chord
        bool chord = false;
        // A pinch on a screen: release soon = click, move = scroll, hold still = right-click.
        enum class Pinch { Undecided, Scrolling, Done } pinch = Pinch::Undecided;
        float pinchTime = 0, pinchStartV = 0, pinchLastV = 0;
        float lastWheelNs = 0;
        int lastMenuPress = 0;
    } m_handState[2];
    int64_t m_lastMenuPressNs = 0;
    WindowHit m_hits[2];
    WindowManager::HandRay m_rays[2];
    uint32_t m_pointerSeq = 0;
    LaserSleep m_laserSleep[2];  // a resting laser leaves the PC's own mouse alone
    ButtonTaps m_backForwardTaps;  // X (left) / A (right) tap: back / forward
    EmptySpaceClick m_emptySpaceClick;
    // A PC mouse button held by a laser: that hand keeps the mouse, across monitors of that host
    // and past their edges, until it lets go.
    int m_dragHand = -1, m_dragSlot = -1;
    int m_buttonHost[2] = {kPrimaryHost, kPrimaryHost};
    std::mutex m_batteryMutex;  // render thread samples; tracking thread sends
    rc::BatteryPayload m_battery{};
    int64_t m_batteryAt = 0;

    // Transitions
    float m_warp = 0;           // hyperspace visibility
    float m_warpPhase = 0;
    float m_warpSpeed = 0;
    float m_arrival = 0;        // 0..1 crossfade into the VR stream
    bool m_vrOverlay = false;
    Quat m_tunnelOrientation;

    Stats m_stats;
    double m_lastDebugPoll = 0;
    std::string m_debugUi, m_debugTab, m_debugPc;
    float m_debugPreLatchMs = 0;    // debug.rincast.prelatch_ms
    bool m_debugSlip = true;        // debug.rincast.slip
    bool m_debugPoseHold = true;    // debug.rincast.pose_hold
    bool m_debugPoseDual = true;    // debug.rincast.pose_dual
    std::set<std::string> m_placed;  // windows that have been positioned at least once
    int64_t m_statsWindowStart = 0;
    uint32_t m_statsFrames = 0;
    double m_latencySum = 0;
    uint32_t m_latencyCount = 0;
    double m_stageSum[kStageCount] = {};
    uint32_t m_stageFrames[kStageCount] = {};
    void AddStages(const double (&ms)[kStageCount]);
    // Periodic polling with nothing to do with this frame's picture (battery over JNI, debug
    // properties, the USB network). During a clear VR frame it runs after xrEndFrame, so the
    // time the headset measures from waking the app to the frame being handed in stays short.
    void PollBattery();
    bool m_deferHousekeeping = false;  // this frame's polling waits until after EndFrame
    // The headset's CPU/GPU levels: higher while a game is shown (XrContext::SetPerformanceLevels).
    // -1: not applied to the running session yet.
    void ApplyPerformanceLevels();
    int m_perfApplied = -1;
    double m_retryChromeAt = 0;
    int m_uiProbe = 0;
    struct {
        int64_t start = 0;
        int frames = 0, untracked = 0, rejected = 0, keyboard = 0, layered = 0;
        float maxMove = 0, maxTurn = 0;
        Pose previous;
        bool havePrevious = false;
    } m_uiSample;

    // Layers built each frame (deque storage: push_back never invalidates pointers held by m_underlays/m_overlays)
    std::deque<XrCompositionLayerQuad> m_quadLayers;
    std::deque<XrCompositionLayerCylinderKHR> m_cylinderLayers;
    std::deque<XrCompositionLayerSettingsFB> m_layerSettings;
    XrCompositionLayerProjection m_vrLayer{};
    XrCompositionLayerProjectionView m_vrViews[2]{};
    std::vector<const XrCompositionLayerBaseHeader*> m_underlays;
    std::vector<const XrCompositionLayerBaseHeader*> m_overlays;
};

}  // namespace rv
