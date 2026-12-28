#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "nlohmann/json.hpp"
#include "rc/protocol.h"

namespace rv {

// One laser owns the mouse during a drag. Keep its modifiers down through the
// last mouse-up, even if the keyboard is hidden or the laser loses tracking.
class DesktopButtons {
   public:
    void Press(int index, const std::vector<uint16_t>& mods, const auto& send) {
        if (m_down & (1u << index)) return;
        for (uint16_t vk : mods) {
            if (std::find(m_keys.begin(), m_keys.end(), vk) != m_keys.end()) continue;
            send(nlohmann::json{{"type", rc::msg::kKey}, {"vk", vk}, {"down", true}});
            m_keys.push_back(vk);
        }
        m_down |= 1u << index;
        send(nlohmann::json{{"type", rc::msg::kMouseButton}, {"button", index}, {"down", true}});
    }

    void Release(int index, const auto& send) {
        if (!(m_down & (1u << index))) return;
        send(nlohmann::json{{"type", rc::msg::kMouseButton}, {"button", index}, {"down", false}});
        m_down &= ~(1u << index);
        if (m_down) return;
        for (auto it = m_keys.rbegin(); it != m_keys.rend(); ++it)
            send(nlohmann::json{{"type", rc::msg::kKey}, {"vk", *it}, {"down", false}});
        m_keys.clear();
    }

    void ReleaseAll(const auto& send) {
        for (int index = 0; index < 3; ++index) Release(index, send);
    }

   private:
    unsigned m_down = 0;
    std::vector<uint16_t> m_keys;
};

}  // namespace rv
