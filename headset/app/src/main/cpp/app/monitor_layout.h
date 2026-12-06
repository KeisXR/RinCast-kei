// Per-PC monitor layouts: the pose math between a monitor, the dock and the saved MonitorLayout.
// Header-only and free of graphics, so the host tests can check it.
#pragma once

#include <string>
#include <vector>

#include "../gfx/math.h"
#include "settings.h"

namespace rv {

// Keeps where a monitor is relative to the dock. Stored this way, the arrangement comes back
// around the dock wherever the dock is placed next time: in front of the user on connecting,
// facing whichever way they face, or after recentering.
inline void CaptureMonitorLayout(MonitorLayout& out, const Pose& dock, const Pose& monitor, float widthM,
                                 float curveRadius, int snapGroup = 0) {
    const Pose rel = dock.Inverse() * monitor;
    const Quat q = Normalize(rel.orientation);
    out.hasLayout = true;
    out.widthM = widthM;
    out.curveRadius = curveRadius;
    out.position[0] = rel.position.x;
    out.position[1] = rel.position.y;
    out.position[2] = rel.position.z;
    out.orientation[0] = q.x;
    out.orientation[1] = q.y;
    out.orientation[2] = q.z;
    out.orientation[3] = q.w;
    out.snapGroup = snapGroup > 0 ? snapGroup : 0;
}

// Where a saved monitor goes for the dock at `dock`.
inline Pose RestoreMonitorPose(const MonitorLayout& m, const Pose& dock) {
    Pose rel;
    rel.position = {m.position[0], m.position[1], m.position[2]};
    rel.orientation = Normalize(Quat(m.orientation[0], m.orientation[1], m.orientation[2], m.orientation[3]));
    return dock * rel;
}

// Of `all` monitors, the ones that aren't hidden, in the same order. Monitors never seen before
// are shown.
inline std::vector<std::string> VisibleMonitorIds(const std::map<std::string, MonitorLayout>* saved,
                                                  const std::vector<std::string>& all) {
    std::vector<std::string> out;
    for (const std::string& id : all) {
        if (saved) {
            const auto it = saved->find(id);
            if (it != saved->end() && !it->second.visible) continue;
        }
        out.push_back(id);
    }
    return out;
}

}  // namespace rv
