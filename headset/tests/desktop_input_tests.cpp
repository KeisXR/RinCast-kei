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
    {
        // ForceSleep puts an awake laser to sleep immediately, keeping its resting aim anchor.
        LaserSleep s;
        Check(!s.Update(true, true, origin, Turned(0), false, false, dt), "awake initially");
        Check(s.ForceSleep(true, false), "ForceSleep puts awake laser to sleep");
        Check(s.Asleep(), "Asleep() is true after ForceSleep");
        // Micro-jitter keeps it asleep.
        for (int i = 0; i < 10; i++) {
            const float wobble = (i % 2 ? 1.f : -1.f) * 0.9f;
            const Vec3 shake{0.004f * float(i % 3) - 0.004f, 0.003f * float(i % 2), 0};
            Check(s.Update(true, true, origin + shake, Turned(wobble), false, false, dt),
                  "stays asleep during micro-jitter after ForceSleep");
        }
        // Turning past threshold wakes it immediately.
        Check(!s.Update(true, true, origin, Turned(LaserSleep::kWakeAngleDeg + 0.5f), false, false, dt),
              "turning wakes it after ForceSleep");
        // Put back to sleep, then move past translation threshold.
        Check(s.ForceSleep(true, false), "ForceSleep again");
        Check(!s.Update(true, true, origin + Vec3{0.03f, 0, 0}, Turned(LaserSleep::kWakeAngleDeg + 0.5f), false, false,
                        dt),
              "moving wakes it after ForceSleep");
        // Put back to sleep, then press a button.
        Check(s.ForceSleep(true, false), "ForceSleep before button");
        Check(!s.Update(true, true, origin + Vec3{0.03f, 0, 0}, Turned(LaserSleep::kWakeAngleDeg + 0.5f), true, false,
                        dt),
              "button wakes it after ForceSleep");
    }
    {
        // ForceSleep does not sleep when holding == true or enabled == false.
        LaserSleep s;
        Check(!s.Update(true, true, origin, Turned(0), false, false, dt), "awake initially");
        Check(!s.ForceSleep(true, true), "ForceSleep ignored while holding");
        Check(!s.Asleep(), "still awake while holding");
        Check(!s.ForceSleep(false, false), "ForceSleep ignored when disabled");
        Check(!s.Asleep(), "still awake when disabled");
    }
    {
        // ForceSleep before the first Update anchors on the first Update without waking unless input/holding.
        LaserSleep s;
        Check(s.ForceSleep(true, false), "ForceSleep before first Update");
        Check(s.Update(true, true, origin, Turned(0), false, false, dt),
              "first Update anchors without waking after ForceSleep");
        Check(s.Update(true, true, origin + Vec3{0.005f, 0, 0}, Turned(1.0f), false, false, dt),
              "micro-jitter after initial anchor stays asleep");
        Check(!s.Update(true, true, origin, Turned(LaserSleep::kWakeAngleDeg + 0.5f), false, false, dt),
              "deliberate turn after initial anchor wakes it");

        LaserSleep sInput;
        Check(sInput.ForceSleep(true, false), "ForceSleep before first Update with input");
        Check(!sInput.Update(true, true, origin, Turned(0), true, false, dt),
              "first Update with button input wakes immediately");
    }
}

static void ButtonTapTests() {
    const float dt = 1.f / 72;
    const bool usable[2] = {true, true};
    const auto run = [&](ButtonTaps& g, bool leftP, bool rightP, bool leftC, bool rightC, float seconds, int counts[2]) {
        for (int i = 0; i < int(seconds / dt + 0.5f); i++) {
            const bool p[2] = {leftP, rightP};
            const bool c[2] = {leftC, rightC};
            bool tapped[2];
            g.Update(p, c, usable, dt, tapped);
            counts[0] += tapped[0];
            counts[1] += tapped[1];
        }
    };
    {
        ButtonTaps g;
        int n[2] = {0, 0};
        run(g, true, false, false, false, 0.15f, n);
        Check(n[0] == 0, "no tap while still held");
        run(g, false, false, false, false, 0.1f, n);
        Check(n[0] == 1 && n[1] == 0, "X tap: back");
        run(g, false, true, false, false, 0.2f, n);
        run(g, false, false, false, false, 0.1f, n);
        Check(n[0] == 1 && n[1] == 1, "A tap: forward");
    }
    {
        // A+B held for the menu, released in any order: never fires forward.
        ButtonTaps g;
        int n[2] = {0, 0};
        run(g, false, true, false, false, 0.05f, n);
        run(g, false, true, false, true, 0.6f, n);
        run(g, false, false, false, true, 0.1f, n);
        run(g, false, false, false, false, 0.1f, n);
        Check(n[0] == 0 && n[1] == 0, "A+B menu chord never taps");
        // Even a quick A+B overlap.
        run(g, false, true, false, true, 0.1f, n);
        run(g, false, true, false, false, 0.05f, n);
        run(g, false, false, false, false, 0.1f, n);
        Check(n[0] == 0 && n[1] == 0, "a quick chord never taps");
    }
    {
        // Held long: not a tap.
        ButtonTaps g;
        int n[2] = {0, 0};
        run(g, true, false, false, false, 0.8f, n);
        run(g, false, false, false, false, 0.1f, n);
        Check(n[0] == 0, "a long hold isn't a tap");
        // A tracked hand can't tap.
        const bool handsOnly[2] = {false, false};
        const bool both[2] = {true, true};
        const bool none[2] = {false, false};
        bool tapped[2];
        g.Update(both, none, handsOnly, dt, tapped);
        g.Update(none, none, handsOnly, dt, tapped);
        Check(!tapped[0] && !tapped[1], "tracked hands don't tap");
    }
    const auto runHold = [&](ButtonTaps& g, bool leftP, bool rightP, bool leftC, bool rightC, bool leftUse, bool rightUse,
                             float seconds, int tapCounts[2], int holdCounts[2]) {
        for (int i = 0; i < int(seconds / dt + 0.5f); i++) {
            const bool p[2] = {leftP, rightP};
            const bool c[2] = {leftC, rightC};
            const bool u[2] = {leftUse, rightUse};
            bool tapped[2], held[2];
            g.Update(p, c, u, dt, tapped, held);
            tapCounts[0] += tapped[0];
            tapCounts[1] += tapped[1];
            holdCounts[0] += held[0];
            holdCounts[1] += held[1];
        }
    };
    {
        // Holding X alone for 0.55s triggers longPressed[0] once and suppresses tapped[0].
        ButtonTaps g;
        int taps[2] = {0, 0}, holds[2] = {0, 0};
        runHold(g, true, false, false, false, true, true, 0.55f, taps, holds);
        Check(holds[0] == 1 && holds[1] == 0 && taps[0] == 0, "holding X triggers longPressed[0] once");
        runHold(g, true, false, false, false, true, true, 0.30f, taps, holds);
        Check(holds[0] == 1, "continuing to hold X does not retrigger longPressed[0]");
        runHold(g, false, false, false, false, true, true, 0.10f, taps, holds);
        Check(taps[0] == 0 && holds[0] == 1, "releasing X after long press does not fire tap");

        // Holding A alone for 0.55s triggers longPressed[1] once and suppresses tapped[1].
        runHold(g, false, true, false, false, true, true, 0.55f, taps, holds);
        Check(holds[1] == 1 && taps[1] == 0, "holding A triggers longPressed[1] once");
        runHold(g, false, false, false, false, true, true, 0.10f, taps, holds);
        Check(taps[1] == 0 && holds[1] == 1, "releasing A after long press does not fire tap");
    }
    {
        // Holding A+B or X+Y chord never triggers single-button longPressed (even if secondary releases early).
        ButtonTaps g;
        int taps[2] = {0, 0}, holds[2] = {0, 0};
        runHold(g, true, false, true, false, true, true, 0.65f, taps, holds);
        runHold(g, true, false, false, false, true, true, 0.65f, taps, holds);
        runHold(g, false, false, false, false, true, true, 0.10f, taps, holds);
        Check(holds[0] == 0 && taps[0] == 0, "X+Y chord never fires longPressed or tap");

        runHold(g, false, true, false, true, true, true, 0.65f, taps, holds);
        runHold(g, false, true, false, false, true, true, 0.65f, taps, holds);
        runHold(g, false, false, false, false, true, true, 0.10f, taps, holds);
        Check(holds[1] == 0 && taps[1] == 0, "A+B chord never fires longPressed or tap");
    }
    {
        // Short tap triggers tapped and never longPressed; tracked hands never trigger longPressed.
        ButtonTaps g;
        int taps[2] = {0, 0}, holds[2] = {0, 0};
        runHold(g, true, false, false, false, true, true, 0.20f, taps, holds);
        runHold(g, false, false, false, false, true, true, 0.05f, taps, holds);
        Check(taps[0] == 1 && holds[0] == 0, "short tap triggers tap and not longPressed");

        runHold(g, true, true, false, false, false, false, 0.70f, taps, holds);
        runHold(g, false, false, false, false, false, false, 0.05f, taps, holds);
        Check(holds[0] == 0 && holds[1] == 0, "tracked hands never trigger longPressed");
    }
}

static void EmptySpaceClickTests() {
    const float dt = 1.f / 72;
    const auto step = [&](EmptySpaceClick& esc, const bool usable[2], const bool onEmpty[2],
                          const bool down[2], const bool pressed[2], const bool released[2], bool out[2]) {
        esc.Update(usable, onEmpty, down, pressed, released, dt, out);
    };
    const bool bothUsable[2] = {true, true};
    const bool bothEmpty[2] = {true, true};
    const bool noHand[2] = {false, false};
    const bool rightHand[2] = {false, true};
    const bool leftHand[2] = {true, false};
    // Quick empty-space click for right and left hand.
    {
        EmptySpaceClick esc;
        bool out[2] = {};
        step(esc, bothUsable, bothEmpty, rightHand, rightHand, noHand, out);
        Check(!out[0] && !out[1], "press on empty does not fire before release");
        for (int i = 0; i < 10; i++) step(esc, bothUsable, bothEmpty, rightHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[0] && out[1], "quick release on empty fires for right hand");

        step(esc, bothUsable, bothEmpty, leftHand, leftHand, noHand, out);
        for (int i = 0; i < 5; i++) step(esc, bothUsable, bothEmpty, leftHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, leftHand, out);
        Check(out[0] && !out[1], "quick release on empty fires for left hand");
    }
    // Press on window -> move to empty -> release does not fire.
    {
        EmptySpaceClick esc;
        bool out[2] = {};
        step(esc, bothUsable, noHand, rightHand, rightHand, noHand, out);
        step(esc, bothUsable, bothEmpty, rightHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[1], "press on window then release on empty does not fire");
    }
    // Press on empty -> move onto window -> release does not fire.
    {
        EmptySpaceClick esc;
        bool out[2] = {};
        step(esc, bothUsable, bothEmpty, rightHand, rightHand, noHand, out);
        step(esc, bothUsable, noHand, rightHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[1], "moving onto window cancels empty-space click");
    }
    // Long hold on empty (> kMaxClickS) -> release does not fire.
    {
        EmptySpaceClick esc;
        bool out[2] = {};
        step(esc, bothUsable, bothEmpty, rightHand, rightHand, noHand, out);
        for (int i = 0; i < int((EmptySpaceClick::kMaxClickS + 0.1f) / dt); i++)
            step(esc, bothUsable, bothEmpty, rightHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[1], "long hold on empty does not fire");
    }
    // usable == false prevents arming and cancels mid-hold.
    {
        EmptySpaceClick esc;
        bool out[2] = {};
        step(esc, noHand, bothEmpty, rightHand, rightHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[1], "unusable hand never arms empty-space click");

        step(esc, bothUsable, bothEmpty, rightHand, rightHand, noHand, out);
        step(esc, noHand, bothEmpty, rightHand, noHand, noHand, out);
        step(esc, bothUsable, bothEmpty, noHand, noHand, rightHand, out);
        Check(!out[1], "becoming unusable mid-hold cancels empty-space click");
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
    ButtonTapTests();
    EmptySpaceClickTests();
    MouseHandTests();
    ClampTests();
    std::puts("desktop input tests passed");
    return 0;
}
