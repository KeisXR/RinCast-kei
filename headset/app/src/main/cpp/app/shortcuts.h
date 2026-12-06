// OS-specific desktop shortcut definitions for the dock Shortcuts popup. Header-only so host
// tests can verify Windows vs macOS chords directly.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>

#include "multi_host.h"

namespace rv {

struct DesktopShortcut {
    const char* id;
    const char* labelKey;
    const char* keysText;
    uint16_t chord[3];  // Windows VK codes; 0 marks unused trailing slots
};

inline const DesktopShortcut* ShortcutsForOs(HostOs os, size_t& count) {
    // Windows virtual-key codes, as both the Windows and macOS streamers map them natively.
    constexpr uint16_t kTab = 0x09, kShift = 0x10, kCtrl = 0x11, kAlt = 0x12, kEsc = 0x1B, kSpace = 0x20,
                       kUp = 0x26, kWin = 0x5B, kF11 = 0x7A;
    static const DesktopShortcut kWindowsShortcuts[] = {
        {"alttab", "shortcut.altTab", "Alt+Tab", {kAlt, kTab, 0}},
        {"wintab", "shortcut.winTab", "Win+Tab", {kWin, kTab, 0}},
        {"wind", "shortcut.showDesktop", "Win+D", {kWin, 'D', 0}},
        {"lock", "shortcut.lock", "Win+L", {kWin, 'L', 0}},
        {"copy", "shortcut.copy", "Ctrl+C", {kCtrl, 'C', 0}},
        {"paste", "shortcut.paste", "Ctrl+V", {kCtrl, 'V', 0}},
        {"undo", "shortcut.undo", "Ctrl+Z", {kCtrl, 'Z', 0}},
        {"taskmgr", "shortcut.taskManager", "Ctrl+Shift+Esc", {kCtrl, kShift, kEsc}},
    };
    static const DesktopShortcut kMacShortcuts[] = {
        {"alttab", "shortcut.altTab", "Cmd+Tab", {kWin, kTab, 0}},
        {"missionctrl", "shortcut.missionCtrl", "Ctrl+Up", {kCtrl, kUp, 0}},
        {"wind", "shortcut.showDesktop", "F11", {kF11, 0, 0}},
        {"lock", "shortcut.lock", "Ctrl+Cmd+Q", {kCtrl, kWin, 'Q'}},
        {"copy", "shortcut.copy", "Cmd+C", {kWin, 'C', 0}},
        {"paste", "shortcut.paste", "Cmd+V", {kWin, 'V', 0}},
        {"undo", "shortcut.undo", "Cmd+Z", {kWin, 'Z', 0}},
        {"spotlight", "shortcut.spotlight", "Cmd+Space", {kWin, kSpace, 0}},
    };
    if (os == HostOs::MacOS) {
        count = std::size(kMacShortcuts);
        return kMacShortcuts;
    }
    count = std::size(kWindowsShortcuts);
    return kWindowsShortcuts;
}

}  // namespace rv
