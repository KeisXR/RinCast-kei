#include "client_session.h"

#include <filesystem>
#include <fstream>
#include "../vr/face_share.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "../app.h"
#include "../audio/audio.h"
#include "../capture/monitor_diff.h"
#include "../encode/encoder.h"
#include "../input/clipboard.h"
#include "../input/input_injector.h"
#include "../settings.h"

#include "../stream/desktop_stream.h"
#include "../stream/foveator.h"
#include "../stream/vr_stream.h"
#include "../vr/steamvr.h"
#include "../vr/vr_bridge_host.h"
#include "rc/platform.h"
#include "rc/controller_tracking.h"
#include "rc/battery.h"

namespace rcs {


namespace {

float QualityScale(const std::string& q) {
    if (q == "low") return 0.6f;
    if (q == "medium") return 0.75f;
    if (q == "ultra") return 1.0f;
    if (q == "godlike") return 1.2f;
    return 0.9f;  // high
}

uint32_t Align(uint32_t v, uint32_t a) { return std::max(a, (v + a / 2) / a * a); }

// 2026-11-11 12.34.56 - colons are not allowed in file names.
std::string ShotStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H.%M.%S", &t);
    return buf;
}

// The most the stream takes of SteamVR's resolution, against the headset's panel (the slider on
// the headset stops there too): Virtual Desktop's highest. Headsets before 1.2.0 send their
// runtime's recommended size instead, smaller, and get less. A codec or decoder that can't take
// the size still brings it down below.
constexpr double kMaxVrScale = 1.5;

}  // namespace

ClientSession::ClientSession(std::unique_ptr<rc::Connection> connection, const HelloInfo& hello,
                             std::string clientPkHex, std::vector<uint8_t> welcome, bool remote, bool vpn)
    : m_connection(std::move(connection)),
      m_hello(hello),
      m_clientPk(std::move(clientPkHex)),
      m_welcome(std::move(welcome)),
      m_remote(remote),
      m_vpn(vpn),
      m_slowPath(remote || vpn) {
    m_connectedAtNs = rc::NowNs();
    m_connection->SetControlHandler([this](const std::string& text) { OnControl(text); });
    m_connection->SetPacketHandler(
        [this](rc::PacketType type, const uint8_t* p, size_t n) { OnPacket(type, p, n); });
    if (hello.raw.contains("display") || hello.raw.contains("decoders")) ApplyClientInfo(hello.raw);
    m_inputAllowed = SettingsStore::Get().Snapshot().desktopInput;
}

// Picks up the setting. With announce, tells the headset when it changed, so a click that does
// nothing isn't a mystery.
void ClientSession::ApplyInputSetting(bool announce) {
    const bool allowed = SettingsStore::Get().Snapshot().desktopInput;
    const bool was = m_inputAllowed.exchange(allowed);
    if (!allowed && was) {
        m_mouseButtonsMask.store(0, std::memory_order_relaxed);
        input::ReleaseAll();  // nothing stays held down
    }
    if (announce && allowed != was) {
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "info"},
                     {"text", allowed ? "This PC now lets the headset use its mouse and keyboard."
                                      : "This PC turned off the headset's mouse and keyboard. You can still watch."}});
    }
}

ClientSession::~ClientSession() { Close("destroyed"); }

void ClientSession::Start() {
    m_worker = std::thread([this] { WorkerLoop(); });
}

void ClientSession::Close(const std::string& reason) {
    if (m_closed.exchange(true)) return;
    RC_LOGI("Session with %s closed (%s)", m_hello.deviceName.c_str(), reason.c_str());
    ResetShot();  // don't leave half a screenshot under a .part name
    m_connection->SendDisconnect();
    {
        std::lock_guard lock(m_queueMutex);
        m_queue.clear();
    }
    m_queueCv.notify_all();
    if (m_worker.joinable() && m_worker.get_id() != std::this_thread::get_id()) m_worker.join();

    std::map<uint8_t, std::unique_ptr<DesktopStream>> desktop;
    std::unique_ptr<VrStream> vr;
    std::unique_ptr<AudioStreamer> audioOut;
    std::unique_ptr<MicPlayer> mic;
    {
        std::lock_guard lock(m_mutex);
        desktop.swap(m_desktop);
        m_desktopActive.store(false, std::memory_order_relaxed);
        vr.swap(m_vr);
        audioOut.swap(m_audio);
        mic.swap(m_mic);
    }
    desktop.clear();
    vr.reset();
    audioOut.reset();
    mic.reset();
    App::Get().Bridge().SetHeadsetConnected(false);
    audio::RestoreDefaults();
    m_mouseButtonsMask.store(0, std::memory_order_relaxed);
    input::ReleaseAll();
}

void ClientSession::HandleDatagram(const uint8_t* data, size_t size, const rc::NetAddress& from) {
    if (m_closed) return;
    const int64_t startNs = rc::NowNs();
    m_connection->HandleDatagram(data, size, from);
    const int64_t endNs = rc::NowNs();
    if (m_rxSamplesUs.size() < 20000) {
        const int64_t us = std::max<int64_t>(0, (endNs - startNs) / 1000);
        m_rxSamplesUs.push_back(uint32_t(std::min<int64_t>(us, int64_t(0xFFFFFFFFu))));
    }
    if (!m_rxLogNs) m_rxLogNs = endNs;
    if (endNs - m_rxLogNs >= 30'000'000'000LL) {
        m_rxLogNs = endNs;
        if (m_rxSamplesUs.size() >= 100) {
            std::sort(m_rxSamplesUs.begin(), m_rxSamplesUs.end());
            const size_t n = m_rxSamplesUs.size();
            const double p50 = double(m_rxSamplesUs[n / 2]) / 1000.0;
            const double p99 = double(m_rxSamplesUs[std::min(n - 1, (n * 99) / 100)]) / 1000.0;
            const double pMax = double(m_rxSamplesUs.back()) / 1000.0;
            RC_LOGI("Net RX HandleDatagram: p50 %.2f / p99 %.2f / max %.2f ms (%zu packets)", p50, p99, pMax, n);
        }
        m_rxSamplesUs.clear();
    }
}

void ClientSession::Tick(int64_t nowNs) {
    if (m_closed) return;
    m_connection->Tick(nowNs);
    static thread_local int64_t lastStats = 0;
    if (nowNs - lastStats > 1'000'000'000LL) {
        lastStats = nowNs;
        // Periodic work runs on the worker thread.
        std::lock_guard lock(m_queueMutex);
        m_queue.push_back(json{{"type", "_tick"}});
        m_queueCv.notify_one();
    }
    if (nowNs - m_lastClipboardPollNs >= 300'000'000LL) {
        m_lastClipboardPollNs = nowNs;
        std::lock_guard lock(m_queueMutex);
        bool queued = false;
        for (const auto& q : m_queue)
            if (q.value("type", "") == "_clipboard") {
                queued = true;
                break;
            }
        if (!queued) {
            m_queue.push_back(json{{"type", "_clipboard"}});
            m_queueCv.notify_one();
        }
    }
}

void ClientSession::SendControl(const json& message) {
    if (m_closed) return;
    m_connection->SendControl(message.dump());
}

ClientCaps ClientSession::Caps() {
    std::lock_guard lock(m_mutex);
    return m_caps;
}

ClientStreamSettings ClientSession::StreamSettings() {
    std::lock_guard lock(m_mutex);
    return m_settings;
}

// ---------------------------------------------------------------------------

void ClientSession::OnControl(const std::string& text) {
    json m;
    try {
        m = json::parse(text);
    } catch (...) {
        RC_LOGW("Malformed control message");
        return;
    }
    if (!m.is_object() || !m.contains("type")) return;
    // Input events are latency sensitive and cheap: handle them inline.
    const std::string type = m["type"].get<std::string>();
    if (!m_inputAllowed && (type == rc::msg::kMouseButton || type == rc::msg::kMouseWheel ||
                            type == rc::msg::kKey || type == rc::msg::kText))
        return;
    if (type == rc::msg::kMouseButton) {
        const int button = m.value("button", 0);
        const bool down = m.value("down", false);
        if (button >= 0 && button < 5) {
            const uint32_t bit = 1u << button;
            if (down)
                m_mouseButtonsMask.fetch_or(bit, std::memory_order_relaxed);
            else
                m_mouseButtonsMask.fetch_and(~bit, std::memory_order_relaxed);
        }
        input::MouseButton(button, down);
        return;
    }
    if (type == rc::msg::kMouseWheel) {
        input::MouseWheel(m.value("dx", 0.f), m.value("dy", 0.f));
        return;
    }
    if (type == rc::msg::kKey) {
        input::Key(uint16_t(m.value("vk", 0)), m.value("down", false));
        return;
    }
    if (type == rc::msg::kText) {
        const auto text = Widen(m.value("text", ""));
#ifdef _WIN32
        if (text.size() == 1 && m.value("asKey", false) && input::TapSymbol(text[0])) return;
#endif
        input::Text(text);
        return;
    }
    std::lock_guard lock(m_queueMutex);
    if (type == rc::msg::kUpdateSettings && !m_queue.empty() &&
        m_queue.back().value("type", "") == rc::msg::kUpdateSettings) {
        if (m.contains("settings") && m["settings"].is_object()) {
            if (!m_queue.back().contains("settings") || !m_queue.back()["settings"].is_object())
                m_queue.back()["settings"] = json::object();
            for (auto& [k, v] : m["settings"].items()) m_queue.back()["settings"][k] = v;
        }
    } else {
        m_queue.push_back(std::move(m));
    }
    m_queueCv.notify_one();
}

void ClientSession::OnPacket(rc::PacketType type, const uint8_t* payload, size_t size) {
    switch (type) {
        case rc::PacketType::Tracking: {
            if (size < sizeof(rc::TrackingPayload)) return;
            rc::TrackingPayload t;
            std::memcpy(&t, payload, sizeof(t));
            if (!(t.flags & rc::kTrackHmdValid) || !rc::NormalizeTrackingPose(t.hmd)) {
                t.flags &= ~rc::kTrackHmdValid;
                t.hmd = {};
                t.hmd.orientation[3] = 1;
            }
            for (auto& controller : t.controllers) {
                if (!(controller.flags & rc::kCtrlPoseValid) || !rc::NormalizeTrackingPose(controller.pose)) {
                    controller.flags &= ~rc::kCtrlPoseValid;
                    controller.pose = {};
                    controller.pose.orientation[3] = 1;
                }
            }
            rcvr::TrackingSnapshot s{};
            static std::atomic<uint64_t> seq{0};
            s.sequence = ++seq;
            s.receivedPcNs = rc::NowNs();
            s.headsetTargetNs = t.targetDisplayTimeNs;
            s.targetDisplayPcNs = m_connection->HasClockOffset()
                                      ? m_connection->RemoteToLocalNs(int64_t(t.targetDisplayTimeNs))
                                      : s.receivedPcNs + 40'000'000;
            s.flags = t.flags;
            std::memcpy(s.hmd.orientation, t.hmd.orientation, sizeof(float) * 4);
            std::memcpy(s.hmd.position, t.hmd.position, sizeof(float) * 3);
            std::memcpy(s.hmd.linearVelocity, t.hmdLinearVelocity, sizeof(float) * 3);
            std::memcpy(s.hmd.angularVelocity, t.hmdAngularVelocity, sizeof(float) * 3);
            for (int h = 0; h < 2; h++) {
                const auto& c = t.controllers[h];
                auto& d = s.controllers[h];
                d.flags = c.flags;
                d.buttons = c.buttons;
                d.trigger = c.trigger;
                d.grip = c.grip;
                d.thumbstick[0] = c.thumbstick[0];
                d.thumbstick[1] = c.thumbstick[1];
                std::memcpy(d.pose.orientation, c.pose.orientation, sizeof(float) * 4);
                std::memcpy(d.pose.position, c.pose.position, sizeof(float) * 3);
                std::memcpy(d.pose.linearVelocity, c.linearVelocity, sizeof(float) * 3);
                std::memcpy(d.pose.angularVelocity, c.angularVelocity, sizeof(float) * 3);
                for (int axis = 0; axis < 3; ++axis) {
                    if (!std::isfinite(d.pose.linearVelocity[axis])) d.pose.linearVelocity[axis] = 0;
                    if (!std::isfinite(d.pose.angularVelocity[axis])) d.pose.angularVelocity[axis] = 0;
                }
            }
            rc::ControllerAimPayload aim{};
            if (rc::ReadControllerAimExtension(payload, size, aim)) {
                for (int h = 0; h < 2; h++) {
                    s.controllers[h].aimValid = ((aim.validMask >> h) & 1) && (s.controllers[h].flags & 7) == 3;
                    std::memcpy(s.controllers[h].aim.orientation, aim.poses[h].orientation, sizeof(float) * 4);
                    std::memcpy(s.controllers[h].aim.position, aim.poses[h].position, sizeof(float) * 3);
                }
            }
            rc::BatteryPayload battery{};
            if (rc::ReadBatteryExtension(payload, size, battery))
                for (int device = 0; device < 3; ++device)
                    s.battery[device] = {battery.devices[device].level, battery.devices[device].flags};
            App::Get().Bridge().PublishTracking(s);
            if (!(t.flags & rc::kTrackPoseBackup)) MeasurePoseWait(s.receivedPcNs);
            // Where the eyes look comes after the poses, from headsets doing foveated encoding.
            if (size >= sizeof(t) + sizeof(rc::GazePayload)) {
                rc::GazePayload g;
                std::memcpy(&g, payload + sizeof(t), sizeof(g));
                std::lock_guard lock(m_mutex);
                if (m_vr) m_vr->SetGaze(g);
            }
            break;
        }
        case rc::PacketType::BodyTracking: {
            if (size < sizeof(rc::BodyTrackingPayload)) return;
            static_assert(rc::kBodyTrackerCount == rcvr::kBodyTrackers);
            rc::BodyTrackingPayload b;
            std::memcpy(&b, payload, sizeof(b));
            rcvr::BodySnapshot s{};
            s.receivedPcNs = rc::NowNs();
            s.validMask = b.validMask;
            for (int i = 0; i < rc::kBodyTrackerCount; i++) {
                std::memcpy(s.poses[i].orientation, b.poses[i].orientation, sizeof(float) * 4);
                std::memcpy(s.poses[i].position, b.poses[i].position, sizeof(float) * 3);
            }
            App::Get().Bridge().PublishBody(s);
            break;
        }
        case rc::PacketType::FaceTracking: {
            if (size < sizeof(rc::FaceTrackingPayload)) return;
            rc::FaceTrackingPayload f;
            std::memcpy(&f, payload, sizeof(f));
            FaceShare::Get().Publish(f);
            break;
        }
        case rc::PacketType::HandSkeleton: {
            if (size < sizeof(rc::HandSkeletonPayload)) return;
            static_assert(rc::kHandBoneCount == rcvr::kHandBones);
            rc::HandSkeletonPayload h;
            std::memcpy(&h, payload, sizeof(h));
            if (h.hand > 1) return;
            rcvr::HandSnapshot s{};
            s.receivedPcNs = rc::NowNs();
            for (int i = 0; i < rc::kHandBoneCount; i++) {
                std::memcpy(s.bones[i].orientation, h.bones[i].orientation, sizeof(float) * 4);
                std::memcpy(s.bones[i].position, h.bones[i].position, sizeof(float) * 3);
            }
            App::Get().Bridge().PublishHand(h.hand, s);
            break;
        }
        case rc::PacketType::Pointer: {
            if (size < sizeof(rc::PointerPayload)) return;
            rc::PointerPayload p;
            std::memcpy(&p, payload, sizeof(p));
            if (!p.visible) return;
            std::lock_guard lock(m_mutex);
            auto it = m_desktop.find(p.monitorStreamId);
            if (it != m_desktop.end()) {
                const bool physicalSuppressed = m_mouseButtonsMask.load(std::memory_order_relaxed) == 0 &&
                                                rc::NowNs() < m_physicalMouseUntilNs.load(std::memory_order_relaxed);
                if (m_inputAllowed && !physicalSuppressed) input::MoveMouse(it->second->Monitor(), p.u, p.v);
                if (m_lastMouseMonitor != p.monitorStreamId) {
                    m_lastMouseMonitor = p.monitorStreamId;
                    for (auto& [id, s] : m_desktop) s->SetActive(true);
                }
            }
            break;
        }
        case rc::PacketType::Audio: {
            if (size < sizeof(rc::AudioPacketHeader)) return;
            if (payload[0] != uint8_t(rc::AudioStream::MicToPc)) return;
            std::lock_guard lock(m_mutex);
            if (m_mic) m_mic->PushPacket(payload, size);
            break;
        }
        case rc::PacketType::VideoFeedback: {
            if (size < rc::kVideoFeedbackMinSize) return;
            rc::VideoFeedbackPayload fb{};
            fb.queueDelayMs = -1;  // stays so when an older headset doesn't send it
            std::memcpy(&fb, payload, std::min(size, sizeof(fb)));
            std::lock_guard lock(m_mutex);
            if (fb.streamId == rc::kVrStreamId) {
                if (m_vr) m_vr->OnFeedback(fb);
            } else if (auto it = m_desktop.find(fb.streamId); it != m_desktop.end()) {
                it->second->OnFeedback(fb);
            }
            break;
        }
        default:
            break;
    }
}

void ClientSession::WorkerLoop() {
#ifdef _WIN32
    ScopedCoInit com;
#endif
    // Greet: announce what this PC can do.
    {
        std::string currentClip;
        const bool hasText = clipboard::ReadText(currentClip);
        m_clipboard.Init(clipboard::SequenceNumber(), hasText ? currentClip : std::string());
    }
    SendServerInfo();
    SendMonitors();
    while (!m_closed) {
        json m;
        {
            std::unique_lock lock(m_queueMutex);
            m_queueCv.wait(lock, [&] { return m_closed || !m_queue.empty(); });
            if (m_closed) break;
            m = std::move(m_queue.front());
            m_queue.pop_front();
        }
        try {
            HandleMessage(m);
        } catch (const std::exception& e) {
            RC_LOGW("Error handling %s: %s", m.value("type", "?").c_str(), e.what());
        }
    }
}

void ClientSession::HandleMessage(const json& m) {
    const std::string type = m.value("type", "");
    if (type == "_tick") {
        // Steam VR launch timeout.
        if (m_steamVrLaunchNs && rc::NowNs() - m_steamVrLaunchNs > 90'000'000'000LL) {
            m_steamVrLaunchNs = 0;
            NotifyVrState("error", "steamvr", "", "SteamVR did not start. Check SteamVR on your PC.");
        }
        FollowSteamVrResolution();
        if (m_monitorRechecks > 0) {
            m_monitorRechecks--;
            SendMonitors();
        }
        // Server statistics for the headset's performance overlay.
        json stats{{"type", rc::msg::kServerStats}};
        {
            std::lock_guard lock(m_mutex);
            if (m_vr) {
                auto s = m_vr->Stats();
                stats["vr"] = {{"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps},
                               {"bitrateKbps", s.bitrateKbps}, {"framesLost", s.framesLost}};
            }
            json desk = json::array();
            for (auto& [id, d] : m_desktop) {
                auto s = d->Stats();
                desk.push_back({{"streamId", id}, {"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps},
                                {"bitrateKbps", s.bitrateKbps}, {"framesLost", s.framesLost}});
            }
            stats["desktop"] = desk;
        }
        stats["rttMs"] = m_connection->Stats().rttMs;
        SendControl(stats);
        return;
    }
    if (type == "_monitors") {
        // Windows can still be settling the new mode when the first word of it comes: look again
        // over the next seconds.
        m_monitorRechecks = 2;
        return SendMonitors();
    }
    if (type == rc::msg::kControllerProfiles) {
        ApplyClientInfo(m);
        const auto caps = Caps();
        App::Get().Bridge().SetControllerProfiles(caps.controllerProfiles[0], caps.controllerProfiles[1]);
        return;
    }
    if (type == "_audio") return UpdateAudio();
    if (type == rc::msg::kClientInfo) {
        ApplyClientInfo(m);
        SendServerInfo();
        SendMonitors();
        StartVr();
        UpdateAudio();
        return;
    }
    if (type == rc::msg::kUpdateSettings) {
        ClientStreamSettings before = StreamSettings();
        ApplyClientInfo(json{{"settings", m.value("settings", json::object())}});
        ClientStreamSettings after = StreamSettings();
        const bool vrRestartNeeded = before.codec != after.codec || before.tenBit != after.tenBit ||
                                     before.vrQuality != after.vrQuality || before.vrScale != after.vrScale ||
                                     before.matchSteamVr != after.matchSteamVr ||
                                     before.gazeFoveation != after.gazeFoveation ||
                                     before.eyesTracked != after.eyesTracked ||
                                     before.frameGeneration != after.frameGeneration ||
                                     before.refreshRate != after.refreshRate ||
                                     before.adaptiveBitrate != after.adaptiveBitrate;
        const bool vrBitrateChanged = before.vrBitrateMbps != after.vrBitrateMbps;
        if (vrRestartNeeded) {
            RestartVr();
        } else if (vrBitrateChanged) {
            const Settings pc = SettingsStore::Get().Snapshot();
            uint32_t kbps = uint32_t((after.vrBitrateMbps > 0 ? after.vrBitrateMbps : pc.vrBitrateMbps) * 1000);
            if (m_slowPath) kbps = std::min<uint32_t>(kbps, 60000);
            std::lock_guard lock(m_mutex);
            if (m_vr) {
                m_vr->SetMaxBitrate(kbps);
                RC_LOGI("VR stream: bitrate limit updated live to %u kbps", kbps);
            }
        }
        if (before.codec != after.codec || before.tenBit != after.tenBit || before.desktopFps != after.desktopFps ||
            before.desktopBitrateMbps != after.desktopBitrateMbps) {
            std::vector<std::string> monitors;
            {
                std::lock_guard lock(m_mutex);
                for (auto& [id, d] : m_desktop) monitors.push_back(d->Monitor().id);
            }
            if (!monitors.empty()) RestartDesktop(monitors);
        }
        if (before.streamAudio != after.streamAudio || before.micPassthrough != after.micPassthrough ||
            before.micNoiseSuppression != after.micNoiseSuppression)
            UpdateAudio();  // noise suppression alone switches live, without a restart
        return;
    }
    if (type == rc::msg::kStartDesktop) return StartDesktop(m);
    if (type == rc::msg::kStopDesktop) return StopDesktop();
    if (type == "desktop.active") {
        const std::string active = m.value("monitorId", "");
        std::lock_guard lock(m_mutex);
        for (auto& [id, d] : m_desktop) d->SetActive(active.empty() || d->Monitor().id == active);
        return;
    }
    if (type == "desktop.keyframe") {
        std::lock_guard lock(m_mutex);
        for (auto& [id, d] : m_desktop) d->RequestKeyframe();
        if (m_vr) m_vr->RequestKeyframe();
        return;
    }
    if (type == rc::msg::kLaunchSteamVr) return LaunchSteamVr();
    if (type == "vr.restartSteamVR") {
        steamvr::Restart();
        m_steamVrLaunchNs = rc::NowNs();
        NotifyVrState("launching", "steamvr", "");
        return;
    }
    if (type == rc::msg::kStartVr) return StartVr();
    if (type == rc::msg::kStopVr) {
        // The headset left the VR view. The game keeps running, so either pause the stream
        // or keep sending it at a low bitrate/fps for the desktop VR background.
        VrBackgroundConfig bg;
        bg.enabled = m.value("background", false);
        bg.bitrateKbps =
            uint32_t(rc::ClampVrBackdropBitrateMbps(m.value("bitrateMbps", rc::kVrBackdropDefaultBitrateMbps))) * 1000u;
        bg.fps = rc::ClampVrBackdropFps(m.value("fps", rc::kVrBackdropDefaultFps));
        bg.blurScale = rc::ClampVrBackdropBlurScale(m.value("blur", rc::kVrBackdropDefaultBlurScale));
        std::lock_guard lock(m_mutex);
        if (m_vr) {
            if (bg.enabled) m_vr->SetBackground(bg);
            else m_vr->SetPaused(true);
        }
        return;
    }
    if (type == rc::msg::kRecenter) {
        App::Get().Bridge().Recenter();
        return;
    }
    if (type == rc::msg::kVrPhase) {
        if (const int64_t slip = m.value("slipNs", int64_t(0)); slip > 0) App::Get().Bridge().SlipVsync(slip);
        else App::Get().Bridge().ShiftVsync(m.value("shiftNs", int64_t(0)));
        return;
    }
    if (type == rc::msg::kListGames) {
        auto games = App::Get().Games().Scan();
        json list = json::array();
        for (const auto& g : games)
            list.push_back({{"id", g.id}, {"name", g.name}, {"source", g.source}, {"hasImage", !g.image.empty()},
                            {"lastPlayed", g.lastPlayed}});
        SendControl({{"type", rc::msg::kGames}, {"games", list}});
        return;
    }
    if (type == "games.image") {
        const std::string id = m.value("id", "");
        auto bytes = App::Get().Games().Image(id);
        if (bytes.size() > 400 * 1024) bytes.clear();  // keep the control channel snappy
        SendControl({{"type", "games.image"}, {"id", id}, {"data", Base64Encode(bytes.data(), bytes.size())}});
        return;
    }
    if (type == rc::msg::kLaunchGame) {
        const std::string id = m.value("id", "");
        const bool ok = App::Get().Games().Launch(id);
        SendControl({{"type", rc::msg::kNotice}, {"level", ok ? "info" : "error"},
                     {"text", ok ? "Launching game…" : "Could not launch the game"}});
        if (ok && !(m_vr && m_vr->Running())) NotifyVrState("launching", "steamvr", "");  // see LaunchSteamVr
        return;
    }
    if (type == "screenshot.begin") {
        ResetShot();
        // Names come from this PC now: which headset, then when. The headset's own file name
        // only says when the system wrote it, and says nothing about the device.
        std::string ext = ".jpg";
        // The name comes from the headset: keep a safe stem only, so the file cannot leave the
        // screenshots folder (or leave it as something executable) no matter what it sends.
        std::string name = m.value("name", "screenshot.jpg");
        if (const size_t slash = name.find_last_of("/\\"); slash != std::string::npos) name = name.substr(slash + 1);
        std::string stem = name;
        if (const size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0) {
            const std::string e = name.substr(dot);
            if (e == ".jpg" || e == ".jpeg" || e == ".png") ext = e;
            stem = name.substr(0, dot);
        }
        // "PICO 4" becomes "pico4": the product name, safe in a file name.
        std::string clean;
        for (const char c : HeadsetName(m_hello.model))
            if (std::isalnum(static_cast<unsigned char>(c))) clean += char(std::tolower(static_cast<unsigned char>(c)));
        if (clean.empty()) clean = "headset";
        m_shotName = clean + " " + ShotStamp() + ext;
        m_shotCap = std::min<uint64_t>(m.value("size", 0), 64u << 20) + 65536;
        namespace fs = std::filesystem;
        std::string dir = SettingsStore::Get().Snapshot().screenshotDir;
        if (dir.empty()) dir = DefaultScreenshotDir();
        std::error_code ec;
        fs::create_directories(dir, ec);
        m_shotTemp = dir + "/." + m_shotName + ".part";
        m_shotFile.open(m_shotTemp, std::ios::binary | std::ios::trunc);
        if (!m_shotFile) {
            RC_LOGE("Screenshot: couldn't write %s", m_shotTemp.c_str());
            SendControl({{"type", "screenshot.saved"}, {"ok", false}});
            ResetShot();
            return;
        }
        m_shotActive = true;
        RC_LOGI("Screenshot: receiving %s (%u bytes)", m_shotName.c_str(), unsigned(m.value("size", 0)));
    } else if (type == "screenshot.data") {
        if (!m_shotActive) return;
        const std::string hex = m.value("data", "");
        const size_t bytes = hex.size() / 2;
        if (m_shotWritten + bytes > m_shotCap) {
            RC_LOGW("Screenshot: more data than %s declared, dropping it", m_shotName.c_str());
            m_shotFile.close();
            std::error_code ec;
            std::filesystem::remove(m_shotTemp, ec);
            SendControl({{"type", "screenshot.saved"}, {"ok", false}});
            ResetShot();
            return;
        }
        std::vector<uint8_t> chunk(bytes);
        rc::HexDecode(hex, chunk.data(), chunk.size());
        m_shotFile.write(reinterpret_cast<const char*>(chunk.data()), std::streamsize(chunk.size()));
        m_shotWritten += bytes;
    } else if (type == "screenshot.end") {
        if (!m_shotActive) return;
        m_shotActive = false;
        namespace fs = std::filesystem;
        m_shotFile.close();
        std::error_code ec;
        if (m_shotWritten == 0 || !m_shotFile) {
            fs::remove(m_shotTemp, ec);
            SendControl({{"type", "screenshot.saved"}, {"ok", false}});
            ResetShot();
            return;
        }
        std::string stem = m_shotName, ext = ".jpg";
        if (const size_t dot = stem.rfind('.'); dot != std::string::npos) {
            ext = stem.substr(dot);
            stem = stem.substr(0, dot);
        }
        const std::string dir = fs::path(m_shotTemp).parent_path().string();
        std::string path = dir + "/" + stem + ext;
        for (int n = 1; fs::exists(path, ec); n++) path = dir + "/" + stem + " (" + std::to_string(n) + ")" + ext;
        fs::rename(m_shotTemp, path, ec);
        if (ec) {
            RC_LOGE("Screenshot: couldn't finish %s: %s", path.c_str(), ec.message().c_str());
            fs::remove(m_shotTemp, ec);
            SendControl({{"type", "screenshot.saved"}, {"ok", false}});
            ResetShot();
            return;
        }
        RC_LOGI("Screenshot: saved %s (%llu bytes)", path.c_str(), (unsigned long long)m_shotWritten);
        App::Get().AddScreenshot(path);
        SendControl({{"type", "screenshot.saved"}, {"ok", true}, {"name", fs::path(path).filename().string()},
                     {"size", m_shotWritten}});
        ResetShot();
    } else if (type == "screenshot.folder") {
        SettingsStore::Get().Update([&](Settings& st) { st.screenshotDir = m.value("path", ""); });
        RC_LOGI("Screenshot folder: %s", m.value("path", "").c_str());
    } else if (type == rc::msg::kStats) {
        std::lock_guard lock(m_mutex);
        m_clientStats = m.value("stats", json::object());
        return;
    } else if (type == "_clipboard") {
        const uint64_t seq = clipboard::SequenceNumber();
        if (!m_clipboard.initialized || seq != m_clipboard.lastSeq) {
            std::string cur;
            const bool hasText = clipboard::ReadText(cur);
            std::string outText;
            if (m_clipboard.OnLocalPoll(seq, hasText, cur, outText))
                SendControl({{"type", rc::msg::kClipboard}, {"text", outText}});
        }
        return;
    } else if (type == rc::msg::kClipboard) {
        if (!m_inputAllowed) return;
        const std::string text = m.value("text", "");
        if (m_clipboard.OnRemoteText(text) && clipboard::WriteText(text))
            m_clipboard.RecordLocalSeq(clipboard::SequenceNumber());
        return;
    }
}

void ClientSession::ResetShot() {
    if (m_shotFile.is_open()) m_shotFile.close();
    if (!m_shotTemp.empty()) {
        std::error_code ec;
        std::filesystem::remove(m_shotTemp, ec);
    }
    m_shotActive = false;
    m_shotTemp.clear();
    m_shotWritten = 0;
    m_shotCap = 0;
}

void ClientSession::ApplyClientInfo(const json& m) {
    std::lock_guard lock(m_mutex);
    if (m.contains("controllerProfiles")) {
        const auto& profiles = m["controllerProfiles"];
        if (profiles.is_array() && profiles.size() == 2 && profiles[0].is_string() && profiles[1].is_string()) {
            const auto left = profiles[0].get<std::string>(), right = profiles[1].get<std::string>();
            if (rc::IsControllerProfilePath(left) && rc::IsControllerProfilePath(right)) {
                m_caps.controllerProfiles[0] = left;
                m_caps.controllerProfiles[1] = right;
            }
        }
    }
    if (m.contains("display")) {
        const auto& d = m["display"];
        m_caps.recommendedEyeWidth = d.value("eyeWidth", m_caps.recommendedEyeWidth);
        m_caps.recommendedEyeHeight = d.value("eyeHeight", m_caps.recommendedEyeHeight);
        m_caps.ipd = d.value("ipd", m_caps.ipd);
        if (d.contains("refreshRates")) m_caps.refreshRates = d["refreshRates"].get<std::vector<float>>();
        if (d.contains("fov") && d["fov"].size() == 2)
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < 4; k++) m_caps.fovTan[e][k] = d["fov"][e][k].get<float>();
    }
    if (m.contains("decoders")) {
        const auto& d = m["decoders"];
        m_caps.h264 = d.value("h264", true);
        m_caps.hevc = d.value("hevc", true);
        m_caps.hevc10 = d.value("hevc10", false);
        m_caps.av1 = d.value("av1", false);
        m_caps.av110 = d.value("av110", false);
        m_caps.maxDecodeWidth = d.value("maxWidth", 4096u);
        m_caps.maxDecodeHeight = d.value("maxHeight", 4096u);
    }
    if (m.contains("settings")) {
        const auto& s = m["settings"];
        m_settings.codec = s.value("codec", m_settings.codec);
        m_settings.tenBit = s.value("tenBit", m_settings.tenBit);
        m_settings.vrQuality = s.value("vrQuality", m_settings.vrQuality);
        m_settings.vrScale = s.value("vrScale", m_settings.vrScale);
        m_settings.matchSteamVr = s.value("matchSteamVr", m_settings.matchSteamVr);
        m_settings.gazeFoveation = s.value("gazeFoveation", m_settings.gazeFoveation);
        m_settings.eyesTracked = s.value("eyesTracked", m_settings.eyesTracked);  // headsets before 1.2.1 only foveate tracked
        m_settings.frameGeneration = s.value("frameGeneration", m_settings.frameGeneration);
        m_settings.refreshRate = s.value("refreshRate", m_settings.refreshRate);
        m_settings.vrBitrateMbps = s.value("vrBitrateMbps", m_settings.vrBitrateMbps);
        m_settings.desktopBitrateMbps = s.value("desktopBitrateMbps", m_settings.desktopBitrateMbps);
        m_settings.desktopFps = s.value("desktopFps", m_settings.desktopFps);
        m_settings.adaptiveBitrate = s.value("adaptiveBitrate", m_settings.adaptiveBitrate);
        m_settings.streamAudio = s.value("streamAudio", m_settings.streamAudio);
        m_settings.micPassthrough = s.value("micPassthrough", m_settings.micPassthrough);
        m_settings.micNoiseSuppression = s.value("micNoiseSuppression", m_settings.micNoiseSuppression);
    }
}

rc::VideoCodec ClientSession::ChooseCodec(bool forVr) const {
    const EncoderCaps& enc = App::Get().Caps();
    const ClientCaps& dec = m_caps;
    const bool tenBit = m_settings.tenBit;
    auto ok = [&](rc::VideoCodec c) {
        switch (c) {
            case rc::VideoCodec::H264: return enc.h264 && dec.h264 && !tenBit;
            case rc::VideoCodec::HEVC: return enc.hevc && dec.hevc && (!tenBit || (enc.hevc10 && dec.hevc10));
            case rc::VideoCodec::AV1: return enc.av1 && dec.av1 && (!tenBit || (enc.av110 && dec.av110));
        }
        return false;
    };
    std::string pref = m_settings.codec;
    if (pref == "auto") pref = SettingsStore::Get().Snapshot().codec;
    if (pref == "av1" && ok(rc::VideoCodec::AV1)) return rc::VideoCodec::AV1;
    if (pref == "h264" && (enc.h264 && dec.h264)) return rc::VideoCodec::H264;
    if (pref == "hevc" && ok(rc::VideoCodec::HEVC)) return rc::VideoCodec::HEVC;
    // Auto: HEVC is the best latency/quality trade-off on Quest; AV1 when HEVC is missing.
    if (ok(rc::VideoCodec::HEVC)) return rc::VideoCodec::HEVC;
    if (ok(rc::VideoCodec::AV1)) return rc::VideoCodec::AV1;
    (void)forVr;
    return rc::VideoCodec::H264;
}

// ---------------------------------------------------------------------------

void ClientSession::MeasurePoseWait(int64_t receivedNs) {
    int64_t wait = 0, period = 0;
    if (!App::Get().Bridge().PoseWaitNs(receivedNs, wait, period)) {
        m_poseWaits.clear();
        return;
    }
    if (period != m_poseWaitPeriodNs) m_poseWaits.clear();
    m_poseWaitPeriodNs = period;
    m_poseWaits.push_back(wait);
    if (receivedNs - m_poseWaitSentNs < 1'000'000'000LL) return;
    m_poseWaitSentNs = receivedNs;
    if (m_poseWaits.size() < 30) {
        m_poseWaits.clear();
        return;
    }
    // Averaged as angles on the period's circle: a pose that just missed a pickup waits almost
    // a whole period, and is the same story as one that just made it.
    const double p = double(period), k = 6.283185307 / p;
    double sinSum = 0, cosSum = 0;
    for (int64_t w : m_poseWaits) {
        sinSum += std::sin(double(w) * k);
        cosSum += std::cos(double(w) * k);
    }
    double mean = std::atan2(sinSum, cosSum) / k;
    if (mean < 0) mean += p;
    // Each one against that, within half a period either way; the 2%, 10%, and 50% percentiles.
    std::vector<double> waited;
    waited.reserve(m_poseWaits.size());
    for (int64_t w : m_poseWaits) waited.push_back(mean + std::fmod(double(w) - mean + 1.5 * p, p) - p / 2);
    m_poseWaits.clear();
    std::sort(waited.begin(), waited.end());
    const size_t n = waited.size();
    const double low02 = waited[n / 50];
    const double low10 = waited[n / 10];
    const double median = waited[n / 2];
    SendControl({{"type", rc::msg::kVrPoseWait},
                 {"waitNs", int64_t(mean)},
                 {"lowNs", int64_t(low02)},
                 {"low10Ns", int64_t(low10)},
                 {"medianNs", int64_t(median)},
                 {"periodNs", period}});
}

void ClientSession::SendServerInfo() {
    const Settings s = SettingsStore::Get().Snapshot();
    std::string vrState;
    {
        std::lock_guard lock(m_mutex);  // the VR threads write it under this lock
        vrState = m_vrState;
    }
    const EncoderCaps& caps = App::Get().Caps();
    const auto route = audio::ResolveRoute(s.audioDevices);
    const auto svr = steamvr::SteamVrPath();
    SendControl({
        {"type", rc::msg::kServerInfo},
        {"pcName", s.pcName},
        {"serverId", s.serverId},
        {"version", App::Get().Version()},
        {"os", WindowsVersion()},
        {"gpu", App::Get().Gpu().name},
        {"vrBitrateMbps", s.vrBitrateMbps},
        {"vrPhaseSlip", true},  // "slipNs" in vr.phase is understood
        {"vrPoseDual", true},   // safety + JIT poses with kTrackPoseBackup supported
        {"vrBackdrop", true},   // "background" in vr.stop is understood
        {"encoder",
         {{"backend", caps.backend}, {"h264", caps.h264}, {"hevc", caps.hevc}, {"av1", caps.av1},
          {"hevc10", caps.hevc10}, {"av110", caps.av110}}},
        {"steamvr",
         {{"installed", svr.has_value()}, {"running", steamvr::IsRunning()},
          {"driverRegistered", steamvr::IsDriverRegistered()}}},
        {"openxr", {{"rincastActive", openxr::IsRinCastActive()}}},
        {"audioDriver", {{"speaker", route.speaker != nullptr}, {"microphone", route.micFeed != nullptr},
                         {"devices", route.micSet.empty() ? route.speakerSet : route.micSet}}},
        {"account", s.cloudUserName},
        {"remote", m_remote},
        {"vrState", vrState},
        {"clipboard", true},
    });
}

void ClientSession::SendMonitors() {
    auto monitors = EnumerateMonitors();
    json list = json::array();
    for (const auto& mon : monitors)
        list.push_back({{"id", mon.id},
                        {"name", mon.name},
                        {"index", mon.index},
                        {"width", mon.width},
                        {"height", mon.height},
                        {"primary", mon.primary},
                        {"refreshHz", mon.refreshHz},
                        {"rotation", mon.rotation},
                        {"hdr", mon.hdrEnabled}});
    // What the running desktop streams were set up for, against the monitors now: one unplugged,
    // plugged in, turned, at a new resolution or switched to or from HDR starts them over.
    std::vector<MonitorInfo> streamed;
    bool all = false;
    {
        std::lock_guard lock(m_mutex);
        m_monitors = monitors;
        for (auto& [id, d] : m_desktop) streamed.push_back(d->Monitor());
        all = m_desktopAll;
    }
    SendControl({{"type", rc::msg::kMonitors}, {"monitors", list}});
    const MonitorDiff diff = DiffMonitors(streamed, monitors, all);
    if (!diff.changed) return;
    RC_LOGI("Desktop: monitors changed under %zu stream(s); starting them again", streamed.size());
    RestartDesktop(diff.keep);
}

void ClientSession::RestartDesktop(const std::vector<std::string>& keep) {
    bool all;
    {
        std::lock_guard lock(m_mutex);
        all = m_desktopAll;
    }
    StopDesktop();
    if (all) StartDesktop(json::object());
    else if (!keep.empty()) StartDesktop(json{{"monitors", keep}});
    bool none;
    {
        std::lock_guard lock(m_mutex);
        none = m_desktop.empty();
    }
    // Nothing left to show (the only monitor streamed was unplugged): the headset closes its windows.
    if (none) SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "desktop"}, {"streams", json::array()}});
}

void ClientSession::OnMonitorsChanged() {
    if (m_closed) return;
    std::lock_guard lock(m_queueMutex);
    // Several streams (and Windows itself) say so at once: one look is enough.
    for (const auto& q : m_queue)
        if (q.value("type", "") == "_monitors") return;
    m_queue.push_back(json{{"type", "_monitors"}});
    m_queueCv.notify_one();
}

void ClientSession::OnPhysicalMouseActivity() {
    if (m_closed || !m_desktopActive.load(std::memory_order_relaxed)) return;
    if (m_mouseButtonsMask.load(std::memory_order_relaxed) != 0) return;
    const int64_t nowNs = rc::NowNs();
    m_physicalMouseUntilNs.store(nowNs + 120'000'000LL, std::memory_order_relaxed);
    int64_t prev = m_lastPhysicalMouseSentNs.load(std::memory_order_relaxed);
    if ((prev == 0 || nowNs - prev >= 200'000'000LL) &&
        m_lastPhysicalMouseSentNs.compare_exchange_strong(prev, nowNs, std::memory_order_relaxed)) {
        SendControl({{"type", rc::msg::kPhysicalMouse}});
    }
}

void ClientSession::OnSettingsChanged() {
    ApplyInputSetting(true);
    std::lock_guard lock(m_queueMutex);
    m_queue.push_back(json{{"type", rc::msg::kUpdateSettings}, {"settings", json::object()}});
    m_queue.push_back(json{{"type", "_audio"}});
    m_queueCv.notify_one();
}

void ClientSession::StartDesktop(const json& m) {
    StopDesktop();
    const Settings pc = SettingsStore::Get().Snapshot();
    std::vector<MonitorInfo> monitors = EnumerateMonitors();
    // "monitors": the ids to stream. Left out, all of them. An empty list streams none: the
    // headset hid every monitor (it sends desktop.stop for that, but an empty list must not
    // turn into "all").
    std::vector<std::string> wanted;
    const bool listed = m.contains("monitors") && m["monitors"].is_array();
    if (listed)
        for (const auto& id : m["monitors"])
            if (id.is_string()) wanted.push_back(id.get<std::string>());
    if (listed && wanted.empty()) {
        {
            std::lock_guard lock(m_mutex);
            m_monitors = monitors;
            m_desktopAll = false;
        }
        SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "desktop"}, {"streams", json::array()}});
        return;
    }

    ClientCaps caps;
    ClientStreamSettings st;
    rc::VideoCodec codec;
    {
        std::lock_guard lock(m_mutex);
        m_monitors = monitors;
        m_desktopAll = !listed;
        caps = m_caps;
        st = m_settings;
        codec = ChooseCodec(false);
    }
    std::vector<const MonitorInfo*> selected;
    for (const auto& mon : monitors)
        if (wanted.empty() || std::find(wanted.begin(), wanted.end(), mon.id) != wanted.end()) selected.push_back(&mon);
    // None of the ids asked for is here any more (monitors were replugged and renamed since the
    // headset's list): all of them, rather than a desktop that never starts.
    if (selected.empty() && !wanted.empty()) {
        RC_LOGI("Desktop: none of the %zu monitor(s) asked for is connected; streaming all", wanted.size());
        for (const auto& mon : monitors) selected.push_back(&mon);
    }
    if (selected.empty()) {
        // Nothing to stream: say so, so the headset doesn't keep windows for streams that stopped.
        SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "desktop"}, {"streams", json::array()}});
        return;
    }

    float fps = st.desktopFps > 0 ? float(st.desktopFps) : (pc.desktopFps > 0 ? float(pc.desktopFps) : st.refreshRate);
    fps = std::clamp(fps, 30.f, 120.f);
    const int totalMbps = st.desktopBitrateMbps > 0 ? st.desktopBitrateMbps : pc.desktopBitrateMbps;
    double totalPixels = 0;
    for (auto* mon : selected) totalPixels += double(mon->width) * mon->height;

    const uint32_t maxW = std::min<uint32_t>(caps.maxDecodeWidth, codec == rc::VideoCodec::H264 ? 4096 : 8192);
    const uint32_t maxH = std::min<uint32_t>(caps.maxDecodeHeight, codec == rc::VideoCodec::H264 ? 4096 : 8192);

    json streams = json::array();
    std::map<uint8_t, std::unique_ptr<DesktopStream>> created;
    for (auto* mon : selected) {
        double w = mon->width, h = mon->height;
        double scale = 1.0;
        if (pc.desktopMaxHeight > 0 && h > pc.desktopMaxHeight) scale = pc.desktopMaxHeight / h;
        scale = std::min({scale, maxW / w, maxH / h});
        DesktopStreamConfig cfg;
        cfg.codec = codec;
        cfg.tenBit = st.tenBit && codec != rc::VideoCodec::H264;
        cfg.width = Align(uint32_t(w * scale), 2);
        cfg.height = Align(uint32_t(h * scale), 2);
        cfg.fps = fps;
        cfg.bitrateKbps = uint32_t(totalMbps * 1000.0 * (double(mon->width) * mon->height / totalPixels));
        cfg.bitrateKbps = std::max<uint32_t>(cfg.bitrateKbps, 5000);
        // Internet paths lose packets and have no retransmissions: recover more of them locally.
        cfg.fecPercent = m_slowPath ? std::max(pc.fecPercent, 12) : pc.fecPercent;
        // Spread packets over the frame interval on Wi-Fi too: bursts are what access
        // points drop. The send runs on its own thread, so this no longer stalls the
        // capture-encode loop.
        cfg.pace = true;
        cfg.adaptiveQuant = pc.adaptiveQuantization;
        // Over the internet a fixed bitrate only fills queues or loses frames: always adapt.
        cfg.adaptive = m_slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate);
        // Over the internet the upload is often far below the LAN bitrate: start low and
        // let the bitrate control find what the path carries, instead of filling queues.
        if (m_slowPath) cfg.startBitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, std::max<uint32_t>(3000, 8000 / uint32_t(selected.size())));
        const uint8_t streamId = uint8_t(rc::kFirstMonitorStreamId + mon->index);
        if (streamId >= rc::kMaxStreams) continue;
        auto ds = std::make_unique<DesktopStream>(m_connection.get(), streamId, *mon, cfg);
        // The streams are stopped (joined) before the session goes, so `this` outlives the callback.
        ds->SetOnModeChanged([this] { OnMonitorsChanged(); });
        streams.push_back(ds->Describe());
        created[streamId] = std::move(ds);
    }
    SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "desktop"}, {"streams", streams}});
    if (!pc.desktopInput)
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "info"},
                     {"text", "This PC has the headset's mouse and keyboard turned off. You can still watch."}});
    for (auto& [id, ds] : created) ds->Start();
    std::lock_guard lock(m_mutex);
    m_desktop = std::move(created);
    m_desktopActive.store(!m_desktop.empty(), std::memory_order_relaxed);
}

void ClientSession::StopDesktop() {
    std::map<uint8_t, std::unique_ptr<DesktopStream>> old;
    {
        std::lock_guard lock(m_mutex);
        old.swap(m_desktop);
        m_desktopActive.store(false, std::memory_order_relaxed);
    }
    // Said, so the log shows whether a monitor's encoder was still running next to VR's.
    if (!old.empty()) RC_LOGI("Desktop: stopped %zu monitor stream(s)", old.size());
    old.clear();
}

void ClientSession::StartVr() {
    if (m_vr) {
        m_vr->SetPaused(false);
        if (m_vr->Running()) {
            // The running stream emits only state changes. Replay its current
            // state when returning from the desktop, even after a launch error.
            m_steamVrLaunchNs = 0;
            {
                std::lock_guard lock(m_mutex);
                m_vrState = "running";
                m_vrProducer = App::Get().Bridge().ActiveProducer() == rcvr::ProducerKind::SteamVR ? "steamvr" : "openxr";
                m_vrApp = App::Get().Bridge().ApplicationName();
            }
            SendControl({{"type", rc::msg::kVrState}, {"state", "running"},
                         {"producer", m_vrProducer}, {"app", m_vrApp}});
        }
        return;
    }
    const Settings pc = SettingsStore::Get().Snapshot();
    ClientCaps caps;
    ClientStreamSettings st;
    rc::VideoCodec codec;
    {
        std::lock_guard lock(m_mutex);
        caps = m_caps;
        st = m_settings;
        codec = ChooseCodec(true);
    }
    // Per-eye resolution from the headset's setting, limited by codec/decoder.
    // Internet uploads rarely carry the higher ones: their pixels would only add blur.
    const float picked = st.vrScale > 0 ? std::clamp(st.vrScale, 0.3f, float(kMaxVrScale)) : QualityScale(st.vrQuality);
    const float scale = m_slowPath ? std::min(picked, QualityScale("medium")) : picked;
    double eyeW = caps.recommendedEyeWidth * scale;
    double eyeH = caps.recommendedEyeHeight * scale;
    // Matching SteamVR's resolution: SteamVR is told the headset's own size, applies its
    // resolution setting to it, and the stream takes whatever it then renders at.
    auto& bridge = App::Get().Bridge();
    const bool match = st.matchSteamVr && !m_slowPath;
    uint32_t renderW = 0, renderH = 0, seenW = 0, seenH = 0;
    if (match) {
        renderW = Align(caps.recommendedEyeWidth, 32);
        renderH = Align(caps.recommendedEyeHeight, 32);
        if (bridge.SteamVrEyeSize(seenW, seenH)) {
            eyeW = seenW;
            eyeH = seenH;
        } else {
            eyeW = renderW;  // until SteamVR's first frame
            eyeH = renderH;
        }
        const double most = std::min(kMaxVrScale * caps.recommendedEyeWidth / eyeW, kMaxVrScale * caps.recommendedEyeHeight / eyeH);
        if (most < 1.0) {
            eyeW *= most;
            eyeH *= most;
        }
    }
    m_vrMatchedWidth = seenW;
    m_vrMatchedHeight = seenH;
    m_vrSeenWidth = m_vrSeenHeight = 0;
    const double maxTotalW = std::min<double>(caps.maxDecodeWidth, codec == rc::VideoCodec::H264 ? 4096 : 8192);
    const double maxH = std::min<double>(caps.maxDecodeHeight, codec == rc::VideoCodec::H264 ? 4096 : 8192);
    const double limit = std::min(maxTotalW / (eyeW * 2), maxH / eyeH);
    if (limit < 1.0) {
        eyeW *= limit;
        eyeH *= limit;
    }
    rcvr::DisplayConfig dc{};
    dc.eyeWidth = Align(uint32_t(eyeW), 32);
    dc.eyeHeight = Align(uint32_t(eyeH), 32);
    if (dc.eyeWidth * 2 > maxTotalW) dc.eyeWidth -= 32;
    if (dc.eyeHeight > maxH) dc.eyeHeight -= 32;
    float rate = st.refreshRate;
    if (!caps.refreshRates.empty()) {
        // Match the closest supported rate (tolerant of float jitter like 207.0 vs 207.00003).
        float best = caps.refreshRates[0];
        for (float r : caps.refreshRates)
            if (std::fabs(r - rate) < std::fabs(best - rate)) best = r;
        rate = best;
    }
    // The desktop path clamps this; a buggy or hostile client could send anything.
    rate = std::clamp(rate, 30.f, 240.f);
    dc.refreshRate = rate;
    dc.ipd = caps.ipd;
    std::memcpy(dc.fovTan, caps.fovTan, sizeof(dc.fovTan));
    std::snprintf(dc.headsetModel, sizeof(dc.headsetModel), "%s", m_hello.model.empty() ? "Quest" : m_hello.model.c_str());
    for (int hand = 0; hand < 2; ++hand)
        std::snprintf(dc.controllerProfiles[hand], sizeof(dc.controllerProfiles[hand]), "%s", caps.controllerProfiles[hand].c_str());
    std::snprintf(dc.headsetSerial, sizeof(dc.headsetSerial), "%s", m_hello.deviceId.c_str());
    dc.renderEyeWidth = renderW;
    dc.renderEyeHeight = renderH;
    RC_LOGI("VR stream: %ux%u per eye%s", dc.eyeWidth, dc.eyeHeight,
            !match ? "" : seenW ? (", SteamVR renders " + std::to_string(seenW) + "x" + std::to_string(seenH)).c_str()
                                : ", following SteamVR's resolution once it renders");

    const bool needsRestart = bridge.Configure(dc);
    bridge.SetHeadsetConnected(true);

    VrStreamConfig cfg;
    cfg.codec = codec;
    cfg.tenBit = st.tenBit && codec != rc::VideoCodec::H264;
    cfg.eyeWidth = dc.eyeWidth;
    cfg.eyeHeight = dc.eyeHeight;
    cfg.fps = rate;
    cfg.bitrateKbps = uint32_t((st.vrBitrateMbps > 0 ? st.vrBitrateMbps : pc.vrBitrateMbps) * 1000);
    if (m_slowPath) cfg.bitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, 60000);
    cfg.fecPercent = m_slowPath ? std::max(pc.fecPercent, 12) : pc.fecPercent;
    // Paced on every path, but differently (VideoSender): internet/VPN at 1.5x the bitrate over
    // most of a frame interval; LAN/Wi-Fi only micro-paced (~1 Gbit/s, a frame leaves in ~2 ms)
    // so it doesn't hit the access point as one line-rate burst nor wait ~8 ms to leave the PC.
    cfg.pace = true;
    cfg.adaptive = m_slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate);  // see above
    if (m_slowPath) cfg.startBitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, 12000);
    cfg.foveated = pc.foveatedEncoding;
    cfg.adaptiveQuant = pc.adaptiveQuantization;
    cfg.twoPass = pc.twoPassEncoding;
    cfg.motionField = st.frameGeneration;
    if (st.gazeFoveation) {
        cfg.foveaSize = st.eyesTracked ? Foveator::kFoveaSize : Foveator::kFixedFoveaSize;
        cfg.foveatedEyeWidth = Foveator::EncodedSize(cfg.eyeWidth, cfg.foveaSize);
        cfg.foveatedEyeHeight = Foveator::EncodedSize(cfg.eyeHeight, cfg.foveaSize);
        RC_LOGI("VR stream: foveated %s, encoding %ux%u per eye", st.eyesTracked ? "where the eyes look" : "at the lens centre",
                cfg.foveatedEyeWidth, cfg.foveatedEyeHeight);
    }
    RC_LOGI("VR stream: %s bitrate, up to %u kbps%s", cfg.adaptive ? "adaptive" : "fixed", cfg.bitrateKbps,
            cfg.startBitrateKbps ? (", starting at " + std::to_string(cfg.startBitrateKbps) + " kbps").c_str() : "");

    std::weak_ptr<ClientSession> weak = shared_from_this();
    auto vr = std::make_unique<VrStream>(m_connection.get(), &bridge, cfg,
                                         [weak](const std::string& state, const std::string& producer,
                                                const std::string& app) {
                                             if (auto self = weak.lock()) self->NotifyVrState(state, producer, app);
                                         });
    json vrStream = {{"streamId", rc::kVrStreamId},
                     {"eyeWidth", cfg.eyeWidth},
                     {"eyeHeight", cfg.eyeHeight},
                     {"fps", cfg.fps},
                     {"codec", int(cfg.codec)},
                     {"tenBit", cfg.tenBit}};
    // See rc::VrFoveationMetadata.
    if (cfg.foveatedEyeWidth)
        vrStream["foveation"] = {{"eyeWidth", cfg.foveatedEyeWidth}, {"eyeHeight", cfg.foveatedEyeHeight}, {"size", cfg.foveaSize}};
    SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "vr"}, {"streams", json::array({vrStream})}});
    vr->Start();
    {
        std::lock_guard lock(m_mutex);
        m_vr = std::move(vr);
    }
    if (needsRestart) {
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "warning"},
                     {"action", "vr.restartSteamVR"},
                     {"text", "Restart SteamVR to use the new resolution."}});
    }
}

// Matching SteamVR's resolution: once SteamVR renders at another size (its resolution setting
// changed, or a game has its own) and stays there, the stream restarts at it.
//
// A restart is expensive: the encoder, the shared textures (SteamVR waits for the driver to
// reopen them, and the game with it) and the headset's decoder all start over, and the
// picture stops until the next keyframe arrives. A game that changes its size as it goes
// (dynamic resolution, or several sizes while it loads) used to restart the stream every
// couple of seconds: an endless freeze, with the game's audio breaking up on the PC. So a
// size has to differ by more than a few percent and hold for 3 s, and the stream follows
// at most every 20 s; in between it keeps scaling what SteamVR renders.
void ClientSession::FollowSteamVrResolution() {
    bool match;
    {
        std::lock_guard lock(m_mutex);
        match = m_settings.matchSteamVr && !m_slowPath && m_vr && !m_vr->Paused();
    }
    if (!match) {
        m_vrSeenWidth = m_vrSeenHeight = 0;
        m_vrSeenTicks = 0;
        return;
    }
    uint32_t w = 0, h = 0;
    if (!App::Get().Bridge().SteamVrEyeSize(w, h)) return;
    const auto similar = [](uint32_t a, uint32_t b) {
        const uint32_t d = a > b ? a - b : b - a;
        return d <= std::max<uint32_t>(16, std::max(a, b) / 20);
    };
    if (similar(w, m_vrMatchedWidth) && similar(h, m_vrMatchedHeight)) {
        m_vrSeenWidth = m_vrSeenHeight = 0;
        m_vrSeenTicks = 0;
        return;
    }
    if (!similar(w, m_vrSeenWidth) || !similar(h, m_vrSeenHeight)) {
        m_vrSeenWidth = w;
        m_vrSeenHeight = h;
        m_vrSeenTicks = 0;
        return;
    }
    constexpr int kHoldTicks = 3;                          // ticks are 1 s apart
    constexpr int64_t kMinFollowNs = 20'000'000'000LL;  // between restarts
    if (++m_vrSeenTicks < kHoldTicks) return;
    const int64_t now = rc::NowNs();
    if (m_vrFollowedNs && now - m_vrFollowedNs < kMinFollowNs) return;
    m_vrFollowedNs = now;
    RC_LOGI("SteamVR now renders %ux%u per eye; restarting the VR stream at that size", w, h);
    RestartVr();
}

// A new VR stream with the current settings. One the headset had paused or placed into
// desktop background mode keeps that mode after the restart.
void ClientSession::RestartVr() {
    bool inBackground = false;
    bool paused = false;
    VrBackgroundConfig bg{};
    {
        std::lock_guard lock(m_mutex);
        if (m_vr) {
            inBackground = m_vr->InBackground();
            paused = m_vr->Paused();
            if (inBackground) bg = m_vr->BackgroundConfig();
        }
    }
    StopVr();
    StartVr();
    std::lock_guard lock(m_mutex);
    if (m_vr) {
        if (inBackground) m_vr->SetBackground(bg);
        else if (paused) m_vr->SetPaused(true);
    }
}

void ClientSession::StopVr() {
    std::unique_ptr<VrStream> old;
    {
        std::lock_guard lock(m_mutex);
        old.swap(m_vr);
    }
    old.reset();
}

void ClientSession::LaunchSteamVr() {
    if (!steamvr::SteamVrPath()) {
        NotifyVrState("error", "steamvr", "", "SteamVR is not installed on this PC.");
        return;
    }
    if (SettingsStore::Get().Snapshot().autoRegisterSteamVrDriver) steamvr::RegisterDriver();
    StartVr();
    // Already streaming, for example when coming back from the desktop: the stream reports
    // only changes, so nothing would ever take the state back from "launching".
    if (m_vr && m_vr->Running()) {
        m_vr->RequestKeyframe();
        return;
    }
    m_steamVrLaunchNs = rc::NowNs();
    NotifyVrState("launching", "steamvr", "");
    {
        std::lock_guard lock(m_mutex);
        if (m_vr) m_vr->RequestKeyframe();
    }
    if (!steamvr::IsRunning()) {
        steamvr::Launch();
    } else if (App::Get().Bridge().ActiveProducer() != rcvr::ProducerKind::SteamVR) {
        m_steamVrLaunchNs = 0;
        NotifyVrState("error", "steamvr", "",
                      "SteamVR is not sending frames to RinCast. If it is using PICO Connect or another headset "
                      "driver, use Restart SteamVR in RinCast to switch to RinCast.");
    }
}

void ClientSession::NotifyVrState(const std::string& state, const std::string& producer, const std::string& app,
                                  const std::string& error) {
    // While SteamVR is starting, "waiting" means "still launching" to the headset.
    std::string effective = state;
    if (state == "running") m_steamVrLaunchNs = 0;
    if (state == "waiting" && m_steamVrLaunchNs) effective = "launching";
    {
        std::lock_guard lock(m_mutex);
        if (m_vrState == effective && m_vrProducer == producer && m_vrApp == app && error.empty()) return;
        m_vrState = effective;
        m_vrProducer = producer;
        m_vrApp = app;
    }
    json msg{{"type", rc::msg::kVrState}, {"state", effective}, {"producer", producer}, {"app", app}};
    if (!error.empty()) msg["error"] = error;
    SendControl(msg);
    App::Get().OnVrStateChanged(effective, producer, app);
}

void ClientSession::UpdateAudio() {
    const Settings pc = SettingsStore::Get().Snapshot();
    ClientStreamSettings st = StreamSettings();
    const auto route = audio::ResolveRoute(pc.audioDevices);
    const bool streamAudio = pc.streamAudio && st.streamAudio;
    const bool mic = pc.micPassthrough && st.micPassthrough && route.micFeed;
    const bool micNs = pc.micNoiseSuppression && st.micNoiseSuppression;
    // "Also play on this PC" keeps the user's speakers: capture the default device instead.
    const wchar_t* speaker = pc.playOnPcToo ? nullptr : route.speaker;
    const int bitrate = m_slowPath ? 96000 : 192000;

    // Every settings change in the PC's UI comes here: restart the devices only when what
    // they play or record changed.
    auto name = [](bool on, const wchar_t* n) { return std::wstring(on ? L"1:" : L"0:") + (on && n ? n : L"") + L"|"; };
    std::wstring config = name(streamAudio, speaker) + name(mic, route.micFeed) + name(mic, route.mic) +
                          name(pc.switchDefaultAudio, nullptr) + std::to_wstring(bitrate);
    if (config == m_audioConfig) {
        std::lock_guard lock(m_mutex);
        if (m_mic) m_mic->SetNoiseSuppression(micNs);
        return;
    }
    m_audioConfig = std::move(config);

    std::unique_ptr<AudioStreamer> oldAudio;
    std::unique_ptr<MicPlayer> oldMic;
    {
        std::lock_guard lock(m_mutex);
        oldAudio.swap(m_audio);
        oldMic.swap(m_mic);
    }
    oldAudio.reset();
    oldMic.reset();
    audio::RestoreDefaults();

    RC_LOGI("Audio (%s): speaker %s, microphone %s%s", pc.audioDevices.c_str(),
            speaker ? Narrow(speaker).c_str() : "default device",
            mic ? Narrow(route.mic).c_str() : "off", mic && micNs ? " (noise suppression)" : "");
    if (pc.switchDefaultAudio) audio::SwitchDefaults(route, streamAudio && speaker, mic);

    std::unique_ptr<AudioStreamer> a;
    std::unique_ptr<MicPlayer> mp;
    if (streamAudio) {
        a = std::make_unique<AudioStreamer>();
        a->Start(m_connection.get(), speaker, bitrate);
    }
    if (mic) {
        mp = std::make_unique<MicPlayer>();
        mp->SetNoiseSuppression(micNs);
        mp->Start(route.micFeed, route.mic);
    }
    std::lock_guard lock(m_mutex);
    m_audio = std::move(a);
    m_mic = std::move(mp);
}

json ClientSession::StatusJson() {
    json j{{"deviceId", m_hello.deviceId},
           {"deviceName", m_hello.deviceName},
           {"model", m_hello.model},
           {"address", m_connection->Remote().IpString()},
           {"remote", m_remote},
           {"vpn", m_vpn},
           // A Quest on a USB cable reaches the PC by IPv6 link-local only.
           {"usb", m_connection->Remote().IsLinkLocalV6()},
           {"connectedSeconds", (rc::NowNs() - m_connectedAtNs) / 1'000'000'000LL},
           {"rttMs", m_connection->Stats().rttMs}};
    std::lock_guard lock(m_mutex);
    // What the headset chose itself, which goes before this PC's settings.
    j["headsetBitrateMbps"] = m_settings.vrBitrateMbps;
    j["headsetCodec"] = m_settings.codec;
    j["vrState"] = m_vrState;
    j["vrProducer"] = m_vrProducer;
    j["vrApp"] = m_vrApp;
    if (m_vr) {
        auto s = m_vr->Stats();
        const auto& c = m_vr->Config();
        j["vr"] = {{"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps}, {"bitrateKbps", s.bitrateKbps},
                   {"codec", CodecName(c.codec)}, {"eyeWidth", c.eyeWidth}, {"eyeHeight", c.eyeHeight},
                   {"refreshRate", c.fps}, {"latencyMs", s.clientLatencyMs}, {"decodeMs", s.clientDecodeMs}};
    }
    json desk = json::array();
    for (auto& [id, d] : m_desktop) {
        auto s = d->Stats();
        desk.push_back({{"name", d->Monitor().name}, {"fps", s.fps}, {"mbps", s.mbps}});
    }
    j["desktop"] = desk;
    j["client"] = m_clientStats;
    return j;
}

}  // namespace rcs
