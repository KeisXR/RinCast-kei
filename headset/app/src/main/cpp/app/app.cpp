#include "app.h"

#ifdef __ANDROID__
#include <android/log.h>
#include <dirent.h>
#include <sys/stat.h>
#include <chrono>
#include <fstream>
#include <android_native_app_glue.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>
#else
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#ifndef _WIN32
#include <time.h>
#endif
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include "../platform/jni_bridge.h"
#include "../gfx/passthrough_geometry.h"

#include <net/if.h>
#include "rc/hand_skeleton.h"
#include "rc/platform.h"
#include "rc/protocol.h"
#include "stb/stb_image.h"
#include "keyboard_placement.h"
#include "monitor_layout.h"
#include "multi_host.h"
#include "pose_schedule.h"
#include "refresh_rates.h"
#include "strings.h"

namespace rv {

namespace screens {
void Build(App& app, WindowManager& wm);
void SetPage(int page);
void ToggleMenu(App& app);
}

static const char* kVersion = RINCAST_VERSION_STRING;

App::~App() { Shutdown(); }

#ifdef __ANDROID__
App::App(android_app* androidApp) : m_android(androidApp), m_assets(androidApp->activity->assetManager) {}

static void OnAppCmd(android_app* app, int32_t cmd) {
    auto* self = static_cast<App*>(app->userData);
    (void)self;
    switch (cmd) {
        case APP_CMD_RESUME: RC_LOGI("onResume"); break;
        case APP_CMD_PAUSE: RC_LOGI("onPause"); break;
        case APP_CMD_DESTROY: RC_LOGI("onDestroy"); break;
        default: break;
    }
}

void App::HandleAndroidEvents() {
    int events;
    android_poll_source* source;
    const int timeout = (!m_xr.Running() && !m_exit) ? 10 : 0;
    while (ALooper_pollOnce(timeout, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
        if (source) source->process(m_android, source);
        if (m_android->destroyRequested) {
            m_exit = true;
            return;
        }
        if (timeout == 0) continue;
        break;
    }
}

void App::Run() {
    // Attached for good: PICO's runtime calls into Java from the app's thread.
    JNIEnv* env = nullptr;
    m_android->activity->vm->AttachCurrentThread(&env, nullptr);
    m_android->userData = this;
    m_android->onAppCmd = OnAppCmd;
    Init();
    while (!m_exit) {
        HandleAndroidEvents();
        if (m_exit) break;
        if (!m_xr.PollEvents()) {
            ANativeActivity_finish(m_android->activity);
            m_exit = true;
            break;
        }
        if (!m_xr.Running()) {
            m_xrRunning.store(false, std::memory_order_release);
            if (m_dragHand >= 0) ReleaseDesktopButtons();
            ReleaseMicInBackground();
            m_music.Update(false);  // headset off or asleep: fade out
            m_perfApplied = -1;     // a session that starts again starts at its own levels
            continue;
        }
        Frame();
    }
    Shutdown();
    m_android->activity->vm->DetachCurrentThread();
}

#else
// Linux (the Steam Frame): a plain program that Steam starts. It ends when SteamVR ends the
// session or on SIGINT / SIGTERM.
namespace {
std::atomic<bool> g_quit{false};
void OnSignal(int) { g_quit = true; }
}  // namespace

App::App(android_app* androidApp) : m_android(androidApp) {}

void App::HandleAndroidEvents() {
    if (g_quit) m_exit = true;
}

void App::Run() {
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    Init();
    while (!m_exit) {
        HandleAndroidEvents();
        if (m_exit) break;
        if (!m_xr.PollEvents()) {
            m_exit = true;
            break;
        }
        if (!m_xr.Running()) {
            m_xrRunning.store(false, std::memory_order_release);
            if (m_dragHand >= 0) ReleaseDesktopButtons();
            ReleaseMicInBackground();
            m_music.Update(false);
            m_perfApplied = -1;
            usleep(10'000);
            continue;
        }
        Frame();
    }
    Shutdown();
}
#endif

void App::Init() {
    Platform::Init(m_android);
    m_settingsPath = Platform::FilesDir() + "/settings.json";
    m_settings = HeadsetSettings::Load(m_settingsPath);
    m_autoSendScreenshots.store(m_settings.autoSendScreenshots, std::memory_order_relaxed);
    SetLanguage(m_settings.language, Platform::SystemLocale());
    StartScreenshotWatch();
    {
        rc::crypto::IdentitySeed seed{};
        if (!rc::HexDecode(m_settings.deviceSecret, seed.data(), seed.size())) {
            seed = rc::crypto::NewIdentitySeed();
            m_settings.deviceSecret = rc::HexEncode(seed.data(), seed.size());
            m_settings.Save(m_settingsPath);
        }
        m_identitySeed = seed;
        m_client.SetIdentity(seed);
    }
    if (!m_xr.Init(m_android, Headset::Extensions()) || !(m_headset = Headset::Create(m_xr)) ||
        !m_xr.StartSession(m_headset->PreferStageSpace() || m_settings.fixedPlaySpace, m_headset->VelocitiesFromPoses())) {
        RC_LOGE("OpenXR initialization failed");
        m_exit = true;
        return;
    }
    RC_LOGI("Headset family: %s", m_headset->Family());
    // The resolution used to count from the runtime's recommended size; it counts from the
    // panel now. The same pixels as before, at the new percentage.
    if (!m_settings.vrScaleOfPanel) {
        uint32_t fullW = 0, fullH = 0;
        m_headset->FullResolution(m_xr, fullW, fullH);
        m_settings.SetVrScale(m_settings.vrScale * float(m_xr.RecommendedWidth()) / float(std::max(1u, fullW)));
        m_settings.vrScaleOfPanel = true;
        SaveSettings();
    }
    std::vector<std::string> startup = m_headset->StartupPermissions();
    // Storage is asked for with the rest, after the first frame (see the frame loop).
    Platform::RequestPermissions(startup);
    // Some systems grant storage quietly (PICO), others need the user (Quest): check
    // once the home screen is up, after the permission dialog had its chance.
    m_storageNoticeAt = m_settings.autoSendScreenshots ? 5.f : 0.f;
    m_input.Init(m_xr, m_headset->Controllers());
    m_sky.Init(m_assets);
    m_music.Load(m_assets);
    m_ui.Init(m_assets);
    m_keyboard.Conf() = m_settings.keyboard;
    kb::Keyboard::Output kbOut;
    kbOut.key = [this](uint16_t vk, bool down) { SendKey(vk, down); };
    kbOut.text = [this](const std::string& t, bool asKey) { SendText(t, asKey); };
    kbOut.hide = [this] { ToggleWindow("keyboard", false); };
    kbOut.recenter = [this] {  // back to its spot in front of you, level again
        if (Window* w = m_windows.Find("keyboard")) {
            w->roll = 0;
            w->pose = m_keyboard.PlaceInFront(m_head);
        }
    };
    kbOut.saved = [this] {
        m_settings.keyboard = m_keyboard.Conf();
        SaveSettings();
    };
    kbOut.haptic = [this](int hand, float amp, float dur) {
        if (m_settings.haptics) m_input.Vibrate(hand, amp, dur);
    };
    if (!m_keyboard.Init(m_assets, kbOut)) RC_LOGE("Keyboard: its assets are missing");
    m_scene.Init();
    m_hands.Init();
    m_windows.Init(&m_ui, &m_scene);
    m_windows.onClose = [this](Window& w) { OnWindowClose(w); };
    m_windows.onRecenter = [this](Window& w) { RecenterWindow(w); };
    m_windows.onSnapChange = [this] {
        CaptureMonitorLayouts(true);
        if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
    };
    m_windows.onDragEnd = [this](Window& w, HitZone) { OnWindowDragEnd(w); };
    m_xr.SetRefreshRate(m_settings.refreshRate);
    m_discovery.Start(Platform::DeviceId(), Platform::DeviceModel());
    m_cloud.Start(m_settings.cloudServer, m_settings.cloudRefreshToken, m_settings.cloudUserName,
                  [this](const std::string& refresh, const std::string& name) {
                      std::lock_guard lock(m_netMutex);
                      m_controlQueue.push_back(json{{"type", "_cloudTokens"}, {"refresh", refresh}, {"name", name}});
                  });

    StreamClient::Callbacks cb;
    cb.onControl = [this](const json& m) {
        std::lock_guard lock(m_netMutex);
        m_controlQueue.push_back(m);
    };
    cb.onVideoFrame = [this](rc::ReceivedFrame&& f) { OnVideoFrame(kPrimaryHost, std::move(f)); };
    cb.onAudio = [this](const uint8_t* d, size_t n) {
        if (n > 0 && d[0] == uint8_t(rc::AudioStream::PcToHeadset)) m_audio.PushPacket(0, d, n);
    };
    cb.onHaptics = [this](const rc::HapticsPayload& h) {
        std::lock_guard lock(m_netMutex);
        m_controlQueue.push_back(json{{"type", "_haptic"}, {"hand", h.hand}, {"duration", h.durationS},
                                      {"frequency", h.frequency}, {"amplitude", h.amplitude}});
    };
    m_client.SetCallbacks(cb);

    CreateWindows();
    m_poseThreadStop = false;
    m_poseThread = std::thread([this] { PoseThread(); });
    m_lastFrameNs = rc::NowNs();
    m_initialized = true;
    RC_LOGI("RinCast %s ready", kVersion);
}

void App::Shutdown() {
    if (!m_initialized) return;
    m_initialized = false;
    // Stop the screenshot poll before anything it touches goes away.
    if (m_screenshotThread.joinable()) m_screenshotThread.join();
    {
        std::lock_guard lock(m_poseMutex);
        m_poseThreadStop = true;
        m_poseQueue.clear();
    }
    m_poseCv.notify_all();
    if (m_poseThread.joinable()) m_poseThread.join();
    DisconnectAllCompanions(false);
    m_client.Disconnect();
    m_discovery.Stop();
    m_cloud.Stop();
    m_audio.Stop();
    m_mic.Stop();
    if (m_vrTimer) {
        glDeleteQueries(1, &m_vrTimer);
        m_vrTimer = 0;
    }
    {
        std::map<uint16_t, std::shared_ptr<VideoDecoder>> oldDecoders;
        std::lock_guard lock(m_decoderMutex);
        oldDecoders.swap(m_decoders);
    }
    for (auto& [id, sc] : m_monitorLayers) m_xr.DestroySwapchain(sc);
    for (auto& [id, sc] : m_uiLayers) m_xr.DestroySwapchain(sc);
    for (auto& [id, sc] : m_chromeLayers) m_xr.DestroySwapchain(sc);
    m_xr.DestroySwapchain(m_vrSwapchain);
    m_xr.DestroySwapchain(m_statsLayer);
    m_hands.Destroy();
    m_headset->StopBody();
    m_xr.Shutdown();
    Platform::SetStreamingLocks(false);
}

void App::SaveSettings() {
    m_autoSendScreenshots.store(m_settings.autoSendScreenshots, std::memory_order_relaxed);
    m_settings.Save(m_settingsPath);
}

void App::ApplyStreamSettings() {
    SaveSettings();
    m_xr.SetRefreshRate(m_settings.refreshRate);
    UpdateAudioChannels();
    // A new rate gets its own chance before the PC is told the display is elsewhere.
    m_displayHzForPc = 0;
    m_displayOffSince = -1;
    if (m_client.GetState() == StreamClient::State::Connected) {
        m_client.SendControl({{"type", rc::msg::kUpdateSettings}, {"settings", StreamSettingsForPc()}});
        if (m_mode == Mode::Desktop) SyncVrBackground();
    }
    for (auto& slot : m_companionSlots) {
        if (slot && slot->client.GetState() == StreamClient::State::Connected) {
            slot->client.SendControl(
                {{"type", rc::msg::kUpdateSettings}, {"settings", CompanionSettingsForPc(*slot)}});
        }
    }
    const bool wantAudio = m_settings.streamAudio || (HasCompanions() && m_settings.companionAudio);
    if (wantAudio && m_client.GetState() == StreamClient::State::Connected && !m_audio.Running())
        m_audio.Start();
    else if (!wantAudio && m_audio.Running())
        m_audio.Stop();
    if (m_settings.micPassthrough && m_client.GetState() == StreamClient::State::Connected && !m_mic.Running())
        m_mic.Start([this](const uint8_t* d, size_t n) { m_client.SendAudio(d, n); });
    if (!m_settings.micPassthrough) m_mic.Stop();
}

json App::StreamSettingsForPc() {
    json s = m_settings.StreamSettingsJson();
    if (m_displayHzForPc > 0) s["refreshRate"] = m_displayHzForPc;
    // Without eye tracking, foveated encoding keeps a larger square fixed at the lens centre.
    s["eyesTracked"] = GazeSupported();
    return s;
}

json App::CompanionSettingsForPc(const CompanionHost& c) const {
    json s = m_settings.StreamSettingsJson();
    s["streamAudio"] = m_settings.companionAudio && !c.audioMuted;
    s["micPassthrough"] = false;
    s["autoLaunchSteamVr"] = false;
    return s;
}

// The PC renders at the rate it's told. When the display stays at another one (the runtime
// keeps its own, or lowers it when hot), frames at the wrong rate stutter: some are never
// shown, or some twice. Tell the PC what the display really runs at, and the setting again
// once the display gets there.
void App::FollowDisplayRate() {
    // Without the extension, or when it can't be read, the rate isn't known: leave the setting.
    if (m_time < m_displayCheckAt || !m_xr.Running() || !m_xr.HasExtension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) return;
    m_displayCheckAt = m_time + 1.f;
    const float hz = m_xr.RefreshRate();
    if (hz <= 0) return;
    const bool off = std::fabs(hz - m_settings.refreshRate) > 0.5f;
    if (!off) m_displayOffSince = -1;
    else if (m_displayOffSince < 0) m_displayOffSince = m_time;
    // KeepRefreshRate asks again every two seconds: give it a few tries first.
    const float forPc = off && m_time - m_displayOffSince > 6.f ? hz : off ? m_displayHzForPc : 0;
    if (std::fabs(forPc - m_displayHzForPc) < 0.5f) return;
    m_displayHzForPc = forPc;
    RC_LOGI("The PC renders at %.0f Hz: the display is at %.0f, %.0f asked for", forPc > 0 ? forPc : m_settings.refreshRate,
            hz, m_settings.refreshRate);
    if (m_client.GetState() == StreamClient::State::Connected)
        m_client.SendControl({{"type", rc::msg::kUpdateSettings}, {"settings", StreamSettingsForPc()}});
}

// ---------------------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------------------

void App::SendHello() {
    // (The display description is also sent in client.info once connected.)
}

static json HelloJson(XrContext& xr, const Headset& headset, const XrInput& input, const json& settings, const FrameState* frame) {
    json fov = json::array();
    float ipd = 0.063f;
    if (frame) {
        for (int e = 0; e < 2; e++) {
            const auto& f = frame->eyes[e].fov;
            fov.push_back({std::tan(-f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(-f.angleDown)});
        }
        ipd = Length(frame->eyes[0].pose.position - frame->eyes[1].pose.position);
        if (ipd < 0.05f || ipd > 0.08f) ipd = 0.063f;
    } else {
        fov = {{1.376, 0.839, 0.966, 1.191}, {0.839, 1.376, 0.966, 1.191}};
    }
    static const DecoderCaps dec = VideoDecoder::Capabilities();
    json rates = json::array();
    for (float r : xr.RefreshRates()) rates.push_back(r);
    // The size the PC scales the resolution setting by, and tells SteamVR is its 100%.
    uint32_t eyeW = 0, eyeH = 0;
    headset.FullResolution(xr, eyeW, eyeH);
    return {{"deviceId", Platform::DeviceId()},
            {"deviceName", Platform::DeviceModel()},
            {"model", Platform::DeviceModel()},
            {"controllerProfiles", {input.ControllerProfilePath(0), input.ControllerProfilePath(1)}},
            {"appVersion", kVersion},
            {"display", {{"eyeWidth", eyeW}, {"eyeHeight", eyeH}, {"refreshRates", rates}, {"ipd", ipd}, {"fov", fov}}},
            {"decoders",
             {{"h264", dec.h264}, {"hevc", dec.hevc}, {"hevc10", dec.hevc10}, {"av1", dec.av1}, {"av110", dec.av110},
              {"maxWidth", dec.maxWidth}, {"maxHeight", dec.maxHeight}}},
            {"settings", settings}};
}

static FrameState g_lastFrame;
static bool g_haveFrame = false;

void App::ConnectLan(const DiscoveredPc& pc) {
    m_haveLast = true;
    m_lastIsCloud = false;
    m_lastLan = pc;
    ConnectTarget t;
    t.name = pc.name;
    t.direct = pc.address;
    t.viaVpn = pc.viaVpn;
    if (pc.viaUsb) t.usbNetwork = m_usbNetwork.handle;
    m_settings.lastPc = pc.serverId;
    // A link-local address means nothing on another day or cable.
    if (!pc.viaUsb) m_settings.lastPcAddress = pc.address.IpString();
    SaveSettings();
    m_client.Connect(t, HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr));
    EnterMode(Mode::Connecting);
}

void App::SetUsbCable(bool on) {
    m_settings.usbCable = on;
    SaveSettings();
    Platform::SetUsbNetwork(on);
    m_usbCheckedNs = 0;
}

void App::UpdateUsbNetwork() {
    const int64_t now = rc::NowNs();
    if (now - m_usbCheckedNs < 1'000'000'000LL) return;
    if (!m_usbCheckedNs && m_settings.usbCable) Platform::SetUsbNetwork(true);  // asked for at start
    m_usbCheckedNs = now;
    const Platform::UsbNetwork u = Platform::GetUsbNetwork();
    const bool changed = u.state != m_usbNetwork.state || u.handle != m_usbNetwork.handle || u.interface != m_usbNetwork.interface;
    m_usbNetwork = u;
    if (!changed) return;
    const uint32_t index = u.state == Platform::UsbNetwork::Connected && !u.interface.empty() ? if_nametoindex(u.interface.c_str()) : 0;
    RC_LOGI("USB network: state %d, interface %s (%u), %d kbps", int(u.state), u.interface.c_str(), index, u.kbps);
    m_discovery.SetUsbNetwork(index ? u.handle : 0, index);
}

static json SerializeCloudTarget(const char* type, int hostIndex, const ConnectTarget& target) {
    json t{{"type", type},
           {"name", target.name},
           {"session", target.cloudSession},
           {"secret", target.connectSecret},
           {"token", target.sessionToken}};
    if (hostIndex > kPrimaryHost) t["hostIndex"] = hostIndex;
    json rendezvous = json::array(), locals = json::array();
    for (const auto& a : target.rendezvous) rendezvous.push_back(a.ToString());
    for (const auto& a : target.pcLocalAddrs) locals.push_back(a.ToString());
    t["rendezvous"] = rendezvous;
    t["locals"] = locals;
    return t;
}

void App::ConnectCloud(const CloudPc& pc) {
    m_haveLast = true;
    m_lastIsCloud = true;
    m_lastCloud = pc;
    m_settings.lastPc = pc.id;
    SaveSettings();
    EnterMode(Mode::Connecting);
    // If the PC is also on this network, prefer the direct path.
    for (const auto& lan : m_discovery.List()) {
        if (lan.serverId == pc.id) {
            ConnectLan(lan);
            return;
        }
    }
    m_cloud.Connect(pc.id, pc.name, [this](bool ok, ConnectTarget target, std::string error) {
        std::lock_guard lock(m_netMutex);
        if (!ok) {
            m_controlQueue.push_back(json{{"type", "_connectFailed"}, {"error", error}});
            return;
        }
        // Hand the target to the main thread (it owns the client lifecycle).
        m_controlQueue.push_back(SerializeCloudTarget("_cloudTarget", kPrimaryHost, target));
    });
}

// Called from window contents, i.e. while windows are being drawn: tearing the session
// down there would delete monitor windows mid-iteration. Do it at the start of the next frame.
void App::Disconnect() { m_disconnectRequested = true; }

void App::DisconnectNow() {
    m_disconnectRequested = false;
    ReleaseDesktopButtons();
    CaptureMonitorLayouts(true);
    RememberMonitors();  // (before the hosts' info goes, below: it's part of the key)
    DisconnectAllCompanions(false);
    m_client.Disconnect();
    m_audio.Stop();
    m_mic.Stop();
    Platform::SetStreamingLocks(false);
    {
        std::map<uint16_t, std::shared_ptr<VideoDecoder>> oldDecoders;
        std::lock_guard lock(m_decoderMutex);
        oldDecoders.swap(m_decoders);
    }
    for (auto& [slot, ds] : m_desktopStreams) m_windows.Remove(MonitorWindowId(slot));
    m_desktopStreams.clear();
    m_lastInputMonitor.clear();
    for (auto& [slot, sc] : m_monitorLayers) m_xr.DestroySwapchain(sc);
    m_monitorLayers.clear();
    m_monitorFresh.clear();
    m_monitorPost.clear();
    m_xr.DestroySwapchain(m_vrSwapchain);
    InvalidateVrPicture();
    m_vrRecovery = {};
    m_vrCodedWidth = m_vrCodedHeight = 0;
    m_vrState = "idle";
    // A new connection starts from nothing: nothing was left behind to stay away from.
    m_vrLeftByUser = false;
    m_vrLastActive = -1e9;
    m_serverInfo = json::object();
    for (auto& g : m_games) g.image.Destroy();
    m_games.clear();
    m_monitors.clear();  // the next PC tells its own
    m_monitorsLaidOut = false;
    m_placedMonitors.clear();
    m_desktopStartPending = false;
    m_desktopStreamsDirty = false;
    m_focusedHost = kPrimaryHost;
    m_keyboard.SetMacMode(false);
    m_primaryAudioMuted = false;
    m_lastClipboardText.clear();
    m_lastClipboardHost = -1;
    m_autoCompanionUntil = 0;
    m_dockPopup = DockPopup::None;
    m_haveLayoutAnchor = false;
    m_emptySpaceClick.Reset();
    EnterMode(Mode::Home);
}

void App::StartScreenshotWatch() {
    m_screenshotThread = std::thread([this] {
        // inotify attaches to shared storage without complaint and then never fires:
        // the folder is a FUSE mount. Poll instead; a screenshot folder is small.
        // Where system screenshots land: PICO uses Pictures/Screenshots, Quest puts them
        // in Oculus/Screenshots, most other devices in DCIM/Screenshots. Watch them all.
        const char* dirs[] = {"/storage/emulated/0/Pictures/Screenshots", "/storage/emulated/0/DCIM/Screenshots",
                              "/storage/emulated/0/Oculus/Screenshots"};
        auto newest = [](const char* dir, std::string& name, int64_t& mtime, bool& opened) {
            opened = false;
            DIR* d = opendir(dir);
            if (!d) return false;
            opened = true;
            bool found = false;
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                const bool image = n.size() > 5 && (n.rfind(".jpeg") == n.size() - 5 ||
                                                     n.rfind(".jpg") == n.size() - 4 ||
                                                     n.rfind(".png") == n.size() - 4);
                if (!image) continue;
                struct stat st{};
                if (fstatat(dirfd(d), e->d_name, &st, 0) != 0) continue;
                if (!found || st.st_mtime > mtime || (st.st_mtime == mtime && n > name)) {
                    name = n;
                    mtime = st.st_mtime;
                    found = true;
                }
            }
            closedir(d);
            return found;
        };
        // Start from what's already in the folders: a fresh app start must not replay history.
        std::string lastName;
        int64_t lastMtime = 0, lastSeenNs = 0;
        bool seeded = false;
        auto seedExisting = [&](bool logDirs) {
            for (const char* dir : dirs) {
                std::string n;
                int64_t t = 0;
                bool opened = false;
                const bool found = newest(dir, n, t, opened);
                if (logDirs) {
                    if (!opened) {
                        if (errno == ENOENT)
                            RC_LOGI("Screenshot: %s doesn't exist yet", dir);
                        else
                            RC_LOGW("Screenshot: can't open %s (errno %d) — is the storage permission granted?", dir,
                                    errno);
                    } else if (!found) {
                        RC_LOGI("Screenshot: %s readable, no images in it yet", dir);
                    }
                }
                if (found && (lastName.empty() || t > lastMtime || (t == lastMtime && n > lastName))) {
                    lastName = std::string(dir) + "/" + n;
                    lastMtime = t;
                }
            }
            seeded = true;
        };
        if (m_autoSendScreenshots.load(std::memory_order_relaxed)) {
            seedExisting(true);
            RC_LOGI("Screenshot: polling %s, %s and %s", dirs[0], dirs[1], dirs[2]);
        } else {
            RC_LOGI("Screenshot: auto-send is off; skipping folder scans until enabled");
        }
        std::string stuckName;  // a file that keeps refusing to be read whole
        int stuckCount = 0;
        while (!m_exit) {
            // Wake often enough to notice shutdown within ~100 ms.
            for (int i = 0; i < 12 && !m_exit; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (m_exit) break;
            if (!m_autoSendScreenshots.load(std::memory_order_relaxed)) {
                seeded = false;
                continue;
            }
            if (!seeded) {
                lastName.clear();
                lastMtime = 0;
                seedExisting(false);
                continue;
            }
            // One at a time: wait for the PC to confirm the last one before sending the next.
            if (m_shotSending) {
                if (rc::NowNs() - m_shotSendingSince < 20'000'000'000LL) continue;
                RC_LOGW("Screenshot: no confirmation after 20 s, sending the next one anyway");
                m_shotSending = false;
            }
            for (const char* dir : dirs) {
                std::string name;
                int64_t mtime = 0;
                bool opened = false;
                if (!newest(dir, name, mtime, opened)) continue;
                const std::string full = std::string(dir) + "/" + name;
                const bool isNew = mtime > lastMtime || (mtime == lastMtime && full > lastName);
                const bool fresh = !(full == lastName && rc::NowNs() - lastSeenNs < 2'000'000'000LL);
                if (!isNew || !fresh) continue;
                // Only remember the file once it has been read whole: the system capture
                // grows it for a moment, and a tick landing inside the write must not
                // mark the screenshot as handled before it ever went out.
                if (SendScreenshot(full, name)) {
                    lastName = full;
                    lastMtime = mtime;
                    lastSeenNs = rc::NowNs();
                    stuckName.clear();
                    stuckCount = 0;
                } else if (full == stuckName && ++stuckCount > 8) {
                    RC_LOGE("Screenshot: giving up on %s after repeated failures", name.c_str());
                    lastName = full;
                    lastMtime = mtime;
                    stuckName.clear();
                    stuckCount = 0;
                } else {
                    stuckName = full;
                }
            }
        }
    });
}

bool App::SendScreenshot(const std::string& path, const std::string& name) {
    if (!m_settings.autoSendScreenshots) {
        RC_LOGW("Screenshot: auto-send is off, not sending %s", name.c_str());
        return true;  // a decision, not a failure: don't keep retrying
    }
    struct stat before{};
    if (stat(path.c_str(), &before) != 0) {
        RC_LOGW("Screenshot: couldn't stat %s", name.c_str());
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        RC_LOGW("Screenshot: couldn't read %s", name.c_str());
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    // A file that grew (or vanished) under us was caught mid-write; the next tick sees it done.
    struct stat after{};
    if (stat(path.c_str(), &after) != 0 || data.size() != size_t(after.st_size) || after.st_size == 0) {
        RC_LOGI("Screenshot: %s still being written (%zu of %lld bytes)", name.c_str(), data.size(),
                after.st_size > 0 ? (long long)after.st_size : (long long)before.st_size);
        return false;
    }
    if (m_client.SendQueueChunks() > 4096) {
        // The link is still draining earlier screenshots: defer rather than pile on.
        RC_LOGW("Screenshot: control queue backed up, deferring %s", name.c_str());
        return false;
    }
    RC_LOGI("Screenshot: sending %s (%zu bytes)", name.c_str(), data.size());
    m_shotSending = true;
    m_shotSendingSince = rc::NowNs();
    m_client.SendControl({{"type", "screenshot.begin"}, {"name", name}, {"size", data.size()}});
    // Paced: a screenshot may take a few seconds, but must not take the control channel from
    // the input and tracking messages that share it. The hex doubles the bytes on the wire, so
    // 600 KB/s of picture is about 10 Mbps there.
    constexpr double kBytesPerSecond = 600.0 * 1024.0;
    const int64_t started = rc::NowNs();
    size_t sent = 0;
    for (size_t off = 0; off < data.size(); off += 262144) {
        const size_t n = std::min<size_t>(262144, data.size() - off);
        m_client.SendControl({{"type", "screenshot.data"}, {"data", rc::HexEncode(data.data() + off, n)}});
        sent += n;
        const int64_t due = started + int64_t(double(sent) / kBytesPerSecond * 1e9);
        while (!m_exit && rc::NowNs() < due) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (m_exit) {
            m_shotSending = false;
            return false;
        }
    }
    m_client.SendControl({{"type", "screenshot.end"}, {"name", name}});
    return true;
}

void App::LaunchSteamVr() {
    m_client.SendControl({{"type", rc::msg::kLaunchSteamVr}});
    if (VrBackdropActive()) {
        EnterMode(Mode::Vr);
        return;
    }
    EnterMode(Mode::LaunchingVr);
}

void App::LaunchGame(const std::string& id) {
    m_client.SendControl({{"type", rc::msg::kLaunchGame}, {"id", id}});
    if (VrBackdropActive()) {
        EnterMode(Mode::Vr);
        return;
    }
    EnterMode(Mode::LaunchingVr);
}

bool App::VrBackdropActive() const {
    return m_mode == Mode::Desktop && m_settings.desktopVrBackground &&
           m_vrState == "running" && m_vrHasFrame && m_vrSwapchain.handle != XR_NULL_HANDLE;
}

void App::SyncVrBackground() {
    if (!m_settings.desktopVrBackground) InvalidateVrPicture();
    if (m_client.GetState() != StreamClient::State::Connected) return;
    json msg = {{"type", rc::msg::kStopVr},
                {"background", m_settings.desktopVrBackground},
                {"bitrateMbps", rc::ClampVrBackdropBitrateMbps(m_settings.desktopVrBitrateMbps)},
                {"fps", rc::kVrBackdropDefaultFps},
                {"blur", rc::ClampVrBackdropBlurScale(m_settings.desktopVrBlur)}};
    m_client.SendControl(msg);
}

float App::TargetVrBackdropBlurPx() const {
    double bitrateKbps = double(rc::ClampVrBackdropBitrateMbps(m_settings.desktopVrBitrateMbps)) * 1000.0;
    double fps = double(rc::kVrBackdropDefaultFps);
    if (m_serverStats.contains("vr") && m_serverStats["vr"].is_object()) {
        const auto& v = m_serverStats["vr"];
        const double targetKbps = v.value("bitrateKbps", 0.0);
        const double actualMbps = v.value("mbps", 0.0);
        if (targetKbps > 0.0) {
            bitrateKbps = actualMbps > 0.2 ? std::min(targetKbps, actualMbps * 1000.0) : targetKbps;
        } else if (actualMbps > 0.2) {
            bitrateKbps = actualMbps * 1000.0;
        }
        const double actualFps = v.value("fps", 0.0);
        if (actualFps >= 5.0) fps = actualFps;
    }
    const uint32_t w = uint32_t(std::max(1, m_vrEyeWidth * 2));
    const uint32_t h = uint32_t(std::max(1, m_vrEyeHeight));
    const float blurAmt = rc::VrBackdropAutoBlur(bitrateKbps, w, h, fps, m_settings.desktopVrBlur);
    return rc::VrBackdropHeadsetBlurPx(blurAmt);
}

void App::StepVrBackdrop(float dt) {
    if (VrBackdropActive()) {
        const float targetBlur = TargetVrBackdropBlurPx();
        if (m_vrBackdropBlend <= 0.001f && !m_vrDrawnBackdrop) m_vrBackdropBlurSmooth = targetBlur;
        m_vrBackdropBlend = Damp(m_vrBackdropBlend, 1.f, 7.f, dt);
        if (m_vrBackdropBlend > 0.995f) m_vrBackdropBlend = 1.f;
        m_vrBackdropBlurSmooth = Damp(m_vrBackdropBlurSmooth, targetBlur, 3.5f, dt);
        return;
    }
    if (m_mode == Mode::Vr && m_vrBackdropBlend > 0.f) {
        m_vrBackdropBlend = Damp(m_vrBackdropBlend, 0.f, 14.f, dt);
        if (m_vrBackdropBlend < 0.01f) m_vrBackdropBlend = 0.f;
        return;
    }
    m_vrBackdropBlend = 0.f;
    m_vrDrawnBackdrop = false;
}

void App::UpdateVrBackdrop() {
    if (m_vrLatched || !m_vrKeptValid || !m_vrSwapchain.handle) return;
    if (VrBackdropActive() || (m_mode == Mode::Vr && m_vrBackdropBlend > 0.f)) {
        const float blurPx = m_vrBackdropBlurSmooth * m_vrBackdropBlend;
        const float brightness = 1.f + (rc::VrBackdropBrightness(m_settings.skyBrightness) - 1.f) * m_vrBackdropBlend;
        if (!m_vrDrawnBackdrop || std::fabs(blurPx - m_vrDrawnBlurPx) > 0.15f ||
            std::fabs(brightness - m_vrDrawnBrightness) > 0.01f) {
            if (const GLuint fbo = AcquireVrImage()) {
                m_scene.DrawKeptBackdrop(fbo, m_vrSwapchain.width, m_vrSwapchain.height, blurPx, brightness);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                if (!ReleaseVrImage()) return;
                glFlush();
                m_vrDrawnBackdrop = true;
                m_vrDrawnBlurPx = blurPx;
                m_vrDrawnBrightness = brightness;
            }
        }
    } else if (m_mode == Mode::Vr && m_vrDrawnBackdrop) {
        if (const GLuint fbo = AcquireVrImage()) {
            if (m_vrUpscaled) m_scene.DrawKeptUpscaled(fbo, m_vrSwapchain.width, m_vrSwapchain.height);
            else m_scene.DrawKept(fbo, m_vrSwapchain.width, m_vrSwapchain.height);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (!ReleaseVrImage()) return;
            glFlush();
            m_vrDrawnBackdrop = false;
            m_vrDrawnBlurPx = 0.f;
            m_vrDrawnBrightness = 1.f;
        }
    }
}

void App::ExitVr(bool byUser) {
    SyncVrBackground();
    // A game that keeps running keeps reporting "running", and a stream restart reports
    // "waiting" and then "running" whenever it happens; none of that is a reason to pull
    // the user back in. When the user asks to leave, stay on the desktop until they ask to
    // go back (the dock's "Back to VR", the Games list and launching SteamVR all go through
    // EnterMode(LaunchingVr) and undo this). Leaving because the game ended is not a choice
    // and pins nothing.
    if (byUser) m_vrLeftByUser = true;
    EnterMode(Mode::Desktop);
}

Pose App::DefaultLayoutAnchor(const Pose& head) {
    return WindowManager::PlaceInFront(head, 0.9f, 0, -0.50f, 0);
}

// Brings the currently shown screens (keeping linked clusters and relative arrangement intact)
// right in front of the user's current gaze, along with the dock and auxiliary panels.
void App::Recenter() {
    m_windows.CancelDrag();
    m_layoutAnchor = DefaultLayoutAnchor(m_head);
    m_haveLayoutAnchor = true;

    auto placePanel = [&](const char* id, const Pose& target, bool animate) {
        Window* pw = m_windows.Find(id);
        if (!pw) return;
        m_placed.insert(id);
        if (animate && pw->visible) m_windows.AnimateWindowTo(*pw, target, pw->widthM, 0.20f);
        else pw->pose = target;
    };
    if (Window* kb = m_windows.Find("keyboard")) kb->roll = 0;
    placePanel("dock", m_layoutAnchor, true);
    placePanel("home", WindowManager::PlaceInFront(m_head, 1.3f, 0, -0.05f), false);
    placePanel("keyboard", m_keyboard.PlaceInFront(m_head), true);
    placePanel("stats", WindowManager::PlaceInFront(m_head, 1.1f, 38.f, 0.18f, 0), true);
    placePanel("notices", WindowManager::PlaceInFront(m_head, 1.0f, 0, 0.40f, 0), false);
    placePanel("launch", WindowManager::PlaceInFront(m_head, 1.0f, 0, -0.18f, 0), false);
    placePanel("vr-overlay", WindowManager::PlaceInFront(m_head, 0.95f, 0, -0.12f, 0), true);

    std::vector<Window*> shown;
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w || !w->visible) continue;
        shown.push_back(w);
    }
    if (!m_monitorsLaidOut || shown.empty()) {
        LayoutMonitors(true);
        return;
    }
    // The screens' middle, seen as one display (two linked ones: their seam), comes straight ahead.
    const Pose groupFrame = m_windows.ViewFrame(shown);
    if (!std::isfinite(groupFrame.position.x) || !std::isfinite(groupFrame.position.y) ||
        !std::isfinite(groupFrame.position.z)) {
        LayoutMonitors(true);
        return;
    }
    const Pose targetCenter = WindowManager::PlaceInFront(m_head, m_settings.screenDistance, 0, 0.04f);
    const Pose delta = targetCenter * groupFrame.Inverse();
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        const Pose targetPose = delta * m_windows.SettledPose(*w);
        const float width = m_windows.SettledWidthM(*w), radius = m_windows.SettledCurveRadius(*w);
        if (w->visible) m_windows.AnimateWindowTo(*w, targetPose, width, 0.20f, radius);
        else w->pose = targetPose;
        if (!d.hostKey.empty() && !d.monitorId.empty())
            CaptureMonitorLayout(m_settings.monitorLayouts[d.hostKey][d.monitorId], m_layoutAnchor, targetPose, width,
                                 radius, w->snapGroup);
    }
    for (auto& [key, p] : m_monitorPlacements) p.pose = delta * p.pose;
    SaveSettings();
}

void App::RecenterWindow(Window& w) {
    auto members = m_windows.ClusterMembers(w);
    if (members.empty()) return;
    if (!m_haveLayoutAnchor) {
        m_layoutAnchor = DefaultLayoutAnchor(m_head);
        m_haveLayoutAnchor = true;
    }
    const Pose targetAnchor = WindowManager::PlaceInFront(m_head, m_settings.screenDistance, 0, 0.02f);
    // A linked cluster is recentered as one display: the middle of it (for two screens, the seam)
    // comes straight ahead, facing the user, rather than the screen whose button was pressed.
    const Pose delta = targetAnchor * m_windows.ViewFrame(members).Inverse();
    for (Window* m : members) {
        const Pose targetPose = delta * m_windows.SettledPose(*m);
        const float width = m_windows.SettledWidthM(*m), radius = m_windows.SettledCurveRadius(*m);
        m_windows.AnimateWindowTo(*m, targetPose, width, 0.20f, radius);
        uint16_t slot = 0;
        if (ParseMonitorWindowId(m->id, slot)) {
            if (auto it = m_desktopStreams.find(slot);
                it != m_desktopStreams.end() && !it->second.hostKey.empty() && !it->second.monitorId.empty()) {
                CaptureMonitorLayout(m_settings.monitorLayouts[it->second.hostKey][it->second.monitorId],
                                     m_layoutAnchor, targetPose, width, radius, m->snapGroup);
            }
        }
    }
    SaveSettings();
    if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
}

void App::RecenterMonitor(const std::string& hostKey, const std::string& monitorId) {
    if (Window* w = MonitorWindow(hostKey, monitorId)) RecenterWindow(*w);
}

void App::OnPhysicalMouseActivity() {
    const bool enabled = m_settings.desktopLaserAutoSleep && m_mode == Mode::Desktop;
    for (int h = 0; h < 2; h++) {
        const auto& st = m_handState[h];
        const bool holding = h == m_dragHand || st.trigger || st.secondary || st.stickClick ||
                             m_windows.Dragging() || m_windows.GripGrabbed(h);
        m_laserSleep[h].ForceSleep(enabled, holding);
    }
}

// The app space moved under us: the user recentered (holding the Meta/PICO button: the runtime
// sends XrEventDataReferenceSpaceChangePending) or XrContext made it again as another type
// (stage <-> local floor). The head didn't move, its coordinates did: `before` is the last
// frame's head in the old space and `after` this frame's in the new one. Carrying every window
// by after * before^-1 keeps it where it was around the user, so the arrangement they made
// survives instead of being laid out again. All these spaces are level, so the change is a turn
// about the vertical and a shift: yaw only, or a tilted head would tip the windows over.
// Two approximations: the runtime may say the space changes a little later (changeTime), and
// the event comes for every space type that moved, not just ours. Then before and after are in
// the same space and the windows follow the head's motion over one frame: a centimetre or two.
void App::FollowSpaceChange(const Pose& before, const Pose& after) {
    // Any direction fixed to the head turns with the space; use one well away from vertical.
    const bool steep = std::fabs(before.Forward().y) > 0.7f;
    auto yaw = [steep](const Pose& p) {
        const Vec3 d = steep ? p.Up() : p.Forward();
        return std::atan2(-d.x, -d.z);
    };
    const Quat turn = Quat::Yaw(yaw(after) - yaw(before));
    const Pose delta{turn, after.position - turn.Rotate(before.position)};
    // Hidden windows too (menus, keyboard, the dock), and places remembered for monitors that
    // aren't streaming now: they're all in the old space's coordinates.
    for (auto& w : m_windows.All()) w->pose = delta * w->pose;
    for (auto& [key, p] : m_monitorPlacements) p.pose = delta * p.pose;
    if (m_haveLayoutAnchor) m_layoutAnchor = delta * m_layoutAnchor;
}

// What tells a monitor apart across reconnections. Not the stream id: that is its place in the
// PC's list (primary first, then left to right), which shifts as monitors come and go. The PC's
// own id for it (\\.\DISPLAY2 on Windows, display-<n> on a Mac) and its name are kept; the PC's
// serverId keeps two PCs' DISPLAY1 apart. A PC that sends no monitor id has the stream id.
std::string App::MonitorKey(const DesktopStreamInfo& d) const {
    const std::string hk = d.hostKey.empty() ? HostKey(d.hostIndex) : d.hostKey;
    if (d.monitorId.empty()) return hk + "/stream-" + std::to_string(d.streamId);
    return hk + "/" + d.monitorId + "/" + d.name;
}

// Before the monitor windows go away or change hands (a disconnect, a new stream list).
void App::RememberMonitors() {
    for (auto& [slot, d] : m_desktopStreams)
        if (const Window* w = m_windows.Find(MonitorWindowId(slot)))
            m_monitorPlacements[MonitorKey(d)] = {m_windows.SettledPose(*w), m_windows.SettledWidthM(*w), w->aspect,
                                                  m_windows.SettledCurveRadius(*w), w->pinned};
}

// Monitors come back where they were this session; only new ones are placed: on the usual arc
// when none comes back, else on the arc beside the others, where there's more room.
void App::PlaceMonitors() {
    const float distance = m_settings.screenDistance;
    auto shape = [&](Window& w) {
        w.curveRadius = m_settings.curvature > 0.02f ? distance / std::max(0.05f, m_settings.curvature) : 0.f;
        w.layerBacked = m_settings.sharpLayers && (w.curveRadius == 0 || m_xr.CylinderLayers());
    };
    Vec3 fwd = m_head.Forward();
    fwd.y = 0;
    fwd = Normalize(fwd);
    const Vec3 right{-fwd.z, 0, fwd.x};
    float leftEdge = 1e9f, rightEdge = -1e9f;  // of those placed, in metres along the arc, right +
    std::vector<Window*> fresh;
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        auto it = m_monitorPlacements.find(MonitorKey(d));
        if (it == m_monitorPlacements.end()) {
            w->pinned = false;
            fresh.push_back(w);
            continue;
        }
        const MonitorPlacement& p = it->second;
        w->pose = p.pose;
        // Turned on its side since: as tall as it was wide.
        w->widthM = (w->aspect > 1.f) == (p.aspect > 1.f) ? p.widthM : p.widthM * p.aspect;
        w->pinned = false;
        shape(*w);
        if (w->curveRadius > 0 && p.curveRadius > 0) w->curveRadius = p.curveRadius;
        const Vec3 to = w->pose.position - m_head.position;
        const float ahead = Dot(to, fwd), across = Dot(to, right);
        const float angle = std::atan2(across, ahead);
        const float half = w->widthM / 2 / std::max(0.2f, std::sqrt(ahead * ahead + across * across));
        leftEdge = std::min(leftEdge, (angle - half) * distance);
        rightEdge = std::max(rightEdge, (angle + half) * distance);
    }
    if (fresh.empty()) return;
    if (fresh.size() == m_desktopStreams.size()) {
        LayoutMonitors(true);
        return;
    }
    const float width = 1.45f * distance / 1.35f;  // as LayoutMonitors
    const float gapM = 0.06f;
    for (Window* w : fresh) {
        w->widthM = w->aspect > 1.f ? width / w->aspect : width;
        shape(*w);
        float centre;
        if (rightEdge <= -leftEdge) {
            centre = rightEdge + gapM + w->widthM / 2;
            rightEdge += gapM + w->widthM;
        } else {
            centre = leftEdge - gapM - w->widthM / 2;
            leftEdge -= gapM + w->widthM;
        }
        w->pose = WindowManager::PlaceInFront(m_head, distance, centre / distance * 180.f / kPi, 0.05f);
    }
}

void App::UpdateScreenShape(float previousDistance, float previousCurvature) {
    const float distance = m_settings.screenDistance;
    const float ratio = distance / std::max(0.2f, previousDistance);
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        // Only a new curvature resets the radius; any other setting on the page keeps it, so a
        // linked cluster resized as one body (its radii scaled with it) keeps its shape.
        if (m_settings.curvature != previousCurvature || (w->curveRadius > 0) != (m_settings.curvature > 0.02f))
            w->curveRadius = m_settings.curvature > 0.02f ? distance / std::max(0.05f, m_settings.curvature) : 0.f;
        else if (distance != previousDistance)
            w->curveRadius *= ratio;
        w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
        if (distance != previousDistance) {
            // Slide along the line from the head, so the arrangement keeps its shape.
            const Vec3 from = w->pose.position - m_head.position;
            w->pose.position = m_head.position + from * ratio;
            w->widthM *= ratio;
        }
    }
    // What's kept for this PC follows (written with the settings that changed this).
    CaptureMonitorLayouts(false);
}

void App::RetryConnection() {
    if (!m_haveLast) return;
    m_problem.clear();
    if (m_lastIsCloud) ConnectCloud(m_lastCloud);
    else ConnectLan(m_lastLan);
}

// A connection that dropped by itself gets a few chances before the user has to act.
void App::ReconnectTick() {
    if (!Reconnecting() || m_time - m_lastRetry < 4.f) return;
    m_lastRetry = m_time;
    m_retryAttempt++;
    RetryConnection();
}

void App::SetManualPc(const std::string& address) {
    m_settings.manualPc = address;
    SaveSettings();
    rc::NetAddress a;
    if (rc::NetAddress::Parse(address, rc::kDiscoveryPort, a)) m_discovery.AddProbeTarget(a);
}

float App::TimeOnHomeWithoutPcs(bool noPcs) {
    if (!noPcs) m_noPcsSince = -1;
    else if (m_noPcsSince < 0) m_noPcsSince = m_time;
    return noPcs ? float(m_time - m_noPcsSince) : 0.f;
}

void App::ApplyAccessibility() {
    theme::SetHighContrast(m_settings.highContrast);
    for (const auto& w : m_windows.All()) {
        if (w->kind == WindowKind::Ui && !w->twoHands) {  // (the keyboard has its own size, from its resize corner)
            if (w->baseWidthM <= 0) w->baseWidthM = w->widthM;
            w->widthM = w->baseWidthM * std::min(m_settings.uiScale, 1.3f);
            w->needsRedraw = true;
        }
    }
}

void App::SendKey(uint16_t vk, bool down) {
    StreamClient* c = HostClient(m_focusedHost);
    if (!c || c->GetState() != StreamClient::State::Connected) c = &m_client;
    c->SendControl({{"type", rc::msg::kKey}, {"vk", vk}, {"down", down}});
}

void App::SendKeyChord(const uint16_t* vks, size_t count) {
    for (size_t i = 0; i < count; i++) SendKey(vks[i], true);
    for (size_t i = count; i-- > 0;) SendKey(vks[i], false);
}

void App::SetMicMuted(bool muted) {
    m_micMuted = muted;
    m_mic.SetMuted(muted);
}

void App::SendText(const std::string& text, bool asKey) {
    StreamClient* c = HostClient(m_focusedHost);
    if (!c || c->GetState() != StreamClient::State::Connected) c = &m_client;
    c->SendControl({{"type", rc::msg::kText}, {"text", text}, {"asKey", asKey}});
}

void App::PostNotice(const std::string& text, const std::string& level, const std::string& action) {
    // An error, or one with something to do, stays until it's answered.
    m_notices.push_back({text, level, action, 0, !action.empty() || level == "error" ? 3600.f : level == "warning" ? 10.f : 6.f});
    if (m_settings.readAloud) Platform::Speak(text);
    while (m_notices.size() > 3) m_notices.pop_front();
    ToggleWindow("notices", true);
}

void App::DismissNotice() {
    if (!m_notices.empty()) m_notices.pop_back();
    if (m_notices.empty()) ToggleWindow("notices", false);
}

const Texture& App::EnvironmentThumbnail(const std::string& key) {
    auto it = m_envThumbnails.find(key);
    if (it != m_envThumbnails.end()) return it->second;
    Texture& t = m_envThumbnails[key];
    std::vector<uint8_t> bytes;
    if (m_assets.Read(("ui/env-" + key + ".png").c_str(), bytes)) LoadImageTexture(bytes, 4, true, true, t);
    return t;
}

void App::RunAction(const std::string& action) {
    if (action == "vr.retry") {
        LaunchSteamVr();
    } else if (action == "vr.restartSteamVR") {
        m_client.SendControl({{"type", action}});
        EnterMode(Mode::LaunchingVr);
    } else if (action == "app.storage") {
        Platform::OpenStorageSettings();
    } else if (!action.empty()) {
        m_client.SendControl({{"type", action}});
    }
}

void App::RequestGames() {
    m_gamesRequestedAt = m_time;
    m_gamesAnswered = false;
    m_client.SendControl({{"type", rc::msg::kListGames}});
}

void App::RequestGameImage(GameInfo& g) {
    if (g.imageRequested || !g.hasImage) return;
    g.imageRequested = true;
    m_client.SendControl({{"type", "games.image"}, {"id", g.id}});
}

std::string App::VrStateText() const {
    if (m_vrState == "launching") return m_vrProducer == "openxr" ? Tr("vrState.startingGame") : Tr("vrState.startingSteamvr");
    if (m_vrState == "running") return m_vrApp.empty() ? Tr("vrState.running") : m_vrApp;
    if (m_vrState == "error") return Tr("vrState.error");
    return Tr("vrState.ready");
}

bool App::IsVisible(const std::string& id) {
    Window* w = m_windows.Find(id);
    return w && w->visible;
}

Pose App::KeyboardOpenPose(Window& keyboard) {
    if (m_mode != Mode::Desktop) return m_keyboard.PlaceInFront(m_head);
    std::vector<const Window*> monitors;
    const Window* last = nullptr;
    for (const auto& [slot, stream] : m_desktopStreams) {
        const Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        monitors.push_back(w);
        if (MonitorKey(stream) == m_lastInputMonitor) last = w;
    }
    const Window* monitor = KeyboardMonitor(m_head, monitors, last);
    if (!monitor) return m_keyboard.PlaceInFront(m_head);
    m_keyboard.Size(keyboard);  // actual layout and user scale, even on first open
    return m_keyboard.PlaceBelow(m_head, *monitor, m_windows.Find("dock"), keyboard.HeightM());
}

void App::ToggleWindow(const std::string& id, bool show) {
    Window* w = m_windows.Find(id);
    if (!w) return;
    if (show && !w->visible) {
        // Re-open in front of the user if it's far behind them or drifted away.
        const Vec3 deltaPos = w->pose.position - m_head.position;
        const float dist = Length(deltaPos);
        const bool badPos = dist < 0.05f || dist > 3.0f;
        const Vec3 toWin = badPos ? Vec3{0, 0, 1} : deltaPos * (1.f / dist);
        // Transient panels always open where the user is looking; the dock and stats keep
        // their own slot while nearby in view so they never stack on top of each other.
        const bool transient = id == "home" || id == "keyboard" || id == "vr-overlay" || id == "notices" || id == "launch";
        if (transient || !m_placed.count(id) || badPos || Dot(toWin, m_head.Forward()) < 0.3f) {
            if (id == "keyboard") {
                w->roll = 0;
                const Pose pose = KeyboardOpenPose(*w);
                m_windows.AnimateWindowTo(*w, pose, w->widthM, 0);  // cancel any unfinished recenter
            }
            else if (id == "dock")
                w->pose = DefaultLayoutAnchor(m_head);
            else if (id == "stats")
                w->pose = WindowManager::PlaceInFront(m_head, 1.1f, 38.f, 0.18f, 0);
            else if (id == "notices")
                w->pose = WindowManager::PlaceInFront(m_head, 1.0f, 0, 0.40f, 0);  // above the main panel, not over it
            else if (id == "launch")
                w->pose = WindowManager::PlaceInFront(m_head, 1.0f, 0, -0.18f, 0);
            else if (id == "vr-overlay")
                w->pose = WindowManager::PlaceInFront(m_head, 0.95f, 0, -0.12f, 0);
            else
                w->pose = WindowManager::PlaceInFront(m_head, 1.3f, 0, -0.05f, 0);
            m_placed.insert(id);
            w->appear = 0;
        }
    }
    w->visible = show;
    // In VR the controllers go to RinCast instead of the game while it's open, however it closes.
    if (id == "vr-overlay") m_vrOverlay = show && m_mode == Mode::Vr;
}

void App::ToggleStats() {
    m_settings.showStats = !m_settings.showStats;
    SaveSettings();
    ToggleWindow("stats", m_settings.showStats && m_mode != Mode::Home);
}

void App::ShowMonitors(bool show) {
    m_monitorsVisible = show;
    for (auto& [slot, ds] : m_desktopStreams)
        if (Window* w = m_windows.Find(MonitorWindowId(slot)))
            w->visible = show && m_mode == Mode::Desktop && MonitorShown(ds.hostKey, ds.monitorId);
}

// ---------------------------------------------------------------------------
// Monitors and multi-host companions
// ---------------------------------------------------------------------------

// The PC's own id; its name only for a PC that never said it.
std::string App::PcKey() const {
    std::string key = m_serverInfo.value("serverId", "");
    if (key.empty()) key = m_settings.lastPc;
    if (key.empty()) key = "name:" + const_cast<StreamClient&>(m_client).ServerName();
    return key;
}

std::string App::HostKey(int hostIndex) const {
    if (hostIndex == kPrimaryHost) return PcKey();
    const CompanionHost* c = FindCompanion(hostIndex);
    if (!c) return {};
    std::string key = c->serverInfo.value("serverId", "");
    if (key.empty()) key = c->serverId;
    if (key.empty()) key = "name:" + c->name;
    return key;
}

App::CompanionHost* App::FindCompanion(int hostIndex) {
    const int idx = hostIndex - 1;
    if (idx < 0 || idx >= kMaxCompanions) return nullptr;
    return m_companionSlots[size_t(idx)].get();
}

const App::CompanionHost* App::FindCompanion(int hostIndex) const {
    const int idx = hostIndex - 1;
    if (idx < 0 || idx >= kMaxCompanions) return nullptr;
    return m_companionSlots[size_t(idx)].get();
}

StreamClient* App::HostClient(int hostIndex) {
    if (hostIndex == kPrimaryHost) return &m_client;
    CompanionHost* c = FindCompanion(hostIndex);
    return c ? &c->client : nullptr;
}

const StreamClient* App::HostClient(int hostIndex) const {
    if (hostIndex == kPrimaryHost) return &m_client;
    const CompanionHost* c = FindCompanion(hostIndex);
    return c ? &c->client : nullptr;
}

HostOs App::HostOsOf(int hostIndex) const {
    if (hostIndex == kPrimaryHost) return DetectHostOs(m_serverInfo.value("os", ""));
    const CompanionHost* c = FindCompanion(hostIndex);
    if (!c) return HostOs::Unknown;
    const std::string os = c->serverInfo.value("os", c->os);
    return DetectHostOs(os);
}

std::string App::HostNameOf(int hostIndex) const {
    if (hostIndex == kPrimaryHost) {
        std::string n = m_serverInfo.value("pcName", "");
        return n.empty() ? const_cast<StreamClient&>(m_client).ServerName() : n;
    }
    const CompanionHost* c = FindCompanion(hostIndex);
    if (!c) return {};
    std::string n = c->serverInfo.value("pcName", "");
    return n.empty() ? c->name : n;
}

bool App::HostAudioMuted(int hostIndex) const {
    if (hostIndex == kPrimaryHost) return m_primaryAudioMuted;
    const CompanionHost* c = FindCompanion(hostIndex);
    return c ? c->audioMuted : true;
}

void App::SetHostAudioMuted(int hostIndex, bool muted) {
    if (hostIndex == kPrimaryHost) {
        m_primaryAudioMuted = muted;
    } else if (CompanionHost* c = FindCompanion(hostIndex)) {
        c->audioMuted = muted;
        if (c->client.GetState() == StreamClient::State::Connected)
            c->client.SendControl({{"type", rc::msg::kUpdateSettings}, {"settings", CompanionSettingsForPc(*c)}});
    }
    UpdateAudioChannels();
}

void App::UpdateAudioChannels() {
    m_audio.SetChannelVolume(0, m_settings.volume);
    m_audio.SetChannelMuted(0, m_primaryAudioMuted || !m_settings.streamAudio);
    m_mic.SetGain(m_settings.micVolume);
    for (int i = 0; i < kMaxCompanions; ++i) {
        const auto& c = m_companionSlots[size_t(i)];
        const int ch = i + 1;
        m_audio.SetChannelVolume(ch, m_settings.companionVolume);
        m_audio.SetChannelMuted(ch, !c || c->audioMuted || !m_settings.companionAudio);
    }
}

void App::SetFocusedHost(int hostIndex) {
    if (hostIndex != kPrimaryHost) {
        const CompanionHost* c = FindCompanion(hostIndex);
        if (!c || c->client.GetState() != StreamClient::State::Connected) hostIndex = kPrimaryHost;
    }
    if (m_focusedHost == hostIndex) return;
    m_focusedHost = hostIndex;
    m_keyboard.SetMacMode(FocusedHostOs() == HostOs::MacOS);
}

void App::CycleFocusedHost() {
    std::vector<int> hosts{kPrimaryHost};
    for (const auto& c : m_companionSlots) {
        if (c && c->client.GetState() == StreamClient::State::Connected) hosts.push_back(c->hostIndex);
    }
    auto it = std::find(hosts.begin(), hosts.end(), m_focusedHost);
    if (it == hosts.end() || std::next(it) == hosts.end()) SetFocusedHost(hosts.front());
    else SetFocusedHost(*std::next(it));
}

bool App::HasCompanions() const {
    for (const auto& c : m_companionSlots)
        if (c) return true;
    return false;
}

bool App::IsHostConnectedOrConnecting(const std::string& serverId) const {
    if (serverId.empty()) return false;
    if (PcKey() == serverId && m_client.GetState() != StreamClient::State::Idle &&
        m_client.GetState() != StreamClient::State::Failed)
        return true;
    for (const auto& c : m_companionSlots) {
        if (!c) continue;
        if (c->serverId == serverId || c->serverInfo.value("serverId", "") == serverId) return true;
    }
    return false;
}

std::vector<App::HostSummary> App::ConnectedHosts() {
    std::vector<HostSummary> out;
    HostSummary p;
    p.hostIndex = kPrimaryHost;
    p.hostKey = PcKey();
    p.serverId = m_serverInfo.value("serverId", m_settings.lastPc);
    p.name = HostNameOf(kPrimaryHost);
    p.os = HostOsOf(kPrimaryHost);
    p.state = m_client.GetState();
    p.statusText = m_client.StatusText();
    p.rttMs = m_client.Stats().rttMs;
    p.audioMuted = m_primaryAudioMuted;
    p.monitors = m_monitors;
    out.push_back(std::move(p));
    for (const auto& c : m_companionSlots) {
        if (!c) continue;
        HostSummary s;
        s.hostIndex = c->hostIndex;
        s.hostKey = HostKey(c->hostIndex);
        s.serverId = c->serverInfo.value("serverId", c->serverId);
        s.name = HostNameOf(c->hostIndex);
        s.os = HostOsOf(c->hostIndex);
        s.state = c->client.GetState();
        s.statusText = c->client.StatusText();
        s.problem = c->problem;
        s.rttMs = c->client.Stats().rttMs;
        s.audioMuted = c->audioMuted;
        s.monitors = c->monitors;
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<MonitorInfo> App::Monitors() const {
    std::vector<MonitorInfo> all = m_monitors;
    for (const auto& c : m_companionSlots) {
        if (c) all.insert(all.end(), c->monitors.begin(), c->monitors.end());
    }
    return all;
}

Window* App::MonitorWindow(const std::string& hostKey, const std::string& monitorId) {
    for (auto& [slot, d] : m_desktopStreams)
        if (d.hostKey == hostKey && d.monitorId == monitorId) return m_windows.Find(MonitorWindowId(slot));
    return nullptr;
}

bool App::MonitorShown(const std::string& hostKey, const std::string& monitorId) {
    auto& saved = m_settings.monitorLayouts;
    const auto pc = saved.find(hostKey);
    if (pc == saved.end()) return true;
    const auto it = pc->second.find(monitorId);
    return it == pc->second.end() || it->second.visible;
}

bool App::MonitorStreaming(const std::string& hostKey, const std::string& monitorId) const {
    for (auto& [slot, d] : m_desktopStreams)
        if (d.hostKey == hostKey && d.monitorId == monitorId) return true;
    return false;
}

bool App::MonitorStreaming(const std::string& monitorId) const {
    return MonitorStreaming(PcKey(), monitorId);
}

void App::SetMonitorShown(const std::string& hostKey, const std::string& monitorId, bool shown) {
    if (hostKey.empty() || monitorId.empty() || MonitorShown(hostKey, monitorId) == shown) return;
    // Where it is now is where it comes back.
    if (!shown && m_monitorsLaidOut) CaptureMonitorLayouts(false);
    m_settings.monitorLayouts[hostKey][monitorId].visible = shown;
    SaveSettings();
    if (Window* w = MonitorWindow(hostKey, monitorId); w && !shown) w->visible = false;  // at once; the stream stops shortly
    // Asked for at the start of the next frame: this runs from inside window updates and
    // drawing, and a few changes at once (Show all) are one request.
    if (hostKey == PcKey()) {
        m_desktopStreamsDirty = true;
    } else {
        for (auto& c : m_companionSlots)
            if (c && HostKey(c->hostIndex) == hostKey) c->desktopStreamsDirty = true;
    }
}

void App::ShowAllMonitors() {
    bool changed = false;
    auto unhide = [&](const std::string& hk, bool* dirtyFlag) {
        auto pc = m_settings.monitorLayouts.find(hk);
        if (pc == m_settings.monitorLayouts.end()) return;
        for (auto& [id, m] : pc->second) {
            if (!m.visible) {
                m.visible = true;
                changed = true;
                *dirtyFlag = true;
            }
        }
    };
    unhide(PcKey(), &m_desktopStreamsDirty);
    for (auto& c : m_companionSlots)
        if (c) unhide(HostKey(c->hostIndex), &c->desktopStreamsDirty);
    if (!changed) return;
    SaveSettings();
    if (!m_monitorsVisible) ShowMonitors(true);
}

void App::ResetMonitorLayout() {
    m_monitorPlacements.clear();
    for (auto& [slot, d] : m_desktopStreams) {
        if (Window* w = m_windows.Find(MonitorWindowId(slot))) w->snapGroup = 0;
    }
    auto clearHost = [&](const std::string& hk) {
        auto pc = m_settings.monitorLayouts.find(hk);
        if (pc == m_settings.monitorLayouts.end()) return;
        for (auto it = pc->second.begin(); it != pc->second.end();) {
            it->second.hasLayout = false;
            it->second.snapGroup = 0;
            if (it->second.visible) it = pc->second.erase(it);  // nothing left worth keeping
            else ++it;
        }
        if (pc->second.empty()) m_settings.monitorLayouts.erase(pc);
    };
    clearHost(PcKey());
    for (const auto& c : m_companionSlots)
        if (c) clearHost(HostKey(c->hostIndex));
    SaveSettings();
    LayoutMonitors(true);
}

void App::StartDesktopStreams(int hostIndex) {
    const std::string hk = HostKey(hostIndex);
    if (hk.empty()) return;
    StreamClient* client = HostClient(hostIndex);
    if (!client || client->GetState() != StreamClient::State::Connected) return;
    std::vector<MonitorInfo>* monitorsPtr = nullptr;
    bool* pendingPtr = nullptr;
    if (hostIndex == kPrimaryHost) {
        monitorsPtr = &m_monitors;
        pendingPtr = &m_desktopStartPending;
    } else if (CompanionHost* c = FindCompanion(hostIndex)) {
        monitorsPtr = &c->monitors;
        pendingPtr = &c->desktopStartPending;
    } else {
        return;
    }
    *pendingPtr = false;
    const auto pc = m_settings.monitorLayouts.find(hk);
    const auto* saved = pc == m_settings.monitorLayouts.end() ? nullptr : &pc->second;
    bool anyHidden = false;
    if (saved)
        for (auto& [id, m] : *saved) anyHidden |= !m.visible;
    // Nothing hidden: all of them, whatever the PC has now (also for PCs before the list).
    if (!anyHidden) {
        client->SendControl({{"type", rc::msg::kStartDesktop}});
        return;
    }
    // Which to leave out needs the PC's list of monitors; it comes right after connecting.
    if (monitorsPtr->empty()) {
        *pendingPtr = true;
        return;
    }
    std::vector<std::string> all;
    for (const auto& m : *monitorsPtr) all.push_back(m.id);
    const std::vector<std::string> visible = VisibleMonitorIds(saved, all);
    if (visible.empty()) {
        // An empty list means "all" to the PC: stop instead, and let the windows go here.
        client->SendControl({{"type", rc::msg::kStopDesktop}});
        ConfigureDesktopStreams(hostIndex, json::array());
        return;
    }
    client->SendControl({{"type", rc::msg::kStartDesktop}, {"monitors", visible}});
}

void App::CaptureMonitorLayouts(bool save) {
    if (!m_monitorsLaidOut) return;
    if (!m_haveLayoutAnchor) {
        m_layoutAnchor = DefaultLayoutAnchor(m_head);
        m_haveLayoutAnchor = true;
    }
    bool any = false;
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        const std::string placedKey = d.hostKey + "/" + d.monitorId;
        if (!w || d.hostKey.empty() || d.monitorId.empty() || !m_placedMonitors.count(placedKey)) continue;
        CaptureMonitorLayout(m_settings.monitorLayouts[d.hostKey][d.monitorId], m_layoutAnchor, m_windows.SettledPose(*w),
                             m_windows.SettledWidthM(*w), m_windows.SettledCurveRadius(*w), w->snapGroup);
        any = true;
    }
    if (any && save) SaveSettings();
}

void App::OnWindowDragEnd(Window& w) {
    // A monitor moved or resized (the dock moves independently of monitors).
    if (w.id.rfind("monitor-", 0) == 0) CaptureMonitorLayouts(true);
}

void App::OnWindowClose(Window& w) {
    uint16_t slot = 0;
    if (!ParseMonitorWindowId(w.id, slot)) return;
    auto it = m_desktopStreams.find(slot);
    if (it == m_desktopStreams.end()) return;
    const std::string hostKey = it->second.hostKey;
    const std::string monitorId = it->second.monitorId;
    SetMonitorShown(hostKey, monitorId, false);
    bool anyShown = false;
    for (const auto& m : Monitors()) anyShown |= MonitorShown(m.hostKey, m.id);
    if (!Monitors().empty() && !anyShown) PostNotice(Tr("notice.allScreensHidden"), "info");
}

void App::ToggleDockPopup(DockPopup popup, float anchorX) {
    m_dockPopup = m_dockPopup == popup ? DockPopup::None : popup;
    m_dockPopupAnchor = anchorX;
    UpdateDockPopup();
}

// Just above the dock, under the button that opened it, as long as the dock is there.
void App::UpdateDockPopup() {
    if (m_desktopStreamsDirty && m_mode == Mode::Desktop) StartDesktopStreams(kPrimaryHost);
    m_desktopStreamsDirty = false;
    for (auto& c : m_companionSlots) {
        if (c && c->desktopStreamsDirty && m_mode == Mode::Desktop) StartDesktopStreams(c->hostIndex);
        if (c) c->desktopStreamsDirty = false;
    }
    Window* popup = m_windows.Find("dock-popup");
    Window* dock = m_windows.Find("dock");
    if (!popup || !dock) return;
    if (m_mode != Mode::Desktop || !dock->visible) m_dockPopup = DockPopup::None;
    if (m_dockPopup == DockPopup::None) {
        popup->visible = false;
        return;
    }
    int cw = 560, ch = HasCompanions() ? 610 : 410;  // the audio popup
    if (m_dockPopup == DockPopup::Shortcuts) cw = 640, ch = HasCompanions() ? 336 : 300;
    if (m_dockPopup == DockPopup::Monitors) {
        cw = 640;
        const auto hosts = ConnectedHosts();
        const int monCount = int(Monitors().size());
        int lanCandidates = 0;
        if (hosts.size() <= size_t(kMaxCompanions)) {
            for (const auto& pc : m_discovery.List()) {
                if (!IsHostConnectedOrConnecting(pc.serverId) && !pc.busy) lanCandidates++;
            }
        }
        const int rows = std::max(1, monCount) + (HasCompanions() ? int(hosts.size()) : 0);
        ch = 160 + rows * 68 + (lanCandidates > 0 ? 48 + std::min(lanCandidates, 2) * 64 : 0);
        ch = std::clamp(ch, 240, 660);
    }
    if (popup->canvasW != cw || popup->canvasH != ch) {
        popup->canvasW = cw;
        popup->canvasH = ch;
        popup->aspect = float(ch) / float(cw);
        popup->needsRedraw = true;
    }
    // The dock's scale, so its text is the same size.
    const float mPerPx = dock->widthM / float(dock->canvasW);
    popup->widthM = cw * mPerPx;
    float x = (m_dockPopupAnchor - dock->canvasW / 2.f) * mPerPx;
    const float room = std::max(0.f, (dock->widthM - popup->widthM) / 2);
    x = std::clamp(x, -room, room);
    const float y = dock->HeightM() / 2 + 0.02f + popup->HeightM() / 2;
    popup->pose = {dock->pose.orientation, dock->pose.Transform({x, y, 0.004f})};
    popup->roll = 0;
    if (!popup->visible) popup->appear = 0;
    popup->visible = true;
}

void App::SummonDock(int hand) {
    if (m_mode != Mode::Desktop) return;
    Window* dock = m_windows.Find("dock");
    if (!dock) return;
    const Pose target = DefaultLayoutAnchor(m_head);
    const Vec3 toDock = dock->pose.position - m_head.position;
    const float dist = Length(toDock);
    const bool inView = m_placed.count("dock") && dist > 0.1f && dist < 3.0f &&
                        Dot(toDock * (1.f / dist), m_head.Forward()) >= 0.55f;
    if (!dock->visible) {
        if (!inView) {
            dock->pose = target;
            m_placed.insert("dock");
        }
        dock->appear = 0;
        dock->visible = true;
    } else if (!inView) {
        m_windows.AnimateWindowTo(*dock, target, dock->widthM, 0.20f);
        m_placed.insert("dock");
    } else {
        return;
    }
    if (hand >= 0 && m_settings.haptics) m_input.Vibrate(hand, 0.2f, 0.015f);
    if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
}

// ---------------------------------------------------------------------------
// Modes
// ---------------------------------------------------------------------------

void App::EnterMode(Mode m) {
    if (m == m_mode) return;
    RC_LOGI("Mode %d -> %d", int(m_mode), int(m));
    const Mode prev = m_mode;
    m_mode = m;
    m_modeTime = 0;
    m_emptySpaceClick.Reset();
    ApplyPerformanceLevels();
    switch (m) {
        case Mode::Home:
            for (auto& w : m_windows.All()) w->visible = false;
            for (auto& f : m_frozenHand) f = {};
            ToggleWindow("home", true);
            m_warp = 0;
            m_arrival = 0;
            break;
        case Mode::Connecting:
            ToggleWindow("home", true);
            break;
        case Mode::Desktop:
            ToggleWindow("home", false);
            ToggleWindow("launch", false);
            ToggleWindow("vr-overlay", false);
            ToggleWindow("dock", true);
            if (m_settings.showStats) ToggleWindow("stats", true);
            m_arrival = 0;
            if (prev == Mode::Vr || prev == Mode::LaunchingVr) {
                StartDesktopStreams(kPrimaryHost);
                for (const auto& c : m_companionSlots)
                    if (c && c->client.GetState() == StreamClient::State::Connected) StartDesktopStreams(c->hostIndex);
            }
            ShowMonitors(m_monitorsVisible);
            break;
        case Mode::LaunchingVr:
            // Going back to VR is the user's own doing (deck, Games list, SteamVR): whatever
            // they left before is no longer a reason to stay on the desktop.
            m_vrLeftByUser = false;
            // Everything floats away; hyperspace takes over.
            for (auto& w : m_windows.All())
                if (w->id != "notices") w->visible = false;
            m_tunnelOrientation = Quat::Yaw(std::atan2(-m_head.Forward().x, -m_head.Forward().z));
            m_warpSpeed = 0.15f;
            m_arrival = 0;
            // Wait for a new picture, not the one from when VR was left.
            InvalidateVrPicture();
            m_vrNoPicture = 0;
            // The desktop isn't shown in VR: stop its streams and free their decoders before the
            // VR decoder starts. A Quest 2 doesn't have the decoding hardware for both at once, and
            // the bandwidth is the game's. Leaving VR starts the desktop again.
            m_client.SendControl({{"type", rc::msg::kStopDesktop}});
            for (const auto& c : m_companionSlots)
                if (c && c->client.GetState() == StreamClient::State::Connected)
                    c->client.SendControl({{"type", rc::msg::kStopDesktop}});
            {
                std::shared_ptr<VideoDecoder> vrDec;
                {
                    std::lock_guard lock(m_decoderMutex);
                    auto it = m_decoders.find(rc::kVrStreamId);
                    if (it != m_decoders.end()) vrDec = it->second;
                }
                if (vrDec) {
                    vrDec->SetTargetQueue(m_queueWanted);
                    vrDec->DropExcess(size_t(std::max(1, m_queueWanted)));
                }
            }
            {
                std::vector<std::shared_ptr<VideoDecoder>> removed;
                std::lock_guard lock(m_decoderMutex);
                for (auto it = m_decoders.begin(); it != m_decoders.end();) {
                    if (it->first != rc::kVrStreamId) {
                        removed.push_back(std::move(it->second));
                        it = m_decoders.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            m_client.SendControl({{"type", rc::msg::kStartVr}});
            ToggleWindow("launch", true);
            break;
        case Mode::Vr: {
            const bool seamlessFromBackdrop =
                prev == Mode::Desktop && m_settings.desktopVrBackground && m_vrHasFrame &&
                m_vrSwapchain.handle != XR_NULL_HANDLE;
            m_vrLeftByUser = false;
            m_vrNoPicture = 0;
            m_motionMoves = false;
            if (seamlessFromBackdrop) {
                // Already looking at the live VR world behind the desktop: skip the hyperspace
                // tunnel and smoothly clear the backdrop blur/dimming as full-rate VR resumes.
                m_arrival = 1.f;
                m_warp = 0.f;
                m_warpSpeed = 0.f;
            } else {
                m_vrBackdropBlend = 0.f;
                m_vrDrawnBackdrop = false;
            }
            for (auto& w : m_windows.All()) {
                w->visible = false;
                if (w->kind == WindowKind::Video) {
                    w->videoReady = false;
                    w->videoTexture = 0;
                    w->appear = 0.f;
                }
            }
            // The performance overlay stays if it's on: it's in a game that it's wanted most.
            if (m_settings.showStats) ToggleWindow("stats", true);
            // Free bandwidth and desktop decoders for the game.
            m_client.SendControl({{"type", rc::msg::kStopDesktop}});
            for (const auto& c : m_companionSlots)
                if (c && c->client.GetState() == StreamClient::State::Connected)
                    c->client.SendControl({{"type", rc::msg::kStopDesktop}});
            {
                std::shared_ptr<VideoDecoder> vrDec;
                std::vector<std::shared_ptr<VideoDecoder>> removed;
                {
                    std::lock_guard lock(m_decoderMutex);
                    for (auto it = m_decoders.begin(); it != m_decoders.end();) {
                        if (it->first == rc::kVrStreamId) {
                            vrDec = it->second;
                            ++it;
                        } else {
                            removed.push_back(std::move(it->second));
                            it = m_decoders.erase(it);
                        }
                    }
                }
                if (vrDec) {
                    vrDec->SetTargetQueue(m_queueWanted);
                    vrDec->DropExcess(size_t(std::max(1, m_queueWanted)));
                }
            }
            if (m_settings.vrMenuHints < 3) {
                m_settings.vrMenuHints++;
                SaveSettings();
                PostNotice(Tr(m_settings.menuSwitchesMode ? "notice.menuHintSwitch" : "notice.menuHint"), "info");
            }
            break;
        }
    }
}

// Developer hooks for testing without controllers (e.g. in an emulator):
//   adb shell setprop debug.rincast.ui home,keyboard       windows to show (others are hidden)
//   adb shell setprop debug.rincast.tab 2                  page of the main panel
//   adb shell setprop debug.rincast.pc 10.0.2.2            extra PC address to probe
// And for measuring a VR stream's timing against the headset's log ("VR frame timing", "VR
// frame arrival"), changed while it runs:
//   adb shell setprop debug.rincast.prelatch_ms 1          that much extra work before the game's
//                                                          picture is picked up (0 to 5 ms): does
//                                                          the headset wake the app earlier for it?
//   adb shell setprop debug.rincast.slip 0                 never ask the PC to let waiting pictures
//                                                          run out (SteamVR games), so one is always
//                                                          kept waiting; on by default, for A/B tests
//   adb shell setprop debug.rincast.pose_hold 0            send poses as soon as they are located,
//                                                          not held back for SteamVR's pickup
//   adb shell setprop debug.rincast.pose_dual 0            disable early safety pose backup (single
//                                                          pose per frame)
// On Linux the same come from the environment: DEBUG_RINCAST_PC, DEBUG_RINCAST_TAB, DEBUG_RINCAST_UI,
// DEBUG_RINCAST_PRELATCH_MS, DEBUG_RINCAST_SLIP, DEBUG_RINCAST_POSE_HOLD, DEBUG_RINCAST_POSE_DUAL.
static void DebugProperty(const char* name, char (&value)[92]) {
#ifdef __ANDROID__
    __system_property_get(name, value);
#else
    std::string env = name;
    for (char& c : env) c = c == '.' ? '_' : char(std::toupper(static_cast<unsigned char>(c)));
    const char* v = std::getenv(env.c_str());
    std::snprintf(value, sizeof(value), "%s", v ? v : "");
#endif
}

void App::PollDebugProperties() {
    if (m_time - m_lastDebugPoll < 1.f) return;
    m_lastDebugPoll = m_time;
    char value[92] = {};  // PROP_VALUE_MAX
    DebugProperty("debug.rincast.pc", value);
    if (value[0] && m_debugPc != value) {
        m_debugPc = value;
        rc::NetAddress a;
        if (rc::NetAddress::Parse(m_debugPc, rc::kDiscoveryPort, a)) m_discovery.AddProbeTarget(a);
    }
    value[0] = 0;
    DebugProperty("debug.rincast.tab", value);
    if (value[0] && m_debugTab != value) {
        m_debugTab = value;
        screens::SetPage(std::atoi(value));
    }
    value[0] = 0;
    DebugProperty("debug.rincast.ui", value);
    if (value[0] && m_debugUi != value) {
        m_debugUi = value;
        const std::string list = "," + m_debugUi + ",";
        for (const char* id : {"home", "dock", "keyboard", "stats", "vr-overlay"})
            ToggleWindow(id, list.find(std::string(",") + id + ",") != std::string::npos);
        RC_LOGI("debug.rincast.ui = %s", m_debugUi.c_str());
    }
    value[0] = 0;
    // Compare on the same session, without changing saved settings or monitor layers.
    DebugProperty("debug.rincast.ui_probe", value);
    const int probe = value[0] == '2' ? 2 : value[0] == '1' ? 1 : 0;
    if (probe != m_uiProbe) {
        m_uiProbe = probe;
        m_uiSample = {};
        RC_LOGI("debug.rincast.ui_probe = %d (1 normal, 2 project keyboard and monitor controls)", probe);
    }
    value[0] = 0;
    DebugProperty("debug.rincast.prelatch_ms", value);
    if (const float ms = std::clamp(float(std::atof(value)), 0.f, 5.f); ms != m_debugPreLatchMs) {
        m_debugPreLatchMs = ms;
        RC_LOGI("debug.rincast.prelatch_ms = %.1f: that much extra work before the game's picture is picked up", ms);
    }
    value[0] = 0;
    DebugProperty("debug.rincast.slip", value);
    if (const bool slip = value[0] != '0'; slip != m_debugSlip) {
        m_debugSlip = slip;
        RC_LOGI("debug.rincast.slip = %d: the PC is %s to let waiting pictures run out", int(slip),
                slip ? "asked" : "never asked");
    }
    value[0] = 0;
    DebugProperty("debug.rincast.pose_hold", value);
    if (const bool hold = value[0] != '0'; hold != m_debugPoseHold) {
        m_debugPoseHold = hold;
        m_poseHoldNs = 0;
        m_poseWakeLeadNs = 0;
        m_poseBridgeNext = false;
        RC_LOGI("debug.rincast.pose_hold = %d: poses are %s", int(hold),
                hold ? "held back until just before SteamVR takes them" : "sent as soon as located");
    }
    value[0] = 0;
    DebugProperty("debug.rincast.pose_dual", value);
    if (const bool dual = value[0] != '0'; dual != m_debugPoseDual) {
        m_debugPoseDual = dual;
        m_poseBridgeNext = false;
        RC_LOGI("debug.rincast.pose_dual = %d: dual-pose backup is %s", int(dual), dual ? "enabled" : "disabled");
    }
}

void App::UpdateMode(float dt) {
    m_modeTime += dt;
    const bool wantLanSearch =
        m_mode == Mode::Home ||
        (m_mode == Mode::Desktop &&
         (m_dockPopup == DockPopup::Monitors || IsVisible("home") || m_time < m_autoCompanionUntil));
    m_discovery.SetSearching(wantLanSearch);
    if (!m_deferHousekeeping) {  // otherwise after EndFrame (Frame)
        PollDebugProperties();
        UpdateUsbNetwork();
    }
    // Until a PC is connected, and not while it's being reconnected to after a drop: the
    // music would only start to stop again.
    m_music.Update(m_settings.music && (m_mode == Mode::Home || m_mode == Mode::Connecting) && m_xr.Visible() &&
                   !Reconnecting());
    const auto clientState = m_client.GetState();
    switch (m_mode) {
        case Mode::Home:
            ReconnectTick();
            break;
        case Mode::Connecting:
            if (clientState == StreamClient::State::Connected) {
                // Introduce ourselves, then show the desktop.
                json info = HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr);
                info["type"] = rc::msg::kClientInfo;
                m_client.SendControl(info);
                Platform::SetStreamingLocks(true);
                const bool wantAudio = m_settings.streamAudio ||
                                       (m_settings.autoReconnectCompanions && !m_settings.savedCompanions.empty() &&
                                        m_settings.companionAudio);
                if (wantAudio) m_audio.Start();
                UpdateAudioChannels();
                if (m_settings.micPassthrough)
                    m_mic.Start([this](const uint8_t* d, size_t n) { m_client.SendAudio(d, n); });
                m_focusedHost = kPrimaryHost;
                m_keyboard.SetMacMode(HostOsOf(kPrimaryHost) == HostOs::MacOS);
                if (m_settings.autoReconnectCompanions && !m_settings.savedCompanions.empty()) {
                    m_autoCompanionUntil = m_time + 15.f;
                    m_lastAutoCompanionCheck = 0.f;
                }
                // Straight into SteamVR when asked, but not on a reconnect: one that comes back
                // while a game runs goes back into it anyway (kVrState), and one that comes back
                // on the desktop stays there.
                const bool launchSteamVr = m_settings.autoLaunchSteamVr && !Reconnecting();
                if (!launchSteamVr) StartDesktopStreams();
                m_problem.clear();
                m_retryUntil = 0;
                m_retryAttempt = 0;
                if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Connected);
                if (launchSteamVr)
                    LaunchSteamVr();
                else
                    EnterMode(Mode::Desktop);
            } else if (clientState == StreamClient::State::Failed) {
                m_problem = m_client.StatusText();
                if (m_settings.uiSounds && !Reconnecting()) Platform::PlaySound(Platform::Sound::Problem);
                m_client.Disconnect();
                EnterMode(Mode::Home);
            }
            break;
        case Mode::Desktop:
        case Mode::LaunchingVr:
        case Mode::Vr:
            if (clientState == StreamClient::State::Failed || clientState == StreamClient::State::Idle) {
                const std::string status = m_client.StatusText();
                DisconnectNow();
                // Anything but the PC ending it on purpose is worth another try.
                if (status != "The PC ended the session." && !status.empty() && m_haveLast) {
                    m_problem = status;
                    m_retryUntil = m_time + 20.f;
                    m_retryAttempt = 0;
                    m_lastRetry = m_time - 3.f;  // first try almost at once
                    if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Problem);
                } else {
                    PostNotice(status.empty() ? Tr("notice.disconnected") : status, "warning");
                }
                return;
            }
            TickCompanions(dt);
            break;
    }

    // Hyperspace choreography.
    if (m_mode == Mode::LaunchingVr) {
        m_warp = Damp(m_warp, 1.f, 3.5f, dt);
        m_warpSpeed = std::min(1.f, m_warpSpeed + dt * 0.45f);  // accelerate into the jump
        if (m_vrState == "running" && m_vrHasFrame) EnterMode(Mode::Vr);
        // The PC sends the game, but no picture comes out of the decoder: say so, instead of
        // blaming SteamVR when the wait runs out.
        if (m_vrState == "running" && !m_vrHasFrame) m_vrNoPicture += dt;
        std::shared_ptr<VideoDecoder> vrDecoder;
        {
            std::lock_guard lock(m_decoderMutex);
            if (auto it = m_decoders.find(rc::kVrStreamId); it != m_decoders.end()) vrDecoder = it->second;
        }
        if (m_mode == Mode::LaunchingVr && m_vrNoPicture > 0 && (m_vrNoPicture > 15.f || (m_vrNoPicture > 3.f && vrDecoder && vrDecoder->Failed()))) {
            RC_LOGW("VR: the PC has been sending for %.0f s, but no picture could be shown. Decoder: %s, started %d, "
                    "failed %d, %u frames decoded, %dx%d",
                    m_vrNoPicture, vrDecoder ? "present" : "missing", vrDecoder && vrDecoder->Started(),
                    vrDecoder && vrDecoder->Failed(), vrDecoder ? vrDecoder->DecodedFrames() : 0u, m_vrEyeWidth * 2,
                    m_vrEyeHeight);
            PostNotice(Tr("notice.cantShow"), "error", "vr.retry");
            EnterMode(Mode::Desktop);
        } else if (m_mode == Mode::LaunchingVr && (m_vrState == "error" || m_modeTime > 100.f)) {
            PostNotice(m_vrState == "error" ? Tr("notice.vrError") : Tr("notice.vrTimeout"), "error", "vr.retry");
            EnterMode(Mode::Desktop);
        }
    } else if (m_mode == Mode::Vr) {
        // Arrival: a final burst of speed, then fade into the stream.
        m_arrival = std::min(1.f, m_arrival + dt / 0.9f);
        m_warpSpeed = m_arrival < 0.35f ? 1.f + m_arrival * 8.f : Damp(m_warpSpeed, 0.f, 4.f, dt);
        m_warp = 1.f - SmoothStep(0.25f, 1.f, m_arrival);
        // The game closed: back to the desktop after a short grace period.
        if (m_vrState != "running" && m_modeTime > 3.f) {
            m_vrIdleS += dt;
            if (m_vrIdleS > 2.f) {
                m_vrIdleS = 0.f;
                ExitVr();
            }
        } else {
            m_vrIdleS = 0.f;
        }
    } else {
        m_vrIdleS = 0.f;
        m_warp = Damp(m_warp, 0.f, 6.f, dt);
        m_warpSpeed = Damp(m_warpSpeed, 0.f, 3.f, dt);
    }
    m_warpPhase += m_warpSpeed * dt;

    for (auto& n : m_notices) n.age += dt;
    while (!m_notices.empty() && m_notices.front().age > m_notices.front().life) m_notices.pop_front();
    if (m_notices.empty()) ToggleWindow("notices", false);
}

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------

void App::SaveCompanionEntry(const SavedCompanion& entry) {
    if (entry.serverId.empty()) return;
    if (!entry.lastAddress.empty()) {
        rc::NetAddress addr;
        if (rc::NetAddress::Parse(entry.lastAddress, rc::kDiscoveryPort, addr)) m_discovery.AddProbeTarget(addr);
    }
    for (auto& existing : m_settings.savedCompanions) {
        if (existing.serverId == entry.serverId) {
            existing.name = entry.name.empty() ? existing.name : entry.name;
            if (!entry.lastAddress.empty()) existing.lastAddress = entry.lastAddress;
            if (!entry.os.empty()) existing.os = entry.os;
            SaveSettings();
            return;
        }
    }
    m_settings.savedCompanions.push_back(entry);
    SaveSettings();
}

void App::ClearCompanionStreams(int hostIndex) {
    for (auto it = m_desktopStreams.begin(); it != m_desktopStreams.end();) {
        const uint16_t slot = it->first;
        if (SlotHost(slot) == hostIndex) {
            m_placedMonitors.erase(it->second.hostKey + "/" + it->second.monitorId);
            m_windows.Remove(MonitorWindowId(slot));
            {
                std::shared_ptr<VideoDecoder> oldDec;
                std::lock_guard lock(m_decoderMutex);
                if (auto dit = m_decoders.find(slot); dit != m_decoders.end()) {
                    oldDec = std::move(dit->second);
                    m_decoders.erase(dit);
                }
            }
            if (m_monitorLayers.count(slot)) m_xr.DestroySwapchain(m_monitorLayers[slot]);
            m_monitorLayers.erase(slot);
            m_monitorFresh.erase(slot);
            m_monitorPost.erase(slot);
            it = m_desktopStreams.erase(it);
        } else {
            ++it;
        }
    }
}

void App::ConnectCompanionLan(const DiscoveredPc& pc, bool autoAdded) {
    if (pc.serverId.empty() || IsHostConnectedOrConnecting(pc.serverId)) return;
    int freeIdx = -1;
    for (int i = 0; i < kMaxCompanions; i++) {
        if (!m_companionSlots[size_t(i)]) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx < 0) {
        if (!autoAdded) PostNotice(Tr("companions.full"), "warning");
        return;
    }
    const int hostIndex = freeIdx + 1;
    auto c = std::make_unique<CompanionHost>();
    c->hostIndex = hostIndex;
    c->serverId = pc.serverId;
    c->name = pc.name;
    c->os = pc.os;
    c->addressHint = pc.viaUsb ? "" : pc.address.IpString();
    c->autoAdded = autoAdded;
    c->lastIsCloud = false;
    c->lastLan = pc;
    c->client.SetIdentity(m_identitySeed);

    CompanionHost* raw = c.get();
    StreamClient::Callbacks cb;
    cb.onControl = [raw](const json& m) {
        std::lock_guard lock(raw->netMutex);
        raw->controlQueue.push_back(m);
    };
    cb.onVideoFrame = [this, hostIndex](rc::ReceivedFrame&& f) { OnVideoFrame(hostIndex, std::move(f)); };
    cb.onAudio = [this, hostIndex](const uint8_t* d, size_t n) {
        if (n > 0 && d[0] == uint8_t(rc::AudioStream::PcToHeadset)) m_audio.PushPacket(hostIndex, d, n);
    };
    c->client.SetCallbacks(cb);

    m_companionSlots[size_t(freeIdx)] = std::move(c);
    SaveCompanionEntry({pc.serverId, pc.name, pc.viaUsb ? "" : pc.address.IpString(), pc.os});

    ConnectTarget t;
    t.name = pc.name;
    t.direct = pc.address;
    t.viaVpn = pc.viaVpn;
    if (pc.viaUsb) t.usbNetwork = m_usbNetwork.handle;
    raw->client.Connect(t, HelloJson(m_xr, *m_headset, m_input, CompanionSettingsForPc(*raw),
                                     g_haveFrame ? &g_lastFrame : nullptr));
}

void App::ConnectCompanionCloud(const CloudPc& pc) {
    if (pc.id.empty() || IsHostConnectedOrConnecting(pc.id)) return;
    for (const auto& lan : m_discovery.List()) {
        if (lan.serverId == pc.id) {
            ConnectCompanionLan(lan);
            return;
        }
    }
    int freeIdx = -1;
    for (int i = 0; i < kMaxCompanions; i++) {
        if (!m_companionSlots[size_t(i)]) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx < 0) {
        PostNotice(Tr("companions.full"), "warning");
        return;
    }
    const int hostIndex = freeIdx + 1;
    auto c = std::make_unique<CompanionHost>();
    c->hostIndex = hostIndex;
    c->serverId = pc.id;
    c->name = pc.name;
    c->lastIsCloud = true;
    c->lastCloud = pc;
    c->client.SetIdentity(m_identitySeed);

    CompanionHost* raw = c.get();
    StreamClient::Callbacks cb;
    cb.onControl = [raw](const json& m) {
        std::lock_guard lock(raw->netMutex);
        raw->controlQueue.push_back(m);
    };
    cb.onVideoFrame = [this, hostIndex](rc::ReceivedFrame&& f) { OnVideoFrame(hostIndex, std::move(f)); };
    cb.onAudio = [this, hostIndex](const uint8_t* d, size_t n) {
        if (n > 0 && d[0] == uint8_t(rc::AudioStream::PcToHeadset)) m_audio.PushPacket(hostIndex, d, n);
    };
    c->client.SetCallbacks(cb);

    m_companionSlots[size_t(freeIdx)] = std::move(c);
    SaveCompanionEntry({pc.id, pc.name, "", ""});

    m_cloud.Connect(pc.id, pc.name, [this, hostIndex](bool ok, ConnectTarget target, std::string error) {
        std::lock_guard lock(m_netMutex);
        if (!ok) {
            m_controlQueue.push_back(
                json{{"type", "_companionCloudFailed"}, {"hostIndex", hostIndex}, {"error", error}});
            return;
        }
        m_controlQueue.push_back(SerializeCloudTarget("_companionCloudTarget", hostIndex, target));
    });
}

void App::DisconnectCompanion(int hostIndex, bool forget) {
    CompanionHost* c = FindCompanion(hostIndex);
    if (!c) return;
    CaptureMonitorLayouts(true);
    RememberMonitors();
    if ((m_dragSlot >= 0 && SlotHost(uint16_t(m_dragSlot)) == hostIndex) || m_buttonHost[0] == hostIndex ||
        m_buttonHost[1] == hostIndex)
        ReleaseDesktopButtons();
    if (m_focusedHost == hostIndex) SetFocusedHost(kPrimaryHost);
    const std::string sid = c->serverInfo.value("serverId", c->serverId);
    c->client.Disconnect();
    ClearCompanionStreams(hostIndex);
    m_audio.ResetChannel(hostIndex);
    m_companionSlots[size_t(hostIndex - 1)].reset();
    UpdateAudioChannels();
    if (!m_settings.streamAudio && (!HasCompanions() || !m_settings.companionAudio) && m_audio.Running())
        m_audio.Stop();
    if (forget && !sid.empty()) {
        auto& saved = m_settings.savedCompanions;
        const size_t before = saved.size();
        saved.erase(std::remove_if(saved.begin(), saved.end(),
                                   [&](const SavedCompanion& s) { return s.serverId == sid; }),
                    saved.end());
        if (saved.size() != before) SaveSettings();
    }
}

void App::DisconnectAllCompanions(bool forget) {
    for (int hostIndex = 1; hostIndex <= kMaxCompanions; hostIndex++) DisconnectCompanion(hostIndex, forget);
}

void App::TickCompanions(float dt) {
    (void)dt;
    if (m_mode == Mode::Desktop && m_settings.autoReconnectCompanions && !m_settings.savedCompanions.empty() &&
        m_time < m_autoCompanionUntil && m_time - m_lastAutoCompanionCheck >= 1.f) {
        m_lastAutoCompanionCheck = m_time;
        const auto saved = m_settings.savedCompanions;
        const auto lans = m_discovery.List();
        const auto clouds = m_cloud.Pcs();
        const bool tryCloud = m_time > m_autoCompanionUntil - 13.f;
        for (const auto& sc : saved) {
            if (IsHostConnectedOrConnecting(sc.serverId)) continue;
            bool started = false;
            for (const auto& lan : lans) {
                if (lan.serverId == sc.serverId && !lan.busy) {
                    ConnectCompanionLan(lan, true);
                    started = true;
                    break;
                }
            }
            if (!started && tryCloud) {
                for (const auto& cpc : clouds) {
                    if (cpc.id == sc.serverId && cpc.online && !cpc.busy) {
                        ConnectCompanionCloud(cpc);
                        break;
                    }
                }
            }
        }
    }

    std::vector<int> toRemove;
    for (int i = 0; i < kMaxCompanions; i++) {
        CompanionHost* c = m_companionSlots[size_t(i)].get();
        if (!c) continue;
        const auto state = c->client.GetState();
        if (state == StreamClient::State::Connected && !c->initialized) {
            c->initialized = true;
            c->wasConnected = true;
            c->problem.clear();
            c->retryUntil = 0;
            json info = HelloJson(m_xr, *m_headset, m_input, CompanionSettingsForPc(*c),
                                  g_haveFrame ? &g_lastFrame : nullptr);
            info["type"] = rc::msg::kClientInfo;
            c->client.SendControl(info);
            if (m_settings.companionAudio && !c->audioMuted && !m_audio.Running()) m_audio.Start();
            UpdateAudioChannels();
            if (m_mode == Mode::Desktop) StartDesktopStreams(c->hostIndex);
            if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Connected);
        } else if (state == StreamClient::State::Failed ||
                   (c->wasConnected && state == StreamClient::State::Idle && c->retryUntil == 0)) {
            const std::string status = c->client.StatusText();
            c->client.Disconnect();
            ClearCompanionStreams(c->hostIndex);
            c->initialized = false;
            if (c->wasConnected && status != "The PC ended the session." && !status.empty()) {
                c->problem = status;
                c->retryUntil = m_time + 20.f;
                c->lastRetry = m_time - 3.f;
                if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Problem);
            } else {
                if (!c->autoAdded) {
                    PostNotice(Trf("companions.failed",
                                   {{"name", HostNameOf(c->hostIndex)},
                                    {"reason", status.empty() ? Tr("notice.disconnected") : status}}),
                               "warning");
                }
                toRemove.push_back(c->hostIndex);
            }
        } else if (state == StreamClient::State::Idle && c->retryUntil > 0) {
            if (m_time >= c->retryUntil) {
                PostNotice(Trf("companions.failed",
                               {{"name", HostNameOf(c->hostIndex)},
                                {"reason", c->problem.empty() ? Tr("notice.disconnected") : c->problem}}),
                           "warning");
                toRemove.push_back(c->hostIndex);
            } else if (m_time - c->lastRetry >= 4.f) {
                c->lastRetry = m_time;
                if (!c->lastIsCloud) {
                    ConnectTarget t;
                    t.name = c->lastLan.name;
                    t.direct = c->lastLan.address;
                    t.viaVpn = c->lastLan.viaVpn;
                    if (c->lastLan.viaUsb) t.usbNetwork = m_usbNetwork.handle;
                    c->client.Connect(t, HelloJson(m_xr, *m_headset, m_input, CompanionSettingsForPc(*c),
                                                   g_haveFrame ? &g_lastFrame : nullptr));
                } else {
                    const int hIdx = c->hostIndex;
                    m_cloud.Connect(
                        c->lastCloud.id, c->lastCloud.name,
                        [this, hIdx](bool ok, ConnectTarget target, std::string error) {
                            std::lock_guard lock(m_netMutex);
                            if (!ok) {
                                m_controlQueue.push_back(
                                    json{{"type", "_companionCloudFailed"}, {"hostIndex", hIdx}, {"error", error}});
                                return;
                            }
                            m_controlQueue.push_back(SerializeCloudTarget("_companionCloudTarget", hIdx, target));
                        });
                }
            }
        }
    }
    for (int idx : toRemove) DisconnectCompanion(idx, false);
}

void App::OnClipboardReceived(int fromHost, const std::string& text) {
    if (!m_settings.clipboardSync || text.empty() || text.size() > rc::kMaxClipboardBytes || text == m_lastClipboardText)
        return;
    m_lastClipboardText = text;
    m_lastClipboardHost = fromHost;
    const json msg = {{"type", rc::msg::kClipboard}, {"text", text}};
    if (fromHost != kPrimaryHost && m_client.GetState() == StreamClient::State::Connected &&
        m_serverInfo.value("clipboard", false)) {
        m_client.SendControl(msg);
    }
    for (const auto& c : m_companionSlots) {
        if (c && c->hostIndex != fromHost && c->client.GetState() == StreamClient::State::Connected &&
            c->serverInfo.value("clipboard", false)) {
            c->client.SendControl(msg);
        }
    }
}

void App::ProcessNetwork() {
    std::vector<json> queue;
    {
        std::lock_guard lock(m_netMutex);
        queue.swap(m_controlQueue);
    }
    for (const auto& m : queue) HandleControl(m);

    for (auto& c : m_companionSlots) {
        if (!c) continue;
        std::vector<json> cqueue;
        {
            std::lock_guard lock(c->netMutex);
            cqueue.swap(c->controlQueue);
        }
        for (const auto& m : cqueue) HandleCompanionControl(*c, m);
    }
}

static bool DecodeImage(const std::string& b64, Texture& out) {
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> bytes;
    uint32_t buf = 0;
    int bits = 0;
    for (char c : b64) {
        const size_t p = chars.find(c);
        if (p == std::string::npos) continue;
        buf = (buf << 6) | uint32_t(p);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(uint8_t(buf >> bits));
        }
    }
    return !bytes.empty() && LoadImageTexture(bytes, 4, true, true, out);
}

static ConnectTarget ParseCloudTarget(const json& m) {
    ConnectTarget t;
    t.name = m.value("name", "");
    t.cloudSession = m.value("session", "");
    t.connectSecret = m.value("secret", "");
    t.sessionToken = m.value("token", "");
    auto endpoints = [](const json& list, std::vector<rc::NetAddress>& out) {
        for (const auto& e : list) {
            rc::NetAddress a;
            if (e.is_string() && rc::NetAddress::ParseEndpoint(e.get<std::string>(), a)) out.push_back(a);
        }
    };
    endpoints(m.value("rendezvous", json::array()), t.rendezvous);
    endpoints(m.value("locals", json::array()), t.pcLocalAddrs);
    return t;
}

void App::HandleControl(const json& m) {
    const std::string type = m.value("type", "");
    if (type == "_cloudTokens") {
        m_settings.cloudRefreshToken = m.value("refresh", "");
        m_settings.cloudUserName = m.value("name", "");
        SaveSettings();
    } else if (type == "_connectFailed") {
        m_problem = m.value("error", Tr("computers.couldntConnect"));
        EnterMode(Mode::Home);
    } else if (type == "_cloudTarget") {
        m_client.Connect(ParseCloudTarget(m),
                         HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr));
    } else if (type == "_companionCloudFailed") {
        const int hostIndex = m.value("hostIndex", 0);
        CompanionHost* c = FindCompanion(hostIndex);
        if (!c) return;
        const std::string err = m.value("error", Tr("computers.couldntConnect"));
        if (c->wasConnected) {
            c->problem = err;
            c->retryUntil = c->retryUntil > 0 ? c->retryUntil : (m_time + 20.f);
        } else {
            PostNotice(Trf("companions.failed", {{"name", HostNameOf(hostIndex)}, {"reason", err}}), "warning");
            DisconnectCompanion(hostIndex, false);
        }
    } else if (type == "_companionCloudTarget") {
        const int hostIndex = m.value("hostIndex", 0);
        CompanionHost* c = FindCompanion(hostIndex);
        if (!c) return;
        c->client.Connect(ParseCloudTarget(m),
                          HelloJson(m_xr, *m_headset, m_input, CompanionSettingsForPc(*c),
                                    g_haveFrame ? &g_lastFrame : nullptr));
    } else if (type == "_haptic") {
        m_input.Vibrate(m.value("hand", 0), m.value("amplitude", 0.f), std::max(0.02f, m.value("duration", 0.05f)),
                        m.value("frequency", 0.f) > 0 ? m.value("frequency", 0.f) : XR_FREQUENCY_UNSPECIFIED);
    } else if (type == rc::msg::kServerInfo) {
        m_serverInfo = m;
        const std::string hk = PcKey(), hn = HostNameOf(kPrimaryHost);
        const HostOs hos = HostOsOf(kPrimaryHost);
        for (auto& mon : m_monitors) {
            mon.hostKey = hk;
            mon.hostName = hn;
            mon.hostOs = hos;
        }
        if (m_focusedHost == kPrimaryHost) m_keyboard.SetMacMode(FocusedHostOs() == HostOs::MacOS);
    } else if (type == rc::msg::kMonitors) {
        m_monitors.clear();
        const std::string hk = PcKey(), hn = HostNameOf(kPrimaryHost);
        const HostOs hos = HostOsOf(kPrimaryHost);
        for (const auto& mon : m.value("monitors", json::array()))
            m_monitors.push_back({kPrimaryHost, hk, hn, hos, mon.value("id", ""), mon.value("name", ""),
                                  mon.value("index", 0), mon.value("width", 0), mon.value("height", 0),
                                  mon.value("primary", false)});
        // Waiting for this list to leave out the monitors this PC's user hid.
        if (m_desktopStartPending && m_mode == Mode::Desktop) StartDesktopStreams(kPrimaryHost);
    } else if (type == rc::msg::kStreamConfig) {
        if (m.value("kind", "") == "desktop")
            ConfigureDesktopStreams(kPrimaryHost, m.value("streams", json::array()));
        else if (!m.value("streams", json::array()).empty())
            ConfigureVrStream(m["streams"][0]);
    } else if (type == rc::msg::kVrState) {
        const bool wasActive = m_vrState == "launching" || m_vrState == "running";
        m_vrState = m.value("state", "idle");
        m_vrProducer = m.value("producer", "");
        m_vrApp = m.value("app", "");
        if (m.contains("error")) PostNotice(m.value("error", ""), "error");
        const bool vrActive = m_vrState == "launching" || m_vrState == "running";
        // A VR app started from the PC: jump in. Only one that starts after VR has been
        // inactive for a while is new; the PC restarts the VR stream whenever a video setting
        // changes (every step of a slider) or SteamVR's resolution moves, and that reports
        // "waiting" and then "running" again within a second or two. Taking those for a new
        // game pulled the user out of the settings and into VR on every change.
        constexpr float kNewVrAppAfter = 10.f;
        const bool newVrApp = vrActive && !wasActive && m_time - m_vrLastActive > kNewVrAppAfter;
        if (vrActive || wasActive) m_vrLastActive = m_time;
        // A new one also ends a deliberate leave: that app is gone.
        if (newVrApp) m_vrLeftByUser = false;
        // Never while one the user deliberately left is still running there.
        if (newVrApp && !m_vrLeftByUser && m_mode == Mode::Desktop) {
            EnterMode(Mode::LaunchingVr);
        } else if (m_mode == Mode::Desktop) {
            if (m_vrState == "running") {
                SyncVrBackground();
            } else if (!vrActive) {
                InvalidateVrPicture();
            }
        }
    } else if (type == rc::msg::kGames) {
        m_gamesAnswered = true;
        std::vector<GameInfo> games;
        for (const auto& g : m.value("games", json::array())) {
            GameInfo gi;
            gi.id = g.value("id", "");
            gi.name = g.value("name", "");
            gi.hasImage = g.value("hasImage", false);
            for (auto& old : m_games)
                if (old.id == gi.id && old.image.id) {
                    gi.image = old.image;
                    gi.imageRequested = true;
                    old.image = {};
                }
            games.push_back(std::move(gi));
        }
        for (auto& old : m_games) old.image.Destroy();
        m_games = std::move(games);
    } else if (type == "screenshot.saved") {
        m_shotSending = false;
        const bool ok = m.value("ok", false);
        const std::string saved = m.value("name", "");
        const int64_t bytes = m.value("size", int64_t(0));
        if (ok) RC_LOGI("Screenshot: the PC saved %s (%lld bytes)", saved.c_str(), (long long)bytes);
        else RC_LOGW("Screenshot: the PC couldn't save it");
    } else if (type == "games.image") {
        for (auto& g : m_games)
            if (g.id == m.value("id", "") && !g.image.id) DecodeImage(m.value("data", ""), g.image);
    } else if (type == rc::msg::kServerStats) {
        m_serverStats = m;
    } else if (type == rc::msg::kVrPoseWait) {
        OnPoseWait(m);
    } else if (type == rc::msg::kClipboard) {
        OnClipboardReceived(kPrimaryHost, m.value("text", ""));
    } else if (type == rc::msg::kPhysicalMouse) {
        OnPhysicalMouseActivity();
    } else if (type == rc::msg::kNotice) {
        PostNotice(m.value("text", ""), m.value("level", "info"), m.value("action", ""));
    }
}

void App::HandleCompanionControl(CompanionHost& c, const json& m) {
    const std::string type = m.value("type", "");
    if (type == rc::msg::kServerInfo) {
        c.serverInfo = m;
        c.os = m.value("os", c.os);
        if (std::string pcName = m.value("pcName", ""); !pcName.empty()) c.name = pcName;
        if (std::string sid = m.value("serverId", ""); !sid.empty()) c.serverId = sid;
        SaveCompanionEntry({c.serverId, c.name, c.addressHint, c.os});
        const std::string hk = HostKey(c.hostIndex), hn = HostNameOf(c.hostIndex);
        const HostOs hos = HostOsOf(c.hostIndex);
        for (auto& mon : c.monitors) {
            mon.hostKey = hk;
            mon.hostName = hn;
            mon.hostOs = hos;
        }
        if (m_focusedHost == c.hostIndex) m_keyboard.SetMacMode(FocusedHostOs() == HostOs::MacOS);
    } else if (type == rc::msg::kMonitors) {
        c.monitors.clear();
        const std::string hk = HostKey(c.hostIndex), hn = HostNameOf(c.hostIndex);
        const HostOs hos = HostOsOf(c.hostIndex);
        for (const auto& mon : m.value("monitors", json::array()))
            c.monitors.push_back({c.hostIndex, hk, hn, hos, mon.value("id", ""), mon.value("name", ""),
                                  mon.value("index", 0), mon.value("width", 0), mon.value("height", 0),
                                  mon.value("primary", false)});
        if (c.desktopStartPending && m_mode == Mode::Desktop) StartDesktopStreams(c.hostIndex);
    } else if (type == rc::msg::kStreamConfig) {
        if (m.value("kind", "") == "desktop") ConfigureDesktopStreams(c.hostIndex, m.value("streams", json::array()));
    } else if (type == rc::msg::kServerStats) {
        c.serverStats = m;
    } else if (type == rc::msg::kClipboard) {
        OnClipboardReceived(c.hostIndex, m.value("text", ""));
    } else if (type == rc::msg::kPhysicalMouse) {
        OnPhysicalMouseActivity();
    } else if (type == rc::msg::kNotice) {
        PostNotice(HostNameOf(c.hostIndex) + ": " + m.value("text", ""), m.value("level", "info"));
    }
}

void App::OnVideoFrame(int hostIndex, rc::ReceivedFrame&& f) {
    if (!m_xrRunning.load(std::memory_order_acquire)) return;
    const uint16_t slot = MakeStreamSlot(hostIndex, f.streamId);
    std::lock_guard lock(m_decoderMutex);
    auto it = m_decoders.find(slot);
    if (it == m_decoders.end() || !it->second) return;
    if (it->second->Codec() != f.codec) return;
    if (slot == rc::kVrStreamId) m_vrLastInputNs.store(f.completeNs, std::memory_order_relaxed);
    it->second->Submit(f.frameIndex, (f.flags & rc::kVideoKeyframe) != 0, (f.flags & rc::kVideoRecovery) != 0,
                       std::move(f.bitstream), std::move(f.metadata), f.completeNs);
    if (StreamClient* hc = HostClient(hostIndex)) {
        hc->SetLastGoodFrame(f.streamId, it->second->LastGoodFrame());
        if (it->second->NeedsKeyframe()) hc->RequestKeyframe(f.streamId);
    }
}

void App::ConfigureDesktopStreams(int hostIndex, const json& streams) {
    // Replies to desktop.start can arrive after desktop.stop. Starting these
    // codecs during VR competes with the game and stalls the render thread
    // again on teardown. Returning to the desktop requests a fresh config.
    if (m_mode == Mode::LaunchingVr || m_mode == Mode::Vr) return;
    const std::string hk = HostKey(hostIndex);
    const std::string hname = HostNameOf(hostIndex);
    const HostOs hos = HostOsOf(hostIndex);
    StreamClient* hc = HostClient(hostIndex);
    std::map<uint16_t, DesktopStreamInfo> hostNext;
    // A stream id can come back showing another monitor: each window is placed again below,
    // from where its monitor was.
    RememberMonitors();
    for (const auto& s : streams) {
        DesktopStreamInfo d;
        d.hostIndex = hostIndex;
        d.streamId = s.value("streamId", uint8_t(1));
        d.slot = MakeStreamSlot(hostIndex, d.streamId);
        d.hostKey = hk;
        d.hostName = hname;
        d.hostOs = hos;
        d.monitorId = s.value("monitorId", "");
        d.name = s.value("name", "");
        d.width = s.value("width", 1920);
        d.height = s.value("height", 1080);
        d.codec = rc::VideoCodec(s.value("codec", 1));
        d.fps = s.value("fps", 60.f);
        hostNext[d.slot] = d;
    }
    // A new stream counts its frames from the start and can't continue the old one's picture,
    // so even with the same size the decoder and frame tracking have to start over too.
    for (auto& [slot, d] : hostNext) {
        auto dec = std::make_unique<VideoDecoder>();
        dec->Init(d.codec, d.width, d.height, d.fps);
        {
            std::shared_ptr<VideoDecoder> oldDec;
            std::lock_guard lock(m_decoderMutex);
            auto& entry = m_decoders[slot];
            oldDec = std::move(entry);
            entry = std::move(dec);
        }
        if (hc) hc->ResetStream(d.streamId);
        // The layer image is the stream's size: a new one comes with the first new picture.
        if (m_monitorLayers.count(slot)) m_xr.DestroySwapchain(m_monitorLayers[slot]);
        m_monitorLayers.erase(slot);
        m_monitorFresh[slot] = false;
        m_monitorPost.erase(slot);
        // Stream ids follow the PC's monitor order: one that now shows another monitor is placed anew.
        const auto old = m_desktopStreams.find(slot);
        const bool swappedMonitor = old != m_desktopStreams.end() && old->second.monitorId != d.monitorId;
        if (swappedMonitor) m_placedMonitors.erase(old->second.hostKey + "/" + old->second.monitorId);
        const std::string windowId = MonitorWindowId(slot);
        Window* existing = m_windows.Find(windowId);
        Window* w = existing ? existing : m_windows.Create(windowId, WindowKind::Video, false);
        w->closable = true;
        const float aspect = float(d.height) / float(std::max(1, d.width));
        if (existing && !swappedMonitor && std::fabs(existing->aspect - aspect) > 1e-3f) {
            // The PC changed the monitor's resolution or turned it: the window stays where the user
            // put it, pinned or not, as wide and as curved. Only turned between landscape and
            // portrait does it keep its long side instead, so it doesn't grow to twice its height.
            const bool turned = (existing->aspect > 1.f) != (aspect > 1.f);
            if (turned)
                w->widthM = std::clamp(w->widthM * std::max(existing->aspect, 1.f) / std::max(aspect, 1.f), w->minWidthM,
                                       w->maxWidthM);
            RC_LOGI("Monitor %s is now %dx%d", d.name.c_str(), d.width, d.height);
        }
        w->title = hostIndex == kPrimaryHost || hname.empty() ? d.name : hname + " · " + d.name;
        w->aspect = aspect;
        w->minWidthM = 0.4f;
        w->maxWidthM = 6.f;
        w->videoReady = false;
    }
    // Where the ones that go were, for when they're shown again.
    bool going = false;
    for (auto& [slot, d] : m_desktopStreams)
        if (SlotHost(slot) == hostIndex && !hostNext.count(slot)) going = true;
    if (going) CaptureMonitorLayouts(true);
    for (auto it = m_desktopStreams.begin(); it != m_desktopStreams.end();) {
        const uint16_t slot = it->first;
        if (SlotHost(slot) == hostIndex && !hostNext.count(slot)) {
            m_placedMonitors.erase(it->second.hostKey + "/" + it->second.monitorId);
            m_windows.Remove(MonitorWindowId(slot));
            {
                std::shared_ptr<VideoDecoder> oldDec;
                std::lock_guard lock(m_decoderMutex);
                if (auto dit = m_decoders.find(slot); dit != m_decoders.end()) {
                    oldDec = std::move(dit->second);
                    m_decoders.erase(dit);
                }
            }
            if (m_monitorLayers.count(slot)) m_xr.DestroySwapchain(m_monitorLayers[slot]);
            m_monitorLayers.erase(slot);
            m_monitorFresh.erase(slot);
            m_monitorPost.erase(slot);
            it = m_desktopStreams.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& [slot, d] : hostNext) m_desktopStreams[slot] = d;
    LayoutMonitors(!m_monitorsLaidOut);
    if (!m_desktopStreams.empty()) m_monitorsLaidOut = true;
    ShowMonitors(m_monitorsVisible);
}

void App::ConfigureVrStream(const json& s) {
    const int eyeW = s.value("eyeWidth", 0), eyeH = s.value("eyeHeight", 0);
    const auto codec = rc::VideoCodec(s.value("codec", 1));
    if (eyeW <= 0 || eyeH <= 0) return;
    m_vrEyeWidth = eyeW;
    m_vrEyeHeight = eyeH;
    m_vrCodec = codec;
    // Foveated: the frames come smaller, and are stretched back to eyeWidth x eyeHeight.
    int codedW = eyeW, codedH = eyeH;
    const json f = s.value("foveation", json());
    m_vrFoveated = false;
    if (f.is_object()) {
        const int fw = f.value("eyeWidth", 0), fh = f.value("eyeHeight", 0);
        const float size = f.value("size", 0.f);
        if (fw > 0 && fh > 0 && fw <= eyeW && fh <= eyeH && size > 0.05f && size < 1.f) {
            codedW = fw;
            codedH = fh;
            m_vrFoveated = true;
            m_vrFoveation = {};
            m_vrFoveation.size = size;
            m_vrFoveation.density[0] = (float(fw) / eyeW - size) / (1 - size);
            m_vrFoveation.density[1] = (float(fh) / eyeH - size) / (1 - size);
            for (int eye = 0; eye < 2; eye++) m_vrFoveation.start[eye][0] = m_vrFoveation.start[eye][1] = (1 - size) / 2;
            RC_LOGI("VR stream: foveated, %dx%d per eye shown at %dx%d", fw, fh, eyeW, eyeH);
        }
    }
    m_vrCodedWidth = codedW * 2;
    m_vrCodedHeight = codedH;
    m_vrFps = s.value("fps", 90.f);
    RestartVrDecoder();
    CreateVrSwapchain();
}

void App::RestartVrDecoder() {
    auto dec = std::make_unique<VideoDecoder>();
    dec->Init(m_vrCodec, m_vrCodedWidth, m_vrCodedHeight, m_vrFps, true);
    {
        std::shared_ptr<VideoDecoder> oldDec;
        std::lock_guard lock(m_decoderMutex);
        auto& entry = m_decoders[rc::kVrStreamId];
        oldDec = std::move(entry);
        entry = std::move(dec);
        m_vrLastInputNs.store(0, std::memory_order_relaxed);
    }
    m_client.ResetStream(rc::kVrStreamId);
    InvalidateVrPicture();
    m_vrRecovery.ResetProgress();
    // A new stream starts with nothing waiting and nothing known about its timing.
    m_behindSinceNs = m_slipUntilNs = m_slipSteerGraceUntilNs = m_slipCooldownUntilNs = m_slipRetryNs = m_queueKeptUntilNs = 0;
    m_slips.clear();
    m_queuedSlips.clear();
    m_phaseErrors.clear();
    m_arrivalSpread.clear();
    m_queueWanted = 1;
    m_queueDrainPending = false;
}

void App::InvalidateVrPicture() {
    m_vrHasFrame = false;
    m_vrKeptValid = false;
    m_vrBackdropBlend = 0.f;
    m_vrDrawnBackdrop = false;
    m_motionMoves = false;
    m_motionIntervalSmoothNs = 0;
}

// The late latch runs immediately before xrEndFrame. Give the compositor
// at most 1 ms here, retrying a pending image on the next display.
GLuint App::AcquireVrImage() {
    if (m_vrImageFailed) return 0;
    const GLuint fbo = m_xr.AcquireImage(m_vrSwapchain, 1'000'000LL);
    m_vrImageFailed = !fbo;
    return fbo;
}

bool App::ReleaseVrImage() {
    if (m_xr.ReleaseImage(m_vrSwapchain)) return true;
    m_vrImageFailed = true;
    InvalidateVrPicture();
    return false;
}

void App::CheckVrProgress(bool render) {
    const bool active = render && m_vrCodedWidth && VrRunning() &&
                        (m_mode == Mode::Vr || m_mode == Mode::LaunchingVr ||
                         (m_mode == Mode::Desktop && m_settings.desktopVrBackground));
    const auto action = m_vrRecovery.Check(rc::NowNs(), active, m_vrLatched, m_vrImageFailed,
                                          m_vrLastInputNs.load(std::memory_order_relaxed));
    switch (action) {
        case VrFrameRecovery::Action::None: return;
        case VrFrameRecovery::Action::RequestFrame:
            m_client.RequestKeyframe(rc::kVrStreamId);
            break;
        case VrFrameRecovery::Action::RestartDecoder:
            RC_LOGW("VR: frames arriving without decoder output, restarting VR decoder");
            RestartVrDecoder();
            break;
        case VrFrameRecovery::Action::RecreateSwapchain:
            RC_LOGW("VR: could not submit decoded images, recreating VR swapchain");
            CreateVrSwapchain();
            break;
    }
}

void App::CreateVrSwapchain() {
    InvalidateVrPicture();
    // Upscaling only has a job while the stream is below the headset's own resolution.
    const float scale = std::min(2.f, float(m_xr.RecommendedWidth()) / float(std::max(1, m_vrEyeWidth)));
    m_vrUpscaleSetting = m_settings.upscaling;
    m_vrUpscaled = m_settings.upscaling && scale > 1.05f && m_scene.UpscalerReady();
    const float s = m_vrUpscaled ? scale : 1.f;
    m_xr.DestroySwapchain(m_vrSwapchain);
    m_xr.CreateSwapchain(int(m_vrEyeWidth * s + 0.5f) * 2, int(m_vrEyeHeight * s + 0.5f), GL_SRGB8_ALPHA8, 1, false, m_vrSwapchain);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

void App::LayoutHome(bool force) {
    Window* home = m_windows.Find("home");
    if (home && (force || home->appear < 0.01f)) {
        home->pose = WindowManager::PlaceInFront(m_head, 1.3f, 0, -0.05f);
        m_placed.insert("home");
    }
}

void App::LayoutMonitors(bool force) {
    if (force || !m_haveLayoutAnchor) {
        m_layoutAnchor = DefaultLayoutAnchor(m_head);
        m_haveLayoutAnchor = true;
    }
    if (force) m_placedMonitors.clear();
    if (m_desktopStreams.empty()) return;
    // The head the default arc is around: the user's, when everything is placed anew. A monitor
    // shown later goes where it would have been then, around the layout anchor (the inverse of
    // DefaultLayoutAnchor).
    const Pose head = force ? m_head
                            : Pose{m_layoutAnchor.orientation, m_layoutAnchor.Transform({0, 0, 0.9f}) + Vec3{0, 0.5f, 0}};

    const float distance = m_settings.screenDistance;
    const float width = 1.45f * distance / 1.35f;
    const float gapM = 0.06f;
    const float curve = m_settings.curvature > 0.02f ? distance / std::max(0.05f, m_settings.curvature) : 0.f;

    // Restore saved layouts per (hostKey, monitorId) first, and collect unplaced monitors.
    std::vector<uint16_t> fresh;
    bool anyPlaced = false;
    for (auto& [slot, d] : m_desktopStreams) {
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        const std::string placedKey = d.hostKey + "/" + d.monitorId;
        if (m_placedMonitors.count(placedKey)) {
            anyPlaced = true;
            continue;
        }
        w->pinned = false;
        const MonitorLayout* layout = nullptr;
        if (!d.hostKey.empty() && !d.monitorId.empty()) {
            if (const auto pc = m_settings.monitorLayouts.find(d.hostKey); pc != m_settings.monitorLayouts.end())
                if (const auto it = pc->second.find(d.monitorId); it != pc->second.end() && it->second.hasLayout)
                    layout = &it->second;
        }
        if (layout) {
            // Where it was left, around the layout anchor; flat or curved as the setting is now.
            w->pose = RestoreMonitorPose(*layout, m_layoutAnchor);
            w->widthM = std::clamp(layout->widthM, w->minWidthM, w->maxWidthM);
            w->curveRadius = curve > 0 ? (layout->curveRadius > 0 ? layout->curveRadius : curve) : 0.f;
            w->snapGroup = m_settings.screenLinking ? layout->snapGroup : 0;
            w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
            m_placedMonitors.insert(placedKey);
            anyPlaced = true;
        } else {
            fresh.push_back(slot);
        }
    }
    if (fresh.empty()) return;

    // A portrait monitor is a landscape one turned on its side: as tall as the others are
    // wide, not as wide (that made a 16:10 one 2.3 m tall).
    std::vector<float> widths(fresh.size(), width);
    float total = gapM * (float(fresh.size()) - 1);
    for (size_t i = 0; i < fresh.size(); i++) {
        if (Window* w = m_windows.Find(MonitorWindowId(fresh[i])); w && w->aspect > 1.f) widths[i] = width / w->aspect;
        total += widths[i];
    }
    if (!anyPlaced) {
        float along = -total / 2;  // metres along the arc, left edge of the next monitor
        for (size_t i = 0; i < fresh.size(); i++) {
            const uint16_t slot = fresh[i];
            Window* w = m_windows.Find(MonitorWindowId(slot));
            const auto& d = m_desktopStreams[slot];
            m_placedMonitors.insert(d.hostKey + "/" + d.monitorId);
            const float centre = along + widths[i] / 2;
            along += widths[i] + gapM;
            w->widthM = widths[i];
            w->curveRadius = curve;
            w->pose = WindowManager::PlaceInFront(head, distance, centre / distance * 180.f / kPi, 0.05f);
            w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
        }
        return;
    }

    // Some monitors (e.g. the primary PC) are already placed: put newly joined hosts beside
    // them on the narrower side of the arc so screens don't overlap.
    Vec3 fwd = head.Forward();
    fwd.y = 0;
    fwd = Length(fwd) > 1e-4f ? Normalize(fwd) : Vec3{0, 0, -1};
    const Vec3 right{-fwd.z, 0, fwd.x};
    float leftEdge = 1e9f, rightEdge = -1e9f;
    for (auto& [slot, d] : m_desktopStreams) {
        const std::string placedKey = d.hostKey + "/" + d.monitorId;
        if (!m_placedMonitors.count(placedKey)) continue;
        Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w) continue;
        const Vec3 to = w->pose.position - head.position;
        const float ahead = Dot(to, fwd), across = Dot(to, right);
        const float angle = std::atan2(across, ahead);
        const float half = w->widthM / 2 / std::max(0.2f, std::sqrt(ahead * ahead + across * across));
        leftEdge = std::min(leftEdge, (angle - half) * distance);
        rightEdge = std::max(rightEdge, (angle + half) * distance);
    }
    for (size_t i = 0; i < fresh.size(); i++) {
        const uint16_t slot = fresh[i];
        Window* w = m_windows.Find(MonitorWindowId(slot));
        const auto& d = m_desktopStreams[slot];
        m_placedMonitors.insert(d.hostKey + "/" + d.monitorId);
        w->widthM = widths[i];
        w->curveRadius = curve;
        float centre;
        if (rightEdge <= -leftEdge) {
            centre = rightEdge + gapM + widths[i] / 2;
            rightEdge += gapM + widths[i];
        } else {
            centre = leftEdge - gapM - widths[i] / 2;
            leftEdge -= gapM + widths[i];
        }
        w->pose = WindowManager::PlaceInFront(head, distance, centre / distance * 180.f / kPi, 0.05f);
        w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
    }
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

// The headset's microphone while RinCast is in the background (the Quest's home, another app,
// the headset asleep). The connection to the PC lives on its own thread, so before, a session
// kept recording there until it ended. Android lets one app at a time record well: a Quest Pro
// gave the next app that opened the microphone, Virtual Desktop say, a much quieter one until
// the headset restarted. Let go of it, and take it again when RinCast is back in front.
void App::ReleaseMicInBackground() {
    if (!m_mic.Running()) return;
    m_mic.Stop();
    m_micReleased = true;
    RC_LOGI("Microphone released while RinCast is in the background");
}

void App::Frame() {
    const int64_t now = rc::NowNs();
    m_audio.PollRestart();
    if (!m_xrRunning.exchange(true, std::memory_order_acq_rel)) {
        for (const auto& [slot, ds] : m_desktopStreams) {
            if (StreamClient* hc = HostClient(ds.hostIndex); hc && hc->GetState() == StreamClient::State::Connected)
                hc->RequestKeyframe(ds.streamId);
        }
    }
    if (m_micReleased) {
        m_micReleased = false;
        if (m_settings.micPassthrough && m_client.GetState() == StreamClient::State::Connected)
            m_mic.Start([this](const uint8_t* d, size_t n) { m_client.SendAudio(d, n); });
    }
    const float dt = std::clamp(float(now - m_lastFrameNs) / 1e9f, 0.001f, 0.1f);
    m_lastFrameNs = now;
    m_time += double(dt);
    if (!m_requestedStorage && m_time > 2.0f) {
        // A couple of seconds in, never before the first frames: PICO answers a permission
        // request by taking the screen over, and doing that during startup made updates look
        // broken (a black screen was all that showed).
        m_requestedStorage = true;
        std::vector<std::string> ask{"android.permission.RECORD_AUDIO"};
        if (m_settings.autoSendScreenshots) ask.push_back("android.permission.READ_EXTERNAL_STORAGE");
        Platform::RequestPermissions(ask);
        if (m_settings.autoSendScreenshots) m_storageNoticeAt = m_time + 5.f;
    }
    if (m_storageNoticeAt > 0 && m_time >= m_storageNoticeAt) {
        m_storageNoticeAt = -1;
        if (!Platform::ScreenshotStorageOk()) PostNotice(Tr("notice.storage"), "warning", "app.storage");
    }

    FrameState frame;
    // Lighthouse trackers calibrated against the headset (Space Calibrator) need a space that
    // stays put; the local floor moves whenever the headset recenters.
    m_xr.SetPreferStage(m_headset->PreferStageSpace() || m_settings.fixedPlaySpace);
    m_xr.KeepRefreshRate();
    FollowDisplayRate();
    if (!m_xr.BeginFrame(frame)) return;
    const int64_t wokeNs = rc::NowNs();
    if (m_vrRecovery.BeginDisplay(wokeNs, frame.shouldRender, m_xr.ResumeGeneration())) {
        InvalidateVrPicture();
        m_phaseErrors.clear();
        m_arrivalSpread.clear();
        m_latchLeadNs = 0;
        if (m_vrCodedWidth && (m_mode == Mode::Vr || m_mode == Mode::LaunchingVr ||
                               (m_mode == Mode::Desktop && m_settings.desktopVrBackground && VrRunning()))) {
            RC_LOGI("VR: display resumed, waiting for a fresh picture");
            m_client.RequestKeyframe(rc::kVrStreamId);
        }
    }
    g_lastFrame = frame;
    g_haveFrame = true;
    const bool firstFrame = !m_haveHead;
    const Pose headBefore = m_head;  // in the space before a change, for FollowSpaceChange
    if (frame.headValid) {
        m_head = frame.head;
        m_haveHead = true;
    }
    if (firstFrame && m_haveHead) LayoutHome(true);
    if (m_xr.SpaceGeneration() != m_spaceGeneration && m_haveHead && frame.headValid) {
        m_spaceGeneration = m_xr.SpaceGeneration();
        // With nothing placed yet there's no arrangement to keep.
        if (firstFrame) Recenter();
        else FollowSpaceChange(headBefore, m_head);
    }
    if (m_xr.RecenterGeneration() != m_recenterGeneration && m_haveHead && frame.headValid) {
        const XrTime changeAt = m_xr.RecenterChangeTime();
        const bool waitingForChange = changeAt > 0 && frame.predictedDisplayTime < changeAt &&
                                      (changeAt - frame.predictedDisplayTime) < 1'000'000'000LL;
        if (!waitingForChange) {
            m_recenterGeneration = m_xr.RecenterGeneration();
            Recenter();
        }
    }

    m_input.Update(frame.predictedDisplayTime, m_settings.ignoreUntouchedStick);
    // A game's picture on its own: the once-a-second polling waits until the frame is handed in
    // (end of Frame), out of the time between waking and xrEndFrame that the headset measures
    // to decide how early to wake the app.
    m_deferHousekeeping = m_mode == Mode::Vr && !m_vrOverlay && m_vrHasFrame && m_warp <= 0.001f;
    if (!m_deferHousekeeping) PollBattery();
    ProcessNetwork();
    if (m_problem != m_spokenProblem) {
        m_spokenProblem = m_problem;
        if (m_settings.readAloud && !m_problem.empty()) Platform::Speak("Connection problem. " + m_problem);
    }
    if (m_disconnectRequested) DisconnectNow();
    UpdateMode(dt);
    UpdateDockPopup();
    UpdateBody(frame);
    UpdateInput(frame, dt);
    if (m_client.GetState() == StreamClient::State::Connected) {
        UpdateTracking(frame);
    } else {
        // Simultaneous controller/finger tracking is only useful in a PC game.
        m_input.SetSimultaneous(false);
    }
    // The monitors' pictures, for what is drawn with them below. The game's picture waits for
    // the late latch: nothing drawn in between needs it.
    m_vrLatched = false;
    m_vrImageFailed = false;
    m_vrLatchNs = 0;
    LatchVideo(frame, false);

    // Environment / passthrough.
    const Environment env = EnvironmentFromKey(m_settings.environment);
    const bool vrBackdrop = VrBackdropActive();
    m_xr.SetPassthrough(env == Environment::Passthrough && m_mode != Mode::Vr && !vrBackdrop);
    const bool passthroughHands = m_settings.passthroughHands && m_xr.PassthroughMaskSupported();
    m_hands.Update(m_input, frame.predictedDisplayTime,
                   m_mode != Mode::Vr || m_vrOverlay || passthroughHands);
    m_passthroughVertices.clear();
    m_passthroughIndices.clear();
    if (passthroughHands && frame.shouldRender) {
        m_hands.AppendPassthroughMesh(m_passthroughVertices, m_passthroughIndices);
        for (const auto& arm : m_passthroughArms) {
            if (!arm.valid) continue;
            AppendArmCapsule(arm.shoulder, arm.elbow, 0.075f, 0.05f, m_passthroughVertices, m_passthroughIndices);
            AppendArmCapsule(arm.elbow, arm.wrist, 0.05f, 0.035f, m_passthroughVertices, m_passthroughIndices);
        }
    }
    m_xr.UpdatePassthroughMask(m_passthroughVertices, m_passthroughIndices, frame.predictedDisplayTime);

    // During a game with nothing on top, drawing an empty eye layer over the stream would
    // only cost GPU time and heat. The performance overlay alone doesn't need it either: it
    // goes to the compositor as a layer of its own, redrawn when its numbers change. Drawing
    // both eye images every frame for it took enough GPU time that the headset started its
    // frames earlier, which added to the very latency it shows.
    Window* stats = m_windows.Find("stats");
    bool anyWindow = false;
    for (const auto& w : m_windows.All())
        if (w.get() != stats) anyWindow = anyWindow || w->visible || w->appear > 0.01f;
    const bool vrClear = m_mode == Mode::Vr && m_vrHasFrame && !m_vrOverlay && m_warp <= 0.001f && !anyWindow;
    const bool statsShown = stats && (stats->visible || stats->appear > 0.01f);
    const bool statsLayer = vrClear && statsShown && stats->visible && stats->appear > 0.98f;
    UpdateStatsLayer(stats, frame.shouldRender && statsLayer, dt);
    const bool uiLayer = !(vrClear && (!statsShown || statsLayer));
    m_keyboard.SetVisible(IsVisible("keyboard"));
    if (Window* kbw = m_windows.Find("keyboard"); kbw && kbw->visible) m_keyboard.Size(*kbw);
    m_windows.RenderCanvases(dt, float(m_time));
    m_windows.SortForDrawing(m_head.position);
    UpdateUiLayers(frame.shouldRender, uiLayer);
    if (frame.shouldRender && uiLayer) {
        RenderEyes(frame, dt);
        // The GPU starts on the eye images now instead of when the frame is handed in, so the
        // game's picture, drawn last, isn't queued behind work that could already be done.
        glFlush();
    }
    SteerVrTiming(frame);
    // Late latch: the game's picture is picked up here and nowhere earlier, as the last thing
    // before the frame is handed in, and frames decoded while we rendered still make it into
    // this frame's compositor layers (VR stream, monitor layers) instead of waiting a whole
    // frame. The headset starts our frame just early enough for everything from here on to be
    // done in time: whatever sits between this and xrEndFrame is time a picture waits.
    // A test of exactly that (debug.rincast.prelatch_ms): work added before the pickup. If
    // "woken ... before the display" in the log grows by as much, the headset counts all of
    // the frame, and what runs before the pickup today is worth moving out of it.
    if (m_debugPreLatchMs > 0 && m_mode == Mode::Vr) {
        const int64_t until = rc::NowNs() + int64_t(m_debugPreLatchMs * 1e6f);
        while (rc::NowNs() < until) {
        }
    }
    StepVrBackdrop(dt);
    m_lateLatchNs = rc::NowNs();
    LatchVideo(frame, true);
    if (frame.shouldRender) UpdateVrBackdrop();
    {
        const double lead = double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - m_lateLatchNs);
        if (lead > 0 && lead < 1e8) m_latchLeadNs = m_latchLeadNs > 0 ? m_latchLeadNs * 0.95 + lead * 0.05 : lead;
    }
    if (frame.shouldRender && m_mode == Mode::Vr && m_vrBackdropBlend <= 0.001f && m_settings.frameGeneration && !m_vrLatched)
        GenerateFrame(frame);
    BuildLayers(frame, uiLayer);
    const bool alpha = m_xr.PassthroughActive() || !m_underlays.empty();
    const XrResult result = m_xr.EndFrame(frame, m_underlays, alpha, m_overlays, uiLayer);
    if (m_uiProbe) LogUiProbe(frame, wokeNs, result);
    // The error can come from either projection as well as from a quad.
    // A transient bad view must not permanently demote the controls.
    if (result == XR_ERROR_POSE_INVALID && m_mode == Mode::Desktop && m_time >= m_retryChromeAt) {
        for (const auto* w : m_windows.DrawOrder()) {
            if (!w->chromeLayerBacked) continue;
            m_retryChromeAt = m_time + 2.0;
            RC_LOGW("Desktop: retrying monitor chrome layers in 2s after invalid pose");
            break;
        }
    }
    // A successfully released image still hasn't made it to the display
    // if the runtime rejected the projection. Don't count it as progress.
    if ((result == XR_ERROR_LAYER_INVALID || result == XR_ERROR_POSE_INVALID ||
         result == XR_ERROR_SWAPCHAIN_RECT_INVALID) &&
        std::find(m_underlays.begin(), m_underlays.end(),
                  reinterpret_cast<const XrCompositionLayerBaseHeader*>(&m_vrLayer)) != m_underlays.end()) {
        InvalidateVrPicture();
        m_vrLatched = false;
        m_vrImageFailed = true;
    }
    LogVrTiming(frame, wokeNs);
    CheckVrProgress(frame.shouldRender);
    // Before the next xrWaitFrame, outside the frame the headset times.
    if (m_deferHousekeeping) {
        m_deferHousekeeping = false;
        PollBattery();
        PollDebugProperties();
        UpdateUsbNetwork();
    }
    ApplyPerformanceLevels();
}

void App::PollBattery() {
    const int64_t now = rc::NowNs();
    if (now - m_batteryAt < 1'000'000'000LL) return;
    m_batteryAt = now;
    rc::BatteryPayload next{};
    next.magic = rc::kBatteryMagic;
    next.devices[0] = Platform::HeadsetBattery();
    for (int hand = 0; hand < 2; ++hand) next.devices[hand + 1] = m_input.ControllerBattery(hand);
    std::lock_guard batteryLock(m_batteryMutex);
    if (std::memcmp(&next, &m_battery, sizeof(next)) != 0)
        RC_LOGI("Battery HMD=%.3f/%u left=%.3f/%u right=%.3f/%u", next.devices[0].level, next.devices[0].flags,
            next.devices[1].level, next.devices[1].flags, next.devices[2].level, next.devices[2].flags);
    m_battery = next;
}

// Higher CPU/GPU levels while a game is shown, the lowest sustained ones otherwise. Applied once
// per session start and mode change; a no-op until the session runs.
void App::ApplyPerformanceLevels() {
    if (!m_xr.Running()) {
        m_perfApplied = -1;
        return;
    }
    const int want = m_mode == Mode::Vr ? 1 : 0;
    if (m_perfApplied == want) return;
    m_perfApplied = want;
    m_xr.SetPerformanceLevels(want == 1);
}

#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif

// The GPU's time for the game's picture, measured on one frame at a time: a result is read
// when it is ready, a frame or two later, and never waited for.
void App::TimeVrDraw(bool begin) {
    if (!m_vrTimerChecked) {
        m_vrTimerChecked = true;
        const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        if (extensions && std::strstr(extensions, "GL_EXT_disjoint_timer_query")) glGenQueries(1, &m_vrTimer);
    }
    if (!m_vrTimer) return;
    if (begin) {
        if (m_vrTimerPending) {
            GLuint available = 0;
            glGetQueryObjectuiv(m_vrTimer, GL_QUERY_RESULT_AVAILABLE, &available);
            if (!available) return;
            m_vrTimerPending = false;
            GLuint ns = 0;
            glGetQueryObjectuiv(m_vrTimer, GL_QUERY_RESULT, &ns);
            GLint disjoint = 0;
            glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
            if (!disjoint) {
                m_timingGpuNs += double(ns);
                m_timingGpuFrames++;
            }
        }
        // Sample 1 in 16 VR frames so mobile GLES drivers don't flush tile bins every frame for timing.
        if ((m_vrTimerSkip++ & 15u) != 0) return;
        glBeginQuery(GL_TIME_ELAPSED_EXT, m_vrTimer);
        m_vrTimerRunning = true;
    } else if (m_vrTimerRunning) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        m_vrTimerRunning = false;
        m_vrTimerPending = true;
    }
}

void App::LogVrTiming(const FrameState& frame, int64_t wokeNs) {
    const int64_t now = rc::NowNs();
    if (m_mode != Mode::Vr) {
        m_timingLogNs = now;
        m_timingFrames = m_timingGpuFrames = 0;
        m_timingWakeLeadNs = m_timingLatchNs = m_timingSubmitNs = m_timingGpuNs = 0;
        m_flowDisplays = m_flowShown = m_flowLate = 0;
        m_flowDecodedStart = 0;
        m_flowDecodeMaxMs = 0;
        m_flowSlackMs.clear();
        m_flowWaiting[0] = m_flowWaiting[1] = m_flowWaiting[2] = 0;
        m_flowSlips = 0;
        return;
    }
    if (m_vrLatchNs) {
        m_timingWakeLeadNs += double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - wokeNs);
        m_timingLatchNs += double(m_vrLatchNs - wokeNs);
        m_timingSubmitNs += double(now - m_vrLatchNs);
        m_timingFrames++;
    }
    m_flowDisplays++;
    if (m_vrLatched) m_flowShown++;
    if (now - m_timingLogNs < 5'000'000'000LL) return;
    m_timingLogNs = now;
    uint32_t decoded = 0;
    {
        std::lock_guard lock(m_decoderMutex);
        auto it = m_decoders.find(rc::kVrStreamId);
        if (it != m_decoders.end() && it->second) decoded = it->second->DecodedFrames();
    }
    if (m_flowDisplays && decoded >= m_flowDecodedStart && m_flowDecodedStart) {
        // Decoded but never shown: skipped to catch up (see VideoDecoder::Latch). A display
        // without a new picture repeats the last one (or a generated one).
        const int n = int(decoded - m_flowDecodedStart);
        RC_LOGI("VR frame flow over %d displays: %d decoded, %d shown, %d never shown, %d displays "
                "repeated, %d decoded after their latch; slowest decode %.1f ms",
                m_flowDisplays, n, m_flowShown, std::max(0, n - m_flowShown), m_flowDisplays - m_flowShown, m_flowLate,
                m_flowDecodeMaxMs);
        // How far ahead poses are predicted, and where that time goes (the last second's stages).
        std::string stages;
        for (int i = 0; i < kStageCount; i++) {
            if (m_stats.stageMs[i] < 0) continue;
            char part[48];
            snprintf(part, sizeof(part), "%s%s %.1f", stages.empty() ? "" : ", ", kLatencyStages[i].key, m_stats.stageMs[i]);
            stages += part;
        }
        RC_LOGI("VR prediction: %.1f ms past the display time, %.1f ms from the pose to its display; %s",
                m_pipelineLatencyMs, m_stats.latencyMs, stages.empty() ? "stages not measured yet" : stages.c_str());
    }
    if (m_flowSlackMs.size() >= 20) {
        // When frames were decoded against the late latch: what the margin has to cover. Folded
        // symmetrically into [-50%, +50%) of a display period around the target, matching SteerVrTiming.
        std::sort(m_flowSlackMs.begin(), m_flowSlackMs.end());
        const auto at = [&](double part) { return m_flowSlackMs[size_t(part * double(m_flowSlackMs.size() - 1))]; };
        RC_LOGI("VR frame arrival: decoded %.1f ms before the latch in the middle, 5%% of frames under %.1f ms, 1%% under "
                "%.1f ms, the latest %.1f ms (below 0: after it); margin %.1f ms, %s; taken with 0, 1, 2 newer pictures "
                "waiting: %d, %d, %d; the PC let them run out %d times",
                at(0.5), at(0.05), at(0.01), m_flowSlackMs.front(), m_phaseMarginNs / 1e6,
                m_queueWanted ? "one picture may wait" : "no picture meant to wait", m_flowWaiting[0],
                m_flowWaiting[1], m_flowWaiting[2], m_flowSlips);
    }
    if (now - m_poseWaitAtNs < 5'000'000'000LL) {
        if (PcDualPose() && m_poseWaitHasP10) {
            RC_LOGI("VR poses: held back %.1f ms (dual, safety -%.1f ms); on the PC JIT waited %.1f ms (p50 %.1f, "
                    "p10 %.1f, p02 %.1f ms; below 0: missed)",
                    m_poseHoldNs / 1e6,
                    double(ComputePoseSafetyLeadNs(frame.period > 0 ? frame.period : m_poseWaitPeriodNs)) / 1e6,
                    double(m_poseWaitNs) / 1e6, double(m_poseWaitMedianNs) / 1e6, double(m_poseWaitP10Ns) / 1e6,
                    double(m_poseWaitLowNs) / 1e6);
        } else {
            RC_LOGI("VR poses: held back %.1f ms before sending; on the PC they waited %.1f ms for SteamVR to take "
                    "them, the 2%% that waited least %.1f ms (below 0: missed one)",
                    m_poseHoldNs / 1e6, double(m_poseWaitNs) / 1e6, double(m_poseWaitLowNs) / 1e6);
        }
    }
    m_flowSlackMs.clear();
    m_flowWaiting[0] = m_flowWaiting[1] = m_flowWaiting[2] = 0;
    m_flowSlips = 0;
    m_flowDecodedStart = decoded;
    m_flowDisplays = m_flowShown = m_flowLate = 0;
    m_flowDecodeMaxMs = 0;
    if (m_timingFrames) {
        const double n = m_timingFrames * 1e6;
        RC_LOGI("VR frame timing at %.0f Hz: woken %.1f ms before the display, the picture picked up %.2f ms after "
                "waking and handed in %.2f ms later, drawn in %.2f ms of GPU time (%d measured)",
                m_xr.RefreshRate(), m_timingWakeLeadNs / n, m_timingLatchNs / n, m_timingSubmitNs / n,
                m_timingGpuFrames ? m_timingGpuNs / (m_timingGpuFrames * 1e6) : 0.0, m_timingGpuFrames);
    }
    m_timingFrames = m_timingGpuFrames = 0;
    m_timingWakeLeadNs = m_timingLatchNs = m_timingSubmitNs = m_timingGpuNs = 0;
}

void App::UpdateInput(const FrameState& frame, float dt) {
    const bool uiActive = m_mode != Mode::Vr || m_vrOverlay;
    for (int h = 0; h < 2; h++) {
        const HandInput& in = m_input.Hand(h);
        auto& r = m_rays[h];
        const bool was = r.triggerDown;
        r.valid = uiActive && in.active && in.aimValid;
        r.origin = in.aim.position;
        // Steady the pointer when it's nearly still (more so for tracked hands), without
        // lag when it really moves.
        {
            const Vec3 target = in.aim.Forward();
            Vec3& smooth = m_smoothDir[h];
            const Vec3 delta = target - smooth;
            const float moved = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
            const float follow = std::clamp((in.isHand ? 0.12f : 0.3f) + moved * (in.isHand ? 18.f : 40.f), 0.f, 1.f);
            smooth = r.valid ? smooth + delta * follow : target;
            const float len = std::sqrt(smooth.x * smooth.x + smooth.y * smooth.y + smooth.z * smooth.z);
            r.dir = len > 0.001f ? smooth * (1.f / len) : target;
        }
        r.triggerDown = was ? in.trigger > 0.35f : in.trigger > 0.65f;
        r.triggerPressed = r.triggerDown && !was;
        r.triggerReleased = !r.triggerDown && was;
        r.scroll = std::fabs(in.thumbstick.y) > 0.15f ? in.thumbstick.y * m_settings.scrollSpeed : 0.f;
        r.push = in.thumbstick.y;

        r.stickX = in.thumbstick.x;
        // The grip takes hold of a window (WindowManager): the raw aim, so it follows the hand
        // exactly, and hysteresis like the trigger's.
        r.aim = in.aim;
        r.isHand = in.isHand;
        const bool gripWas = r.gripDown;
        r.gripDown = r.valid && !in.isHand && (gripWas ? in.squeeze > 0.35f : in.squeeze > 0.65f);
        r.gripPressed = r.gripDown && !gripWas;
        r.detachPressed = r.valid && !in.isHand && in.secondary && !m_handState[h].detachSecondary;
        m_handState[h].detachSecondary = in.secondary;
        // Left menu: toggle the dock (desktop) / double-press opens the VR overlay. On the
        // desktop while SteamVR runs, a double-press opens the same small menu, with "Back to
        // VR" where it has "Back to desktop" in VR: one gesture and one menu both ways.
        // With menuSwitchesMode, the double-press skips the menu and goes straight to the
        // other side (the menu is still on A and B held).
        if (in.menu && !m_handState[h].menu) {
            int64_t now = rc::NowNs();
            const bool twice = now - m_lastMenuPressNs < 450'000'000LL;
            if (m_mode == Mode::Vr) {
                if (twice && m_settings.menuSwitchesMode) {
                    ExitVr(true);
                    now = 0;
                } else if (twice) {
                    ToggleWindow("vr-overlay", !m_vrOverlay);
                }
            } else if (m_mode == Mode::Desktop) {
                if (twice && VrRunning()) {
                    ToggleWindow("dock");  // undo the first press
                    if (m_settings.menuSwitchesMode)
                        LaunchSteamVr();
                    else
                        ToggleWindow("vr-overlay", !IsVisible("vr-overlay"));
                    now = 0;  // a third press starts over
                } else {
                    ToggleWindow("dock");
                }
            } else {
                screens::ToggleMenu(*this);
            }
            m_lastMenuPressNs = now;
        }
        m_handState[h].menu = in.menu;
    }
    // Both grips held: the keyboard, without hunting for the dock's button first. Not while a
    // grip holds a window, or a window is being moved.
    {
        const HandInput& left = m_input.Hand(0);
        const HandInput& right = m_input.Hand(1);
        const bool both = left.active && right.active && left.squeeze > 0.7f && right.squeeze > 0.7f &&
                          !m_windows.Dragging() && !m_windows.GripGrabbed(0) && !m_windows.GripGrabbed(1);
        const float before = m_gripsHeld;
        m_gripsHeld = both ? m_gripsHeld + dt : 0.f;
        if (before < 0.5f && m_gripsHeld >= 0.5f && m_mode == Mode::Desktop) ToggleWindow("keyboard", !IsVisible("keyboard"));
    }
    // X (left) or A (right) tapped on its own: the PC's back or forward button, used below.
    // Holding X or A on its own toggles the keyboard in Desktop mode.
    // Grip stays free for grabbing screens (feat/window-free-placement).
    bool backForwardTapped[2];
    bool keyboardHold[2];
    {
        bool pressed[2], chorded[2], usable[2];
        for (int h = 0; h < 2; h++) {
            const HandInput& in = m_input.Hand(h);
            pressed[h] = in.primary;
            chorded[h] = in.secondary;
            usable[h] = in.active && !in.isHand;
        }
        m_backForwardTaps.Update(pressed, chorded, usable, dt, backForwardTapped, keyboardHold);
    }
    // Left X + Y held, or X / A long-pressed on its own: toggle the virtual keyboard.
    {
        const HandInput& left = m_input.Hand(0);
        const bool xyHeld = left.active && !left.isHand && left.primary && left.secondary &&
                            !m_windows.Dragging() && !m_windows.GripGrabbed(0);
        const float before = m_xyHeld;
        m_xyHeld = xyHeld ? m_xyHeld + dt : 0.f;
        int kbHand = -1;
        if (before < 0.45f && m_xyHeld >= 0.45f) kbHand = 0;
        else if (keyboardHold[1] && !m_windows.Dragging() && !m_windows.GripGrabbed(1)) kbHand = 1;
        else if (keyboardHold[0] && !m_windows.Dragging() && !m_windows.GripGrabbed(0)) kbHand = 0;
        if (kbHand >= 0 && m_mode == Mode::Desktop) {
            ToggleWindow("keyboard", !IsVisible("keyboard"));
            if (m_settings.haptics) m_input.Vibrate(kbHand, 0.3f, 0.025f);
            if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
        }
    }
    // One-handed route to the same menu for the right hand: hold A and B.
    {
        const HandInput& right = m_input.Hand(1);
        const bool held = right.active && right.primary && right.secondary;
        const float before = m_abHeld;
        m_abHeld = held ? m_abHeld + dt : 0.f;
        if (before < 0.6f && m_abHeld >= 0.6f) {
            if (m_mode == Mode::Vr) {
                ToggleWindow("vr-overlay", !m_vrOverlay);
            } else if (m_mode == Mode::Desktop) {
                ToggleWindow("dock");
            } else {
                screens::ToggleMenu(*this);
            }
        }
    }

    // Both thumbsticks held in: the performance overlay on or off, in a game too (which sees the
    // clicks as well; holding them a moment keeps a quick press in a game from toggling it).
    {
        const HandInput& left = m_input.Hand(0);
        const HandInput& right = m_input.Hand(1);
        const bool both = m_settings.statsSticks && left.active && right.active && !left.isHand && !right.isHand &&
                          left.thumbstickClick && right.thumbstickClick;
        const float before = m_sticksHeld;
        m_sticksHeld = both ? m_sticksHeld + dt : 0.f;
        if (before < 0.4f && m_sticksHeld >= 0.4f && (m_mode == Mode::Vr || m_mode == Mode::Desktop)) {
            ToggleStats();
            if (m_settings.haptics)
                for (int h = 0; h < 2; h++) m_input.Vibrate(h, 0.3f, 0.03f);
        }
    }

    m_windows.SetSnapEnabled(m_settings.screenLinking);  // turning it off drops the links (onSnapChange saves)
    m_windows.SetLevelSnapEnabled(m_settings.levelSnap);
    m_windows.Update(m_rays, m_head, dt, float(m_time), m_hits);
    if (m_settings.haptics && m_windows.ConsumeHaptic())
        m_input.Vibrate(m_windows.HapticHand(), m_windows.HapticStrength(), m_windows.HapticDuration());
    if (m_windows.UiContext().ConsumeHoverChange() && m_settings.haptics) m_input.Vibrate(m_windows.HapticHand(), 0.06f, 0.008f);
    if (const std::string speech = m_windows.UiContext().ConsumeSpeech(); m_settings.readAloud && !speech.empty()) Platform::Speak(speech);
    const bool uiClicked = m_windows.UiContext().ConsumeClick();
    if (uiClicked && m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
    if (m_settings.haptics && uiClicked)
        m_input.Vibrate(m_windows.HapticHand(), 0.35f, 0.025f);

    // Click empty space outside all windows in Desktop mode to summon/open the dock.
    {
        bool usable[2], onEmpty[2], triggerDown[2], triggerPressed[2], triggerReleased[2], emptyClicked[2];
        for (int h = 0; h < 2; h++) {
            usable[h] = m_mode == Mode::Desktop && m_rays[h].valid && !m_windows.Dragging() &&
                        !m_windows.GripGrabbed(h) && m_dragHand != h;
            onEmpty[h] = m_hits[h].window == nullptr;
            triggerDown[h] = m_rays[h].triggerDown;
            triggerPressed[h] = m_rays[h].triggerPressed;
            triggerReleased[h] = m_rays[h].triggerReleased;
        }
        m_emptySpaceClick.Update(usable, onEmpty, triggerDown, triggerPressed, triggerReleased, dt, emptyClicked);
        for (int h = 1; h >= 0; h--) {
            if (emptyClicked[h]) {
                SummonDock(h);
                break;
            }
        }
    }

    // A laser resting on the desktop lets the PC's own mouse be (desktopLaserAutoSleep). It
    // wakes at once when it moves, a button is used, or it comes to a panel of ours.
    for (int h = 0; h < 2; h++) {
        const HandInput& in = m_input.Hand(h);
        const auto& r = m_rays[h];
        const auto& st = m_handState[h];
        const bool input = r.triggerDown || in.squeeze > 0.4f || in.primary || in.secondary ||
                           in.thumbstickClick || in.menu || std::fabs(in.thumbstick.x) > 0.3f ||
                           std::fabs(in.thumbstick.y) > 0.3f;
        const bool onPanel = m_hits[h].window && m_hits[h].window->kind == WindowKind::Ui;
        const bool holding = h == m_dragHand || st.trigger || st.secondary || st.stickClick ||
                             m_windows.Dragging() || m_windows.GripGrabbed(h);
        m_laserSleep[h].Update(m_settings.desktopLaserAutoSleep && m_mode == Mode::Desktop, r.valid, r.origin, r.dir,
                               input || onPanel, holding, dt);
    }

    // ---- PC mouse from laser over a monitor ----
    if (m_mode != Mode::Desktop || m_windows.Dragging() || !m_settings.desktopInput) {
        ReleaseDesktopButtons();
        return;
    }
    if (m_dragHand >= 0 && !m_rays[m_dragHand].valid) ReleaseDesktopButtons();  // lost tracking
    bool onMonitor[2], triggerDown[2];
    for (int h = 0; h < 2; h++) {
        const WindowHit& hit = m_hits[h];
        onMonitor[h] = !m_laserSleep[h].Asleep() && hit.window && hit.window->kind == WindowKind::Video &&
                       hit.zone == HitZone::Content;
        triggerDown[h] = m_rays[h].triggerDown;
    }
    const int mouseHand = PickMouseHand(onMonitor, triggerDown, m_dragHand);
    if (mouseHand < 0) {
        // Nothing held, and no laser on a monitor.
        ReleaseDesktopButtons();
        return;
    }
    uint16_t slot = 0;
    Vec2 uv;
    if (onMonitor[mouseHand]) {
        // A drag carries over to the monitor the laser moved onto, while staying on the same host.
        const WindowHit& hit = m_hits[mouseHand];
        if (!ParseMonitorWindowId(hit.window->id, slot)) {
            ReleaseDesktopButtons();
            return;
        }
        if (m_dragHand == mouseHand && m_dragSlot >= 0 && SlotHost(slot) != SlotHost(uint16_t(m_dragSlot))) {
            slot = uint16_t(m_dragSlot);
            const Window* w = m_windows.Find(MonitorWindowId(slot));
            if (!w || !w->visible) {
                ReleaseDesktopButtons();
                return;
            }
            const auto& r = m_rays[mouseHand];
            uv = ClampedContentUv({w->pose, w->widthM, w->HeightM(), w->curveRadius}, r.origin, r.dir);
        } else {
            uv = hit.uv;
        }
    } else {
        // Held past the monitor's edge (or over its bar): the cursor stays on its edge, and
        // scrollbars, selections and windows dragged on the PC keep following.
        if (m_dragSlot < 0) {
            ReleaseDesktopButtons();
            return;
        }
        slot = uint16_t(m_dragSlot);
        const Window* w = m_windows.Find(MonitorWindowId(slot));
        if (!w || !w->visible) {
            ReleaseDesktopButtons();
            return;
        }
        const auto& r = m_rays[mouseHand];
        uv = ClampedContentUv({w->pose, w->widthM, w->HeightM(), w->curveRadius}, r.origin, r.dir);
    }
    const int targetHost = SlotHost(slot);
    StreamClient* targetClient = HostClient(targetHost);
    if (!targetClient || targetClient->GetState() != StreamClient::State::Connected) {
        ReleaseDesktopButtons();
        return;
    }
    rc::PointerPayload p{};
    p.monitorStreamId = SlotStreamId(slot);
    p.visible = 1;
    p.u = uv.x;
    p.v = uv.y;

    const HandInput& in = m_input.Hand(mouseHand);
    auto& st = m_handState[mouseHand];
    if (st.usingHand != in.isHand) {
        if (m_dragHand == mouseHand) ReleaseDesktopButtons();
        st.usingHand = in.isHand;
    }
    // Pulling a controller's trigger moves the ray a little, which the PC would take for
    // a drag: the cursor stays where the press landed until the ray has clearly moved
    // away, so a click is a click. The drag then starts from the pressed spot.
    if (!in.isHand && onMonitor[mouseHand]) {
        const WindowHit& hit = m_hits[mouseHand];
        const bool down = m_rays[mouseHand].triggerDown;
        if (down && !st.trigger) {
            st.pressHeld = true;
            st.pressStream = int(slot);
            st.pressUv = uv;
            st.pressPoint = hit.point;
            st.pressTime = 0;
        } else if (!down && !st.trigger) {
            st.pressHeld = false;
        }
        if (down) st.pressTime += dt;
        // (On the frame the trigger lets go, the button goes up where it went down.)
        // A click is quick: a press held longer is a drag, even a small one (selecting text).
        if (st.pressHeld) {
            const Vec3 d = hit.point - st.pressPoint;
            const float moved = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            constexpr float kDragStartRad = 0.012f;  // about 0.7 degrees of ray travel
            constexpr float kClickHoldS = 0.25f;
            if (int(slot) != st.pressStream || moved > std::max(hit.distance, 0.1f) * kDragStartRad ||
                (down && st.pressTime > kClickHoldS)) {
                st.pressHeld = false;
            } else {
                p.u = st.pressUv.x;
                p.v = st.pressUv.y;
            }
        }
    } else {
        st.pressHeld = false;
    }
    p.inputSeq = ++m_pointerSeq;
    targetClient->SendPointer(p);

    // Whichever button is down now, this hand keeps the mouse until it lets go.
    const auto keepDrag = [&] {
        const bool held = st.trigger || st.secondary || st.stickClick;
        m_dragHand = held ? mouseHand : -1;
        m_dragSlot = held ? int(slot) : -1;
    };
    // Only deliberate input counts, not a resting laser or one crossing a screen.
    const auto focusMonitor = [&](uint16_t inputSlot) {
        SetFocusedHost(SlotHost(inputSlot));
        if (auto it = m_desktopStreams.find(inputSlot); it != m_desktopStreams.end())
            m_lastInputMonitor = MonitorKey(it->second);
    };
    // X (left) or A (right) tapped alone: back or forward button on the pointed host.
    for (int h = 0; h < 2; h++) {
        if (!backForwardTapped[h]) continue;
        uint16_t bfSlot = slot;
        if (onMonitor[h] && !ParseMonitorWindowId(m_hits[h].window->id, bfSlot)) bfSlot = slot;
        StreamClient* bfClient = HostClient(SlotHost(bfSlot));
        if (bfClient && bfClient->GetState() == StreamClient::State::Connected) focusMonitor(bfSlot);
        else bfClient = targetClient;
        const int index = h == 0 ? 3 : 4;
        bfClient->SendControl({{"type", rc::msg::kMouseButton}, {"button", index}, {"down", true}});
        bfClient->SendControl({{"type", rc::msg::kMouseButton}, {"button", index}, {"down", false}});
        if (m_settings.haptics) m_input.Vibrate(h, 0.25f, 0.02f);
    }
    // targetHost stays pinned during the drag, even if keyboard focus changes.
    const auto send = [&](const json& event) { targetClient->SendControl(event); };
    auto button = [&](bool now, bool& prev, int index) {
        if (now != prev) {
            if (now) {
                focusMonitor(slot);
                m_buttonHost[mouseHand] = targetHost;
                st.buttons.Press(index, m_keyboard.TakeClickModifiers(), send);
                if (m_settings.haptics) m_input.Vibrate(mouseHand, 0.25f, 0.02f);
            } else {
                st.buttons.Release(index, send);
            }
            prev = now;
        }
    };
    if (in.isHand) {
        const bool down = m_rays[mouseHand].triggerDown;
        using Pinch = HandState::Pinch;
        if (down && !st.trigger) {
            m_buttonHost[mouseHand] = targetHost;
            focusMonitor(slot);
            st.pinch = Pinch::Undecided;
            st.pinchTime = 0;
            st.pinchStartV = st.pinchLastV = uv.y;
        }
        const auto click = [&](int index) {
            focusMonitor(slot);
            st.buttons.Press(index, m_keyboard.TakeClickModifiers(), send);
            st.buttons.Release(index, send);
            if (m_settings.haptics) m_input.Vibrate(mouseHand, 0.25f, 0.02f);
        };
        if (down) {
            st.pinchTime += dt;
            if (st.pinch == Pinch::Undecided && std::fabs(uv.y - st.pinchStartV) > 0.02f) st.pinch = Pinch::Scrolling;
            if (st.pinch == Pinch::Scrolling) {
                // The page follows the hand, as on a touch screen.
                focusMonitor(slot);
                targetClient->SendControl({{"type", rc::msg::kMouseWheel}, {"dx", 0.f}, {"dy", (uv.y - st.pinchLastV) * 24.f * m_settings.scrollSpeed}});
                st.pinchLastV = uv.y;
            } else if (st.pinch == Pinch::Undecided && st.pinchTime > 0.6f) {
                click(1);
                st.pinch = Pinch::Done;
            }
        } else if (st.trigger && st.pinch == Pinch::Undecided) {
            click(0);
        }
        st.trigger = down;
        keepDrag();
        (void)frame;
        return;
    }
    button(m_rays[mouseHand].triggerDown, st.trigger, 0);
    // B or Y right-clicks, a moment later: holding A and B opens the menu instead.
    if (in.secondary && in.primary) st.chord = true;
    if (in.secondary) {
        st.secondaryHeld += dt;
    } else if (st.secondaryHeld > 0 && !st.secondary && !st.chord) {
        // A quick tap, over before the wait ended: still a click.
        button(true, st.secondary, 1);
    }
    button(in.secondary && !st.chord && (st.secondary || st.secondaryHeld > 0.1f), st.secondary, 1);
    if (!in.secondary) {
        st.secondaryHeld = 0;
        if (!in.primary) st.chord = false;
    }
    button(in.thumbstickClick, st.stickClick, 2);
    keepDrag();
    // Smooth scrolling: thumbstick -> wheel notches.
    const float sy = std::fabs(in.thumbstick.y) > 0.2f ? in.thumbstick.y : 0.f;
    const float sx = std::fabs(in.thumbstick.x) > 0.5f ? in.thumbstick.x : 0.f;
    if (sy != 0 || sx != 0) {
        focusMonitor(slot);
        targetClient->SendControl({{"type", rc::msg::kMouseWheel},
                                   {"dx", sx * dt * 8.f * m_settings.scrollSpeed},
                                   {"dy", sy * dt * 12.f * m_settings.scrollSpeed}});
    }
    (void)frame;
}

void App::ReleaseDesktopButtons() {
    for (int h = 0; h < 2; h++) {
        auto& st = m_handState[h];
        StreamClient* hc = HostClient(m_buttonHost[h]);
        // Never send a disconnected companion's key-ups to the primary PC.
        st.buttons.ReleaseAll([&](const json& event) {
            if (hc && hc->GetState() == StreamClient::State::Connected) hc->SendControl(event);
        });
        st.trigger = st.secondary = st.stickClick = false;
        st.pressHeld = false;
        st.secondaryHeld = 0;
        m_buttonHost[h] = kPrimaryHost;
    }
    m_dragHand = m_dragSlot = -1;
}

static void PutHead(rc::TrackingPayload& t, const Pose& p, const Vec3& lin, const Vec3& ang) {
    t.hmd.orientation[0] = p.orientation.x;
    t.hmd.orientation[1] = p.orientation.y;
    t.hmd.orientation[2] = p.orientation.z;
    t.hmd.orientation[3] = p.orientation.w;
    t.hmd.position[0] = p.position.x;
    t.hmd.position[1] = p.position.y;
    t.hmd.position[2] = p.position.z;
    std::memcpy(t.hmdLinearVelocity, &lin, sizeof(float) * 3);
    std::memcpy(t.hmdAngularVelocity, &ang, sizeof(float) * 3);
}

template <typename Controller>
static void PutGrip(Controller& c, const Pose& g, const Vec3& lin, const Vec3& ang) {
    c.pose.orientation[0] = g.orientation.x;
    c.pose.orientation[1] = g.orientation.y;
    c.pose.orientation[2] = g.orientation.z;
    c.pose.orientation[3] = g.orientation.w;
    c.pose.position[0] = g.position.x;
    c.pose.position[1] = g.position.y;
    c.pose.position[2] = g.position.z;
    std::memcpy(c.linearVelocity, &lin, sizeof(float) * 3);
    std::memcpy(c.angularVelocity, &ang, sizeof(float) * 3);
}

void App::PoseThread() {
#ifdef __ANDROID__
    // Poses are sent from here a millisecond or two before SteamVR takes them: woken late, this
    // thread would cost the game a fresh pose. Raised, and known to the runtime as app work.
    const pid_t tid = gettid();
    if (setpriority(PRIO_PROCESS, id_t(tid), -10) != 0) RC_LOGW("Pose thread: priority not raised");
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    m_xr.RegisterWorkerThread(int32_t(tid));
#endif
    std::unique_lock lock(m_poseMutex);
    while (!m_poseThreadStop) {
        if (m_poseQueue.empty()) {
            m_poseCv.wait(lock);
            continue;
        }
        const int64_t targetNs = m_poseQueue.front().sendAtNs;
        const int64_t wait = targetNs - rc::NowNs();
        if (wait > 300'000) {
            m_poseCv.wait_for(lock, std::chrono::nanoseconds(wait - 250'000));
            continue;
        }
        if (wait > 0) {
            lock.unlock();
#if defined(__ANDROID__) || defined(__linux__)
            timespec ts{};
            ts.tv_sec = time_t(targetNs / 1'000'000'000LL);
            ts.tv_nsec = long(targetNs % 1'000'000'000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
            }
#else
            std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
#endif
            lock.lock();
            continue;
        }
        HeldPose p = std::move(m_poseQueue.front());
        m_poseQueue.pop_front();
        lock.unlock();
        SendPose(p);
        lock.lock();
    }
}

// Head and controllers located again for the same display time, now that it is later: what
// the PC renders with is that much fresher, and predicted that much less far ahead.
void App::SendPose(HeldPose& p) {
    rc::TrackingPayload& t = p.t;
    if ((p.relocateHead || p.relocateGrip[0] || p.relocateGrip[1]) &&
        (p.mustRelocate || rc::NowNs() - int64_t(t.sampleTimeNs) >= 300'000)) {
        t.sampleTimeNs = uint64_t(rc::NowNs());
        Pose pose;
        Vec3 lin, ang;
        if (p.relocateHead && m_xr.LocateSpace(m_xr.ViewSpace(), p.target, pose, &lin, &ang)) PutHead(t, pose, lin, ang);
        for (int h = 0; h < 2; h++) {
            if (!p.relocateGrip[h]) continue;
            if (m_input.LocateGrip(h, p.target, pose, &lin, &ang)) PutGrip(t.controllers[h], pose, lin, ang);
            // The aim from the same moment as the grip, so the two stay together.
            if ((p.aim.validMask & (1u << h)) && m_input.LocateAim(h, p.target, pose))
                p.aim.poses[h] = {{pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                                  {pose.position.x, pose.position.y, pose.position.z}};
        }
    }
    rc::BatteryPayload battery{};
    { std::lock_guard batteryLock(m_batteryMutex); battery = m_battery; }
    m_client.SendTracking(t, p.hasGaze ? &p.gaze : nullptr, &battery, &p.aim);
    std::lock_guard lock(m_trackingSentMutex);
    m_trackingSent[t.targetDisplayTimeNs] = int64_t(t.sampleTimeNs);
    while (m_trackingSent.size() > 512) m_trackingSent.erase(m_trackingSent.begin());
}

// The PC's report of how long poses waited there for SteamVR. Held back by that much, they
// would arrive just in time; the 2% that waited least are kept 1 ms early, as Wi-Fi delays
// some packets more than others, and one that misses leaves the game a pose a frame old.
// Later in steps of about two thirds; earlier at once only when poses actually missed
// (lowNs < 0), by half when they were merely closer than the 1 ms: one noisy second of Wi-Fi
// then doesn't throw away what the hold had reached.
void App::OnPoseWait(const json& m) {
    const int64_t period = m.value("periodNs", int64_t(0));
    m_poseWaitNs = m.value("waitNs", int64_t(0));
    m_poseWaitLowNs = m.value("lowNs", int64_t(0));
    m_poseWaitPeriodNs = period;
    m_poseWaitHasP10 = m.contains("low10Ns");
    m_poseWaitP10Ns = m.value("low10Ns", m_poseWaitLowNs);
    m_poseWaitMedianNs = m.value("medianNs", m_poseWaitNs);
    m_poseWaitAtNs = rc::NowNs();
    if (!m_debugPoseHold || period <= 0) {
        m_poseHoldNs = 0;
        m_poseBridgeNext = false;
        return;
    }
    // While the PC is slipping its vsync (and for the 1 s reporting window after), poses land
    // across a moving vsync; don't let that smeared sample yank the hold off target.
    if (m_lastSlipEndNs && m_poseWaitAtNs < m_lastSlipEndNs + 1'200'000'000LL) return;
    const bool dual = PcDualPose() && m_poseWaitHasP10;
    const int64_t controlLowNs = dual ? m_poseWaitP10Ns : m_poseWaitLowNs;
    const PoseHoldStep step = StepPoseHold(m_poseHoldNs, controlLowNs, period, dual);
    m_poseHoldNs = step.nextHoldNs;
    if (step.wrappedBackward) m_poseBridgeNext = true;
}

void App::UpdateTracking(const FrameState& frame) {
    static int64_t lastProfilesNs = 0;
    const int64_t now = rc::NowNs();
    if (now - lastProfilesNs > 1'000'000'000LL) {
        lastProfilesNs = now;
        m_client.SendControl({{"type", rc::msg::kControllerProfiles},
                              {"controllerProfiles", {m_input.ControllerProfilePath(0), m_input.ControllerProfilePath(1)}}});
    }
    // Predict to when the PC's frame for this pose will reach the display.
    const XrTime target = frame.predictedDisplayTime + XrTime(m_pipelineLatencyMs * 1e6);
    HeldPose held;
    held.target = target;
    rc::TrackingPayload& t = held.t;
    t.sampleTimeNs = uint64_t(rc::NowNs());
    t.targetDisplayTimeNs = uint64_t(m_xr.ToMonotonicNs(target));
    Pose head;
    Vec3 lin, ang;
    if (m_xr.LocateSpace(m_xr.ViewSpace(), target, head, &lin, &ang)) {
        t.flags |= rc::kTrackHmdValid;
        PutHead(t, head, lin, ang);
        held.relocateHead = true;
    }
    HandInput predicted[2];
    m_input.Locate(target, predicted);
    // On the desktop (or on the way back into the game), the game keeps the hands it last saw.
    const bool freezeHands = m_settings.freezeHandsOnDesktop && (m_mode == Mode::Desktop || m_mode == Mode::LaunchingVr);
    for (int h = 0; h < 2; h++) {
        const HandInput& in = m_input.Hand(h);
        auto& c = t.controllers[h];
        if (freezeHands && m_frozenHand[h].valid) {
            const FrozenHand& f = m_frozenHand[h];
            c = f.c;
            if (f.hasBones) m_client.SendHandSkeleton(f.bones);
            continue;
        }
        if (!in.active) {
            // A controller held still goes to sleep after a while, and stops being tracked. Told
            // so, SteamVR took it away and games lost it (out of view) until it was moved again.
            // It stays where it was last seen instead, as it does in the headset's own home.
            if (m_haveControllerPose[h]) {
                c.flags = rc::kCtrlConnected | rc::kCtrlPoseValid;
                c.pose = m_controllerPose[h];
            }
            continue;
        }
        c.flags = rc::kCtrlConnected;
        rc::Pose joints[rc::kHandJointCount];
        const auto sendBones = [&] {
            rc::HandSkeletonPayload bones{};
            bones.hand = uint8_t(h);
            rc::HandJointsToBones(h, joints, bones.bones);
            m_client.SendHandSkeleton(bones);
            m_frozenHand[h].bones = bones;
            m_frozenHand[h].bonesNs = now;
        };
        const bool playingWithHand = in.isHand && m_settings.handsInGames && m_mode == Mode::Vr && m_input.LocateHandJoints(h, target, joints);
        // Only the fingers matter here: the bones are placed relative to the palm, so a slower
        // hand can't shake against the controller. The hand runs at about 30 Hz in this mode,
        // so don't ask it to predict as far ahead as the controller.
        if (in.held && m_input.LocateHandJoints(h, frame.predictedDisplayTime, joints)) sendBones();
        if (playingWithHand) {
            c.flags |= rc::kCtrlPoseValid;
            c.pose = rc::HandDevicePose(h, joints[0]);
            sendBones();
        } else if (predicted[h].gripValid) {
            c.flags |= rc::kCtrlPoseValid;
            PutGrip(c, predicted[h].grip, predicted[h].gripLinearVelocity, predicted[h].gripAngularVelocity);
            if (!in.isHand) {
                m_controllerPose[h] = c.pose;
                m_haveControllerPose[h] = true;
                held.relocateGrip[h] = true;
            }
        } else if (!in.isHand && m_haveControllerPose[h]) {
            c.flags |= rc::kCtrlPoseValid;  // tracking lost for a moment: where it was last seen
            c.pose = m_controllerPose[h];
        }
        if (in.isHand) c.flags |= rc::kCtrlHandTracked;
        // Don't leak clicks on the desktop or the overlay into a game still running behind them.
        const bool gameInput = m_mode == Mode::Vr && !m_vrOverlay;
        if (gameInput) {
            uint32_t b = 0;
            if (h == 0) {
                if (in.primary) b |= rc::kBtnX;
                if (in.secondary) b |= rc::kBtnY;
                if (in.touchPrimary) b |= rc::kTouchX;
                if (in.touchSecondary) b |= rc::kTouchY;
                if (in.menu) b |= rc::kBtnMenu;
            } else {
                const bool menuChord = in.primary && in.secondary;  // hold both: RinCast's menu
                if (in.primary && !menuChord) b |= rc::kBtnA;
                if (in.secondary && !menuChord) b |= rc::kBtnB;
                if (in.touchPrimary) b |= rc::kTouchA;
                if (in.touchSecondary) b |= rc::kTouchB;
            }
            if (in.thumbstickClick) b |= rc::kBtnThumbstick;
            if (in.touchThumbstick) b |= rc::kTouchThumbstick;
            if (in.touchTrigger) b |= rc::kTouchTrigger;
            if (in.touchThumbrest) b |= rc::kTouchThumbrest;
            if (in.trigger > 0.85f) b |= rc::kBtnTrigger;
            if (in.squeeze > 0.85f) b |= rc::kBtnGrip;
            c.buttons = b;
            c.trigger = in.trigger;
            c.grip = in.squeeze;
            c.thumbstick[0] = in.thumbstick.x;
            c.thumbstick[1] = in.thumbstick.y;
            if (playingWithHand) {
                // A fist closes the fingers that would otherwise read as pinches.
                c.grip = rc::HandGrip(joints);
                if (c.grip > 0.85f) c.buttons |= rc::kBtnGrip;
                if (c.grip < 0.5f) {
                    if (in.pinchMiddle > 0.85f) c.buttons |= h == 0 ? rc::kBtnX : rc::kBtnA;
                    if (in.pinchRing > 0.85f) c.buttons |= h == 0 ? rc::kBtnY : rc::kBtnB;
                }
            }
        }
    }
    // Where the eyes look, for foveated encoding. Now rather than predicted: eyes jump, and the
    // PC keeps every pixel of a square around it.
    const bool foveate = m_settings.gazeFoveation && m_mode == Mode::Vr && GazeSupported();
    if (!foveate) {
        m_headset->StopGaze();
    } else if (!m_gazePermissionAsked) {
        m_gazePermissionAsked = true;
        Platform::RequestPermissions(m_headset->GazePermissions());
    }
    held.hasGaze = foveate && ReadGaze(frame.predictedDisplayTime, held.gaze);
    // Where each controller points, for the native controller profiles on the PC. Controllers
    // only: a tracked hand's aim comes with its joints.
    for (int h = 0; h < 2; h++) {
        FrozenHand& f = m_frozenHand[h];
        if (freezeHands && f.valid) {
            if (f.hasAim) {
                held.aim.validMask |= 1u << h;
                held.aim.poses[h] = f.aim;
            }
            continue;
        }
        if (!m_input.Hand(h).active || !predicted[h].aimValid || !(t.controllers[h].flags & rc::kCtrlPoseValid) ||
            (t.controllers[h].flags & rc::kCtrlHandTracked))
            continue;
        held.aim.validMask |= 1u << h;
        const auto& p = predicted[h].aim;
        held.aim.poses[h] = {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
    }
    // What the game sees now, to hold on to once the desktop takes over. Still, and without
    // the presses that would act (face buttons, menu, stick); fingers, trigger and grip stay
    // as they were, so the hand keeps its shape and whatever it holds.
    if (m_mode == Mode::Vr) {
        for (int h = 0; h < 2; h++) {
            FrozenHand& f = m_frozenHand[h];
            rc::ControllerState c = t.controllers[h];
            if (!(c.flags & rc::kCtrlPoseValid)) continue;  // keep the last hand that had a place
            std::memset(c.linearVelocity, 0, sizeof(c.linearVelocity));
            std::memset(c.angularVelocity, 0, sizeof(c.angularVelocity));
            c.buttons &= rc::kBtnTrigger | rc::kBtnGrip | rc::kTouchX | rc::kTouchY | rc::kTouchA | rc::kTouchB |
                         rc::kTouchThumbstick | rc::kTouchTrigger | rc::kTouchThumbrest;
            c.thumbstick[0] = c.thumbstick[1] = 0;
            f.c = c;
            f.hasAim = held.aim.validMask & (1u << h);
            f.aim = held.aim.poses[h];
            // Hands are located at about 30 Hz with controllers: not every frame sends bones.
            f.hasBones = now - f.bonesNs < 200'000'000LL;
            f.valid = true;
        }
    }
    // Held back on the display grid only while the PC reports pose wait (SteamVR games); otherwise
    // sent at once, as it always was.
    const bool poseHoldActive =
        m_debugPoseHold && m_mode == Mode::Vr && now - m_poseWaitAtNs <= 3'000'000'000LL && frame.period > 0;
    if (!poseHoldActive) {
        m_poseHoldNs = 0;
        m_poseWakeLeadNs = 0;
        m_poseBridgeNext = false;
        {
            std::lock_guard lock(m_poseMutex);
            m_poseQueue.clear();
        }
        held.relocateHead = held.relocateGrip[0] = held.relocateGrip[1] = false;  // just located
        SendPose(held);
    } else {
        const bool dual = PcDualPose();
        const bool bridge = std::exchange(m_poseBridgeNext, false);
        const int64_t displayNs = m_xr.ToMonotonicNs(frame.predictedDisplayTime);
        const FramePosePlan plan =
            PlanFramePoses(now, displayNs, frame.period, m_poseWakeLeadNs, m_poseHoldNs, dual, bridge);
        {
            std::lock_guard lock(m_poseMutex);
            for (int i = 0; i < plan.count; i++) {
                HeldPose item = held;
                item.sendAtNs = plan.slots[i].sendAtNs;
                item.target = target + XrTime(plan.slots[i].targetOffsetNs);
                // Distinct LSB avoids m_trackingSent key collisions between safety (LSB 0) and JIT (LSB 1)
                // poses targeting the same predicted display time.
                const uint64_t monoTarget = uint64_t(m_xr.ToMonotonicNs(item.target)) & ~uint64_t(1);
                item.t.targetDisplayTimeNs = plan.slots[i].isBackup ? monoTarget : (monoTarget | uint64_t(1));
                if (plan.slots[i].isBackup) item.t.flags |= rc::kTrackPoseBackup;
                else item.t.flags &= ~rc::kTrackPoseBackup;
                item.mustRelocate = plan.slots[i].mustRelocate;
                bool replaced = false;
                for (auto& existing : m_poseQueue) {
                    if ((existing.t.flags & rc::kTrackPoseBackup) == (item.t.flags & rc::kTrackPoseBackup) &&
                        std::llabs(existing.sendAtNs - item.sendAtNs) < 1'500'000LL) {
                        existing = std::move(item);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) m_poseQueue.push_back(std::move(item));
            }
            std::stable_sort(m_poseQueue.begin(), m_poseQueue.end(),
                             [](const HeldPose& a, const HeldPose& b) { return a.sendAtNs < b.sendAtNs; });
            while (m_poseQueue.size() > 4) m_poseQueue.pop_front();
        }
        m_poseCv.notify_one();
    }
    UpdateFace(frame);
}

bool App::ReadGaze(XrTime time, rc::GazePayload& out) {
    if (m_headset->GazeSupported(m_xr)) return m_headset->ReadGaze(m_xr, time, out);
    float d[3];
    if (!m_input.LocateGaze(time, d)) return false;
    // One gaze for both eyes: plenty to place the sharp square.
    out.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
    for (int eye = 0; eye < 2; eye++) std::memcpy(out.gaze[eye], d, sizeof(d));
    return true;
}

void App::UpdateBody(const FrameState& frame) {
    const bool body = m_settings.bodyTracking && m_mode == Mode::Vr &&
                      m_client.GetState() == StreamClient::State::Connected && m_headset->BodySupported(m_xr);
    const bool arms = m_settings.passthroughHands && m_settings.passthroughArms &&
                      m_xr.PassthroughMaskSupported() && m_headset->ArmsSupported(m_xr);
    const bool tracking = body || arms;
    m_passthroughArms[0] = m_passthroughArms[1] = {};
    // Stop body tracking before simultaneous tracking starts, and the other way round.
    if (!tracking) m_headset->StopBody();
    m_input.SetSimultaneous(m_settings.fingersWithControllers && m_mode == Mode::Vr &&
                            !(tracking && m_headset->BodyExcludesFingers()));
    if (!tracking) return;
    if (!m_bodyPermissionAsked) {
        m_bodyPermissionAsked = true;
        Platform::RequestPermissions(m_headset->BodyPermissions());
    }
    rc::BodyTrackingPayload b{};
    // For the current frame rather than the stream's prediction: body estimates are the
    // headset's own best guess already, and fail when asked far ahead.
    if (body && m_headset->LocateBody(m_xr, frame.predictedDisplayTime, b)) m_client.SendBody(b);
    if (arms) m_headset->LocateArms(m_xr, frame.predictedDisplayTime, m_passthroughArms);
}

void App::UpdateFace(const FrameState& frame) {
    const bool face = m_settings.faceTracking && m_mode == Mode::Vr && m_headset->FaceSupported(m_xr);
    if (!face) {
        m_headset->StopFace();
        return;
    }
    if (!m_facePermissionAsked) {
        m_facePermissionAsked = true;
        Platform::RequestPermissions(m_headset->FacePermissions());
    }
    rc::FaceTrackingPayload f{};
    if (m_headset->ReadFace(m_xr, frame.predictedDisplayTime, f)) m_client.SendFace(f);
}

// Whether the motion field is worth warping a picture by. A block's motion is one
// translation, so warping only looks right when the picture mostly moves as one: a pan or a
// translate. Judging that:
//   - matches that jumped further than a fast pan (repeating text, fences, flat areas) are not
//     motion: they are dropped before anything is counted.
//   - rotation and zoom spread the vectors in every direction, so few of them stay close to
//     the field's own mean; a pan keeps them together.
// The counts go to the log, so a gate that skips too much can be seen for what it is.
struct MotionGate {
    bool worth = false;
    int moving = 0;  // blocks with any motion left
    int mean = 0;    // the field's mean vector, in units
    int spread = 0;  // blocks far from that mean
    int far = 0;     // matches dropped as too far to be motion
};
static MotionGate JudgeMotionField(std::vector<int8_t>& grid, int w, int h) {
    MotionGate g;
    if (w < 1 || h < 1 || grid.size() < size_t(w) * size_t(h) * 2) return g;
    const auto mag = [](int v) { return v < 0 ? -v : v; };
    constexpr int kFarUnits = 12;  // 48 px in one frame: a wrong match, not motion
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (mag(grid[i]) > kFarUnits || mag(grid[i + 1]) > kFarUnits) {
            g.far++;
            grid[i] = grid[i + 1] = 0;
        }
    }
    long sx = 0, sy = 0;
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        g.moving++;
        sx += grid[i];
        sy += grid[i + 1];
    }
    if (g.moving < 2) return g;
    const int mx = int(sx / g.moving), my = int(sy / g.moving);
    g.mean = mag(mx) + mag(my);
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        if (mag(grid[i] - mx) + mag(grid[i + 1] - my) > 2 + g.mean / 2) g.spread++;
    }
    g.worth = g.spread <= g.moving * 3 / 4;
    return g;
}

void App::ReadMotion(const std::vector<uint8_t>& metadata) {
    m_motionMoves = false;
    // After the frame's metadata, and its foveation's.
    const size_t at = sizeof(rc::VrFrameMetadata) + (m_vrFoveated ? sizeof(rc::VrFoveationMetadata) : 0);
    if (!m_settings.frameGeneration || metadata.size() < at + sizeof(rc::MotionHeader)) return;
    rc::MotionHeader h;
    std::memcpy(&h, metadata.data() + at, sizeof(h));
    const size_t head = at + sizeof(h);
    if (!h.gridWidth || !h.gridHeight || !h.blockSize || m_vrMeta.trackingTimestampNs <= h.previousTimestampNs) return;
    if (!rc::DecodeMotionRuns(metadata.data() + head, metadata.size() - head, size_t(h.gridWidth) * h.gridHeight, m_motionGrid)) return;
    m_motionWidth = h.gridWidth;
    m_motionHeight = h.gridHeight;
    m_motionBlock = h.blockSize;
    m_motionFrameNs = int64_t(m_vrMeta.trackingTimestampNs - h.previousTimestampNs);
    // Smoothed, for how far a generated frame may reach: the interval jitters, and the cap
    // should follow what the stream does, not each frame's noise.
    m_motionIntervalSmoothNs = m_motionIntervalSmoothNs > 0 ? m_motionIntervalSmoothNs * 0.8 + double(m_motionFrameNs) * 0.2
                                                           : double(m_motionFrameNs);
    // Before anything is counted or uploaded: far matches dropped, so the picture is warped by
    // motion only.
    const MotionGate gate = JudgeMotionField(m_motionGrid, m_motionWidth, m_motionHeight);
    m_motionConsistent = gate.worth;
    m_motionGateMoving = gate.moving;
    m_motionGateMean = gate.mean;
    m_motionGateSpread = gate.spread;
    m_motionGateFar = gate.far;
    m_motionMoves = std::any_of(m_motionGrid.begin(), m_motionGrid.end(), [](int8_t v) { return v != 0; });
    if (m_motionMoves) m_scene.UploadMotion(m_motionGrid.data(), m_motionWidth, m_motionHeight);
}

// No new frame for this display: move the moving things on from the last picture. The layer
// keeps the last frame's pose, so the compositor still turns it with the head.
void App::GenerateFrame(const FrameState& frame) {
    if (!m_motionMoves || !m_motionConsistent || !m_vrHasFrame || !m_vrSwapchain.handle || m_motionFrameNs <= 0) {
        if (m_motionMoves && !m_motionConsistent) m_generatedSkipped++;
        return;
    }
    const int64_t sinceFrame = m_xr.ToMonotonicNs(frame.predictedDisplayTime) - int64_t(m_vrMeta.trackingTimestampNs);
    const float amount = float(double(sinceFrame) / double(m_motionFrameNs));
    // How many displays one stream frame has to cover decides how far a generated one may reach:
    // at half the display rate every other display has no frame, at a third, two in three. The
    // cap follows that ratio (smoothed), within limits: past a few frames the motion field can't
    // say where things went, and a stall would otherwise ask for exactly that.
    const double displayNs = frame.period > 0 ? double(frame.period) : 1e9 / 90.0;
    const double cap = std::clamp(m_motionIntervalSmoothNs > 0 ? m_motionIntervalSmoothNs / displayNs + 0.3 : 1.2, 1.0, 2.5);
    m_lastGenCap = float(cap);
    if (amount <= 0.05f || amount > cap) return;
    const GLuint fbo = AcquireVrImage();
    if (!fbo) return;
    // The field is in the picture's own pixels, which can be larger than what is shown
    // (SteamVR supersampling above the stream's cap, foveated encoding): scale against the
    // picture and sample the whole field. Pushing a little less than asked undershoots
    // instead of overshooting, which reads as steady rather than wobbly.
    const float fieldW = float(m_motionWidth * m_motionBlock);
    const float fieldH = float(m_motionHeight * m_motionBlock);
    const float perPixel = amount * 0.85f * 127.f * rc::kMotionUnitPixels;
    m_scene.DrawKeptMoved(fbo, m_vrSwapchain.width, m_vrSwapchain.height, perPixel / fieldW, perPixel / fieldH, 1.f, 1.f);
    if (!ReleaseVrImage()) return;
    glFlush();  // as for a new frame: the GPU starts now
    m_generatedFrames++;
    const int64_t now = rc::NowNs();
    if (now - m_generatedLogNs > 5'000'000'000LL) {
        const double secs = double(now - m_generatedLogNs) / 1e9;
        double streamFps = 0;
        if (m_serverStats.contains("vr")) streamFps = m_serverStats["vr"].value("fps", 0.0);
        RC_LOGI("Frame generation: %.0f/s generated, %.0f/s shown of %.0f Hz, stream %.0f fps, %.0f%% skipped "
                "(cap %.1f, field: %d moving, mean %d, spread %d, far %d)",
                m_generatedFrames / secs, m_stats.fps, m_xr.RefreshRate(), streamFps,
                m_generatedFrames + m_generatedSkipped ? 100.0 * m_generatedSkipped / double(m_generatedFrames + m_generatedSkipped) : 0.0,
                m_lastGenCap, m_motionGateMoving, m_motionGateMean, m_motionGateSpread, m_motionGateFar);
        m_generatedFrames = 0;
        m_generatedSkipped = 0;
        m_generatedLogNs = now;
    }
}

void App::BlitMonitor(uint16_t slot, VideoDecoder& dec) {
    Window* w = m_windows.Find(MonitorWindowId(slot));
    if (!w || !w->layerBacked) return;
    auto& sc = m_monitorLayers[slot];
    if (!sc.handle) m_xr.CreateSwapchain(dec.Width(), dec.Height(), GL_SRGB8_ALPHA8, 1, false, sc);
    if (!sc.handle) return;
    const DesktopPostProcess post = m_settings.DesktopPost();
    const GLuint fbo = m_xr.AcquireImage(sc);
    if (!fbo) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    m_scene.BlitExternal(dec.Texture(), sc.width, sc.height, dec.Crop(), post);
    if (!m_xr.ReleaseImage(sc)) return;
    m_monitorFresh[slot] = true;
    m_monitorPost[slot] = post;
}

void App::LatchVideo(const FrameState& frame, bool late) {
    // Latching waits for swapchain images and blits: keep the network thread out of that.
    // (Only this thread removes decoders, so the last reference still drops on the GL thread.)
    std::map<uint16_t, std::shared_ptr<VideoDecoder>> decoders;
    {
        std::lock_guard lock(m_decoderMutex);
        decoders = m_decoders;
    }
    for (auto& [slot, dec] : decoders) {
        if (!dec) continue;
        // Taken early, a frame would only sit in its layer while the menus are drawn, and one
        // decoded in that time would wait for the next display.
        if (slot == rc::kVrStreamId && !late) continue;
        DecodedFrameInfo info;
        if (!dec->Latch(info)) {
            if (slot == rc::kVrStreamId) m_behindSinceNs = 0;  // no picture to take: none waited behind one either
            // A still desktop sends nothing new: a moved brightness, contrast or sharpening slider
            // draws the picture it has again, so the change shows while it's being made.
            else if (m_monitorFresh[slot] && m_monitorPost[slot] != m_settings.DesktopPost()) BlitMonitor(slot, *dec);
            continue;
        }
        const int64_t latchNs = rc::NowNs();
        if (slot == rc::kVrStreamId) {
            m_vrRecovery.Decoded();
            const bool backdrop = m_mode == Mode::Desktop && m_settings.desktopVrBackground && VrRunning();
            const bool fadeOutBackdrop = !backdrop && m_mode == Mode::Vr && m_vrBackdropBlend > 0.f;
            // Drain the decoder even when hidden, but never publish a pre-resume
            // image, or one whose corresponding pose is missing or invalid.
            if (!frame.shouldRender || (m_mode == Mode::Desktop && !backdrop) ||
                !m_vrRecovery.Fresh(info.receivedNs) || info.metadata.size() < sizeof(rc::VrFrameMetadata)) continue;
            rc::VrFrameMetadata meta;
            std::memcpy(&meta, info.metadata.data(), sizeof(meta));
            if (!ValidVrProjection(meta)) continue;
            if (m_vrFoveated && info.metadata.size() >= sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata)) {
                rc::VrFoveationMetadata fm;
                std::memcpy(&fm, info.metadata.data() + sizeof(rc::VrFrameMetadata), sizeof(fm));
                std::memcpy(m_vrFoveation.start, fm.foveaStart, sizeof(fm.foveaStart));
            }
            const VideoFoveation* foveation = m_vrFoveated ? &m_vrFoveation : nullptr;
            if (m_settings.upscaling != m_vrUpscaleSetting && m_vrSwapchain.handle) CreateVrSwapchain();
            const GLuint fbo = AcquireVrImage();
            if (!fbo) continue;
            if (!backdrop) TimeVrDraw(true);
            if (backdrop || fadeOutBackdrop) {
                if (m_scene.UpscalerReady()) {
                    m_scene.KeepVideo(dec->Texture(), dec->Crop(), m_vrEyeWidth * 2, m_vrEyeHeight, foveation);
                    m_vrKeptValid = true;
                    if (backdrop && m_vrBackdropBlend <= 0.001f && !m_vrDrawnBackdrop)
                        m_vrBackdropBlurSmooth = TargetVrBackdropBlurPx();
                    const float blurPx = m_vrBackdropBlurSmooth * m_vrBackdropBlend;
                    const float brightness =
                        1.f + (rc::VrBackdropBrightness(m_settings.skyBrightness) - 1.f) * m_vrBackdropBlend;
                    m_scene.DrawKeptBackdrop(fbo, m_vrSwapchain.width, m_vrSwapchain.height, blurPx, brightness);
                    m_vrDrawnBackdrop = true;
                    m_vrDrawnBlurPx = blurPx;
                    m_vrDrawnBrightness = brightness;
                } else {
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                    m_scene.BlitExternal(dec->Texture(), m_vrSwapchain.width, m_vrSwapchain.height, dec->Crop(),
                                         0, 0, 1, 1, foveation);
                    m_vrKeptValid = false;
                    m_vrDrawnBackdrop = false;
                    if (fadeOutBackdrop) m_vrBackdropBlend = 0.f;
                }
            } else {
                // Generating a frame needs the last picture afterwards, too.
                const bool keep = m_settings.frameGeneration && m_scene.UpscalerReady();
                if (m_vrUpscaled || keep) {
                    m_scene.KeepVideo(dec->Texture(), dec->Crop(), m_vrEyeWidth * 2, m_vrEyeHeight, foveation);
                    m_vrKeptValid = true;
                    if (m_vrUpscaled) m_scene.DrawKeptUpscaled(fbo, m_vrSwapchain.width, m_vrSwapchain.height);
                    else m_scene.DrawKept(fbo, m_vrSwapchain.width, m_vrSwapchain.height);
                } else {
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                    m_scene.BlitExternal(dec->Texture(), m_vrSwapchain.width, m_vrSwapchain.height, dec->Crop(),
                                         0, 0, 1, 1, foveation);
                    m_vrKeptValid = false;
                }
                m_vrDrawnBackdrop = false;
            }
            if (!backdrop) TimeVrDraw(false);
            if (!ReleaseVrImage()) continue;
            // The GPU starts on the picture now, while the rest of the frame is put
            // together, not when the frame is handed in.
            glFlush();
            // The compositor still uses the previous image on a failed wait.
            // Commit its replacement and the matching render pose together.
            m_vrMeta = meta;
            m_vrLatchNs = latchNs;
            m_vrHasFrame = true;
            m_vrLatched = true;
            if (backdrop) continue;
            ReadMotion(info.metadata);
            m_vrFrames++;
            // Latency feedback: the frame was rendered for `trackingTimestampNs` and will be
            // shown at this frame's display time; steer our prediction toward reality.
            const int64_t displayNs = m_xr.ToMonotonicNs(frame.predictedDisplayTime);
            const double errorMs = double(displayNs - int64_t(m_vrMeta.trackingTimestampNs)) / 1e6;
            if (std::fabs(errorMs) < 200) m_pipelineLatencyMs = std::clamp(m_pipelineLatencyMs + errorMs * 0.05, 15.0, 120.0);
            int64_t sampledNs = 0;
            {
                std::lock_guard lock(m_trackingSentMutex);
                auto it = m_trackingSent.find(m_vrMeta.trackingTimestampNs);
                if (it != m_trackingSent.end()) sampledNs = it->second;
            }
            if (sampledNs) {
                const double latency = double(displayNs - sampledNs) / 1e6;
                m_latencySum += latency;
                m_latencyCount++;
                if (info.receivedNs && info.decodedNs && m_client.HasClockOffset()) {
                    // PC times onto the headset's clock. How the pose's trip to the PC and the
                    // game share the time between them isn't measured: the trip counts as half
                    // the round trip.
                    const int64_t offset = m_client.ClockOffsetNs();
                    const double up = m_client.Stats().rttMs / 2;
                    double s[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
                    s[kStageUplink] = up;
                    s[kStageGame] = double(m_vrMeta.pcSubmitNs - offset - sampledNs) / 1e6 - up;
                    s[kStageEncoderWait] = double(m_vrMeta.pcEncodeStartNs - m_vrMeta.pcSubmitNs) / 1e6;
                    s[kStageEncode] = double(m_vrMeta.pcEncodeEndNs - m_vrMeta.pcEncodeStartNs) / 1e6;
                    s[kStageDownlink] = double(info.receivedNs - (m_vrMeta.pcEncodeEndNs - offset)) / 1e6;
                    s[kStageDecode] = double(info.decodedNs - info.receivedNs) / 1e6;
                    s[kStageNextFrame] = double(latchNs - info.decodedNs) / 1e6;
                    s[kStageCompositor] = double(displayNs - latchNs) / 1e6;
                    AddStages(s);
                }
            }
            // Where this frame landed against the moment it should have been ready: the late
            // latch, less a margin. Folded into one display period, since a frame that just
            // missed it is the same story as one a whole period too early. Not while the PC
            // moves its frames to let waiting pictures run out: they land all over the period.
            if (m_latchLeadNs > 0 && info.decodedNs && frame.period > 0 && latchNs >= m_slipUntilNs) {
                const double period = double(frame.period);
                const double rawRel = double(info.decodedNs) - (double(displayNs) - m_latchLeadNs);
                const double e = VrPhaseErrorToTarget(rawRel, m_phaseMarginNs, period);
                m_phaseErrors.push_back(e);
                if (e > m_phaseMarginNs) m_flowLate++;
                m_flowSlackMs.push_back(float((m_phaseMarginNs - e) / 1e6));
            }
            CatchUpVr(*dec, info.waiting, frame);
        } else {
            Window* w = m_windows.Find(MonitorWindowId(slot));
            if (!w) continue;
            w->videoTexture = dec->Texture();
            std::memcpy(w->videoCrop, dec->Crop(), sizeof(w->videoCrop));
            w->videoReady = true;
            if (w->layerBacked) BlitMonitor(slot, *dec);
            if (info.receivedNs) {
                const int64_t displayNs = m_xr.ToMonotonicNs(frame.predictedDisplayTime);
                rc::DesktopFrameMetadata dm{};
                StreamClient* hc = HostClient(SlotHost(slot));
                if (info.metadata.size() >= sizeof(dm) && info.decodedNs && hc && hc->HasClockOffset()) {
                    // From the PC's capture to the headset's display, as the protocol defines it.
                    std::memcpy(&dm, info.metadata.data(), sizeof(dm));
                    const int64_t offset = hc->ClockOffsetNs();
                    m_latencySum += double(displayNs - (dm.pcCaptureNs - offset)) / 1e6;
                    double s[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
                    s[kStageCapture] = double(dm.pcEncodeEndNs - dm.pcCaptureNs) / 1e6;
                    s[kStageDownlink] = double(info.receivedNs - (dm.pcEncodeEndNs - offset)) / 1e6;
                    s[kStageDecode] = double(info.decodedNs - info.receivedNs) / 1e6;
                    s[kStageNextFrame] = double(latchNs - info.decodedNs) / 1e6;
                    s[kStageCompositor] = double(displayNs - latchNs) / 1e6;
                    AddStages(s);
                } else {
                    // Before the clocks are matched: the headset's part only.
                    m_latencySum += double(displayNs - info.receivedNs) / 1e6;
                }
                m_latencyCount++;
            }
        }
        const bool vrMode = m_mode == Mode::Vr || m_mode == Mode::LaunchingVr;
        m_statsFrames += (slot == rc::kVrStreamId) == vrMode ? 1 : 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Once per second: statistics for the overlay and the PC.
    const int64_t now = rc::NowNs();
    if (now - m_statsWindowStart > 1'000'000'000LL) {
        const double secs = double(now - m_statsWindowStart) / 1e9;
        m_statsWindowStart = now;
        const bool vr = m_mode == Mode::Vr || m_mode == Mode::LaunchingVr;
        m_stats.fps = m_statsFrames / secs / std::max<size_t>(1, vr ? 1 : m_desktopStreams.size());
        m_stats.latencyMs = m_latencyCount ? m_latencySum / m_latencyCount : 0;
        m_statsFrames = 0;
        m_latencySum = 0;
        m_latencyCount = 0;
        json stages = json::object();
        for (int i = 0; i < kStageCount; i++) {
            m_stats.stageMs[i] = m_stageFrames[i] ? m_stageSum[i] / m_stageFrames[i] : -1;
            if (m_stats.stageMs[i] >= 0) stages[kLatencyStages[i].key] = std::round(m_stats.stageMs[i] * 10) / 10;
            m_stageSum[i] = 0;
            m_stageFrames[i] = 0;
        }
        m_stats.rttMs = m_client.Stats().rttMs;
        double decode = 0;
        for (auto& [slot, dec] : decoders) {
            if (!dec) continue;
            const double d = dec->AverageDecodeMs();
            const double slowest = dec->TakeMaxDecodeMs();
            if (slot == rc::kVrStreamId) m_flowDecodeMaxMs = std::max(m_flowDecodeMaxMs, slowest);
            if (StreamClient* hc = HostClient(SlotHost(slot)))
                hc->ReportDecode(SlotStreamId(slot), d, m_stats.latencyMs);
            if ((slot == rc::kVrStreamId) == vr) decode = std::max(decode, d);
        }
        m_stats.decodeMs = decode;
        if (vr && m_serverStats.contains("vr")) {
            m_stats.mbps = m_serverStats["vr"].value("mbps", 0.0);
            m_stats.targetKbps = m_serverStats["vr"].value("bitrateKbps", 0.0);
            m_stats.pcEncodeMs = m_serverStats["vr"].value("encodeMs", 0.0);
            m_stats.pcFramesLost = m_serverStats["vr"].value("framesLost", 0);
        } else {
            double mbps = 0, target = 0, encode = 0;
            int lost = 0;
            auto accumDesktop = [&](const json& st) {
                if (!st.contains("desktop")) return;
                for (const auto& d : st["desktop"]) {
                    mbps += d.value("mbps", 0.0);
                    target += d.value("bitrateKbps", 0.0);
                    encode = std::max(encode, d.value("encodeMs", 0.0));
                    lost += d.value("framesLost", 0);
                }
            };
            accumDesktop(m_serverStats);
            for (const auto& c : m_companionSlots)
                if (c) accumDesktop(c->serverStats);
            m_stats.mbps = mbps;
            m_stats.targetKbps = target;
            m_stats.pcEncodeMs = encode;
            m_stats.pcFramesLost = lost;
        }
        const char* names[] = {"H.264", "HEVC", "AV1"};
        m_stats.codec = vr ? names[int(m_vrCodec) % 3]
                           : (m_desktopStreams.empty() ? "" : names[int(m_desktopStreams.begin()->second.codec) % 3]);
        m_stats.width = vr ? m_vrEyeWidth : (m_desktopStreams.empty() ? 0 : m_desktopStreams.begin()->second.width);
        m_stats.height = vr ? m_vrEyeHeight : (m_desktopStreams.empty() ? 0 : m_desktopStreams.begin()->second.height);
        m_client.SendControl({{"type", rc::msg::kStats},
                              {"stats", {{"fps", m_stats.fps}, {"latencyMs", m_stats.latencyMs}, {"decodeMs", m_stats.decodeMs}, {"latencyStages", stages}}}});
    }
}

// The PC paces SteamVR with a vsync of its own, at the headset's rate but not in step with
// its display: frames finished at any point of the headset's frame and waited up to a whole
// one to be shown. Twice a second, tell the PC how far to move its vsync so they finish just
// before the late latch, with a margin wide enough for how much they vary.
void App::SteerVrTiming(const FrameState& frame) {
    const int64_t now = rc::NowNs();
    if (m_mode != Mode::Vr || frame.period <= 0) {
        m_phaseErrors.clear();
        m_arrivalSpread.clear();
        m_queueWanted = 1;
        m_queueDrainPending = false;
        m_slipSteerGraceUntilNs = 0;
        m_slipCooldownUntilNs = 0;
        m_queuedSlips.clear();
        m_phaseSentNs = now;
        return;
    }
    // While the PC moves its frames later (CatchUpVr), there is nothing to steer by.
    // Arm the first post-slip steering tick 250 ms after the slip finishes (instead of 500 ms)
    // so phase re-centers before CatchUpVr's post-slip cooldown ends.
    if (now < m_slipUntilNs) {
        m_phaseErrors.clear();
        m_phaseSentNs = m_slipUntilNs - 250'000'000LL;
        return;
    }
    if (now - m_phaseSentNs < 500'000'000LL) return;
    m_phaseSentNs = now;
    if (m_phaseErrors.size() < 10) {
        m_phaseErrors.clear();
        return;
    }
    // Averaged as angles on the period's circle, or early and late arrivals near the wrap
    // point would cancel out.
    const double period = double(frame.period), k = 6.283185307 / period;
    double sinSum = 0, cosSum = 0;
    for (double e : m_phaseErrors) {
        sinSum += std::sin(e * k);
        cosSum += std::cos(e * k);
    }
    const double mean = FoldVrPhaseSymmetric(std::atan2(sinSum, cosSum) / k, period);
    const bool phaseCoherent = IsPhaseConcentrationUsable(sinSum, cosSum, m_phaseErrors.size());
    double spread = 0;
    for (double e : m_phaseErrors) {
        const double d = FoldVrPhaseSymmetric(e - mean, period);
        spread += d * d;
    }
    spread = std::sqrt(spread / double(m_phaseErrors.size()));
    // Signed offset from the circular mean, kept up to ~3 s of active samples (scaled for high
    // refresh rates up to 240 Hz) with an 8 s age limit so brief CatchUpVr slips don't starve the
    // window. Folded symmetrically into [-50%, +50%) of a period.
    for (double e : m_phaseErrors) {
        const double late = FoldVrPhaseSymmetric(e - mean, period);
        m_arrivalSpread.push_back({now, float(late)});
    }
    const size_t maxSpread = std::max<size_t>(270, size_t(3.2 * (1e9 / period)));
    while (m_arrivalSpread.size() > maxSpread) m_arrivalSpread.pop_front();
    while (m_arrivalSpread.size() > 60 && now - m_arrivalSpread.front().first > 8'000'000'000LL)
        m_arrivalSpread.pop_front();
    m_phaseErrors.clear();
    // The margin that covers the 98th percentile of late arrivals, plus a total-width check
    // (p98 - p02) so genuinely chaotic arrivals spread across the whole period still keep one
    // picture waiting instead of oscillating in 0-queue mode.
    float p02 = 0.f, p98 = 0.f;
    if (!m_arrivalSpread.empty()) {
        std::vector<float> lates;
        lates.reserve(m_arrivalSpread.size());
        for (const auto& [when, late] : m_arrivalSpread) lates.push_back(late);
        const size_t n = lates.size();
        const size_t loAt = std::min(n - 1, size_t(0.02 * double(n - 1) + 0.5));
        const size_t hiAt = std::min(n - 1, size_t(0.98 * double(n - 1) + 0.5));
        std::nth_element(lates.begin(), lates.begin() + std::ptrdiff_t(loAt), lates.end());
        p02 = lates[loAt];
        std::nth_element(lates.begin() + std::ptrdiff_t(loAt), lates.begin() + std::ptrdiff_t(hiAt), lates.end());
        p98 = lates[hiAt];
    }
    // Known after a second and a half of frames (or 60 samples once already running at 0-queue).
    const bool known = m_arrivalSpread.size() >= 60 &&
                       (m_queueWanted == 0 || now - m_arrivalSpread.front().first >= 1'500'000'000LL);
    // Keep maxMargin strictly below 0.5 * period: past half a period, early headroom shrinks below
    // 50% (normal early frames arrive before the previous latch and trigger spurious waiting=1),
    // and +/-period/2 phase wrapping inverts late arrivals and silences m_flowLate.
    // Bounds scale with period so high refresh rates (144-240 Hz) never violate clamp(lo <= hi).
    const VrPhaseMarginBounds bounds = ComputeVrPhaseMarginBounds(period);
    const double needed = std::max(0.0, double(p98)) + bounds.padNs;
    const double totalWidth = double(p98 - p02) + bounds.padNs;
    // Hysteresis: slightly stricter to drop the queued picture than to keep running without one.
    const bool fits = known && phaseCoherent && PcSlips() &&
                      (m_queueWanted == 0 ? (needed <= 0.48 * period && totalWidth <= 0.92 * period)
                                          : (needed <= 0.45 * period && totalWidth <= 0.86 * period));
    const int wanted = fits && now >= m_queueKeptUntilNs ? 0 : 1;
    const int prevQueueWanted = m_queueWanted;
    // From one to none: the picture that was meant to wait runs out once (CatchUpVr), which
    // isn't a late frame. Back to one: nothing to let run out.
    if (wanted != m_queueWanted) {
        m_queueDrainPending = wanted == 0;
        RC_LOGI("VR frames: %s (2%%..98%% arrivals %.1f..+%.1f ms vs avg, period %.1f ms)",
                wanted == 0 ? "no picture kept waiting" : "one picture kept waiting", double(p02) / 1e6,
                double(p98) / 1e6, period / 1e6);
    }
    m_queueWanted = wanted;
    const double prevMargin = m_phaseMarginNs;
    if (m_queueWanted == 0) {
        // Jump immediately to the needed margin on 1->0 transition so the first seconds without a
        // queued picture don't miss latches and spiral into slips; afterwards widen fast, narrow slowly.
        const double margin = std::clamp(needed, bounds.minZeroQueueNs, bounds.maxZeroQueueNs);
        if (prevQueueWanted != 0 && margin > m_phaseMarginNs)
            m_phaseMarginNs = margin;
        else
            m_phaseMarginNs += (margin - m_phaseMarginNs) * (margin > m_phaseMarginNs ? 0.75 : 0.10);
    } else {
        const double margin = std::clamp(2.5 * spread, bounds.minQueuedNs, bounds.maxQueuedNs);
        m_phaseMarginNs = m_phaseMarginNs * 0.7 + margin * 0.3;
    }
    if (phaseCoherent) {
        // Include any margin change right away on the shortest path around the period circle:
        // a wider margin needs PC frames that much earlier.
        const double shift = -VrPhaseErrorToTarget(mean - prevMargin, m_phaseMarginNs, period);
        m_client.SendControl({{"type", rc::msg::kVrPhase}, {"shiftNs", int64_t(shift)}});
    }
}

// A newer picture waiting at display after display: the stream runs a frame behind. With a
// margin wide enough for how arrivals vary (m_queueWanted 0) that frame is time lost, and with
// two waiting one of them always is. The decoder gets rid of them by skipping (VideoDecoder::
// Latch), which shows, and the next late frame then repeats a picture: about once a second on
// Wi-Fi. A PC that can is asked instead to make its frames a little later for a moment, each a
// few percent after the one before: the display takes the waiting ones faster than new ones
// come, every frame is shown, and the timing ends up where it was, one display earlier. The
// numbers here were chosen on a model of this (frames arriving with Wi-Fi's kind of variation):
// about the latency the skipping gave, with a fifth of the repeated pictures and no skipped ones.
void App::CatchUpVr(VideoDecoder& decoder, int waiting, const FrameState& frame) {
    const int64_t now = rc::NowNs();
    m_flowWaiting[std::clamp(waiting, 0, 2)]++;
    decoder.SetTargetQueue(m_queueWanted);
    if (!PcSlips() || frame.period <= 0) return;  // the decoder's own way
    if (now < m_slipUntilNs) {
        m_slipLeast = std::min(m_slipLeast, waiting);
        decoder.HoldCatchUp(m_slipUntilNs + 100'000'000LL);
        return;
    }
    if (m_slipUntilNs) {
        // It has had its time. Never fewer waiting than before: moving SteamVR's vsync didn't
        // move this game's frames, so the decoder's own way it is, for a while.
        m_slipUntilNs = 0;
        m_behindSinceNs = 0;
        // Let SteerVrTiming run at least once (+250 ms) uninterrupted before even an urgent
        // multi-frame slip can fire, then wait out the remaining cooldown for 1-frame slips.
        m_slipSteerGraceUntilNs = now + 350'000'000LL;
        m_slipCooldownUntilNs = now + 600'000'000LL;
        if (std::min(m_slipLeast, waiting) >= m_slipFrom) {
            m_slipRetryNs = now + 60'000'000'000LL;
            m_queuedSlips.clear();
            decoder.DropExcess(size_t(m_queueWanted));
            decoder.HoldCatchUp(0);
            RC_LOGW("VR frames: still %d waiting after the PC was asked to let them run out; skipping them instead "
                    "for the next minute", waiting);
        }
    }
    if (waiting == 0) {
        m_behindSinceNs = 0;
        // Nothing waiting with none wanted: the picture that was meant to wait ran out by itself.
        if (m_queueWanted == 0) m_queueDrainPending = false;
        return;
    }
    if (now < m_slipRetryNs) return;
    // Either the one waiting is wanted, or the PC is about to be asked: no skipping.
    decoder.HoldCatchUp(std::max(now + 1'000'000'000LL, m_slipCooldownUntilNs + 100'000'000LL));
    // Protect the first post-slip SteerVrTiming window unconditionally so urgent slips never starve steering.
    if (now < m_slipSteerGraceUntilNs) {
        m_behindSinceNs = 0;
        return;
    }
    // During post-slip settle grace, wait for SteerVrTiming before firing another 1-frame slip,
    // while still letting an urgent multi-frame backlog (>= 2 waiting) drain immediately.
    if (now < m_slipCooldownUntilNs && waiting < std::max(2, m_queueWanted + 1)) {
        m_behindSinceNs = 0;
        return;
    }
    // Looked at 100 ms at a time: more waiting than wanted at four displays in five. Not at
    // every one, or a single late frame would start the count again, as it did for the decoder.
    // Two or more waiting at three displays running is a frame and more behind already (over
    // 20 ms at 90 Hz): no need to watch the rest of the window.
    if (!m_behindSinceNs) {
        m_behindSinceNs = now;
        m_behindLeast = waiting;
        m_behindLatches = m_behindOver = 0;
    }
    m_behindLeast = std::min(m_behindLeast, waiting);
    m_behindLatches++;
    if (waiting > m_queueWanted) m_behindOver++;
    const bool urgent = m_behindLatches >= 3 && m_behindLeast >= std::max(2, m_queueWanted + 1);
    if (!urgent && now - m_behindSinceNs < 100'000'000LL) return;
    const int over = m_behindOver, latches = m_behindLatches, least = m_behindLeast;
    m_behindSinceNs = 0;  // the next 100 ms count anew
    if (!urgent && (latches < 5 || over * 5 < latches * 4)) return;
    // With no picture meant to wait, each time one does again is a frame that came later than
    // the margin, and a repeated picture. Eight times in 12 s is more often than the margin
    // was sized for (a decode that takes two frames' time looks early in the spread, not
    // late): one stays waiting for 15 s, which covers those, and a loading screen or a burst
    // of Wi-Fi trouble is over by then. The one let run out right after m_queueWanted became 0
    // doesn't count: it was meant to wait until then.
    while (!m_slips.empty() && now - m_slips.front() > 15'000'000'000LL) m_slips.pop_front();
    if (m_queueWanted == 0) {
        if (m_queueDrainPending) {
            m_queueDrainPending = false;
        } else if (m_slips.size() >= 5) {
            m_queueKeptUntilNs = now + 15'000'000'000LL;
            m_queueWanted = 1;
            m_slips.clear();
            RC_LOGI("VR frames: a picture waited again six times in 15 s after running out; one is kept waiting for 15 s");
            return;
        } else {
            m_slips.push_back(now);
            // A real slip means the margin was slightly too tight: nudge it wider right away,
            // staying strictly below 0.5 * period so early arrivals never wrap or hit the previous latch.
            const VrPhaseMarginBounds bounds = ComputeVrPhaseMarginBounds(double(frame.period));
            m_phaseMarginNs = std::min(m_phaseMarginNs + bounds.slipBumpNs, bounds.maxZeroQueueNs);
        }
    }
    while (!m_queuedSlips.empty() && now - m_queuedSlips.front() > 10'000'000'000LL) m_queuedSlips.pop_front();
    if (m_queueWanted > 0) {
        if (m_queuedSlips.size() >= 3) {
            m_slipRetryNs = now + 15'000'000'000LL;
            m_queuedSlips.clear();
            decoder.DropExcess(size_t(m_queueWanted));
            decoder.HoldCatchUp(0);
            RC_LOGW("VR frames: %d waiting persisted across 3 slips in 10 s (%d wanted); letting decoder catch up for 15 s",
                    least, m_queueWanted);
            return;
        }
        m_queuedSlips.push_back(now);
    }
    const int excess = std::max(1, least - m_queueWanted);
    const int64_t slip = int64_t(excess) * frame.period;
    // The time the PC takes for it, and for the frames made since to get here.
    const int64_t takes = int64_t(double(slip) / rc::kVrPhaseSlipRate) + 300'000'000LL;
    m_client.SendControl({{"type", rc::msg::kVrPhase}, {"slipNs", slip}});
    m_slipUntilNs = now + takes;
    m_lastSlipEndNs = m_slipUntilNs;
    m_slipFrom = std::max(least, m_queueWanted + 1);
    m_slipLeast = m_slipFrom;
    m_flowSlips++;
    decoder.HoldCatchUp(m_slipUntilNs + 100'000'000LL);
    RC_LOGI("VR frames: %d waiting at %d of %d displays (%d wanted); the PC makes its frames %.1f ms later over the "
            "next %.0f ms",
            m_slipFrom, over, latches, m_queueWanted, double(slip) / 1e6, double(takes) / 1e6);
}

void App::AddStages(const double (&ms)[kStageCount]) {
    for (int i = 0; i < kStageCount; i++) {
        if (ms[i] < 0 && ms[i] > -2) {
            // A slightly wrong clock offset can push a short stage just below zero.
            m_stageFrames[i]++;
        } else if (ms[i] >= 0 && ms[i] < 1000) {
            m_stageSum[i] += ms[i];
            m_stageFrames[i]++;
        }
    }
}

void App::RenderEyes(const FrameState& frame, float dt) {
    const Environment env = EnvironmentFromKey(m_settings.environment);
    const bool inVr = m_mode == Mode::Vr || VrBackdropActive();
    m_sky.Prepare(inVr ? Environment::Passthrough : env, float(m_time));
    for (int eye = 0; eye < 2; eye++) {
        if (!m_xr.BindEye(eye)) continue;
        glClearColor(0, 0, 0, 0);
        glClearDepthf(1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        const EyeView& v = frame.eyes[eye];
        const Mat4 viewProj = v.projection * v.view;

        // Environment (or hyperspace). In VR the game stream is underneath; we only
        // draw the fading tunnel on top of it.
        const Environment drawEnv = inVr ? Environment::Passthrough : env;
        m_sky.Draw(v.projection, v.pose.orientation, drawEnv, float(m_time), m_settings.skyBrightness, m_warp, m_warpPhase,
                   m_tunnelOrientation);

        m_scene.SetViewProjection(viewProj, v.pose.position);
        m_windows.Draw(m_scene, m_settings.DesktopPost());
        // Luminous magnetic snap guide, pull-apart warning and snap confirmation flash seams.
        for (const auto& sv : m_windows.SnapVisuals()) {
            if (!sv.active || sv.intensity <= 0.01f) continue;
            const Color outer = sv.color.WithAlpha(std::min(1.f, sv.color.a * 0.62f * sv.intensity));
            const Color core = Color(1.f, 1.f, 1.f, std::min(1.f, 0.96f * sv.intensity));
            m_scene.Beam(sv.a, sv.b, 0.024f + 0.014f * sv.intensity, outer, outer);
            m_scene.Beam(sv.a, sv.b, 0.0065f + 0.0035f * sv.intensity, core, core);
        }
        if (!m_xr.PassthroughMaskActive()) m_hands.Draw(viewProj, v.pose.position);

        // Lasers.
        for (int h = 0; h < 2; h++) {
            const auto& r = m_rays[h];
            if (!r.valid) continue;
            if (m_laserSleep[h].Asleep()) {
                // Resting: no beam or dot, only the controller.
                if (!m_hands.Visible(h)) m_scene.ControllerOrb(m_input.Hand(h).aim, Color(1, 1, 1, 0.65f));
                continue;
            }
            const WindowHit& hit = m_hits[h];
            const float len = hit.window ? hit.distance : 2.5f;
            const Vec3 end = r.origin + r.dir * len;
            const float press = r.triggerDown ? 1.f : 0.f;
            const Color start = Color(1.f, 1.f, 1.f, 0.0f);
            const Color tip = Mix(Color(1.f, 1.f, 1.f, hit.window ? 0.6f : 0.3f), Color(0.42f, 0.7f, 1.f, 0.9f), press);
            m_scene.Beam(r.origin + r.dir * 0.03f, end, 0.0035f, start, tip);
            if (!m_hands.Visible(h)) m_scene.ControllerOrb(m_input.Hand(h).aim, Color(1, 1, 1, 0.65f));
            if (hit.window) {
                const bool onMonitor = hit.window->kind == WindowKind::Video && hit.zone == HitZone::Content;
                // The PC cursor is part of the video; keep our dot subtle there.
                m_scene.Dot(hit.point, hit.normal, onMonitor ? 0.004f : 0.007f,
                            Color(1, 1, 1, onMonitor ? 0.35f : 0.95f));
            }
        }
        const GLenum depthAtt = GL_DEPTH_ATTACHMENT;
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &depthAtt);
    }
    (void)dt;
}

void App::UpdateStatsLayer(Window* stats, bool active, float dt) {
    if (stats) stats->canvasLayer = active && m_statsLayer.handle;
    m_statsLayerActive = active && m_statsLayer.handle && m_statsDrawnNs;
    if (!active) {
        m_statsDrawnNs = 0;  // the next time, draw at once
        return;
    }
    const int w = int(stats->canvasW * stats->rtScale), h = int(stats->canvasH * stats->rtScale);
    if (m_statsLayer.handle && (m_statsLayer.width != w || m_statsLayer.height != h)) m_xr.DestroySwapchain(m_statsLayer);
    if (!m_statsLayer.handle && !m_xr.CreateSwapchain(w, h, GL_SRGB8_ALPHA8, 1, false, m_statsLayer)) return;
    stats->canvasLayer = true;
    // Its numbers change once a second.
    const int64_t now = rc::NowNs();
    if (m_statsDrawnNs && now - m_statsDrawnNs < 1'000'000'000LL) return;
    const GLuint fbo = m_xr.AcquireImage(m_statsLayer);
    if (!fbo) return;
    m_windows.RenderCanvasTo(*stats, fbo, w, h, dt, float(m_time));
    m_xr.ReleaseImage(m_statsLayer);
    m_statsDrawnNs = now;
    m_statsLayerActive = true;
}

void App::LogUiProbe(const FrameState& frame, int64_t wokeNs, XrResult result) {
    auto& s = m_uiSample;
    if (!frame.shouldRender) {
        s = {};
        return;
    }
    if (!s.start) s.start = wokeNs;
    ++s.frames;
    constexpr auto tracked = XR_VIEW_STATE_POSITION_TRACKED_BIT | XR_VIEW_STATE_ORIENTATION_TRACKED_BIT;
    if ((frame.viewFlags & tracked) != tracked) ++s.untracked;
    if (XR_FAILED(result)) ++s.rejected;
    const Window* kb = m_windows.Find("keyboard");
    if (kb && kb->visible && kb->appear > 0.01f) {
        ++s.keyboard;
        if (kb->layerBacked) ++s.layered;
        if (s.havePrevious) {
            s.maxMove = std::max(s.maxMove, Length(kb->pose.position - s.previous.position));
            const Quat d = kb->pose.orientation * s.previous.orientation.Conjugate();
            s.maxTurn = std::max(s.maxTurn, 2.f * std::atan2(Length({d.x, d.y, d.z}), std::fabs(d.w)));
        }
        s.previous = kb->pose;
        s.havePrevious = true;
    } else {
        s.havePrevious = false;
    }
    if (wokeNs - s.start < 1'000'000'000LL) return;
    int chrome = 0;
    for (const auto* w : m_windows.DrawOrder()) chrome += int(w->chromeLayerBacked);
    RC_LOGI("UI probe=%d mode=%d frames=%d untracked=%d rejected=%d keyboardLayer=%d/%d curved=%d "
            "maxStep=%.3fmm/%.3fdeg chrome=%d quads=%zu cylinders=%zu backdrop=%d",
            m_uiProbe, int(m_mode), s.frames, s.untracked, s.rejected, s.layered, s.keyboard,
            int(kb && kb->curveRadius > 0), s.maxMove * 1000.f, s.maxTurn * 180.f / kPi,
            chrome, m_quadLayers.size(), m_cylinderLayers.size(), int(VrBackdropActive()));
    s = {};
}

void App::UpdateUiLayers(bool shouldRender, bool uiLayer) {
    // Decide which UI windows (including curved keyboard) and monitor chrome pills are submitted
    // as compositor layers BEFORE RenderEyes so hole-punching and BuildLayers stay strictly in sync
    // and total layers never exceed the runtime's maxLayerCount.
    for (const auto& wp : m_windows.All()) {
        Window& w = *wp;
        if (w.kind == WindowKind::Ui) w.layerBacked = false;
        w.chromeLayerBacked = false;
    }

    int fixedLayers = 0;
    if (m_xr.PassthroughLayerActive()) fixedLayers++;
    if (uiLayer) fixedLayers++;
    if (m_xr.PassthroughMaskActive()) fixedLayers++;
    if ((m_mode == Mode::Vr || VrBackdropActive()) && m_vrSwapchain.handle) fixedLayers++;
    if (m_statsLayerActive && m_windows.Find("stats")) fixedLayers++;
    if (m_mode == Mode::Desktop) {
        for (Window* w : m_windows.DrawOrder()) {
            uint16_t slot = 0;
            if (w->kind == WindowKind::Video && ParseMonitorWindowId(w->id, slot) && w->layerBacked && w->visible &&
                w->appear >= 0.98f) {
                fixedLayers++;
            }
        }
    }
    int remaining = std::max(0, int(m_xr.MaxLayerCount()) - fixedLayers);

    constexpr int kMaxUiLayers = 6;
    int used = 0;
    const auto& order = m_windows.DrawOrder();

    // Pass 1: UI windows (nearest first when budget is tight; curved UI uses CylinderKHR when available).
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        Window& w = **it;
        if (w.kind != WindowKind::Ui) continue;
        const bool curvedOk = w.curveRadius == 0.0f || m_xr.CylinderLayers();
        const bool layer = !(m_uiProbe == 2 && w.id == "keyboard") &&
                           shouldRender && uiLayer && m_settings.sharpLayers && !w.canvasLayer && !w.removed &&
                           w.visible && w.appear > 0.01f && curvedOk && w.rt.fbo && used < kMaxUiLayers &&
                           remaining > 0;
        if (!layer) {
            w.layerCurrent = false;
            continue;
        }
        XrSwapchainGl& sc = m_uiLayers[w.id];
        const int width = w.rt.color.width, height = w.rt.color.height;
        if (width <= 0 || height <= 0) {
            w.layerCurrent = false;
            continue;
        }
        if (sc.handle && (sc.width != width || sc.height != height)) m_xr.DestroySwapchain(sc);
        if (!sc.handle) {
            w.layerCurrent = false;
            if (!m_xr.CreateSwapchain(width, height, GL_SRGB8_ALPHA8, 1, false, sc)) continue;
        }
        // A layer shows the image last released into it: an unchanged, fully faded canvas needn't be copied again.
        if (w.layerCurrent && !w.canvasRedrawn && w.appear >= 0.995f) {
            w.layerBacked = true;
            used++;
            remaining--;
            continue;
        }
        const GLuint fbo = m_xr.AcquireImage(sc);
        if (!fbo) {
            w.layerCurrent = false;
            continue;
        }
        if (w.appear < 0.995f) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            m_scene.Blit2DAlpha(w.rt.color.id, width, height, w.appear);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, w.rt.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        if (!m_xr.ReleaseImage(sc)) {
            w.layerCurrent = false;
            continue;
        }
        w.layerBacked = true;
        w.layerCurrent = w.appear >= 0.995f;
        used++;
        remaining--;
    }

    // Pass 2: Monitor chrome pills as Quad underlay layers so they share the monitor's compositor reprojection path.
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        Window& w = **it;
        if (w.kind != WindowKind::Video) continue;
        const bool wantChrome = m_uiProbe != 2 && m_time >= m_retryChromeAt &&
                                shouldRender && uiLayer && m_mode == Mode::Desktop &&
                                m_settings.sharpLayers && !w.removed && w.visible && w.appear > 0.01f && m_windows.HasVisibleChrome(w) &&
                                w.chromeShow > 0.01f && w.chromeRt.fbo && remaining > 0;
        if (!wantChrome) {
            w.chromeLayerCurrent = false;
            continue;
        }
        const ChromePillLayout layout = m_windows.ComputeChromeLayout(w);
        const int cw = w.chromeRt.color.width, ch = w.chromeRt.color.height;
        if (layout.items.empty() || layout.pillPanelWidthM <= 0.0f || cw <= 0 || ch <= 0) {
            w.chromeLayerCurrent = false;
            continue;
        }
        XrSwapchainGl& sc = m_chromeLayers[w.id];
        if (sc.handle && (sc.width != cw || sc.height != ch)) m_xr.DestroySwapchain(sc);
        if (!sc.handle) {
            w.chromeLayerCurrent = false;
            if (!m_xr.CreateSwapchain(cw, ch, GL_SRGB8_ALPHA8, 1, false, sc)) continue;
        }
        const float opacity = w.appear * w.chromeShow;
        if (w.chromeLayerCurrent && !w.chromeRedrawn && opacity >= 0.995f) {
            w.chromeLayerBacked = true;
            remaining--;
            continue;
        }
        const GLuint fbo = m_xr.AcquireImage(sc);
        if (!fbo) {
            w.chromeLayerCurrent = false;
            continue;
        }
        if (opacity < 0.995f) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            m_scene.Blit2DAlpha(w.chromeRt.color.id, cw, ch, opacity);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, w.chromeRt.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            glBlitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        if (!m_xr.ReleaseImage(sc)) {
            w.chromeLayerCurrent = false;
            continue;
        }
        w.chromeLayerBacked = true;
        w.chromeLayerCurrent = opacity >= 0.995f;
        remaining--;
    }

    // Clear stale current flags for hidden/removed windows not in DrawOrder.
    for (const auto& wp : m_windows.All()) {
        Window& w = *wp;
        if (w.kind == WindowKind::Ui && !w.layerBacked) w.layerCurrent = false;
        if (!w.chromeLayerBacked) w.chromeLayerCurrent = false;
    }

    // Windows that are gone, hidden, or no longer layered give their images back.
    for (auto it = m_uiLayers.begin(); it != m_uiLayers.end();) {
        const Window* w = m_windows.Find(it->first);
        if (!w || w->removed || (!w->visible && w->appear < 0.01f) || !m_settings.sharpLayers) {
            m_xr.DestroySwapchain(it->second);
            it = m_uiLayers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_chromeLayers.begin(); it != m_chromeLayers.end();) {
        const Window* w = m_windows.Find(it->first);
        if (!w || w->removed || (!w->visible && w->appear < 0.01f) ||
            m_mode != Mode::Desktop || !m_settings.sharpLayers || !m_windows.HasVisibleChrome(*w) || w->chromeShow < 0.01f) {
            m_xr.DestroySwapchain(it->second);
            it = m_chromeLayers.erase(it);
        } else {
            ++it;
        }
    }
}

void App::BuildLayers(const FrameState& frame, bool uiLayer) {
    m_underlays.clear();
    m_overlays.clear();
    m_quadLayers.clear();
    m_cylinderLayers.clear();
    m_layerSettings.clear();

    const uint32_t maxLayers = m_xr.MaxLayerCount();
    const uint32_t nonWindowLayers = (m_xr.PassthroughLayerActive() ? 1u : 0u) + (uiLayer ? 1u : 0u) +
                                     (m_xr.PassthroughMaskActive() ? 1u : 0u);
    auto canAddLayer = [&]() { return nonWindowLayers + uint32_t(m_underlays.size() + m_overlays.size()) < maxLayers; };

    // VR stream: the PC frame with the exact pose it was rendered for; the Quest
    // compositor reprojects it to the current head pose. Also shown behind desktop mode
    // when desktopVrBackground is enabled while a VR session is running.
    const bool showVrLayer = m_mode == Mode::Vr || VrBackdropActive();
    if (showVrLayer && m_vrHasFrame && m_vrSwapchain.handle && canAddLayer()) {
        const Pose head{Normalize(Quat{m_vrMeta.renderPose.orientation[0], m_vrMeta.renderPose.orientation[1],
                                       m_vrMeta.renderPose.orientation[2], m_vrMeta.renderPose.orientation[3]}),
                        {m_vrMeta.renderPose.position[0], m_vrMeta.renderPose.position[1], m_vrMeta.renderPose.position[2]}};
        const float ipd = m_vrMeta.ipd > 0.04f ? m_vrMeta.ipd : 0.063f;
        for (int eye = 0; eye < 2; eye++) {
            XrCompositionLayerProjectionView& v = m_vrViews[eye];
            v = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            const Pose eyePose = head * Pose{{}, {eye == 0 ? -ipd / 2 : ipd / 2, 0, 0}};
            v.pose = ToXr(eyePose);
            const float* t = m_vrMeta.fovTan[eye];
            v.fov = {-std::atan(t[0]), std::atan(t[1]), std::atan(t[2]), -std::atan(t[3])};
            v.subImage.swapchain = m_vrSwapchain.handle;
            v.subImage.imageRect.offset = {eye * m_vrSwapchain.width / 2, 0};
            v.subImage.imageRect.extent = {m_vrSwapchain.width / 2, m_vrSwapchain.height};
        }
        m_vrLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        m_vrLayer.space = m_xr.AppSpace();
        m_vrLayer.viewCount = 2;
        m_vrLayer.views = m_vrViews;
        // Sharpening shows up compression artifacts, so only in active VR with bits to spare.
        if (m_mode == Mode::Vr && m_vrBackdropBlend <= 0.001f && m_xr.LayerSettings() && m_stats.mbps >= 40) {
            XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
            s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
            m_layerSettings.push_back(s);
            m_vrLayer.next = &m_layerSettings.back();
        }
        m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_vrLayer));
    }

    // Window poses also come from saved layouts, animations and space changes.
    // Keep the submitted rotation unit length without changing the tracked views.
    auto windowPose = [](const Pose& p) { return ToXr({Normalize(p.orientation), p.position}); };
    if (m_statsLayerActive && canAddLayer()) {
        if (Window* w = m_windows.Find("stats")) {
            const void* next = nullptr;
            if (m_xr.LayerSettings()) {
                XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                m_layerSettings.push_back(s);
                next = &m_layerSettings.back();
            }
            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.next = next;
            // The canvas is premultiplied, and its rounded corners are see-through.
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            q.space = m_xr.AppSpace();
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = m_statsLayer.handle;
            q.subImage.imageRect.extent = {m_statsLayer.width, m_statsLayer.height};
            q.pose = windowPose(w->pose);
            q.size = {w->widthM, w->HeightM()};
            m_quadLayers.push_back(q);
            m_overlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
        }
    }

    // Monitors, UI windows (including curved keyboard), and monitor chrome pills as compositor
    // layers: underneath the projection layer, which punches matching holes. Back to front like
    // the windows, so where two overlap the nearer one is on top.
    for (Window* w : m_windows.DrawOrder()) {
        const float scale = 0.94f + 0.06f * w->appear;
        if (w->kind == WindowKind::Ui) {
            const auto it = m_uiLayers.find(w->id);
            if (!w->layerBacked || it == m_uiLayers.end() || !it->second.handle || !canAddLayer()) continue;
            const void* next = nullptr;
            if (m_xr.LayerSettings()) {
                XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                m_layerSettings.push_back(s);
                next = &m_layerSettings.back();
            }
            if (w->curveRadius > 0.0f && m_xr.CylinderLayers()) {
                XrCompositionLayerCylinderKHR c{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
                c.next = next;
                c.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                c.space = m_xr.AppSpace();
                c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                c.subImage.swapchain = it->second.handle;
                c.subImage.imageRect.extent = {it->second.width, it->second.height};
                c.pose = windowPose({w->pose.orientation, w->pose.Transform({0, 0, w->curveRadius})});
                c.radius = w->curveRadius;
                const float arcW = std::min(w->widthM * scale, w->curveRadius * kPi * 1.9f);
                const float hM = w->HeightM() * scale;
                c.centralAngle = arcW / w->curveRadius;
                c.aspectRatio = hM > 1e-4f ? (arcW / hM) : 1.0f;
                m_cylinderLayers.push_back(c);
                m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_cylinderLayers.back()));
            } else {
                XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
                q.next = next;
                // Premultiplied, with see-through rounded corners (as the overlay above).
                q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                q.space = m_xr.AppSpace();
                q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q.subImage.swapchain = it->second.handle;
                q.subImage.imageRect.extent = {it->second.width, it->second.height};
                q.pose = windowPose(w->pose);
                q.size = {w->widthM * scale, w->HeightM() * scale};
                m_quadLayers.push_back(q);
                m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
            }
            continue;
        }
        if (m_mode == Mode::Desktop) {
            uint16_t slot = 0;
            if (ParseMonitorWindowId(w->id, slot)) {
                const auto it = m_monitorLayers.find(slot);
                if (it != m_monitorLayers.end()) {
                    XrSwapchainGl& sc = it->second;
                    if (sc.handle && w->layerBacked && w->visible && w->appear >= 0.98f && m_monitorFresh[slot] &&
                        canAddLayer()) {
                        const void* next = nullptr;
                        if (m_xr.LayerSettings()) {
                            XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                            // The compositor's own sharpening only while ours (CAS, in the layer image) is off:
                            // both at once ring around text.
                            s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                            if (!(m_settings.DesktopPost().Sharpens() && m_scene.DesktopPostReady()))
                                s.layerFlags |= XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
                            m_layerSettings.push_back(s);
                            next = &m_layerSettings.back();
                        }
                        if (w->curveRadius > 0) {
                            XrCompositionLayerCylinderKHR c{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
                            c.next = next;
                            c.space = m_xr.AppSpace();
                            c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            c.subImage.swapchain = sc.handle;
                            c.subImage.imageRect.extent = {sc.width, sc.height};
                            // Cylinder centre sits `radius` in front of the window surface.
                            c.pose = windowPose({w->pose.orientation, w->pose.Transform({0, 0, w->curveRadius})});
                            c.radius = w->curveRadius;
                            c.centralAngle = w->widthM / w->curveRadius;
                            c.aspectRatio = w->widthM / w->HeightM();
                            m_cylinderLayers.push_back(c);
                            m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_cylinderLayers.back()));
                        } else {
                            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
                            q.next = next;
                            q.space = m_xr.AppSpace();
                            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            q.subImage.swapchain = sc.handle;
                            q.subImage.imageRect.extent = {sc.width, sc.height};
                            q.pose = windowPose(w->pose);
                            q.size = {w->widthM, w->HeightM()};
                            m_quadLayers.push_back(q);
                            m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
                        }
                    }
                }
            }
            if (w->chromeLayerBacked && canAddLayer()) {
                const auto cit = m_chromeLayers.find(w->id);
                const ChromePillLayout layout = m_windows.ComputeChromeLayout(*w);
                if (cit != m_chromeLayers.end() && cit->second.handle && layout.pillPanelWidthM > 0.0f) {
                    const void* next = nullptr;
                    if (m_xr.LayerSettings()) {
                        XrCompositionLayerSettingsFB ls{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                        ls.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                        m_layerSettings.push_back(ls);
                        next = &m_layerSettings.back();
                    }
                    XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
                    q.next = next;
                    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    q.space = m_xr.AppSpace();
                    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    q.subImage.swapchain = cit->second.handle;
                    q.subImage.imageRect.extent = {cit->second.width, cit->second.height};
                    q.pose = windowPose(w->ChromePose());
                    q.size = {layout.pillPanelWidthM * scale, w->ChromeHeightM() * scale};
                    m_quadLayers.push_back(q);
                    m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
                }
            }
        }
    }
    (void)frame;
}

void App::CreateWindows() {
    screens::Build(*this, m_windows);
    ApplyAccessibility();
    if (!m_settings.manualPc.empty()) SetManualPc(m_settings.manualPc);
    rc::NetAddress lastAddress;
    if (rc::NetAddress::Parse(m_settings.lastPcAddress, rc::kDiscoveryPort, lastAddress)) m_discovery.AddProbeTarget(lastAddress);
    for (const auto& sc : m_settings.savedCompanions) {
        rc::NetAddress cAddr;
        if (rc::NetAddress::Parse(sc.lastAddress, rc::kDiscoveryPort, cAddr)) m_discovery.AddProbeTarget(cAddr);
    }
}

}  // namespace rv

// ---------------------------------------------------------------------------

#ifdef __ANDROID__
void android_main(android_app* app) {
    rv::App rincast(app);
    rincast.Run();
}
#else
int main() {
    rv::App rincast(nullptr);
    rincast.Run();
    return 0;
}
#endif
