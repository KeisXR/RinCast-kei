#include "desktop_input.h"

namespace rv {

bool LaserSleep::Update(bool enabled, bool valid, const Vec3& origin, const Vec3& dir, bool input, bool holding,
                        float dt) {
    if (!enabled || !valid) {
        m_have = m_asleep = false;
        m_idle = 0;
        return false;
    }
    const Vec3 d = Normalize(dir);
    if (!m_have) {
        m_origin = origin;
        m_dir = d;
        m_have = true;
        // ForceSleep may have put the laser to sleep before the first Update; anchor without
        // waking unless there is active input or a hold.
        if (m_asleep && !input && !holding) return true;
        m_idle = 0;
        m_asleep = false;
        return false;
    }
    bool moved = input || holding;
    if (!moved) {
        // Against where it came to rest, not the last frame: a slow, steady turn adds up and
        // wakes it, the shake of a hand held still doesn't.
        const float cosAngle = std::clamp(Dot(d, m_dir), -1.f, 1.f);
        moved = cosAngle < std::cos(kWakeAngleDeg * kPi / 180.f) || Length(origin - m_origin) > kWakeMoveM;
    }
    if (moved) {
        m_origin = origin;
        m_dir = d;
        m_idle = 0;
        m_asleep = false;
        return false;
    }
    m_idle += dt;
    if (m_idle >= kSleepAfterS) m_asleep = true;
    return m_asleep;
}

bool LaserSleep::ForceSleep(bool enabled, bool holding) {
    if (!enabled || holding) return m_asleep;
    m_asleep = true;
    m_idle = kSleepAfterS;
    return m_asleep;
}

void ButtonTaps::Update(const bool pressed[2], const bool chorded[2], const bool usable[2], float dt, bool tapped[2],
                        bool longPressed[2]) {
    for (int h = 0; h < 2; h++) {
        const bool now = usable[h] && pressed[h];
        tapped[h] = false;
        if (longPressed) longPressed[h] = false;
        if (now && !m_down[h]) {
            m_held[h] = 0;
            m_chord[h] = chorded[h];
            m_longFired[h] = false;
        }
        if (now) {
            m_held[h] += dt;
            if (chorded[h]) m_chord[h] = true;
            if (!m_chord[h] && !m_longFired[h] && m_held[h] >= kLongHoldS) {
                m_longFired[h] = true;
                if (longPressed) longPressed[h] = true;
            }
        } else if (m_down[h]) {
            tapped[h] = usable[h] && !m_chord[h] && !m_longFired[h] && m_held[h] <= kMaxTapS;
            m_chord[h] = false;
            m_longFired[h] = false;
            m_held[h] = 0;
        }
        m_down[h] = now;
    }
}

void EmptySpaceClick::Update(const bool usable[2], const bool onEmpty[2], const bool triggerDown[2],
                             const bool triggerPressed[2], const bool triggerReleased[2], float dt, bool clicked[2]) {
    for (int h = 0; h < 2; h++) {
        clicked[h] = false;
        if (!usable[h] || !onEmpty[h]) {
            m_armed[h] = false;
            m_held[h] = 0;
            continue;
        }
        if (triggerPressed[h]) {
            m_armed[h] = true;
            m_held[h] = 0;
            continue;
        }
        if (m_armed[h]) {
            if (triggerReleased[h] || !triggerDown[h]) {
                clicked[h] = m_held[h] <= kMaxClickS;
                m_armed[h] = false;
                m_held[h] = 0;
            } else {
                m_held[h] += dt;
                if (m_held[h] > kMaxClickS) {
                    m_armed[h] = false;
                    m_held[h] = 0;
                }
            }
        }
    }
}

void EmptySpaceClick::Reset() {
    for (int h = 0; h < 2; h++) {
        m_armed[h] = false;
        m_held[h] = 0;
    }
}

int PickMouseHand(const bool onMonitor[2], const bool triggerDown[2], int lockedHand) {
    if (lockedHand == 0 || lockedHand == 1) return lockedHand;
    int hand = -1;
    for (int h = 1; h >= 0; h--)
        if (onMonitor[h] && (hand < 0 || triggerDown[h])) hand = h;
    return hand;
}

static Vec2 FlatUv(const Vec3& o, const Vec3& d, float widthM, float heightM) {
    Vec3 p;
    const float t = std::fabs(d.z) > 1e-5f ? -o.z / d.z : -1.f;
    if (t > 0) {
        p = o + d * t;
    } else {
        // Along the picture or away from it: towards the edge it points at.
        p = o + Vec3{d.x, d.y, 0} * 1e4f;
    }
    return {Clamp01(p.x / widthM + 0.5f), Clamp01(0.5f - p.y / heightM)};
}

Vec2 ClampedContentUv(const ContentSurface& s, const Vec3& origin, const Vec3& dir) {
    const Quat inv = s.pose.orientation.Conjugate();
    const Vec3 o = inv.Rotate(origin - s.pose.position);
    const Vec3 d = inv.Rotate(Normalize(dir));
    if (s.curveRadius <= 0 || s.widthM <= 0 || s.heightM <= 0) return FlatUv(o, d, s.widthM, s.heightM);
    // The same cylinder as the window's own hit test (centred at local (0, *, R)), unbounded.
    const float R = s.curveRadius;
    const float a = d.x * d.x + d.z * d.z;
    const float b = 2 * (o.x * d.x + (o.z - R) * d.z);
    const float c = o.x * o.x + (o.z - R) * (o.z - R) - R * R;
    const float disc = b * b - 4 * a * c;
    if (a > 1e-8f && disc >= 0) {
        const float sq = std::sqrt(disc);
        for (float t : {(-b + sq) / (2 * a), (-b - sq) / (2 * a)}) {
            if (t < 0) continue;
            const Vec3 p = o + d * t;
            if (p.z > R) continue;  // the half of the cylinder the picture is on
            const float arc = std::atan2(p.x, R - p.z) * R;
            return {Clamp01(arc / s.widthM + 0.5f), Clamp01(0.5f - p.y / s.heightM)};
        }
    }
    return FlatUv(o, d, s.widthM, s.heightM);
}

}  // namespace rv
