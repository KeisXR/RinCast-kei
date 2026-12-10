// Thumbstick drift suppression using the controller's capacitive touch sensor.
// Kept free of OpenXR headers so host unit tests can exercise it directly.
#pragma once

#include "../gfx/math.h"

namespace rv {

// Zeroes thumbstick XY when the user isn't touching the stick, to stop stick drift while
// keeping full responsiveness once a finger is on the cap.
// Passes input through unchanged when disabled, when the active controller/profile has no
// active touch sensor (`!touchSensorActive`), or while the stick is clicked in.
inline Vec2 FilterThumbstick(Vec2 stick, bool enabled, bool touchSensorActive, bool touched, bool clicked) {
    if (!enabled || !touchSensorActive || touched || clicked) return stick;
    return {};
}

}  // namespace rv
