#include "window.h"

#include <algorithm>
#include <cstring>
#include <cmath>

namespace rv {

Pose Window::ChromePose() const {
    // The handle bar sits under the content; for curved windows it follows the
    // chord at the bottom centre.
    const float y = -(HeightM() / 2 + ChromeGapM() + ChromeHeightM() / 2);
    return {pose.orientation, pose.Transform({0, y, 0})};
}

bool WindowManager::Init(UiRenderer* ui, SceneRenderer* scene) {
    m_r = ui;
    m_scene = scene;
    m_ui = std::make_unique<Ui>(*ui);
    return true;
}

Window* WindowManager::Create(const std::string& id, WindowKind kind, bool pinByDefault) {
    if (Window* w = Find(id)) return w;
    auto w = std::make_unique<Window>();
    w->id = id;
    w->kind = kind;
    w->pinnable = kind == WindowKind::Video;
    w->pinned = pinByDefault;
    m_windows.push_back(std::move(w));
    return m_windows.back().get();
}

void WindowManager::FollowAnchorMove(const Window& anchor, const Pose& before) {
    if (anchor.movementAnchor) MoveGroup(anchor, before);
}

void WindowManager::MoveGroup(const Window& mover, const Pose& before) {
    const Pose delta = mover.pose * before.Inverse();
    for (auto& w : m_windows) {
        if (w.get() == &mover || w->removed || !(w->movementAnchor || (w->pinnable && w->pinned))) continue;
        // Include hidden windows so showing one again doesn't break the group layout.
        w->pose = delta * w->pose;
    }
}

Window* WindowManager::Find(const std::string& id) {
    for (auto& w : m_windows)
        if (w->id == id && !w->removed) return w.get();
    return nullptr;
}

// Removal is deferred: a window can be removed from inside another window's content
// (for example the Disconnect button), while the window list is being iterated. The
// window is hidden right away and freed at the start of the next Update().
void WindowManager::Remove(const std::string& id) {
    for (auto& w : m_windows) {
        if (w->id != id || w->removed) continue;
        if (m_drag.window == w.get()) m_drag = {};
        w->removed = true;
        w->visible = false;
        w->appear = 0;
        return;
    }
}

void WindowManager::PurgeRemoved() {
    for (auto it = m_windows.begin(); it != m_windows.end();) {
        if ((*it)->removed) {
            (*it)->rt.Destroy();
            (*it)->chromeRt.Destroy();
            m_pointers.erase((*it)->id);
            m_chromeHover.erase((*it)->id);
            m_order.erase(std::remove(m_order.begin(), m_order.end(), it->get()), m_order.end());
            it = m_windows.erase(it);
        } else {
            ++it;
        }
    }
}

Quat WindowManager::FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation) {
    // Window +Z faces the target, upright while that leaves it readable. A window right above or
    // below the head - a user lying down, looking up at it - is turned flat instead, because an
    // upright one is seen edge-on there; its up then comes from the head, so the text still reads
    // the right way round.
    const Vec3 f = Normalize(position - target);
    Vec3 up{0, 1, 0};
    if (std::fabs(f.y) > 0.9f) up = headOrientation ? headOrientation->Rotate({0, 1, 0}) : Vec3{0, 0, -1};
    return LookRotation(f, up);
}

Pose WindowManager::PlaceInFront(const Pose& head, float distance, float yawOffsetDeg, float heightOffset,
                                 float pitchDeg) {
    // Horizontally in front of a user sitting or standing, along the gaze when they look steeply
    // up or down (lying down), so the window is where they are looking. Offsets follow the head's
    // up, which is the world's while it is upright and "towards the feet" when lying.
    Vec3 fwd = head.Forward();
    const bool steep = std::fabs(fwd.y) > 0.5f;
    if (!steep) fwd.y = 0;
    fwd = Normalize(fwd);
    const Vec3 up = steep ? head.orientation.Rotate({0, 1, 0}) : Vec3{0, 1, 0};
    const Quat yaw = Quat::AxisAngle(up, -yawOffsetDeg * kPi / 180.f);
    const Vec3 dir = yaw.Rotate(fwd);
    const float pitch = pitchDeg * kPi / 180.f;
    const Vec3 pos = head.position + dir * (distance * std::cos(pitch)) + up * (heightOffset + distance * std::sin(pitch));
    return {FaceTowards(pos, head.position, &head.orientation), pos};
}

// Ray against a window's content (flat or cylindrical) and chrome.
static bool HitContent(const Window& w, const Vec3& origin, const Vec3& dir, WindowHit& out) {
    const float hw = w.widthM / 2, hh = w.HeightM() / 2;
    const Quat inv = w.pose.orientation.Conjugate();
    const Vec3 o = inv.Rotate(origin - w.pose.position);
    const Vec3 d = inv.Rotate(dir);
    if (w.curveRadius <= 0) {
        if (std::fabs(d.z) < 1e-6f) return false;
        const float t = -o.z / d.z;
        if (t < 0) return false;
        const Vec3 p = o + d * t;
        if (std::fabs(p.x) > hw || std::fabs(p.y) > hh) return false;
        out.distance = t;
        out.uv = {p.x / w.widthM + 0.5f, 0.5f - p.y / w.HeightM()};
        out.point = origin + dir * t;
        out.normal = w.pose.orientation.Rotate({0, 0, 1});
        return true;
    }
    // Cylinder centred at local (0, *, R), surface passes through the origin.
    const float R = w.curveRadius;
    const float a = d.x * d.x + d.z * d.z;
    const float b = 2 * (o.x * d.x + (o.z - R) * d.z);
    const float c = o.x * o.x + (o.z - R) * (o.z - R) - R * R;
    const float disc = b * b - 4 * a * c;
    if (a < 1e-8f || disc < 0) return false;
    const float sq = std::sqrt(disc);
    for (float t : {(-b + sq) / (2 * a), (-b - sq) / (2 * a)}) {
        if (t < 0) continue;
        const Vec3 p = o + d * t;
        if (p.z > R) continue;  // only the half of the cylinder behind the axis
        const float angle = std::atan2(p.x, R - p.z);
        const float arc = angle * R;
        if (std::fabs(arc) > hw || std::fabs(p.y) > hh) continue;
        out.distance = t;
        out.uv = {arc / w.widthM + 0.5f, 0.5f - p.y / w.HeightM()};
        out.point = origin + dir * t;
        out.normal = w.pose.orientation.Rotate(Normalize(Vec3{-p.x, 0, R - p.z}));
        return true;
    }
    return false;
}

HitZone WindowManager::ChromeZoneAt(const Window& w, float u) {
    if (u < 0 || u > 1) return HitZone::None;
    const float handleHalf = std::min(0.16f, 0.12f / std::max(w.widthM, 0.3f)) + 0.06f;
    if (w.pinnable && u >= kPinLeft && u <= kPinRight) return HitZone::Pin;
    if (w.closable && u >= kCloseLeft && u <= kCloseRight) return HitZone::Close;
    if (w.movable && std::fabs(u - 0.5f) < handleHalf) return HitZone::Handle;
    if (w.resizable && u < 0.1f) return HitZone::ResizeLeft;
    if (w.resizable && u > 0.9f) return HitZone::ResizeRight;
    return HitZone::None;
}

WindowHit WindowManager::Raycast(const Vec3& origin, const Vec3& dir) {
    WindowHit best;
    for (auto& wp : m_windows) {
        Window& w = *wp;
        if (!w.visible || w.appear < 0.6f) continue;
        WindowHit h;
        if (HitContent(w, origin, dir, h) && h.distance < best.distance) {
            h.window = &w;
            h.zone = w.zoneAt ? w.zoneAt({h.uv.x * w.canvasW, h.uv.y * w.canvasH}) : HitZone::Content;
            if (h.zone != HitZone::None) best = h;
        }
        if (w.showChrome && (w.movable || w.resizable) && w.chromeShow > 0.5f) {
            const Pose cp = w.ChromePose();
            Vec2 local;
            const float t = RayRect(origin, dir, cp, w.widthM / 2, w.ChromeHeightM() / 2, &local);
            if (t > 0 && t < best.distance) {
                const float u = local.x / w.widthM + 0.5f;
                HitZone zone = ChromeZoneAt(w, u);
                if (zone == HitZone::Handle && ReducedChrome(w)) zone = HitZone::None;
                if (zone != HitZone::None) {
                    best.window = &w;
                    best.zone = zone;
                    best.distance = t;
                    best.uv = {u, 0.5f};
                    best.point = origin + dir * t;
                    best.normal = cp.orientation.Rotate({0, 0, 1});
                }
            }
        }
    }
    return best;
}

void WindowManager::Update(const HandRay hands[2], const Pose& head, float dt, float time, WindowHit hits[2]) {
    PurgeRemoved();
    m_controllers = false;
    for (int h = 0; h < 2; h++) {
        m_controllers = m_controllers || (hands[h].valid && !hands[h].isHand);
        if (!hands[h].gripDown) m_gripGrabbed[h] = false;
    }
    for (int h = 0; h < 2; h++) hits[h] = hands[h].valid ? Raycast(hands[h].origin, hands[h].dir) : WindowHit{};

    // Appear / disappear animations.
    for (auto& w : m_windows) w->appear = Damp(w->appear, w->visible ? 1.f : 0.f, 14.f, dt);
    // A cut-down bar fades in while a ray is on its window or where the bar is, and lingers a
    // moment after, so the ray can cross the gap from the window down to it.
    for (auto& wp : m_windows) {
        Window& w = *wp;
        bool show = !ReducedChrome(w) || m_drag.window == &w;
        for (int h = 0; h < 2 && !show && w.visible; h++) {
            show = hits[h].window == &w ||
                   (hands[h].valid && RayRect(hands[h].origin, hands[h].dir, w.ChromePose(), w.widthM / 2, w.ChromeHeightM() / 2, nullptr) > 0);
        }
        w.chromeShow = Damp(w.chromeShow, show ? 1.f : 0.f, show ? 14.f : 6.f, dt);
    }

    // ---- dragging (move / resize) ----
    if (m_drag.window) {
        const HandRay& r = hands[m_drag.hand];
        Window& w = *m_drag.window;
        if (!r.valid || !(m_drag.grip ? r.gripDown : r.triggerDown) || !w.visible) {
            const HitZone zone = m_drag.zone;
            m_drag = {};
            if (onDragEnd) onDragEnd(w, zone);
        } else if (m_drag.rigid) {
            // Held like an object in the hand: moving the controller moves it, turning the wrist
            // turns it. The stick pushes it away or pulls it in along the line from the hand
            // (farther ones faster), and sizes it about its centre.
            const Pose before = w.pose;
            Vec3& rel = m_drag.offset.position;
            const float dist = Length(rel);
            if (std::fabs(r.push) > 0.15f && dist > 1e-3f) {
                const float to = dist + r.push * dt * 1.6f * std::max(1.f, dist * 0.6f);
                rel = rel * (std::clamp(to, std::min(dist, 0.35f), std::max(dist, 8.f)) / dist);
            }
            if (w.resizable && std::fabs(r.stickX) > 0.25f)
                w.widthM = std::clamp(w.widthM * std::exp(r.stickX * dt * 1.2f), w.minWidthM, w.maxWidthM);
            const Pose target = r.aim * m_drag.offset;
            // Upright however the wrist rolls; steeply up or down it takes the head's up, as in
            // FaceTowards.
            const Vec3 fwd = target.Forward();
            const Vec3 up = std::fabs(fwd.y) > 0.9f ? head.orientation.Rotate({0, 1, 0}) : Vec3{0, 1, 0};
            const Quat upright = LookRotation(fwd, up) * Quat::AxisAngle({0, 0, 1}, w.roll);
            // Tight while it really moves, loose while it's held still, so tracking jitter doesn't
            // shake a far window. The lag is measured as an angle from the hand.
            const float lag = Length(target.position - w.pose.position) / std::max(Length(target.position - r.aim.position), 0.5f);
            const float follow = 1.f - std::exp(-std::clamp(10.f + 800.f * lag, 10.f, 30.f) * dt);
            w.pose.position = Lerp(w.pose.position, target.position, follow);
            w.pose.orientation = Slerp(w.pose.orientation, upright, follow);
            if (m_drag.group) MoveGroup(w, before);
            else FollowAnchorMove(w, before);
        } else if (m_drag.zone == HitZone::Handle) {
            const Pose before = w.pose;
            m_drag.distance = std::clamp(m_drag.distance + r.push * dt * 1.6f, 0.35f, 8.f);
            const Vec3 grab = r.origin + r.dir * m_drag.distance;
            const Quat rolled = Quat::AxisAngle({0, 0, 1}, w.roll);
            const Quat facing = FaceTowards(grab, head.position, &head.orientation) * rolled;
            const Vec3 target = grab + facing.Rotate(m_drag.offsetLocal);
            w.pose.position = Damp(w.pose.position, target, 22.f, dt);
            w.pose.orientation = Slerp(w.pose.orientation, FaceTowards(w.pose.position, head.position, &head.orientation) * rolled, Clamp01(dt * 18.f));
            FollowAnchorMove(w, before);
        } else if (m_drag.zone == HitZone::Tilt) {
            // Like a steering wheel, still facing you: the corner held follows the ray. Within 3
            // degrees of level it snaps level (the keyboard's tilt handle).
            const Quat level = w.pose.orientation * Quat::AxisAngle({0, 0, 1}, -w.roll);
            const Vec3 n = level.Rotate({0, 0, 1});
            const float denom = Dot(r.dir, n);
            if (std::fabs(denom) > 1e-5f) {
                const Vec3 p = r.origin + r.dir * (Dot(w.pose.position - r.origin, n) / denom);
                const Vec3 local = level.Conjugate().Rotate(p - w.pose.position);
                if (std::hypot(local.x, local.y) >= 0.03f) {
                    const float delta = std::remainder(std::atan2(local.y, local.x) - m_drag.angle0, 2 * kPi);
                    const float a = std::clamp(m_drag.roll0 + delta, -1.4f, 1.4f);
                    w.roll = std::fabs(a) < 3 * kPi / 180 ? 0.f : a;
                    w.pose.orientation = level * Quat::AxisAngle({0, 0, 1}, w.roll);
                }
            }
        } else {
            // Resize: measure the pointer's horizontal distance from the window centre on its plane.
            const Vec3 n = w.pose.orientation.Rotate({0, 0, 1});
            const float denom = Dot(r.dir, n);
            if (std::fabs(denom) > 1e-5f) {
                const float t = Dot(w.pose.position - r.origin, n) / denom;
                const Vec3 p = r.origin + r.dir * t;
                const Vec3 local = w.pose.orientation.Conjugate().Rotate(p - w.pose.position);
                const float span = std::max(0.05f, std::fabs(local.x));
                const float width = std::clamp(m_drag.startWidth * span / m_drag.startSpan, w.minWidthM, w.maxWidthM);
                // Keep the top edge in place while growing (feels natural, like the Quest shell).
                const float oldH = w.HeightM();
                w.widthM = Damp(w.widthM, width, 25.f, dt);
                w.pose.position = w.pose.position + w.pose.orientation.Rotate({0, (oldH - w.HeightM()) / 2, 0});
            }
        }
    } else {
        for (int h = 0; h < 2; h++) {
            const WindowHit& hit = hits[h];
            if (!hit.window) continue;
            // The grip takes hold of a window from anywhere on it (the keyboard has handles of its
            // own). A linked window's handle moves the whole group; anywhere else, just that one.
            if (hands[h].gripPressed && !hands[h].isHand && hit.zone != HitZone::None && hit.window->movable &&
                !hit.window->twoHands) {
                Window& w = *hit.window;
                m_drag = {};
                m_drag.window = &w;
                m_drag.hand = h;
                m_drag.zone = hit.zone == HitZone::Handle ? HitZone::Handle : HitZone::Content;
                m_drag.grip = m_drag.rigid = true;
                m_drag.group = hit.zone == HitZone::Handle && w.pinnable && w.pinned;
                m_drag.offset = hands[h].aim.Inverse() * w.pose;
                m_gripGrabbed[h] = true;
                m_hapticPending = true;
                m_hapticHand = h;
                break;
            }
            if (!hands[h].triggerPressed) continue;
            if (hit.zone == HitZone::Pin && hit.window->pinnable) {
                hit.window->pinned = !hit.window->pinned;
                m_hapticPending = true;
                m_hapticHand = h;
                break;
            }
            if (hit.zone == HitZone::Close && hit.window->closable) {
                m_hapticPending = true;
                m_hapticHand = h;
                if (onClose) onClose(*hit.window);
                break;
            }
            if (hit.zone == HitZone::Handle || hit.zone == HitZone::ResizeLeft || hit.zone == HitZone::ResizeRight ||
                hit.zone == HitZone::Tilt) {
                Window& w = *hit.window;
                m_drag.window = &w;
                m_drag.hand = h;
                m_drag.zone = hit.zone;
                m_drag.distance = hit.distance;
                m_drag.offsetLocal = w.pose.orientation.Conjugate().Rotate(w.pose.position - hit.point);
                m_drag.startWidth = w.widthM;
                const Vec3 local = w.pose.orientation.Conjugate().Rotate(hit.point - w.pose.position);
                m_drag.startSpan = std::max(0.05f, std::fabs(local.x));
                const Vec3 level = Quat::AxisAngle({0, 0, 1}, w.roll).Rotate(local);
                m_drag.angle0 = std::atan2(level.y, level.x);
                m_drag.roll0 = w.roll;
                // A controller holds it as the grip does; a tracked hand sweeps it along the ray.
                m_drag.grip = false;
                m_drag.rigid = hit.zone == HitZone::Handle && !hands[h].isHand && !w.twoHands;
                m_drag.group = m_drag.rigid && w.pinnable && w.pinned;
                m_drag.offset = hands[h].aim.Inverse() * w.pose;
                m_hapticPending = true;
                m_hapticHand = h;
                break;
            }
        }
    }

    // ---- pointer routing to UI windows ----
    m_pointers.clear();
    // A press is a click when it's let go, so the hand that pressed keeps the pointer until then,
    // wherever the other hand points. Otherwise, on the frame one hand lets go, the other one
    // could take over, and the press was lost (typing with one hand while the other pointed at
    // another key).
    const auto onUi = [&](int h) {
        return hits[h].window && hits[h].zone == HitZone::Content && hits[h].window->kind == WindowKind::Ui;
    };
    if (m_pressHand >= 0 && !hands[m_pressHand].triggerDown && !hands[m_pressHand].triggerReleased) m_pressHand = -1;
    int primary = -1;
    if (m_pressHand >= 0) {
        if (onUi(m_pressHand)) primary = m_pressHand;  // off every window: the release below still reaches it
    } else {
        for (int h = 1; h >= 0; h--) {  // right hand wins ties
            if (onUi(h) && (primary < 0 || hands[h].triggerDown || hands[h].triggerPressed)) primary = h;
        }
        if (primary >= 0 && hands[primary].triggerPressed) m_pressHand = primary;
    }
    if (primary >= 0 && !m_drag.window) {
        const WindowHit& hit = hits[primary];
        Window& w = *hit.window;
        PointerState p;
        p.hovering = true;
        p.pos = {hit.uv.x * w.canvasW, hit.uv.y * w.canvasH};
        p.down = hands[primary].triggerDown;
        p.pressed = hands[primary].triggerPressed;
        p.released = hands[primary].triggerReleased;
        p.scroll = -hands[primary].scroll * 900.f * dt;
        m_pointers[w.id] = p;
        m_hapticHand = primary;
    }
    // Releases must reach the window that captured the press even if the ray left it, or while
    // a window is held (a press on one, then its grip).
    for (int h = 0; h < 2; h++) {
        if (hands[h].triggerReleased && (primary != h || m_drag.window) && (m_pressHand < 0 || m_pressHand == h)) {
            for (auto& w : m_windows)
                if (w->kind == WindowKind::Ui && !m_pointers.count(w->id)) {
                    PointerState p;
                    p.released = true;
                    m_pointers[w->id] = p;
                }
        }
    }
    // Windows that point for themselves get both hands, wherever they point: a press is theirs
    // until it's let go.
    for (auto& w : m_windows) {
        if (!w->twoHands) continue;
        for (int h = 0; h < 2; h++) {
            PointerState& p = w->hands[h];
            const bool over = !m_drag.window && hits[h].window == w.get() && hits[h].zone == HitZone::Content;
            p.hovering = over;
            if (over) p.pos = {hits[h].uv.x * w->canvasW, hits[h].uv.y * w->canvasH};
            const bool wasDown = p.down;
            p.down = hands[h].valid && hands[h].triggerDown;
            p.pressed = over && hands[h].triggerPressed;
            p.released = hands[h].triggerReleased || (wasDown && !p.down);  // (or the hand went away)
            p.scroll = 0;
        }
    }
    // Chrome hover (for highlighting).
    for (auto& w : m_windows) {
        HitZone hover = HitZone::None;
        for (int h = 0; h < 2; h++)
            if (hits[h].window == w.get() && hits[h].zone != HitZone::Content) hover = hits[h].zone;
        if (m_drag.window == w.get()) hover = m_drag.zone == HitZone::Content ? HitZone::None : m_drag.zone;
        if (m_chromeHover[w->id] != hover) {
            m_chromeHover[w->id] = hover;
            if (hover != HitZone::None) {
                m_hapticPending = true;
            }
        }
    }
    (void)time;
}

void WindowManager::SortForDrawing(const Vec3& head) {
    // Last frame's order first, then any new windows.
    std::vector<Window*> order;
    for (const std::string& id : m_orderIds)
        if (Window* w = Find(id); w && w->appear > 0.01f) order.push_back(w);
    for (auto& w : m_windows)
        if (w->appear > 0.01f && std::find(order.begin(), order.end(), w.get()) == order.end()) order.push_back(w.get());
    std::vector<float> d(order.size());
    for (size_t i = 0; i < order.size(); i++) d[i] = Length(order[i]->pose.position - head);
    // Swaps neighbours only when the later one is farther by more than a margin; a handful of
    // windows, so a bubble sort.
    constexpr float kMargin = 0.02f;
    for (bool swapped = true; swapped;) {
        swapped = false;
        for (size_t i = 0; i + 1 < order.size(); i++) {
            if (d[i + 1] > d[i] + kMargin) {
                std::swap(order[i], order[i + 1]);
                std::swap(d[i], d[i + 1]);
                swapped = true;
            }
        }
    }
    m_order = order;
    m_orderIds.clear();
    for (Window* w : order) m_orderIds.push_back(w->id);
}

}  // namespace rv
