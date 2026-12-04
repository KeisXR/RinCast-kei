// RinCast Helper: what RinCast Streamer and the helper agent say to each other.
//
// The helper is an optional Windows service. It runs an agent as SYSTEM in the console
// session, and the agent injects the streamer's mouse and keyboard input on whichever
// desktop has the input: the normal desktop, where it reaches windows that run as
// administrator (Task Manager), and the secure desktop (UAC prompts, sign-in screen).
//
// The agent listens on a message-mode named pipe per session. Each message is one
// HelperInputHeader followed by `count` INPUT structures for SendInput. Both programs are
// 64-bit builds of the same source, so INPUT has the same layout on both ends.
#pragma once

#include <cstdint>
#include <string>

namespace rc::helper {

inline constexpr const wchar_t* kServiceName = L"RinCastHelper";
inline constexpr const wchar_t* kServiceDisplayName = L"RinCast Helper";
inline constexpr const wchar_t* kExeName = L"RinCast Helper.exe";
inline constexpr const wchar_t* kStreamerExeName = L"RinCast Streamer.exe";

inline constexpr uint32_t kMagic = 0x50484352;  // "RCHP"
inline constexpr uint32_t kVersion = 1;
inline constexpr uint32_t kMaxInputs = 4096;      // Text() of a long paste
inline constexpr uint32_t kPipeBufferBytes = 256 * 1024;

struct HelperInputHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;     // INPUT structures that follow
    uint32_t reserved;
};

inline std::wstring PipeName(unsigned long sessionId) {
    return L"\\\\.\\pipe\\RinCastHelper-" + std::to_wstring(sessionId);
}

}  // namespace rc::helper
