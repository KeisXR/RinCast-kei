// Persistent headset settings (<files dir>/settings.json).
#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "gfx/desktop_post.h"
#include "keyboard/kb_config.h"
#include "nlohmann/json.hpp"
#include "rc/vr_backdrop.h"

namespace rv {

// One PC monitor as the user left it: shown or hidden, and where it was, relative to the dock
// (dockPose.Inverse() * monitorPose), so the arrangement comes back around the dock wherever
// the dock is placed next time (see monitor_layout.h).
struct MonitorLayout {
    bool visible = true;
    bool hasLayout = false;   // position, orientation, widthM and curveRadius are set
    float widthM = 0;
    float curveRadius = 0;
    float position[3] = {0, 0, 0};
    float orientation[4] = {0, 0, 0, 1};  // x, y, z, w
    int snapGroup = 0;        // >0: magnetically linked cluster id
};
// Per PC (its server id), per monitor id.
using MonitorLayouts = std::map<std::string, std::map<std::string, MonitorLayout>>;

// Companion hosts (such as a Mac) remembered for quick reconnection alongside the primary PC.
struct SavedCompanion {
    std::string serverId;
    std::string name;
    std::string lastAddress;
    std::string os;
};

// Of the panel's pixels per eye (Headset::FullResolution). 150% reaches Virtual Desktop's highest.
inline constexpr float kMinVrScale = 0.4f, kMaxVrScale = 1.5f;

struct HeadsetSettings {
    // Environment
    std::string environment = "space-violet";
    float skyBrightness = 1.0f;
    bool passthroughHands = false;      // camera imagery over the tracked hand silhouettes
    bool passthroughArms = false;       // extend the mask using body tracking (approximate outline)
    bool desktopVrBackground = false;   // show running VR stream at low bitrate behind desktop mode
    int desktopVrBitrateMbps = rc::kVrBackdropDefaultBitrateMbps;  // 4..30 Mbps
    float desktopVrBlur = rc::kVrBackdropDefaultBlurScale;         // 0 (off) .. 1.5 (1 = auto from bitrate)

    // Interface
    std::string language = "auto";      // auto | en | zh-CN | de | es | fr | ja

    // Streaming (sent to the PC)
    float vrScale = 0.75f;              // pixels per eye against the panel's, kMinVrScale..kMaxVrScale
    bool vrScaleOfPanel = true;         // false: vrScale is still against the recommended size (before 1.2.0)
    bool matchSteamVr = false;          // stream at the resolution SteamVR renders at instead
    bool gazeFoveation = false;         // foveated encoding: full detail only where the eyes look
    std::string vrQuality = "high";     // the preset nearest vrScale, for PCs before 1.1.0
    float refreshRate = 90;
    std::string codec = "auto";         // auto | hevc | av1 | h264
    bool tenBit = false;
    int vrBitrateMbps = 0;              // 0 = PC default
    bool adaptiveBitrate = true;
    int desktopFps = 0;                 // 0 = match refresh rate
    bool upscaling = false;             // Snapdragon GSR on the VR picture
    bool frameGeneration = false;       // make a frame from motion when the next is late
    bool bodyTracking = false;          // send the body to SteamVR as trackers
    bool faceTracking = false;          // send the face (and eyes) to the PC, for VRCFaceTracking
    bool fixedPlaySpace = true;         // SteamVR's space on the stage, which recentering doesn't move
    bool handsInGames = false;          // play PC games with tracked hands
    bool fingersWithControllers = false;  // real fingers while holding controllers; not with bodyTracking

    // Desktop
    float curvature = 0.35f;            // 0 flat .. 1 strongly curved
    bool sharpLayers = true;            // monitors as compositor layers
    float screenDistance = 1.35f;
    bool desktopInput = true;           // send pointer and click events to PC monitors
    bool desktopLaserAutoSleep = true;  // a laser left still stops moving the PC cursor
    bool pinWindowsByDefault = false;    // newly opened desktop screens and panels follow the dock
    bool screenLinking = false;         // screens moved edge to edge snap together and move as one
    bool levelSnap = false;             // a held window settles level within 5 degrees of tilt
    MonitorLayouts monitorLayouts;      // which monitors are shown, and where, for each PC
    float desktopBrightness = 1.0f;     // the PC screens' picture: 0.3 .. 1.5 (DesktopPostProcess)
    float desktopContrast = 1.0f;       // 0.5 .. 1.5
    float desktopSharpening = 0.35f;    // 0 (off) .. 1, contrast-adaptive

    // Audio
    bool streamAudio = true;
    bool micPassthrough = true;
    float volume = 1.0f;
    float micVolume = 1.0f;             // 0 .. 2
    bool micNoiseSuppression = true;    // the PC cleans up the microphone before passing it on
    bool music = true;                  // while no PC is connected

    // Controls
    bool haptics = true;
    float scrollSpeed = 1.0f;
    bool menuSwitchesMode = true;       // left menu twice: straight between the game and the desktop
    bool freezeHandsOnDesktop = true;   // the game's hands stay where they were while on the desktop
    bool showStats = false;
    bool statsSticks = true;            // both thumbsticks held in: the performance overlay on or off
    bool ignoreUntouchedStick = false;  // zero thumbstick XY unless touched or clicked (drift suppression)
    float uiScale = 1.0f;               // window size: 1, 1.25 or 1.5
    bool highContrast = false;
    bool uiSounds = true;
    bool readAloud = false;             // speak what the pointer is on
    int vrMenuHints = 0;                // times the "how to open the menu" hint was shown
    kb::Config keyboard;                // the keyboard's own settings

    // Account
    std::string cloudServer = "https://rincast.com";
    std::string cloudRefreshToken;
    std::string cloudUserName;
    std::string lastPc;
    std::string lastPcAddress;          // where it answered, for networks that drop broadcasts
    bool autoConnect = false;           // connect to lastPc as soon as it's found
    bool autoSendScreenshots = true;    // headset screenshots land on the PC automatically
    bool autoLaunchSteamVr = false;     // start SteamVR on the PC on connecting
    bool usbCable = false;              // use a USB cable to the PC when one is plugged in
    std::string manualPc;               // for networks that block discovery
    std::string deviceSecret;           // identity seed (hex), made on first start
    std::vector<SavedCompanion> savedCompanions;
    bool autoReconnectCompanions = true;
    bool companionAudio = true;
    float companionVolume = 1.0f;
    bool clipboardSync = true;

    nlohmann::json ToJson() const;
    void FromJson(const nlohmann::json& j);
    nlohmann::json StreamSettingsJson() const;  // what the PC needs
    // The desktop picture adjustments, within their ranges.
    DesktopPostProcess DesktopPost() const {
        return DesktopPostProcess{desktopBrightness, desktopContrast, desktopSharpening}.Clamped();
    }
    void SetVrScale(float scale) {              // and vrQuality to match
        vrScale = std::clamp(std::round(scale * 20.f) / 20.f, kMinVrScale, kMaxVrScale);  // 5% steps
        static const char* presets[] = {"low", "medium", "high", "ultra", "godlike"};
        static const float scales[] = {0.6f, 0.75f, 0.9f, 1.f, 1.2f};
        int nearest = 0;
        for (int i = 1; i < 5; i++)
            if (std::fabs(scales[i] - vrScale) < std::fabs(scales[nearest] - vrScale)) nearest = i;
        vrQuality = presets[nearest];
    }

    static HeadsetSettings Load(const std::string& path);
    void Save(const std::string& path) const;
};

}  // namespace rv
