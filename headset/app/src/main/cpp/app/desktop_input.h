// Desktop-mode pointing, kept free of the rest of the app so the host tests can run it:
// when a resting laser goes to sleep, where a drag that left the monitors points, and X/A
// taps (back and forward) told apart from the A+B menu chord.
#pragma once

#include "../gfx/math.h"

namespace rv {

// A laser that hasn't moved for a while lets the PC's own mouse be: a controller put down on
// the desk, or a hand resting in view, would otherwise pull the cursor back every frame.
// Small shakes don't count as moving; any button does.
class LaserSleep {
   public:
    static constexpr float kWakeAngleDeg = 2.25f;  // turned more than this, from where it rested
    static constexpr float kWakeMoveM = 0.015f;    // or moved more than this
    static constexpr float kSleepAfterS = 2.5f;

    // `input`: a button, trigger, grip or stick in use. `holding`: a mouse button or a window
    // held by this hand, which never sleeps. Returns whether the laser sleeps now.
    bool Update(bool enabled, bool valid, const Vec3& origin, const Vec3& dir, bool input, bool holding, float dt);
    // Immediately puts the laser to sleep (e.g. when the PC's physical mouse moves) unless
    // disabled or holding. Keeps the resting aim anchor so deliberate motion wakes it.
    bool ForceSleep(bool enabled, bool holding);
    bool Asleep() const { return m_asleep; }
    float IdleSeconds() const { return m_idle; }

   private:
    Vec3 m_origin, m_dir;  // where it rested since its last real move
    float m_idle = 0;
    bool m_have = false, m_asleep = false;
};

// X (left primary) / A (right primary) pressed and let go quickly sends the PC's back and
// forward mouse buttons. Pressing secondary (Y/B) during the press marks it as a chord (e.g.
// A+B held for the menu, X+Y held for the keyboard), so releasing never fires a tap or long press.
class ButtonTaps {
   public:
    static constexpr float kMaxTapS = 0.45f;    // held longer: not a tap
    static constexpr float kLongHoldS = 0.50f;  // held without chord: single-button long press

    // `pressed`: primary button per hand (X/A). `chorded`: button that shares a chord (Y/B).
    // `usable`: a controller that can tap (not a tracked hand). `tapped` says per hand whether
    // a tap ended in this update. `longPressed` (optional) fires once when held >= kLongHoldS
    // without a chord.
    void Update(const bool pressed[2], const bool chorded[2], const bool usable[2], float dt, bool tapped[2],
                bool longPressed[2] = nullptr);
    bool Down(int hand) const { return m_down[hand]; }

   private:
    bool m_down[2] = {false, false};
    bool m_chord[2] = {false, false};
    bool m_longFired[2] = {false, false};
    float m_held[2] = {0, 0};
};

// Trigger press and quick release while pointing at empty space outside any window.
class EmptySpaceClick {
   public:
    static constexpr float kMaxClickS = 0.55f;

    void Update(const bool usable[2], const bool onEmpty[2], const bool triggerDown[2], const bool triggerPressed[2],
                const bool triggerReleased[2], float dt, bool clicked[2]);
    void Reset();

   private:
    bool m_armed[2] = {false, false};
    float m_held[2] = {0, 0};
};

// Which hand drives the PC mouse: the one holding a button down keeps it (`lockedHand`);
// otherwise one pressing its trigger on a monitor, else the right hand before the left.
int PickMouseHand(const bool onMonitor[2], const bool triggerDown[2], int lockedHand);

// A monitor's picture: centred at `pose`, flat or bent around a cylinder of `curveRadius`.
struct ContentSurface {
    Pose pose;
    float widthM = 1, heightM = 1;
    float curveRadius = 0;  // 0: flat
};

// Where a ray points on a monitor's surface carried on past its edges (its plane, or its
// cylinder), held to the picture: uv in [0, 1], top-left origin, the same uv as a hit on it.
// A drag that leaves the monitor keeps going along its edge instead of letting go.
Vec2 ClampedContentUv(const ContentSurface& s, const Vec3& origin, const Vec3& dir);

}  // namespace rv
