#include "../app/src/main/cpp/app/desktop_input.h"

#include <cstdio>
#include <cstdlib>

using namespace rv;

static void Check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}

static bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

static Vec3 Turned(float yawDeg) {
    const float a = yawDeg * kPi / 180.f;
    return {std::sin(a), 0, -std::cos(a)};
}

static void LaserSleepTests() {
    const float dt = 1.f / 72;
    const Vec3 origin{0.1f, 1.0f, -0.2f};
    {
        // Still: asleep after the timeout, not before.
        LaserSleep s;
        float t = 0;
        while (t < LaserSleep::kSleepAfterS - 0.1f) {
            Check(!s.Update(true, true, origin, Turned(0), false, false, dt), "awake before the timeout");
            t += dt;
        }
        for (int i = 0; i < 20; i++) s.Update(true, true, origin, Turned(0), false, false, dt);
        Check(s.Asleep(), "asleep after the timeout");
        // A button wakes it at once.
        Check(!s.Update(true, true, origin, Turned(0), true, false, dt), "a button wakes it");
    }
    {
        // Shaking within the threshold (a controller on a desk, a hand held still) sleeps anyway.
        LaserSleep s;
        for (int i = 0; i < int(3.0f / dt); i++) {
            const float wobble = (i % 2 ? 1.f : -1.f) * 0.9f;  // degrees
            const Vec3 shake{0.004f * float(i % 3) - 0.004f, 0.003f * float(i % 2), 0};
            s.Update(true, true, origin + shake, Turned(wobble), false, false, dt);
        }
        Check(s.Asleep(), "micro-jitter doesn't keep it awake");
        // Turning past the threshold wakes it.
        Check(!s.Update(true, true, origin, Turned(LaserSleep::kWakeAngleDeg + 0.5f), false, false, dt),
              "turning wakes it");
        // Asleep again, then moved a few centimetres.
        for (int i = 0; i < int(3.0f / dt); i++) s.Update(true, true, origin, Turned(3), false, false, dt);
        Check(s.Asleep(), "asleep again");
        Check(!s.Update(true, true, origin + Vec3{0.03f, 0, 0}, Turned(3), false, false, dt), "moving wakes it");
    }
    {
        // A slow, steady turn adds up and keeps it awake.
        LaserSleep s;
        float yaw = 0;
        for (int i = 0; i < int(6.0f / dt); i++) {
            yaw += 1.5f * dt;  // 1.5 degrees a second, far below the threshold per frame
            s.Update(true, true, origin, Turned(yaw), false, false, dt);
            Check(s.IdleSeconds() < LaserSleep::kSleepAfterS, "a slow turn never rests long enough");
        }
        Check(!s.Asleep(), "slow turn stays awake");
    }
    {
        // Holding a mouse button or a window, it never sleeps; disabled or untracked, it's awake.
        LaserSleep s;
        for (int i = 0; i < int(4.0f / dt); i++) s.Update(true, true, origin, Turned(0), false, true, dt);
        Check(!s.Asleep(), "holding keeps it awake");
        for (int i = 0; i < int(4.0f / dt); i++) s.Update(false, true, origin, Turned(0), false, false, dt);
        Check(!s.Asleep(), "disabled never sleeps");
        for (int i = 0; i < int(4.0f / dt); i++) s.Update(true, true, origin, Turned(0), false, false, dt);
        Check(s.Asleep(), "asleep");
        Check(!s.Update(true, false, origin, Turned(0), false, false, dt), "lost tracking resets it");
    }
}

static void GripTapTests() {
    const float dt = 1.f / 72;
    const bool usable[2] = {true, true};
    const auto run = [&](GripTaps& g, float left, float right, float seconds, int counts[2]) {
        for (int i = 0; i < int(seconds / dt + 0.5f); i++) {
            const float sq[2] = {left, right};
            bool tapped[2];
            g.Update(sq, usable, dt, tapped);
            counts[0] += tapped[0];
            counts[1] += tapped[1];
        }
    };
    {
        GripTaps g;
        int n[2] = {0, 0};
        run(g, 1, 0, 0.15f, n);
        Check(n[0] == 0, "no tap while still held");
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 1 && n[1] == 0, "left tap: back");
        run(g, 0, 0.9f, 0.2f, n);
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 1 && n[1] == 1, "right tap: forward");
    }
    {
        // Both grips for the keyboard, released one after the other: no taps.
        GripTaps g;
        int n[2] = {0, 0};
        run(g, 1, 0, 0.05f, n);
        run(g, 1, 1, 0.6f, n);
        run(g, 0, 1, 0.1f, n);
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 0 && n[1] == 0, "the keyboard chord never taps");
        // Even a quick both-grip squeeze.
        run(g, 1, 1, 0.1f, n);
        run(g, 1, 0, 0.05f, n);
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 0 && n[1] == 0, "a quick chord never taps");
        // One grip pressed while the other was down, outlasting it: still the chord.
        run(g, 0, 1, 0.1f, n);
        run(g, 1, 1, 0.05f, n);
        run(g, 1, 0, 0.1f, n);
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 0 && n[1] == 0, "overlapping presses never tap");
    }
    {
        // Held long: not a tap. Hysteresis: a dip that doesn't go below the release level holds.
        GripTaps g;
        int n[2] = {0, 0};
        run(g, 1, 0, 0.8f, n);
        run(g, 0, 0, 0.1f, n);
        Check(n[0] == 0, "a long hold isn't a tap");
        run(g, 0.8f, 0, 0.1f, n);
        run(g, 0.5f, 0, 0.1f, n);
        Check(n[0] == 0 && g.Down(0), "between the levels it stays down");
        run(g, 0.1f, 0, 0.05f, n);
        Check(n[0] == 1, "released: a tap");
        // A tracked hand can't tap.
        const bool handsOnly[2] = {false, false};
        const float sq[2] = {1, 1};
        bool tapped[2];
        g.Update(sq, handsOnly, dt, tapped);
        const float none[2] = {0, 0};
        g.Update(none, handsOnly, dt, tapped);
        Check(!tapped[0] && !tapped[1], "tracked hands don't tap");
    }
}

static void MouseHandTests() {
    const bool both[2] = {true, true}, leftOnly[2] = {true, false}, none[2] = {false, false};
    const bool noTrigger[2] = {false, false}, leftTrigger[2] = {true, false};
    Check(PickMouseHand(both, noTrigger, -1) == 1, "right hand first");
    Check(PickMouseHand(both, leftTrigger, -1) == 0, "the hand pressing wins");
    Check(PickMouseHand(leftOnly, noTrigger, -1) == 0, "the hand on a monitor");
    Check(PickMouseHand(none, noTrigger, -1) == -1, "no hand on a monitor");
    // A held button keeps its hand, even off the monitors and with the other hand on one.
    Check(PickMouseHand(none, noTrigger, 0) == 0, "drag stays off the monitors");
    Check(PickMouseHand(both, noTrigger, 0) == 0, "drag keeps its hand");
    Check(PickMouseHand(leftOnly, leftTrigger, 1) == 1, "drag keeps the right hand");
}

static void ClampTests() {
    // A flat 1.6 x 0.9 m monitor 2 m ahead, facing the viewer at the origin.
    ContentSurface flat;
    flat.pose.position = {0, 0, -2};
    flat.widthM = 1.6f;
    flat.heightM = 0.9f;
    const Vec3 eye{0, 0, 0};
    Vec2 uv = ClampedContentUv(flat, eye, {0, 0, -1});
    Check(Near(uv.x, 0.5f) && Near(uv.y, 0.5f), "centre");
    uv = ClampedContentUv(flat, eye, Normalize(Vec3{0.4f, 0.225f, -2}));
    Check(Near(uv.x, 0.75f) && Near(uv.y, 0.25f), "inside: the same uv as a hit");
    uv = ClampedContentUv(flat, eye, Normalize(Vec3{3, 0.1f, -2}));
    Check(Near(uv.x, 1.f) && uv.y > 0.f && uv.y < 0.5f, "past the right edge: on it, at the height pointed at");
    uv = ClampedContentUv(flat, eye, Normalize(Vec3{-3, -5, -2}));
    Check(Near(uv.x, 0.f) && Near(uv.y, 1.f), "past the bottom-left corner: the corner");
    uv = ClampedContentUv(flat, eye, Normalize(Vec3{1, 0, 0.2f}));
    Check(Near(uv.x, 1.f) && Near(uv.y, 0.5f), "pointing away to the right: the right edge");
    uv = ClampedContentUv(flat, eye, Normalize(Vec3{-1, 0.3f, 0}));
    Check(Near(uv.x, 0.f) && Near(uv.y, 0.f), "parallel to the left and up: the top-left corner");

    // The same monitor off to the viewer's right, turned to face them: rotations are honoured.
    ContentSurface turned = flat;
    turned.pose.position = {2, 0, 0};
    turned.pose.orientation = Quat::AxisAngle({0, 1, 0}, -kPi / 2);
    uv = ClampedContentUv(turned, eye, {1, 0, 0});
    Check(Near(uv.x, 0.5f) && Near(uv.y, 0.5f), "turned: centre");
    uv = ClampedContentUv(turned, eye, Normalize(Vec3{1, 0, -5}));
    Check(Near(uv.x, 0.f), "turned: off its left edge");

    // Curved around the viewer (radius 2 m): uv is along the arc, clamped the same way.
    ContentSurface curved = flat;
    curved.curveRadius = 2;
    uv = ClampedContentUv(curved, eye, {0, 0, -1});
    Check(Near(uv.x, 0.5f) && Near(uv.y, 0.5f), "curved: centre");
    const float angle = 0.4f;  // radians along the arc: 0.8 m, the right edge
    uv = ClampedContentUv(curved, eye, {std::sin(angle * 0.5f), 0, -std::cos(angle * 0.5f)});
    Check(Near(uv.x, 0.75f, 2e-3f), "curved: a quarter in from the right, by arc length");
    uv = ClampedContentUv(curved, eye, {std::sin(1.2f), 0, -std::cos(1.2f)});
    Check(Near(uv.x, 1.f), "curved: past the right edge");
    uv = ClampedContentUv(curved, eye, {-1, 0, 0.5f});
    Check(Near(uv.x, 0.f), "curved: behind on the left");
    uv = ClampedContentUv(curved, eye, Normalize(Vec3{0, 3, -1}));
    Check(Near(uv.y, 0.f) && Near(uv.x, 0.5f), "curved: above the top");

    // A drag crossing from one monitor to the next: each hit is in range on its own monitor,
    // and the gap between them clamps to the edge of the one the drag came from.
    ContentSurface left = flat, right = flat;
    left.pose.position = {-0.85f, 0, -2};
    right.pose.position = {0.85f, 0, -2};
    uv = ClampedContentUv(left, eye, {0, 0, -1});
    Check(Near(uv.x, 1.f), "between two monitors: the left one's right edge");
    uv = ClampedContentUv(right, eye, Normalize(Vec3{0.85f, 0, -2}));
    Check(Near(uv.x, 0.5f), "onto the next monitor: its own uv");
}

int main() {
    LaserSleepTests();
    GripTapTests();
    MouseHandTests();
    ClampTests();
    std::puts("desktop input tests passed");
    return 0;
}
