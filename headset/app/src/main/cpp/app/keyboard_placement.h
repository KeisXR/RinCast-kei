// Pick a monitor once, when the keyboard opens. Menus and the dock don't
// intercept this ray, and placing the keyboard never changes the input host.
#pragma once

#include "desktop_input.h"
#include "../ui/window.h"

namespace rv {

inline const Window* KeyboardMonitor(const Pose& head, const std::vector<const Window*>& monitors,
                                     const Window* lastInput) {
    const Vec3 forward = head.Forward();
    const Window* hit = nullptr;
    const Window* nearby = nullptr;
    float nearest = 1e9f, bestAngle = 18.f, lastAngle = 180.f;
    for (const Window* w : monitors) {
        if (!w->visible || w->removed || Dot(w->pose.position - head.position, forward) <= 0) continue;
        // Project the head ray onto the picture, clamping a miss to its edge.
        // Measure the angle to that point, not the centre of a wide screen.
        const ContentSurface s{w->pose, w->widthM, w->HeightM(), w->curveRadius};
        const Vec2 uv = ClampedContentUv(s, head.position, forward);
        const float x = (uv.x - 0.5f) * s.widthM, y = (0.5f - uv.y) * s.heightM;
        const float r = s.curveRadius;
        const float a = r > 0 ? x / r : 0;
        const Vec3 local = r > 0 ? Vec3{r * std::sin(a), y, r * (1 - std::cos(a))} : Vec3{x, y, 0};
        const Vec3 toPoint = s.pose.Transform(local) - head.position;
        const Vec3 normal = s.pose.orientation.Rotate({-std::sin(a), 0, std::cos(a)});
        const float depth = Dot(toPoint, forward);
        if (depth <= 0 || Dot(toPoint, normal) >= 0) continue;
        const float angle = std::atan2(Length(Cross(toPoint, forward)), depth) * 180.f / kPi;
        if (angle < 0.001f && depth < nearest) {
            hit = w;
            nearest = depth;
        }
        if (angle < bestAngle) {
            nearby = w;
            bestAngle = angle;
        }
        if (w == lastInput) lastAngle = angle;
    }
    if (hit) return hit;
    // Break near ties at seams. Looking down at the dock can also take the
    // head ray a little farther from the monitor that was just clicked.
    if (lastAngle <= (nearby ? bestAngle + 2.f : 35.f)) return lastInput;
    return nearby;
}

}  // namespace rv
