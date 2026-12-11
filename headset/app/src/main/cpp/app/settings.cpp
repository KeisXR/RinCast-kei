#include "settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "multi_host.h"
#include "rc/platform.h"

namespace rv {

using json = nlohmann::json;

namespace {

json LayoutsToJson(const MonitorLayouts& layouts) {
    json pcs = json::object();
    for (const auto& [pc, monitors] : layouts) {
        json list = json::object();
        for (const auto& [id, m] : monitors) {
            json e = {{"visible", m.visible}, {"hasLayout", m.hasLayout}};
            if (m.hasLayout) {
                e["widthM"] = m.widthM;
                e["curveRadius"] = m.curveRadius;
                e["position"] = {m.position[0], m.position[1], m.position[2]};
                e["orientation"] = {m.orientation[0], m.orientation[1], m.orientation[2], m.orientation[3]};
                if (m.snapGroup > 0) e["snapGroup"] = m.snapGroup;
            }
            list[id] = e;
        }
        if (!list.empty()) pcs[pc] = list;
    }
    return pcs;
}

// Anything unreadable is left out, or falls back to "shown, placed by default".
MonitorLayouts LayoutsFromJson(const json& j) {
    MonitorLayouts out;
    if (!j.is_object()) return out;
    for (const auto& [pc, list] : j.items()) {
        if (pc.empty() || !list.is_object()) continue;
        for (const auto& [id, e] : list.items()) {
            if (id.empty() || !e.is_object()) continue;
            MonitorLayout m;
            const auto boolean = [&](const char* k, bool fallback) {
                return e.contains(k) && e[k].is_boolean() ? e[k].get<bool>() : fallback;
            };
            const auto number = [&](const json& v, float& f) {
                if (!v.is_number()) return false;
                f = v.get<float>();
                return std::isfinite(f);
            };
            m.visible = boolean("visible", true);
            m.hasLayout = boolean("hasLayout", false);
            if (m.hasLayout) {
                bool ok = e.contains("widthM") && number(e["widthM"], m.widthM) && m.widthM > 0.05f &&
                          e.contains("curveRadius") && number(e["curveRadius"], m.curveRadius) && m.curveRadius >= 0;
                const json p = e.value("position", json()), q = e.value("orientation", json());
                ok = ok && p.is_array() && p.size() == 3 && q.is_array() && q.size() == 4;
                for (int i = 0; ok && i < 3; i++) ok = number(p[i], m.position[i]);
                for (int i = 0; ok && i < 4; i++) ok = number(q[i], m.orientation[i]);
                const float n = ok ? std::sqrt(m.orientation[0] * m.orientation[0] + m.orientation[1] * m.orientation[1] +
                                               m.orientation[2] * m.orientation[2] + m.orientation[3] * m.orientation[3])
                                   : 0.f;
                if (ok && n > 1e-4f) {
                    for (float& c : m.orientation) c /= n;
                    if (e.contains("snapGroup") && e["snapGroup"].is_number_integer()) {
                        const int sg = e["snapGroup"].get<int>();
                        if (sg > 0) m.snapGroup = sg;
                    }
                } else {
                    m = MonitorLayout{};
                    m.visible = boolean("visible", true);
                }
            }
            out[pc][id] = m;
        }
    }
    return out;
}

}  // namespace

json HeadsetSettings::ToJson() const {
    return {{"environment", environment},
            {"skyBrightness", skyBrightness},
            {"passthroughHands", passthroughHands},
            {"passthroughArms", passthroughArms},
            {"desktopVrBackground", desktopVrBackground},
            {"desktopVrBitrateMbps", desktopVrBitrateMbps},
            {"desktopVrBlur", desktopVrBlur},
            {"language", language},
            {"vrQuality", vrQuality},
            {"vrScale", vrScale},
            {"vrScaleOfPanel", vrScaleOfPanel},
            {"matchSteamVr", matchSteamVr},
            {"gazeFoveation", gazeFoveation},
            {"autoConnect", autoConnect},
            {"autoSendScreenshots", autoSendScreenshots},
            {"autoLaunchSteamVr", autoLaunchSteamVr},
            {"usbCable", usbCable},
            {"refreshRate", refreshRate},
            {"codec", codec},
            {"tenBit", tenBit},
            {"vrBitrateMbps", vrBitrateMbps},
            {"adaptiveBitrate", adaptiveBitrate},
            {"desktopFps", desktopFps},
            {"curvature", curvature},
            {"sharpLayers", sharpLayers},
            {"desktopInput", desktopInput},
            {"desktopLaserAutoSleep", desktopLaserAutoSleep},
            {"pinWindowsByDefault", pinWindowsByDefault},
            {"screenLinking", screenLinking},
            {"levelSnap", levelSnap},
            {"monitorLayouts", LayoutsToJson(monitorLayouts)},
            {"desktopBrightness", desktopBrightness},
            {"desktopContrast", desktopContrast},
            {"desktopSharpening", desktopSharpening},
            {"upscaling", upscaling},
            {"frameGeneration", frameGeneration},
            {"bodyTracking", bodyTracking},
            {"faceTracking", faceTracking},
            {"fixedPlaySpace", fixedPlaySpace},
            {"handsInGames", handsInGames},
            {"fingersWithControllers", fingersWithControllers},
            {"screenDistance", screenDistance},
            {"streamAudio", streamAudio},
            {"micPassthrough", micPassthrough},
            {"volume", volume},
            {"micVolume", micVolume},
            {"micNoiseSuppression", micNoiseSuppression},
            {"haptics", haptics},
            {"scrollSpeed", scrollSpeed},
            {"menuSwitchesMode", menuSwitchesMode},
            {"freezeHandsOnDesktop", freezeHandsOnDesktop},
            {"showStats", showStats},
            {"statsSticks", statsSticks},
            {"ignoreUntouchedStick", ignoreUntouchedStick},
            {"uiScale", uiScale},
            {"highContrast", highContrast},
            {"uiSounds", uiSounds},
            {"music", music},
            {"readAloud", readAloud},
            {"vrMenuHints", vrMenuHints},
            {"manualPc", manualPc},
            {"deviceSecret", deviceSecret},
            {"cloudServer", cloudServer},
            {"cloudRefreshToken", cloudRefreshToken},
            {"cloudUserName", cloudUserName},
            {"lastPc", lastPc},
            {"lastPcAddress", lastPcAddress},
            {"autoReconnectCompanions", autoReconnectCompanions},
            {"companionAudio", companionAudio},
            {"companionVolume", companionVolume},
            {"clipboardSync", clipboardSync},
            {"savedCompanions", [&] {
                 json arr = json::array();
                 for (const auto& c : savedCompanions) {
                     arr.push_back({{"serverId", c.serverId}, {"name", c.name},
                                    {"lastAddress", c.lastAddress}, {"os", c.os}});
                 }
                 return arr;
             }()},
            {"keyboard", keyboard.ToJson()}};
}

void HeadsetSettings::FromJson(const json& j) {
    auto get = [&](const char* k, auto& field) {
        if (j.contains(k)) {
            try {
                field = j[k].get<std::decay_t<decltype(field)>>();
            } catch (...) {
            }
        }
    };
    get("environment", environment);
    get("skyBrightness", skyBrightness);
    get("passthroughHands", passthroughHands);
    get("passthroughArms", passthroughArms);
    get("desktopVrBackground", desktopVrBackground);
    get("desktopVrBitrateMbps", desktopVrBitrateMbps);
    desktopVrBitrateMbps = rc::ClampVrBackdropBitrateMbps(desktopVrBitrateMbps);
    get("desktopVrBlur", desktopVrBlur);
    desktopVrBlur = rc::ClampVrBackdropBlurScale(desktopVrBlur);
    get("language", language);
    get("vrQuality", vrQuality);
    // Settings from before the resolution slider: the preset's scale.
    if (!j.contains("vrScale")) {
        static const char* presets[] = {"low", "medium", "high", "ultra", "godlike"};
        static const float scales[] = {0.6f, 0.75f, 0.9f, 1.f, 1.2f};
        for (int i = 0; i < 5; i++)
            if (vrQuality == presets[i]) vrScale = scales[i];
    }
    get("vrScale", vrScale);
    // Saved before 1.2.0: of the runtime's recommended size; App::Init converts it.
    vrScaleOfPanel = j.value("vrScaleOfPanel", false);
    SetVrScale(vrScale);
    get("matchSteamVr", matchSteamVr);
    get("gazeFoveation", gazeFoveation);
    get("autoConnect", autoConnect);
    get("autoSendScreenshots", autoSendScreenshots);
    get("autoLaunchSteamVr", autoLaunchSteamVr);
    get("usbCable", usbCable);
    get("refreshRate", refreshRate);
    get("codec", codec);
    get("tenBit", tenBit);
    get("vrBitrateMbps", vrBitrateMbps);
    get("adaptiveBitrate", adaptiveBitrate);
    get("desktopFps", desktopFps);
    get("curvature", curvature);
    get("sharpLayers", sharpLayers);
    get("desktopInput", desktopInput);
    get("desktopLaserAutoSleep", desktopLaserAutoSleep);
    get("pinWindowsByDefault", pinWindowsByDefault);
    get("screenLinking", screenLinking);
    get("levelSnap", levelSnap);
    if (j.contains("monitorLayouts")) monitorLayouts = LayoutsFromJson(j["monitorLayouts"]);
    get("desktopBrightness", desktopBrightness);
    get("desktopContrast", desktopContrast);
    get("desktopSharpening", desktopSharpening);
    {
        const DesktopPostProcess post = DesktopPost();
        desktopBrightness = post.brightness;
        desktopContrast = post.contrast;
        desktopSharpening = post.sharpening;
    }
    get("upscaling", upscaling);
    get("frameGeneration", frameGeneration);
    get("bodyTracking", bodyTracking);
    get("faceTracking", faceTracking);
    get("fixedPlaySpace", fixedPlaySpace);
    get("handsInGames", handsInGames);
    get("fingersWithControllers", fingersWithControllers);
    get("screenDistance", screenDistance);
    get("streamAudio", streamAudio);
    get("micPassthrough", micPassthrough);
    get("volume", volume);
    get("micVolume", micVolume);
    micVolume = std::clamp(micVolume, 0.f, 2.f);
    get("micNoiseSuppression", micNoiseSuppression);
    get("haptics", haptics);
    get("scrollSpeed", scrollSpeed);
    get("menuSwitchesMode", menuSwitchesMode);
    get("freezeHandsOnDesktop", freezeHandsOnDesktop);
    get("showStats", showStats);
    get("statsSticks", statsSticks);
    get("ignoreUntouchedStick", ignoreUntouchedStick);
    get("uiScale", uiScale);
    get("highContrast", highContrast);
    get("uiSounds", uiSounds);
    get("music", music);
    get("readAloud", readAloud);
    get("vrMenuHints", vrMenuHints);
    get("manualPc", manualPc);
    get("deviceSecret", deviceSecret);
    get("cloudServer", cloudServer);
    get("cloudRefreshToken", cloudRefreshToken);
    get("cloudUserName", cloudUserName);
    get("lastPc", lastPc);
    get("lastPcAddress", lastPcAddress);
    get("autoReconnectCompanions", autoReconnectCompanions);
    get("companionAudio", companionAudio);
    get("companionVolume", companionVolume);
    if (!std::isfinite(companionVolume)) companionVolume = 1.0f;
    companionVolume = std::clamp(companionVolume, 0.f, 1.f);
    get("clipboardSync", clipboardSync);
    if (j.contains("savedCompanions") && j["savedCompanions"].is_array()) {
        savedCompanions.clear();
        for (const auto& item : j["savedCompanions"]) {
            if (!item.is_object()) continue;
            SavedCompanion c;
            c.serverId = item.value("serverId", "");
            c.name = item.value("name", "");
            c.lastAddress = item.value("lastAddress", "");
            c.os = item.value("os", "");
            if (c.serverId.empty()) continue;
            bool dup = false;
            for (const auto& existing : savedCompanions)
                if (existing.serverId == c.serverId) dup = true;
            if (dup) continue;
            savedCompanions.push_back(std::move(c));
            if (savedCompanions.size() >= size_t(kMaxCompanions)) break;
        }
    }
    if (j.contains("keyboard")) keyboard.FromJson(j["keyboard"]);
}

json HeadsetSettings::StreamSettingsJson() const {
    return {{"codec", codec},
            {"tenBit", tenBit},
            {"vrQuality", vrQuality},
            {"vrScale", vrScale},
            {"matchSteamVr", matchSteamVr},
            {"gazeFoveation", gazeFoveation},
            {"autoConnect", autoConnect},
            {"frameGeneration", frameGeneration},
            {"refreshRate", refreshRate},
            {"vrBitrateMbps", vrBitrateMbps},
            {"adaptiveBitrate", adaptiveBitrate},
            {"desktopFps", desktopFps},
            {"streamAudio", streamAudio},
            {"micPassthrough", micPassthrough},
            {"micNoiseSuppression", micNoiseSuppression}};
}

HeadsetSettings HeadsetSettings::Load(const std::string& path) {
    HeadsetSettings s;
    std::ifstream f(path);
    if (!f) return s;
    std::stringstream ss;
    ss << f.rdbuf();
    try {
        s.FromJson(json::parse(ss.str()));
    } catch (...) {
        RC_LOGW("settings.json unreadable, using defaults");
    }
    return s;
}

void HeadsetSettings::Save(const std::string& path) const {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << ToJson().dump(2);
    }
    std::rename(tmp.c_str(), path.c_str());
}

}  // namespace rv
