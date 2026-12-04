// The streamer's end of RinCast Helper (pc/helper, pc/common/helper_protocol.h): when the
// optional service runs, input goes through its SYSTEM agent, which reaches windows that run
// as administrator and the secure desktop. Without it, the caller injects input itself.
#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>

namespace rcs::helper {

// Sends one SendInput batch through the helper. False when the helper isn't there or
// didn't take it; the caller then sends the batch itself.
bool SendInputs(const INPUT* inputs, uint32_t count);

struct Status {
    bool available = false;  // RinCast Helper.exe is next to the streamer
    bool installed = false;  // the service is registered
    bool running = false;    // the service is running
    bool connected = false;  // input goes through it right now
};
Status Query();

std::filesystem::path HelperExe();

}  // namespace rcs::helper
