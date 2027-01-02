#include "window.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rv {

namespace {

// A follower receives a new delta every drag frame. Roundoff in the quaternion
// product accumulates until OpenXR rejects the chrome quad and the entire frame.
void ApplyWindowDelta(Window& w, const Pose& delta) {
    w.pose = delta * w.pose;
    w.pose.orientation = Normalize(w.pose.orientation);
}

SnapWindowDesc ToSnapDesc(const Window& w, float overrideWidthM = -1.0f) {
    SnapWindowDesc d;
    d.pose = w.pose;
    d.widthM = overrideWidthM > 0.0f ? overrideWidthM : w.widthM;
    d.aspect = w.aspect;
    d.minWidthM = w.minWidthM;
    d.maxWidthM = w.maxWidthM;
    // A linked window's radius follows its width (MoveCluster), so at another width it has another radius.
    d.curveRadius = w.curveRadius;
    if (w.snapGroup > 0 && w.curveRadius > 0.0f && w.widthM > 1e-4f) d.curveRadius *= d.widthM / w.widthM;
    d.snapGroup = w.snapGroup;
    d.visible = w.visible && !w.removed;
    return d;
}

void ComputeEdgePairSeam(const Window& a, const Window& b, Vec3& outA, Vec3& outB) {
    const Vec3 mid = (a.pose.position + b.pose.position) * 0.5f;
    const Vec3 sep = b.pose.position - a.pose.position;
    const bool horizontal = std::fabs(Dot(sep, a.pose.Right())) >= std::fabs(Dot(sep, a.pose.Up()));
    if (horizontal) {
        const Vec3 dir = a.pose.Up();
        const float half = std::min(a.HeightM(), b.HeightM()) * 0.5f;
        outA = mid - dir * half;
        outB = mid + dir * half;
    } else {
        const Vec3 dir = a.pose.Right();
        const float half = std::min(a.widthM, b.widthM) * 0.5f;
        outA = mid - dir * half;
        outB = mid + dir * half;
    }
}

}  // namespace

Pose Window::ChromePose() const {
    const float gap = ChromeGapM() + ChromeHeightM() * 0.5f;
    if (SideChrome()) {
        const int side = chromeEdge == ChromeEdge::Right ? 1 : -1;
        Pose edge;
        detail::HorizontalEdgeFrame(ToSnapDesc(*this), widthM, side, edge.position, edge.orientation);
        return {edge.orientation * Quat::AxisAngle({0, 0, 1}, side * kPi * 0.5f),
                edge.Transform({side * gap, 0, 0})};
    }
    const float y = HeightM() * 0.5f + gap;
    return {pose.orientation, pose.Transform({0, chromeEdge == ChromeEdge::Top ? y : -y, 0})};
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
    w->recenterable = kind == WindowKind::Video;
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
        ApplyWindowDelta(*w, delta);
    }
}

void WindowManager::MoveCluster(Window& mover, const Pose& before, float widthBefore, const Window* skip) {
    if (mover.snapGroup <= 0) return;
    // A follower can become the next grab's reference frame. Without unit rotations
    // its conjugate isn't its inverse and switching grips amplifies the error.
    const Quat rotation = Normalize(mover.pose.orientation * before.orientation.Conjugate());
    const float scale = widthBefore > 1e-4f ? (mover.widthM / widthBefore) : 1.0f;
    const bool scaled = std::fabs(scale - 1.0f) > 1e-5f;
    // One rigid curved body: every radius scales with the size, so the screens keep meeting
    // tangentially at their seams.
    if (scaled && mover.curveRadius > 0.0f) mover.curveRadius *= scale;
    for (auto& wp : m_windows) {
        Window* m = wp.get();
        if (m == &mover || m == skip || m->removed || m->snapGroup != mover.snapGroup) continue;
        const Vec3 offset = rotation.Rotate(m->pose.position - before.position);
        m->pose.position = mover.pose.position + offset * scale;
        m->pose.orientation = Normalize(rotation * m->pose.orientation);
        if (scaled) {
            const float oldW = m->widthM;
            m->widthM = std::clamp(m->widthM * scale, m->minWidthM, m->maxWidthM);
            if (m->curveRadius > 0.0f && oldW > 1e-4f) m->curveRadius *= m->widthM / oldW;
        }
    }
}

Window* WindowManager::Find(const std::string& id) {
    for (auto& w : m_windows)
        if (w->id == id && !w->removed) return w.get();
    return nullptr;
}

const Window* WindowManager::Find(const std::string& id) const {
    for (auto& w : m_windows)
        if (w->id == id && !w->removed) return w.get();
    return nullptr;
}

bool WindowManager::IsLinked(const Window& w) const {
    if (w.snapGroup <= 0 || w.removed) return false;
    int count = 0;
    for (const auto& wp : m_windows) {
        if (!wp->removed && wp->snapGroup == w.snapGroup) {
            if (++count >= 2) return true;
        }
    }
    return false;
}

void WindowManager::UnlinkWindow(Window& w) {
    if (w.snapGroup <= 0) return;
    const int oldGroup = w.snapGroup;
    w.snapGroup = 0;
    std::vector<Window*> survivors;
    for (auto& wp : m_windows) {
        if (!wp->removed && wp->snapGroup == oldGroup) survivors.push_back(wp.get());
    }
    if (survivors.size() == 1) survivors[0]->snapGroup = 0;
    if (onSnapChange) onSnapChange();
}

std::vector<Window*> WindowManager::ClusterMembers(const Window& w) const {
    std::vector<Window*> members;
    if (w.removed) return members;
    if (w.snapGroup <= 0) {
        members.push_back(const_cast<Window*>(&w));
        return members;
    }
    for (const auto& wp : m_windows) {
        if (!wp->removed && wp->snapGroup == w.snapGroup) members.push_back(wp.get());
    }
    if (members.empty()) members.push_back(const_cast<Window*>(&w));
    return members;
}

void WindowManager::AnimateWindowTo(Window& w, const Pose& targetPose, float targetWidthM, float durationS,
                                    float targetCurveRadius) {
    const float clampedW = std::clamp(targetWidthM, w.minWidthM, w.maxWidthM);
    const float radius = targetCurveRadius >= 0.0f ? targetCurveRadius : w.curveRadius;
    m_anims.erase(std::remove_if(m_anims.begin(), m_anims.end(),
                                 [&](const WindowAnim& a) { return a.window == &w; }),
                  m_anims.end());
    if (durationS <= 0.0f) {
        w.pose = targetPose;
        w.widthM = clampedW;
        w.curveRadius = radius;
        return;
    }
    WindowAnim a;
    a.window = &w;
    a.startPose = w.pose;
    a.targetPose = targetPose;
    a.startWidth = w.widthM;
    a.targetWidth = clampedW;
    a.startRadius = w.curveRadius;
    a.targetRadius = radius;
    a.duration = durationS;
    m_anims.push_back(a);
}

// Take over the final layout as a unit, before recording the new grab offset.
// Otherwise a follower still snapping or recentering overwrites the drag each frame.
void WindowManager::FinishClusterAnimations(const Window& w) {
    if (w.snapGroup <= 0) return;
    std::erase_if(m_anims, [&](const WindowAnim& a) {
        if (a.window->snapGroup != w.snapGroup) return false;
        a.window->pose = a.targetPose;
        a.window->widthM = a.targetWidth;
        a.window->curveRadius = a.targetRadius;
        return true;
    });
}

float WindowManager::SettledCurveRadius(const Window& w) const {
    for (const auto& a : m_anims)
        if (a.window == &w) return a.targetRadius;
    return w.curveRadius;
}

SnapWindowDesc WindowManager::SettledSnapDesc(const Window& w) const {
    auto d = ToSnapDesc(w);
    d.pose = SettledPose(w);
    d.widthM = SettledWidthM(w);
    d.curveRadius = SettledCurveRadius(w);
    return d;
}

Pose WindowManager::ViewFrame(const std::vector<Window*>& members) const {
    std::vector<SnapWindowDesc> descs;
    for (const Window* m : members) {
        if (!m || m->removed) continue;
        descs.push_back(SettledSnapDesc(*m));
    }
    return ClusterViewFrame(descs);
}

Pose WindowManager::SettledPose(const Window& w) const {
    for (const auto& a : m_anims)
        if (a.window == &w) return a.targetPose;
    return w.pose;
}

float WindowManager::SettledWidthM(const Window& w) const {
    for (const auto& a : m_anims)
        if (a.window == &w) return a.targetWidth;
    return w.widthM;
}

std::vector<SnapVisual> WindowManager::SnapVisuals() const {
    std::vector<SnapVisual> visuals;
    if (m_snapPreview.active) {
        const float pulse = 0.84f + 0.16f * std::sin(m_snapVisualTime * 9.0f);
        visuals.push_back({true, m_snapPreview.seamA, m_snapPreview.seamB, Color(0.20f, 0.86f, 1.0f, 0.96f), pulse});
    }
    if (m_pullApart.pullWindow) {
        const float t = Clamp01(m_pullApart.pullDist / kDetachPullM);
        const Color warnColor(1.0f, Lerp(0.62f, 0.16f, t), 0.12f, 0.95f);
        visuals.push_back({true, m_pullApart.seamA, m_pullApart.seamB, warnColor, 0.45f + 0.55f * t});
    }
    if (m_snapFlashTimer > 0.0f && m_snapFlashDuration > 0.0f) {
        const float k = Clamp01(m_snapFlashTimer / m_snapFlashDuration);
        visuals.push_back({true, m_snapFlashA, m_snapFlashB, m_snapFlashColor.WithAlpha(k), k});
    }
    return visuals;
}

void WindowManager::SetSnapEnabled(bool enabled) {
    if (enabled == m_snapEnabled) return;
    m_snapEnabled = enabled;
    if (enabled) return;
    m_snapPreview = {};
    m_pullApart = {};
    m_drag.cluster = false;
    m_drag.detachIgnore.clear();
    bool any = false;
    for (auto& wp : m_windows) {
        if (wp->snapGroup > 0) {
            wp->snapGroup = 0;
            any = true;
        }
    }
    if (any && onSnapChange) onSnapChange();
}

float WindowManager::ScaleCluster(Window& w, float k, const Vec3& pivot) {
    const std::vector<Window*> members = ClusterMembers(w);
    float lo = 0.0f, hi = 1e9f;
    for (const Window* m : members) {
        if (m->widthM <= 1e-4f) continue;
        lo = std::max(lo, m->minWidthM / m->widthM);
        hi = std::min(hi, m->maxWidthM / m->widthM);
    }
    k = std::clamp(k, std::min(lo, 1.0f), std::max(hi, 1.0f));
    if (std::fabs(k - 1.0f) < 1e-6f) return 1.0f;
    for (Window* m : members) {
        m->widthM *= k;
        if (m->curveRadius > 0.0f) m->curveRadius *= k;
        m->pose.position = pivot + (m->pose.position - pivot) * k;
    }
    return k;
}

void WindowManager::UpdateSnapPreview(Window& w, Pose& targetPose, float& desiredWidth, const Vec3& headPos) {
    if (!m_snapEnabled) {
        m_snapPreview = {};
        return;
    }
    SnapWindowDesc movingTarget = ToSnapDesc(w, m_drag.unpreviewedWidthM);
    movingTarget.pose = targetPose;
    for (auto it = m_drag.detachIgnore.begin(); it != m_drag.detachIgnore.end();) {
        Window* ig = *it;
        if (!ig || ig->removed || !FindBestSnapCandidate(movingTarget, {ToSnapDesc(*ig)}, headPos).active) {
            it = m_drag.detachIgnore.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<Window*> candPtrs;
    std::vector<SnapWindowDesc> candDescs;
    int preferredIdx = -1;
    for (auto& wp : m_windows) {
        if (wp.get() == &w || wp->removed || !wp->visible || wp->kind != WindowKind::Video) continue;
        if (w.snapGroup > 0 && wp->snapGroup == w.snapGroup) continue;
        if (std::find(m_drag.detachIgnore.begin(), m_drag.detachIgnore.end(), wp.get()) != m_drag.detachIgnore.end())
            continue;
        if (m_snapPreview.active && m_snapPreview.target == wp.get()) preferredIdx = int(candPtrs.size());
        candPtrs.push_back(wp.get());
        candDescs.push_back(SettledSnapDesc(*wp));
    }
    const SnapCandidate cand = FindBestSnapCandidate(
        movingTarget, candDescs, headPos, preferredIdx, preferredIdx >= 0 ? m_snapPreview.edge : SnapEdge::None);
    if (cand.active && cand.targetIndex >= 0 && cand.targetIndex < int(candPtrs.size())) {
        Window* tgtPtr = candPtrs[cand.targetIndex];
        const bool newlyEngaged =
            !m_snapPreview.active || m_snapPreview.target != tgtPtr || m_snapPreview.edge != cand.edge;
        m_snapPreview.active = true;
        m_snapPreview.target = tgtPtr;
        m_snapPreview.edge = cand.edge;
        m_snapPreview.snappedPose = cand.snappedPose;
        m_snapPreview.snappedWidthM = cand.snappedWidthM;
        m_snapPreview.snappedCurveRadius = cand.snappedCurveRadius;
        m_snapPreview.seamA = cand.seamA;
        m_snapPreview.seamB = cand.seamB;
        if (newlyEngaged) TriggerHaptic(m_drag.hand, 0.26f, 0.020f);
        // Strong tactile magnetic detent pull toward the snapped pose & width while detection still
        // runs on the raw hand pose so pulling away releases cleanly.
        targetPose.position = Lerp(targetPose.position, cand.snappedPose.position, 0.68f);
        targetPose.orientation = Slerp(targetPose.orientation, cand.snappedPose.orientation, 0.68f);
        desiredWidth = Lerp(m_drag.unpreviewedWidthM, cand.snappedWidthM, 0.65f);
    } else {
        m_snapPreview = {};
    }
}

void WindowManager::CancelDrag() {
    m_drag = {};
    m_snapPreview = {};
    m_pullApart = {};
    m_gripGrabbed[0] = m_gripGrabbed[1] = false;
}

// Removal is deferred: a window can be removed from inside another window's content
// (for example the Disconnect button), while the window list is being iterated. The
// window is hidden right away and freed at the start of the next Update().
void WindowManager::Remove(const std::string& id) {
    for (auto& w : m_windows) {
        if (w->id != id || w->removed) continue;
        if (m_drag.window == w.get()) {
            m_drag = {};
            m_snapPreview = {};
        }
        if (m_pullApart.anchor == w.get() || m_pullApart.pullWindow == w.get()) m_pullApart = {};
        if (m_snapPreview.target == w.get()) m_snapPreview = {};
        m_anims.erase(std::remove_if(m_anims.begin(), m_anims.end(),
                                     [&](const WindowAnim& a) { return a.window == w.get(); }),
                      m_anims.end());
        if (w->snapGroup > 0) UnlinkWindow(*w);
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

void WindowManager::TriggerHaptic(int hand, float strength, float duration) {
    m_hapticPending = true;
    m_hapticHand = hand;
    m_hapticStrength = strength;
    m_hapticDuration = duration;
}

Window* WindowManager::ResolveGrabTarget(Window* w) {
    if (!w || w->removed) return nullptr;
    if (w->grabProxy && !w->grabProxy->removed) return w->grabProxy;
    if (!w->grabRedirectId.empty()) {
        if (Window* r = Find(w->grabRedirectId)) return r;
    }
    return w;
}

Quat WindowManager::FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation,
                                const Vec3* refUp) {
    const Vec3 f = Normalize(position - target);
    Vec3 up{0, 1, 0};
    if (std::fabs(f.y) > 0.8f) {
        if (refUp) {
            up = ParallelTransportUp(f, *refUp);
        } else {
            const Vec3 hint = headOrientation ? headOrientation->Rotate({0, 1, 0}) : Vec3{0, 0, -1};
            up = ParallelTransportUp(f, hint);
        }
    }
    return LookRotation(f, up);
}

Pose WindowManager::PlaceInFront(const Pose& head, float distance, float yawOffsetDeg, float heightOffset,
                                 float pitchDeg) {
    // Horizontally in front of a user sitting or standing, along the gaze when they look steeply
    // up or down (lying down, > ~53 deg), so the window is where they are looking.
    Vec3 fwd = head.Forward();
    const bool steep = std::fabs(fwd.y) > 0.8f;
    if (!steep) fwd.y = 0;
    fwd = Normalize(fwd);
    const Vec3 up = steep ? head.orientation.Rotate({0, 1, 0}) : Vec3{0, 1, 0};
    const Quat yaw = Quat::AxisAngle(up, -yawOffsetDeg * kPi / 180.0f);
    const Vec3 dir = yaw.Rotate(fwd);
    const float pitch = pitchDeg * kPi / 180.0f;
    const Vec3 pos = head.position + dir * (distance * std::cos(pitch)) + up * (heightOffset + distance * std::sin(pitch));
    return {FaceTowards(pos, head.position, &head.orientation), pos};
}

// The saved layout only records group membership. Derive occupied edges in the
// screens' own frames so the controls stay put when the stack rotates or scales.
void WindowManager::UpdateChromeEdges() {
    for (auto& wp : m_windows) {
        Window& w = *wp;
        w.chromeEdge = ChromeEdge::Bottom;
        if (!w.visible || w.snapGroup <= 0 || !w.showChrome) continue;
        const auto a = SettledSnapDesc(w);
        const auto occupied = [&](SnapEdge edge) {
            for (const auto& other : m_windows) {
                if (other == wp || !other->visible || other->removed || other->snapGroup != w.snapGroup) continue;
                const auto m = detail::MeasureSnapEdges(a, SettledSnapDesc(*other), edge);
                if (m.overlapFrac > 0 && m.lateralM < w.ChromeGapM() + w.ChromeHeightM() &&
                    m.depthM < kSnapDetectDepthM) return true;
            }
            return false;
        };
        if (!occupied(SnapEdge::BottomToTop)) continue;
        if (!occupied(SnapEdge::TopToBottom)) w.chromeEdge = ChromeEdge::Top;
        else w.chromeEdge = occupied(SnapEdge::RightToLeft) ? ChromeEdge::Left : ChromeEdge::Right;
    }
}

std::vector<ChromeButton> WindowManager::ChromeButtons(const Window& w) const {
    std::vector<ChromeButton> out;
    if (w.recenterable) out.push_back({HitZone::Recenter, "center_focus_strong", false, false});
    if (w.kind == WindowKind::Video && IsLinked(w)) out.push_back({HitZone::Unlink, "link", true, true});
    if (w.closable) out.push_back({HitZone::Close, "close", true, false});
    return out;
}

ChromePillLayout WindowManager::ComputeChromeLayout(const Window& w) const {
    ChromePillLayout layout;
    const auto buttons = ChromeButtons(w);
    const bool wantHandle = !ReducedChrome(w) && w.movable;
    const float s = w.ChromeScale();
    const float halfW = w.ChromeSpanM() * 0.5f;
    const float resizeW = w.resizable ? std::min(0.065f * s, w.ChromeSpanM() * 0.14f) : 0.0f;
    layout.resizeWidthM = resizeW;
    layout.resizeLeftX1 = -halfW + resizeW;
    layout.resizeRightX0 = halfW - resizeW;
    layout.hasHandle = wantHandle;

    if (!wantHandle && buttons.empty()) return layout;

    const float kSlotW = 0.056f * s;
    const float kSlotGap = 0.004f * s;
    const float kPadX = 0.012f * s;
    const float kPanelMargin = 0.016f * s;

    const float availW = std::max(0.12f, w.ChromeSpanM() - 2.0f * resizeW - 0.012f);
    float handleW = wantHandle ? (buttons.empty() ? std::min(0.16f * s, availW * 0.65f)
                                                  : std::min(0.092f * s, availW * 0.30f))
                               : 0.0f;

    struct Slot {
        ChromeButton btn;
        float w = 0.0f;
    };
    std::vector<Slot> slots;
    const size_t split = wantHandle ? (buttons.size() / 2) : buttons.size();
    for (size_t i = 0; i < split; i++) slots.push_back({buttons[i], kSlotW});
    if (wantHandle) slots.push_back({ChromeButton{HitZone::Handle, nullptr, false, false}, handleW});
    for (size_t i = split; i < buttons.size(); i++) slots.push_back({buttons[i], kSlotW});

    float gap = kSlotGap;
    float pad = kPadX;
    float slotsSum = 0.0f;
    for (const auto& s : slots) slotsSum += s.w;
    const float gapsSum = slots.size() > 1 ? gap * float(slots.size() - 1) : 0.0f;
    const float rawPillW = 2.0f * pad + slotsSum + gapsSum;
    if (rawPillW > availW && rawPillW > 1e-4f) {
        const float scale = availW / rawPillW;
        for (auto& s : slots) s.w *= scale;
        gap *= scale;
        pad *= scale;
        slotsSum *= scale;
    }

    const float finalGapsSum = slots.size() > 1 ? gap * float(slots.size() - 1) : 0.0f;
    const float pillW = 2.0f * pad + slotsSum + finalGapsSum;
    layout.pillX0 = -pillW * 0.5f;
    layout.pillX1 = +pillW * 0.5f;
    layout.pillPanelWidthM = pillW + kPanelMargin;

    float x = layout.pillX0 + pad;
    for (size_t i = 0; i < slots.size(); i++) {
        const float wSlot = slots[i].w;
        const float x0 = x - (i == 0 ? pad * 0.5f : gap * 0.5f);
        const float x1 = x + wSlot + (i + 1 == slots.size() ? pad * 0.5f : gap * 0.5f);
        layout.items.push_back(
            ChromeItem{slots[i].btn.zone, slots[i].btn.icon, x0, x1, x + wSlot * 0.5f, slots[i].btn.danger, slots[i].btn.active});
        x += wSlot + gap;
    }
    return layout;
}

HitZone WindowManager::ChromeZoneAt(const Window& w, float u) const {
    if (u < 0.0f || u > 1.0f) return HitZone::None;
    const float localX = (u - 0.5f) * w.ChromeSpanM();
    const ChromePillLayout layout = ComputeChromeLayout(w);
    for (const auto& item : layout.items) {
        if (localX >= item.x0 && localX <= item.x1) return item.zone;
    }
    if (w.resizable) {
        if (localX <= layout.resizeLeftX1) return HitZone::ResizeLeft;
        if (localX >= layout.resizeRightX0) return HitZone::ResizeRight;
    }
    return HitZone::None;
}

bool WindowManager::HasVisibleChrome(const Window& w) const {
    if (!w.showChrome) return false;
    return (!ReducedChrome(w) && w.movable) || !ChromeButtons(w).empty() || w.resizable;
}

Pose WindowManager::ResizeCornerPose(const Window& w, bool left, float cornerWidthM) const {
    const Pose bar = w.ChromePose();
    const float side = left ? -1.0f : +1.0f;
    if (!w.SideChrome() && w.curveRadius > 0.0f) {
        Pose edge;
        detail::HorizontalEdgeFrame(ToSnapDesc(w), w.widthM, left ? -1 : 1, edge.position, edge.orientation);
        return {edge.orientation, edge.Transform({-side * cornerWidthM * 0.5f, 0, 0}) + (bar.position - w.pose.position)};
    }
    const float x = side * (w.ChromeSpanM() - cornerWidthM) * 0.5f;
    return {bar.orientation, bar.Transform({x, 0, 0})};
}

// Ray against a window's content (flat or cylindrical).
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

WindowHit WindowManager::Raycast(const Vec3& origin, const Vec3& dir) const {
    WindowHit best;
    for (const auto& wp : m_windows) {
        Window& w = *wp;
        if (!w.visible || w.appear < 0.6f) continue;
        WindowHit h;
        if (HitContent(w, origin, dir, h) && h.distance < best.distance) {
            h.window = &w;
            h.zone = w.zoneAt ? w.zoneAt({h.uv.x * w.canvasW, h.uv.y * w.canvasH}) : HitZone::Content;
            if (h.zone != HitZone::None) best = h;
        }
        if (HasVisibleChrome(w) && w.chromeShow > 0.5f) {
            const ChromePillLayout layout = ComputeChromeLayout(w);
            const float halfH = w.ChromeHeightM() * 0.5f;
            if (!layout.items.empty()) {
                const Pose cp = w.ChromePose();
                Vec2 local;
                const float pillHalfW = (layout.pillX1 - layout.pillX0) * 0.5f;
                const float t = RayRect(origin, dir, cp, pillHalfW, halfH, &local);
                if (t > 0 && t < best.distance) {
                    HitZone zone = HitZone::None;
                    for (const auto& item : layout.items) {
                        if (local.x >= item.x0 && local.x <= item.x1) {
                            zone = item.zone;
                            break;
                        }
                    }
                    if (zone != HitZone::None) {
                        best.window = &w;
                        best.zone = zone;
                        best.distance = t;
                        best.uv = {local.x / w.ChromeSpanM() + 0.5f, 0.5f};
                        best.point = origin + dir * t;
                        best.normal = cp.orientation.Rotate({0, 0, 1});
                    }
                }
            }
            if (w.resizable) {
                const float resizeW = layout.resizeWidthM;
                for (bool left : {true, false}) {
                    const Pose rp = ResizeCornerPose(w, left, resizeW);
                    Vec2 local;
                    const float t = RayRect(origin, dir, rp, resizeW * 0.5f, halfH, &local);
                    if (t > 0 && t < best.distance) {
                        best.window = &w;
                        best.zone = left ? HitZone::ResizeLeft : HitZone::ResizeRight;
                        best.distance = t;
                        best.uv = {left ? (0.02f) : (0.98f), 0.5f};
                        best.point = origin + dir * t;
                        best.normal = rp.orientation.Rotate({0, 0, 1});
                    }
                }
            }
        }
    }
    return best;
}

void WindowManager::Update(const HandRay hands[2], const Pose& head, float dt, float time, WindowHit hits[2]) {
    PurgeRemoved();
    UpdateChromeEdges();
    m_controllers = false;
    for (int h = 0; h < 2; h++) {
        m_controllers = m_controllers || (hands[h].valid && !hands[h].isHand);
        if (!hands[h].gripDown) m_gripGrabbed[h] = false;
    }
    for (int h = 0; h < 2; h++) hits[h] = hands[h].valid ? Raycast(hands[h].origin, hands[h].dir) : WindowHit{};

    m_snapFlashTimer = std::max(0.0f, m_snapFlashTimer - dt);
    m_snapVisualTime = time;

    // Appear / disappear animations.
    for (auto& w : m_windows) w->appear = Damp(w->appear, w->visible ? 1.f : 0.f, 14.f, dt);

    // Chrome fades in smoothly ONLY when a ray hovers the window or its chrome area (or while resizing)
    // on controllers, and stays hidden otherwise; tracked hands keep chrome visible on movable/resizable
    // windows. Windows with no remaining chrome elements (e.g. dock/stats/vr-overlay on controllers)
    // fade chromeShow cleanly to 0.
    for (auto& wp : m_windows) {
        Window& w = *wp;
        bool show = false;
        if (w.visible && HasVisibleChrome(w)) {
            if (!m_controllers) {
                show = true;
            } else {
                const bool resizing = m_drag.window == &w &&
                                      (m_drag.zone == HitZone::ResizeLeft || m_drag.zone == HitZone::ResizeRight);
                show = resizing;
                const ChromePillLayout layout = ComputeChromeLayout(w);
                const float resizeW = layout.resizeWidthM;
                for (int h = 0; h < 2 && !show; h++) {
                    if (!hands[h].valid) continue;
                    show = hits[h].window == &w ||
                           RayRect(hands[h].origin, hands[h].dir, w.ChromePose(), w.ChromeSpanM() * 0.5f,
                                   w.ChromeHeightM() * 0.65f, nullptr) > 0;
                    if (!show && w.resizable && w.curveRadius > 0.0f) {
                        show = RayRect(hands[h].origin, hands[h].dir, ResizeCornerPose(w, true, resizeW),
                                       resizeW * 0.5f, w.ChromeHeightM() * 0.65f, nullptr) > 0 ||
                               RayRect(hands[h].origin, hands[h].dir, ResizeCornerPose(w, false, resizeW),
                                       resizeW * 0.5f, w.ChromeHeightM() * 0.65f, nullptr) > 0;
                    }
                }
            }
        }
        w.chromeShow = Damp(w.chromeShow, show ? 1.f : 0.f, show ? 14.f : 6.f, dt);
    }

    // ---- Two-hand pull-apart check & update ----
    if (m_drag.window && m_drag.grip && !m_pullApart.pullWindow && IsLinked(*m_drag.window)) {
        const int h1 = 1 - m_drag.hand;
        if (hands[h1].valid && !hands[h1].isHand && hands[h1].gripPressed && hits[h1].window) {
            Window* t1 = ResolveGrabTarget(hits[h1].window);
            if (t1 && t1 != m_drag.window && t1->visible && t1->movable && t1->snapGroup > 0 &&
                t1->snapGroup == m_drag.window->snapGroup) {
                m_pullApart.anchor = m_drag.window;
                m_pullApart.pullWindow = t1;
                m_pullApart.hand = h1;
                m_pullApart.aimOffset = hands[h1].aim.Inverse() * t1->pose;
                m_pullApart.clusterRelPose = m_drag.window->pose.Inverse() * t1->pose;
                m_pullApart.pullDist = 0.0f;
                m_pullApart.hapticWarned = false;
                ComputeEdgePairSeam(*m_drag.window, *t1, m_pullApart.seamA, m_pullApart.seamB);
                m_gripGrabbed[h1] = true;
                m_snapPreview = {};
                TriggerHaptic(h1, 0.14f, 0.012f);
            }
        }
    }

    // ---- dragging (move / resize / tilt) ----
    if (m_drag.window) {
        const HandRay& r = hands[m_drag.hand];
        Window& w = *m_drag.window;
        if (!r.valid || !(m_drag.grip ? r.gripDown : r.triggerDown) || !w.visible) {
            const HitZone zone = m_drag.zone;
            if (m_pullApart.pullWindow) {
                if (!m_pullApart.pullWindow->removed && m_pullApart.pullWindow->visible) {
                    AnimateWindowTo(*m_pullApart.pullWindow, w.pose * m_pullApart.clusterRelPose,
                                    m_pullApart.pullWindow->widthM, 0.14f);
                }
                m_pullApart = {};
            }
            const bool snapCapableDrag = m_drag.rigid || zone == HitZone::Handle;
            if (snapCapableDrag && m_snapPreview.active && m_snapPreview.target && !m_snapPreview.target->removed) {
                Window& tgt = *m_snapPreview.target;
                const Pose snappedPose = m_snapPreview.snappedPose;
                const float snappedW = m_snapPreview.snappedWidthM;
                const Pose rigidDelta = snappedPose * w.pose.Inverse();
                const float scale = w.widthM > 1e-4f ? (snappedW / w.widthM) : 1.0f;
                const int oldGroup = w.snapGroup;
                // Groups restored from saved layouts keep their ids: a fresh one goes past them all.
                for (const auto& wp : m_windows) m_nextSnapGroup = std::max(m_nextSnapGroup, wp->snapGroup + 1);
                const int newGroup = tgt.snapGroup > 0 ? tgt.snapGroup : (oldGroup > 0 ? oldGroup : m_nextSnapGroup++);
                tgt.snapGroup = newGroup;

                std::vector<Window*> movedMembers;
                if (oldGroup > 0) {
                    for (auto& wp : m_windows) {
                        if (wp.get() != &w && !wp->removed && wp->snapGroup == oldGroup) {
                            wp->snapGroup = newGroup;
                            movedMembers.push_back(wp.get());
                        }
                    }
                }
                w.snapGroup = newGroup;

                for (Window* m : movedMembers) {
                    Pose mp = rigidDelta * m->pose;
                    mp.position = snappedPose.position + (mp.position - snappedPose.position) * scale;
                    const float mw = std::clamp(m->widthM * scale, m->minWidthM, m->maxWidthM);
                    const float mr = m->widthM > 1e-4f ? m->curveRadius * (mw / m->widthM) : m->curveRadius;
                    AnimateWindowTo(*m, mp, mw, 0.16f, mr);
                }
                AnimateWindowTo(w, snappedPose, snappedW, 0.16f, m_snapPreview.snappedCurveRadius);
                UpdateChromeEdges();

                m_snapFlashA = m_snapPreview.seamA;
                m_snapFlashB = m_snapPreview.seamB;
                m_snapFlashColor = Color(0.72f, 0.96f, 1.0f, 1.0f);
                m_snapFlashDuration = 0.35f;
                m_snapFlashTimer = m_snapFlashDuration;
                TriggerHaptic(m_drag.hand, 0.48f, 0.035f);
                m_snapPreview = {};
                m_drag = {};
                if (onSnapChange) onSnapChange();
                if (onDragEnd) onDragEnd(w, zone);
            } else {
                if (snapCapableDrag && w.kind == WindowKind::Video && !m_snapPreview.active) {
                    const Pose before = w.pose;
                    const float widthBefore = w.widthM;
                    w.widthM = m_drag.unpreviewedWidthM;
                    if (m_drag.cluster) MoveCluster(w, before, widthBefore);
                }
                m_snapPreview = {};
                m_drag = {};
                if (onDragEnd) onDragEnd(w, zone);
            }
        } else if (m_drag.rigid) {
            // One-hand detach while gripping a linked screen.
            bool detachedThisFrame = false;
            if (m_drag.grip && r.detachPressed && IsLinked(w)) {
                detachedThisFrame = true;
                m_drag.detachIgnore.clear();
                for (Window* m : ClusterMembers(w)) {
                    if (m != &w) {
                        m_drag.detachIgnore.push_back(m);
                        if (m_snapFlashTimer <= 0.0f) ComputeEdgePairSeam(w, *m, m_snapFlashA, m_snapFlashB);
                    }
                }
                m_snapFlashColor = Color(1.0f, 0.58f, 0.18f, 1.0f);
                m_snapFlashDuration = 0.30f;
                m_snapFlashTimer = m_snapFlashDuration;
                UnlinkWindow(w);
                m_drag.cluster = false;
                m_pullApart = {};
                TriggerHaptic(m_drag.hand, 0.40f, 0.025f);
            }

            // A linked cluster sized with the stick grows and shrinks about its own middle (the seam
            // for two screens), not about the screen held, so neither side runs off sideways. The
            // hold follows: the held screen's target is scaled about the same point.
            const bool clusterStick = m_drag.cluster && !m_pullApart.pullWindow && w.resizable &&
                                      std::fabs(r.stickX) > 0.25f;
            if (clusterStick) {
                const Vec3 pivot = ViewFrame(ClusterMembers(w)).position;
                const float k = ScaleCluster(w, std::exp(r.stickX * dt * 1.2f), pivot);
                Pose held = r.aim * m_drag.offset;
                held.position = pivot + (held.position - pivot) * k;
                m_drag.offset = r.aim.Inverse() * held;
                m_drag.unpreviewedWidthM *= k;
            }

            const Pose before = w.pose;
            const float widthBefore = w.widthM;

            Vec3& rel = m_drag.offset.position;
            const float dist = Length(rel);
            if (std::fabs(r.push) > 0.15f && dist > 1e-3f) {
                const float to = dist + r.push * dt * 1.6f * std::max(1.f, dist * 0.6f);
                rel = rel * (std::clamp(to, std::min(dist, 0.35f), std::max(dist, 8.f)) / dist);
            }
            if (!m_drag.cluster && w.resizable && std::fabs(r.stickX) > 0.25f) {
                m_drag.unpreviewedWidthM =
                    std::clamp(m_drag.unpreviewedWidthM * std::exp(r.stickX * dt * 1.2f), w.minWidthM, w.maxWidthM);
            }

            Pose target = r.aim * m_drag.offset;
            float computedRoll = w.roll;
            target.orientation =
                ApplySixDofRollSnap(target.orientation, m_drag.rollSnapped, &computedRoll, m_levelSnapEnabled);
            if (std::fabs(target.Forward().y) < kOverheadThreshold) w.roll = computedRoll;

            float desiredWidth = m_drag.unpreviewedWidthM;

            // Magnetic screen-to-screen snap preview (Video windows, not during two-hand pull-apart or detach frame).
            if (w.kind == WindowKind::Video && !m_pullApart.pullWindow && !detachedThisFrame) {
                UpdateSnapPreview(w, target, desiredWidth, head.position);
            } else {
                m_snapPreview = {};
            }

            const float lag =
                Length(target.position - w.pose.position) / std::max(Length(target.position - r.aim.position), 0.5f);
            const float follow = 1.f - std::exp(-std::clamp(10.f + 800.f * lag, 10.f, 30.f) * dt);
            w.pose.position = Lerp(w.pose.position, target.position, follow);
            w.pose.orientation = Slerp(w.pose.orientation, target.orientation, follow);
            w.widthM = Damp(w.widthM, desiredWidth, 24.0f, dt);

            if (m_drag.cluster) MoveCluster(w, before, widthBefore, m_pullApart.pullWindow);
            else if (m_drag.group) MoveGroup(w, before);
            else FollowAnchorMove(w, before);
        } else if (m_drag.zone == HitZone::Handle) {
            const Pose before = w.pose;
            const float widthBefore = w.widthM;
            m_drag.distance = std::clamp(m_drag.distance + r.push * dt * 1.6f, 0.35f, 8.f);
            const Vec3 grab = r.origin + r.dir * m_drag.distance;
            const Quat rolled = Quat::AxisAngle({0, 0, 1}, w.roll);
            const Quat unrolledPrev = w.pose.orientation * Quat::AxisAngle({0, 0, 1}, -w.roll);
            const Vec3 prevUp = unrolledPrev.Rotate({0, 1, 0});
            const Vec3 prevRight = unrolledPrev.Rotate({1, 0, 0});
            const Quat facing = ParallelTransportOrientation(grab - head.position, prevUp, &prevRight) * rolled;
            const Vec3 rawPos = grab + facing.Rotate(m_drag.offsetLocal);
            const Quat rawOri = ParallelTransportOrientation(rawPos - head.position, prevUp, &prevRight) * rolled;
            Pose target{rawOri, rawPos};
            float desiredWidth = m_drag.unpreviewedWidthM;
            if (w.kind == WindowKind::Video && !m_pullApart.pullWindow) {
                UpdateSnapPreview(w, target, desiredWidth, head.position);
            } else {
                m_snapPreview = {};
            }
            w.pose.position = Damp(w.pose.position, target.position, 22.f, dt);
            w.pose.orientation = Slerp(w.pose.orientation, target.orientation, Clamp01(dt * 18.f));
            w.widthM = Damp(w.widthM, desiredWidth, 24.0f, dt);
            if (m_drag.cluster) MoveCluster(w, before, widthBefore, m_pullApart.pullWindow);
            else FollowAnchorMove(w, before);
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
            // A linked screen resizes its whole cluster as one body about the cluster's middle
            // (m_drag.pivot, fixed when the drag began), radii included. The pointer's distance from
            // that middle on its plane sets the size; up and down count too, so a corner right at
            // the seam doesn't make it jump.
            const Pose& pv = m_drag.pivot;
            const Vec3 n = (m_drag.cluster ? pv.orientation : w.pose.orientation).Rotate({0, 0, 1});
            const float denom = Dot(r.dir, n);
            if (m_drag.cluster && std::fabs(denom) > 1e-5f) {
                const Vec3 p = r.origin + r.dir * (Dot(pv.position - r.origin, n) / denom);
                const Vec3 local = pv.Inverse().Transform(p);
                const float span = std::max(0.05f, std::hypot(local.x, local.y));
                const float target = std::max(0.05f, m_drag.startWidth * span / m_drag.startSpan);
                ScaleCluster(w, Damp(w.widthM, target, 25.f, dt) / w.widthM, pv.position);
            } else if (std::fabs(denom) > 1e-5f) {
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

        // Update active two-hand pull-apart if still running after anchor move.
        if (m_pullApart.pullWindow) {
            const int h1 = m_pullApart.hand;
            Window* pw = m_pullApart.pullWindow;
            if (!hands[h1].valid || !hands[h1].gripDown || pw->removed || !pw->visible || m_drag.window != m_pullApart.anchor) {
                if (pw && !pw->removed && pw->visible && m_drag.window) {
                    // The anchor is still moving. Rejoin it now, not at a stale world-space target.
                    pw->pose = m_drag.window->pose * m_pullApart.clusterRelPose;
                }
                m_pullApart = {};
            } else {
                const Pose desired = hands[h1].aim * m_pullApart.aimOffset;
                const Pose nominal = m_pullApart.anchor->pose * m_pullApart.clusterRelPose;
                const Vec3 pullVec = desired.position - nominal.position;
                const float dist = Length(pullVec);
                m_pullApart.pullDist = dist;
                pw->pose.position = nominal.position + pullVec * 0.35f;
                pw->pose.orientation = Slerp(nominal.orientation, desired.orientation, 0.35f);
                ComputeEdgePairSeam(*m_pullApart.anchor, *pw, m_pullApart.seamA, m_pullApart.seamB);
                if (dist >= kDetachPullM * 0.5f && !m_pullApart.hapticWarned) {
                    m_pullApart.hapticWarned = true;
                    TriggerHaptic(h1, 0.14f, 0.015f);
                }
                if (dist > kDetachPullM) {
                    m_snapFlashA = m_pullApart.seamA;
                    m_snapFlashB = m_pullApart.seamB;
                    m_snapFlashColor = Color(1.0f, 0.52f, 0.16f, 1.0f);
                    m_snapFlashDuration = 0.30f;
                    m_snapFlashTimer = m_snapFlashDuration;
                    std::vector<Window*> ignore;
                    for (Window* m : ClusterMembers(*pw)) {
                        if (m != pw) ignore.push_back(m);
                    }
                    UnlinkWindow(*pw);
                    TriggerHaptic(h1, 0.40f, 0.025f);

                    m_drag = {};
                    m_drag.window = pw;
                    m_drag.hand = h1;
                    m_drag.zone = HitZone::Content;
                    m_drag.grip = m_drag.rigid = true;
                    m_drag.cluster = false;
                    m_drag.offset = m_pullApart.aimOffset;
                    m_drag.unpreviewedWidthM = pw->widthM;
                    m_drag.rollSnapped = true;
                    m_drag.detachIgnore = std::move(ignore);
                    m_pullApart = {};
                }
            }
        }
    } else {
        for (int h = 0; h < 2; h++) {
            const WindowHit& hit = hits[h];
            if (!hit.window) continue;
            // Universal grip move: any movable window (including keyboard twoHands and UI panels) can be
            // grabbed from anywhere on it, and proxy windows (e.g. dock-popup) redirect to their target.
            if (hands[h].gripPressed && !hands[h].isHand && hit.zone != HitZone::None) {
                Window* target = ResolveGrabTarget(hit.window);
                if (target && target->visible && target->movable) {
                    Window& w = *target;
                    FinishClusterAnimations(w);
                    m_drag = {};
                    m_drag.window = &w;
                    m_drag.hand = h;
                    m_drag.zone = hit.zone == HitZone::Handle ? HitZone::Handle : HitZone::Content;
                    m_drag.grip = m_drag.rigid = true;
                    m_drag.cluster = IsLinked(w);
                    m_drag.group = !m_drag.cluster && hit.zone == HitZone::Handle && w.pinnable && w.pinned;
                    m_drag.offset = hands[h].aim.Inverse() * w.pose;
                    m_drag.unpreviewedWidthM = w.widthM;
                    m_drag.rollSnapped = true;
                    m_gripGrabbed[h] = true;
                    TriggerHaptic(h, 0.15f, 0.015f);
                    break;
                }
            }
            if (!hands[h].triggerPressed) continue;
            if (hit.zone == HitZone::Pin && hit.window->pinnable) {
                hit.window->pinned = !hit.window->pinned;
                TriggerHaptic(h, 0.15f, 0.015f);
                break;
            }
            if (hit.zone == HitZone::Unlink && IsLinked(*hit.window)) {
                for (Window* m : ClusterMembers(*hit.window)) {
                    if (m != hit.window) {
                        ComputeEdgePairSeam(*hit.window, *m, m_snapFlashA, m_snapFlashB);
                        break;
                    }
                }
                m_snapFlashColor = Color(1.0f, 0.58f, 0.18f, 1.0f);
                m_snapFlashDuration = 0.25f;
                m_snapFlashTimer = m_snapFlashDuration;
                UnlinkWindow(*hit.window);
                TriggerHaptic(h, 0.30f, 0.020f);
                break;
            }
            if (hit.zone == HitZone::Recenter && hit.window->recenterable) {
                TriggerHaptic(h, 0.18f, 0.015f);
                if (onRecenter) onRecenter(*hit.window);
                break;
            }
            if (hit.zone == HitZone::Close && hit.window->closable) {
                TriggerHaptic(h, 0.15f, 0.015f);
                if (onClose) onClose(*hit.window);
                break;
            }
            if (hit.zone == HitZone::Handle || hit.zone == HitZone::ResizeLeft || hit.zone == HitZone::ResizeRight ||
                hit.zone == HitZone::Tilt) {
                Window& w = *hit.window;
                FinishClusterAnimations(w);
                m_drag = {};
                m_drag.window = &w;
                m_drag.hand = h;
                m_drag.zone = hit.zone;
                m_drag.distance = hit.distance;
                m_drag.offsetLocal = w.pose.orientation.Conjugate().Rotate(w.pose.position - hit.point);
                m_drag.startWidth = w.widthM;
                m_drag.unpreviewedWidthM = w.widthM;
                const Vec3 local = w.pose.orientation.Conjugate().Rotate(hit.point - w.pose.position);
                m_drag.startSpan = std::max(0.05f, std::fabs(local.x));
                const Vec3 level = Quat::AxisAngle({0, 0, 1}, w.roll).Rotate(local);
                m_drag.angle0 = std::atan2(level.y, level.x);
                m_drag.roll0 = w.roll;
                // A controller holds it as the grip does; a tracked hand sweeps it along the ray.
                m_drag.grip = false;
                m_drag.rigid = hit.zone == HitZone::Handle && !hands[h].isHand && !w.twoHands;
                m_drag.cluster = (hit.zone == HitZone::Handle || hit.zone == HitZone::ResizeLeft ||
                                  hit.zone == HitZone::ResizeRight) &&
                                 IsLinked(w);
                m_drag.group = !m_drag.cluster && m_drag.rigid && w.pinnable && w.pinned;
                m_drag.offset = hands[h].aim.Inverse() * w.pose;
                m_drag.rollSnapped = true;
                if (m_drag.cluster && (hit.zone == HitZone::ResizeLeft || hit.zone == HitZone::ResizeRight)) {
                    m_drag.pivot = ViewFrame(ClusterMembers(w));
                    const Vec3 lp = m_drag.pivot.Inverse().Transform(hit.point);
                    m_drag.startSpan = std::max(0.05f, std::hypot(lp.x, lp.y));
                }
                TriggerHaptic(h, 0.15f, 0.015f);
                break;
            }
        }
    }

    // ---- Advance smooth window animations ----
    for (auto it = m_anims.begin(); it != m_anims.end();) {
        WindowAnim& a = *it;
        if (!a.window || a.window->removed || m_drag.window == a.window || m_pullApart.pullWindow == a.window) {
            it = m_anims.erase(it);
            continue;
        }
        a.elapsed += dt;
        const float u = a.duration > 1e-5f ? Clamp01(a.elapsed / a.duration) : 1.0f;
        const float inv = 1.0f - u;
        const float e = 1.0f - inv * inv * inv;  // ease-out cubic
        a.window->pose.position = Lerp(a.startPose.position, a.targetPose.position, e);
        a.window->pose.orientation = Slerp(a.startPose.orientation, a.targetPose.orientation, e);
        a.window->widthM = Lerp(a.startWidth, a.targetWidth, e);
        a.window->curveRadius = Lerp(a.startRadius, a.targetRadius, e);
        if (u >= 1.0f) it = m_anims.erase(it);
        else ++it;
    }

    // ---- pointer routing to UI windows ----
    m_pointers.clear();
    const auto onUi = [&](int h) {
        return hits[h].window && hits[h].zone == HitZone::Content && hits[h].window->kind == WindowKind::Ui;
    };
    if (m_pressHand >= 0 && !hands[m_pressHand].triggerDown && !hands[m_pressHand].triggerReleased) m_pressHand = -1;
    int primary = -1;
    if (m_pressHand >= 0) {
        if (onUi(m_pressHand)) primary = m_pressHand;
    } else {
        for (int h = 1; h >= 0; h--) {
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
            p.released = hands[h].triggerReleased || (wasDown && !p.down);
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
            if (hover != HitZone::None) TriggerHaptic(m_hapticHand, 0.08f, 0.008f);
        }
    }
    (void)time;
}

void WindowManager::SortForDrawing(const Vec3& head) {
    std::vector<Window*> order;
    for (const std::string& id : m_orderIds)
        if (Window* w = Find(id); w && w->appear > 0.01f) order.push_back(w);
    for (auto& w : m_windows)
        if (w->appear > 0.01f && std::find(order.begin(), order.end(), w.get()) == order.end()) order.push_back(w.get());
    std::vector<float> d(order.size());
    for (size_t i = 0; i < order.size(); i++) d[i] = Length(order[i]->pose.position - head);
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
