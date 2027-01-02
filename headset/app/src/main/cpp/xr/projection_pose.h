#pragma once

#include "../gfx/math.h"

namespace rv {

// An invalid eye rejects the whole submission, including independent desktop
// layers. Use the same unit rotation for the inverse view and xrEndFrame.
inline bool PrepareProjectionPose(Pose& pose) {
    const Vec3& p = pose.position;
    const Quat& q = pose.orientation;
    const float norm2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
        !(norm2 >= 0.5f && norm2 <= 1.5f)) return false;
    pose.orientation = Normalize(q);
    return true;
}

}  // namespace rv
