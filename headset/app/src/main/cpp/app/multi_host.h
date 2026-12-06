// Multi-host identifiers, OS detection, and stream slot mapping. Kept header-only and free of
// graphics/OpenXR headers so host unit tests can run it directly.
#pragma once

#include <cctype>
#include <cstdint>
#include <string>

#include "rc/protocol.h"

namespace rv {

enum class HostOs { Unknown, Windows, MacOS, Linux };

inline constexpr int kPrimaryHost = 0;
inline constexpr int kMaxCompanions = 3;
inline constexpr int kMaxHosts = 1 + kMaxCompanions;

inline HostOs DetectHostOs(const std::string& os) {
    if (os.empty()) return HostOs::Unknown;
    std::string low;
    low.reserve(os.size());
    for (char c : os) low += char(std::tolower(static_cast<unsigned char>(c)));
    if (low.find("mac") != std::string::npos || low.find("darwin") != std::string::npos) return HostOs::MacOS;
    if (low.find("win") != std::string::npos) return HostOs::Windows;
    if (low.find("linux") != std::string::npos || low.find("ubuntu") != std::string::npos ||
        low.find("debian") != std::string::npos || low.find("fedora") != std::string::npos ||
        low.find("arch") != std::string::npos || low.find("steamos") != std::string::npos)
        return HostOs::Linux;
    return HostOs::Unknown;
}

// Each host's wire streamIds are 0 (VR) and 1..15 (monitors). Mapping them into a single local
// uint16_t slot keeps VR at 0 and gives each host a disjoint range of monitor window/decoder IDs.
inline constexpr uint16_t MakeStreamSlot(int hostIndex, uint8_t streamId) {
    return uint16_t(hostIndex * rc::kMaxStreams + streamId);
}

inline constexpr int SlotHost(uint16_t slot) { return int(slot / rc::kMaxStreams); }

inline constexpr uint8_t SlotStreamId(uint16_t slot) { return uint8_t(slot % rc::kMaxStreams); }

inline std::string MonitorWindowId(uint16_t slot) { return "monitor-" + std::to_string(slot); }

inline bool ParseMonitorWindowId(const std::string& id, uint16_t& slotOut) {
    constexpr char kPrefix[] = "monitor-";
    constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
    if (id.rfind(kPrefix, 0) != 0 || id.size() <= kPrefixLen) return false;
    uint32_t value = 0;
    for (size_t i = kPrefixLen; i < id.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(id[i]);
        if (ch < '0' || ch > '9') return false;
        value = value * 10u + uint32_t(ch - '0');
        if (value > 65535u) return false;
    }
    slotOut = uint16_t(value);
    return true;
}

}  // namespace rv
