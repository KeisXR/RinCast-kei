#include "../app/src/main/cpp/ui/screen_snap.h"
#include "../app/src/main/cpp/ui/window.h"
#include "rc/platform.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace rv;

namespace rv { void RenderTarget::Destroy() {} }
namespace rc { void Log(LogLevel, const char*, ...) {} }

static void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

static bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) < eps; }
static bool Near(Vec3 a, Vec3 b, float eps = 1e-3f) { return Length(a - b) < eps; }

static float RollAngleDeg(const Quat& q) {
    const Vec3 fwd = q.Rotate({0, 0, -1});
    const Quat level = LookRotation(fwd, {0, 1, 0});
    const Vec3 levelUp = level.Rotate({0, 1, 0});
    return std::atan2(Dot(q.Rotate({1, 0, 0}), levelUp), Dot(q.Rotate({0, 1, 0}), levelUp)) * 180.0f / kPi;
}

// A vertical stack with the actual inward tilt and seam used by magnetic snapping.
struct Stack {
    WindowManager wm;
    Window* screens[3]{};
    WindowManager::HandRay hands[2]{};
    WindowHit hits[2]{};
    float time = 0;

    explicit Stack(int count, float radius = 0) {
        SnapWindowDesc d;
        d.pose.position = {0, -0.4f, -1.5f};
        d.curveRadius = radius;
        for (int i = 0; i < count; ++i) {
            if (i) {
                const auto below = d;
                Vec3 a, b;
                ComputeSnappedPlacement(below, below, SnapEdge::BottomToTop, {}, d.pose, d.widthM, a, b);
            }
            Window* w = screens[i] = wm.Create(std::to_string(i), WindowKind::Video);
            w->visible = true;
            w->appear = 1;
            w->snapGroup = 1;
            w->pose = d.pose;
            w->curveRadius = radius;
        }
    }

    void Tick() {
        constexpr float dt = 1.f / 90;
        time += dt;
        wm.Update(hands, {}, dt, time, hits);
    }

    void Grab(Window* w) {
        auto& hand = hands[0];
        hand = {};
        hand.valid = hand.gripDown = hand.gripPressed = true;
        hand.origin = w->pose.Transform({0, 0, 0.5f});
        hand.dir = w->pose.Forward();
        hand.aim.position = hand.origin;
        Tick();
        Check(hits[0].window == w && wm.GripGrabbed(0), "grip picks the intended screen");
        hand.gripPressed = false;
    }
};

static void TestAlternatingGrabs(int count) {
    Stack s(count);
    const Window* bottom = s.screens[0];
    const Pose relative = bottom->pose.Inverse() * s.screens[1]->pose;
    for (int i = 0; i < 60; ++i) {
        s.Grab(s.screens[i % count]);
        for (int frame = 0; frame < 30; ++frame) {
            const float angle = 0.2f * std::sin(frame * 0.2f);
            s.hands[0].aim.orientation = Quat::Yaw(angle) * Quat::AxisAngle({1, 0, 0}, angle * 0.6f);
            s.Tick();
        }
        s.hands[0].gripDown = false;
        s.Tick();
        for (int j = 1; j < count; ++j) {
            const Pose actual = s.screens[j - 1]->pose.Inverse() * s.screens[j]->pose;
            Check(Near(actual.position, relative.position) && Near(actual.Up(), relative.Up()) &&
                      Near(actual.Forward(), relative.Forward()), "alternating grips preserve every seam");
        }
    }
}

static void TestInterruptedSnap() {
    Stack s(2);
    Window* bottom = s.screens[0];
    Window* top = s.screens[1];
    const Pose relative = bottom->pose.Inverse() * top->pose;
    top->snapGroup = bottom->snapGroup = 0;
    top->pose.position.x += 0.1f;
    s.Grab(top);
    s.Tick();
    s.hands[0].gripDown = false;
    s.Tick();
    Check(s.wm.IsLinked(*bottom), "release starts a vertical snap");
    s.Grab(bottom);
    s.hands[0].aim.position.y += 0.45f;
    for (int frame = 0; frame < 30; ++frame) s.Tick();
    const Pose actual = bottom->pose.Inverse() * top->pose;
    Check(Near(actual.position, relative.position) && Near(actual.Up(), relative.Up()),
          "grabbing the target during snap keeps the moving screen attached");
}

static void TestCancelledPull() {
    Stack s(2);
    Window* bottom = s.screens[0];
    Window* top = s.screens[1];
    const Pose relative = bottom->pose.Inverse() * top->pose;
    s.Grab(bottom);
    auto& other = s.hands[1];
    other.valid = other.gripDown = other.gripPressed = true;
    other.origin = top->pose.Transform({0, 0, 0.5f});
    other.dir = top->pose.Forward();
    s.Tick();
    Check(s.wm.GripGrabbed(1), "second hand takes the top screen");
    other.gripPressed = false;
    other.aim.position.y += 0.04f;
    s.Tick();
    other.gripDown = false;
    s.Tick();
    s.hands[0].aim.position.x += 0.3f;
    for (int frame = 0; frame < 20; ++frame) s.Tick();
    Check(s.wm.IsLinked(*top) && Near((bottom->pose.Inverse() * top->pose).position, relative.position),
          "cancelled pull returns to the moving cluster");
}

static void TestStackChrome(float radius) {
    Stack s(3, radius);
    Window& bottom = *s.screens[0];
    Window& middle = *s.screens[1];
    Window& top = *s.screens[2];
    // Exercise the controller hover and button hit areas with the entire stack tilted.
    for (Window* w : s.screens) w->pose = Pose{Quat::Yaw(0.4f), {}} * w->pose;
    auto& hand = s.hands[0];
    hand.valid = true;
    hand.origin = top.pose.Transform({0, 0, 1});
    hand.dir = top.pose.Forward();
    s.Tick();
    const float y = top.HeightM() * 0.5f + top.ChromeGapM() + top.ChromeHeightM() * 0.5f;
    Check(Near(top.ChromePose().position, top.pose.Transform({0, y, 0})), "top controls above the stack");
    Check(Near(bottom.ChromePose().position, bottom.pose.Transform({0, -y, 0})), "bottom controls below the stack");
    Check(Dot(middle.ChromePose().position - middle.pose.position, middle.pose.Right()) > 0.45f,
          "middle controls beside the stack");
    for (Window* w : s.screens) {
        const Pose bar = w->ChromePose();
        const auto layout = s.wm.ComputeChromeLayout(*w);
        for (const auto& item : layout.items) {
            const WindowHit hit = s.wm.Raycast(bar.Transform({item.cx, 0, 0.5f}), bar.Forward());
            Check(hit.window == w && hit.zone == item.zone, "stack buttons hit their own screen");
        }
        for (int side : {-1, 1}) {
            const float x = side * (w->ChromeSpanM() - layout.resizeWidthM) * 0.5f;
            const auto hit = s.wm.Raycast(bar.Transform({x, 0, 0.5f}), bar.Forward());
            Check(hit.window == w && hit.zone == (side < 0 ? HitZone::ResizeLeft : HitZone::ResizeRight),
                  "resize handles follow the relocated bar");
        }
    }
    // Aim where the top screen used to draw its unlink button.
    const WindowHit content = s.wm.Raycast(top.pose.Transform({0.045f, -y, 0.5f}), top.pose.Forward());
    Check(content.window == &middle && content.zone == HitZone::Content, "lower screen receives the pointer");
    // Point and click across the old toolbar area while the upper controls fade.
    const Pose original[] = {bottom.pose, middle.pose, top.pose};
    for (int i = 0; i < 30; ++i) {
        hand.origin = top.pose.Transform({0.045f, i % 2 ? -y : 0, 0.5f});
        hand.triggerPressed = hand.triggerDown = i % 2;
        hand.triggerReleased = !hand.triggerDown;
        s.Tick();
        Check(s.hits[0].window == (i % 2 ? &middle : &top) && s.hits[0].zone == HitZone::Content,
              "switching between screens never captures a desktop click on chrome");
    }
    for (int i = 0; i < 3; ++i) {
        const auto& w = *s.screens[i];
        Check(s.wm.IsLinked(w) && Near(w.pose.position, original[i].position) && Near(w.pose.Up(), original[i].Up()),
              "desktop clicks leave the stack in place");
    }
    bottom.visible = false;
    s.Tick();
    Check(Near(middle.ChromePose().position, middle.pose.Transform({0, -y, 0})), "hidden neighbor frees bottom edge");
    s.wm.UnlinkWindow(top);
    s.Tick();
    Check(Near(top.ChromePose().position, top.pose.Transform({0, -y, 0})), "unlink restores default chrome");
}

int main() {
    // A linked screen accumulates a rotation delta on every grip update. A
    // non-unit orientation on its chrome quad can invalidate the whole frame.
    {
        WindowManager wm;
        Window* a = wm.Create("a", WindowKind::Video);
        Window* b = wm.Create("b", WindowKind::Video);
        a->visible = b->visible = true;
        a->appear = b->appear = 1;
        a->snapGroup = b->snapGroup = 1;
        a->pose.position = {0, 0, -1.5f};
        b->pose = {Quat::Yaw(-0.3f), {1.5f, 0, -1.3f}};
        const Pose relative = a->pose.Inverse() * b->pose;
        WindowManager::HandRay hands[2]{};
        WindowHit hits[2]{};
        auto& hand = hands[0];
        hand.valid = hand.gripDown = hand.gripPressed = true;
        hand.dir = {0, 0, -1};
        constexpr float dt = 1.f / 120.f;
        wm.Update(hands, {}, dt, 0, hits);
        Check(wm.GripGrabbed(0), "long drag grabbed the first monitor");
        hand.gripPressed = false;
        float worst = 0;
        for (int i = 1; i <= 1200; ++i) {
            const float t = i * dt;
            hand.aim.orientation =
                Quat::Yaw(0.5f * std::sin(t)) * Quat::AxisAngle({1, 0, 0}, 0.8f * std::sin(2 * t));
            wm.Update(hands, {}, dt, t, hits);
            const Quat q = b->ChromePose().orientation;
            const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            Check(std::isfinite(n2), "linked rotation stays finite");
            worst = std::max(worst, std::fabs(n2 - 1.f));
        }
        std::printf("Peak linked rotation squared-norm error: %.9g\n", worst);
        Check(worst < 1e-6f, "linked monitor rotation stays normalized during a long drag");
        const Pose after = a->pose.Inverse() * b->pose;
        Check(Near(after.position, relative.position) && Near(after.Forward(), relative.Forward()),
              "long drag preserves the linked layout");
    }
    TestStackChrome(0);
    TestStackChrome(1.5f);
    TestAlternatingGrabs(2);
    TestAlternatingGrabs(3);
    TestInterruptedSnap();
    TestCancelledPull();
    // =========================================================================
    // 1. 6DoF Roll Snap (Option B) + Hysteresis + Overhead Stability
    // =========================================================================
    {
        bool snapped = false;
        const Quat yawOnly = Quat::Yaw(0.4f) * Quat::AxisAngle({1, 0, 0}, 0.2f);
        // 3.5 deg roll -> snaps to 0 deg.
        const Quat q3 = yawOnly * Quat::AxisAngle({0, 0, 1}, 3.5f * kPi / 180.0f);
        float outRoll = 99.0f;
        const Quat r3 = ApplySixDofRollSnap(q3, snapped, &outRoll);
        Check(snapped && Near(outRoll, 0.0f) && Near(RollAngleDeg(r3), 0.0f, 0.05f),
              "roll within +-5 deg snaps to level");

        // 6.0 deg roll while already snapped -> hysteresis keeps it snapped (exit > 7 deg).
        const Quat q6 = yawOnly * Quat::AxisAngle({0, 0, 1}, 6.0f * kPi / 180.0f);
        const Quat r6 = ApplySixDofRollSnap(q6, snapped, &outRoll);
        Check(snapped && Near(RollAngleDeg(r6), 0.0f, 0.05f),
              "hysteresis holds roll snap up to 7 deg");

        // 8.0 deg roll -> breaks snap and allows free tilt.
        const Quat q8 = yawOnly * Quat::AxisAngle({0, 0, 1}, 8.0f * kPi / 180.0f);
        const Quat r8 = ApplySixDofRollSnap(q8, snapped, &outRoll);
        Check(!snapped && Near(RollAngleDeg(r8), 8.0f, 0.1f),
              "tilting past 7 deg releases snap");

        // 6.0 deg roll when NOT snapped -> stays unsnapped until <= 5 deg.
        const Quat r6free = ApplySixDofRollSnap(q6, snapped, &outRoll);
        Check(!snapped && Near(RollAngleDeg(r6free), 6.0f, 0.1f),
              "outside hysteresis band stays free until re-entering 5 deg");

        // Free tilt at 45 deg.
        const Quat q45 = yawOnly * Quat::AxisAngle({0, 0, 1}, 45.0f * kPi / 180.0f);
        const Quat r45 = ApplySixDofRollSnap(q45, snapped, &outRoll);
        Check(!snapped && Near(RollAngleDeg(r45), 45.0f, 0.1f), "free 45 deg roll preserved");

        // Steeply overhead (|fwd.y| >= 0.78): passes full 6DoF orientation untouched without flipping.
        const Quat overhead = Quat::AxisAngle({1, 0, 0}, -80.0f * kPi / 180.0f) * Quat::AxisAngle({0, 0, 1}, 0.7f);
        Check(std::fabs(overhead.Rotate({0, 0, -1}).y) >= kOverheadThreshold, "test pitch is steeply overhead");
        snapped = true;
        const Quat rOver = ApplySixDofRollSnap(overhead, snapped, &outRoll);
        Check(!snapped && Near(rOver.Rotate({0, 1, 0}), overhead.Rotate({0, 1, 0})),
              "overhead orientation preserves full 6DoF without snapping or flipping");

        // Level snap off: a 3.5 deg tilt stays exactly as held, and the roll is still measured.
        snapped = true;
        const Quat r3off = ApplySixDofRollSnap(q3, snapped, &outRoll, false);
        Check(!snapped && Near(RollAngleDeg(r3off), 3.5f, 0.1f) && Near(outRoll * 180.0f / kPi, 3.5f, 0.1f),
              "level snap off leaves a small tilt as held");
    }

    // Parallel Transport overhead drag continuity (no jump across zenith).
    {
        Vec3 prevUp{0, 1, 0};
        Vec3 prevRight{1, 0, 0};
        // Sweep gaze smoothly from forward (0,0,-1) up through zenith (0,1,0) to slightly behind (0, 0.85, 0.5).
        for (int step = 0; step <= 20; step++) {
            const float pitch = float(step) / 20.0f * 110.0f * kPi / 180.0f;
            const Vec3 fwd{0.0f, std::sin(pitch), -std::cos(pitch)};
            const Quat q = ParallelTransportOrientation(fwd, prevUp, &prevRight);
            const Vec3 newUp = q.Rotate({0, 1, 0});
            Check(Dot(newUp, prevUp) > 0.75f, "parallel transport up vector evolves smoothly across zenith without flipping");
            prevUp = newUp;
            prevRight = q.Rotate({1, 0, 0});
        }
    }

    // PlaceInFront 0.8f threshold & FaceTowards refUp overhead stability.
    {
        // Looking 35 deg up (sin 35 = 0.57 < 0.8): stays upright horizontally in front.
        const Pose head35{Quat::AxisAngle({1, 0, 0}, 35.0f * kPi / 180.0f), {0, 1.6f, 0}};
        const Pose p35 = WindowManager::PlaceInFront(head35, 1.5f);
        Check(Near(p35.position.y, 1.6f, 0.01f), "PlaceInFront keeps level placement below 0.8 threshold");

        // Looking 65 deg up (sin 65 = 0.906 > 0.8): places along gaze.
        const Pose head65{Quat::AxisAngle({1, 0, 0}, 65.0f * kPi / 180.0f), {0, 1.6f, 0}};
        const Pose p65 = WindowManager::PlaceInFront(head65, 1.5f);
        Check(p65.position.y > 2.5f, "PlaceInFront places along gaze when steeply looking up (>0.8)");

        // FaceTowards with refUp overhead does not flip to head orientation.
        const Vec3 refUp{0.0f, 0.0f, 1.0f};
        const Quat headRotated = Quat::Yaw(1.5f);
        const Quat faced = WindowManager::FaceTowards({0, 3.0f, 0.1f}, {0, 1.6f, 0}, &headRotated, &refUp);
        Check(Dot(faced.Rotate({0, 1, 0}), refUp) > 0.9f, "FaceTowards honors refUp overhead without flipping");
    }

    // =========================================================================
    // 2. Horizontal & Vertical Magnetic Snap Math (Flat + Curved)
    // =========================================================================
    {
        const Vec3 headPos{0, 1.2f, 0};
        SnapWindowDesc b;
        b.pose = {Quat{}, {0.0f, 1.2f, -1.5f}};
        b.widthM = 1.6f;
        b.aspect = 0.5625f;  // Height = 0.9m
        b.visible = true;

        SnapWindowDesc a;
        a.widthM = 0.8f;
        a.aspect = 0.75f;  // Height = 0.6m initially; should resize to 0.9 / 0.75 = 1.2m
        a.minWidthM = 0.35f;
        a.maxWidthM = 5.0f;
        // Place A's left edge 0.06m to the right of B's right edge.
        a.pose = {Quat{}, {b.widthM * 0.5f + a.widthM * 0.5f + 0.06f, 1.25f, -1.5f}};

        const SnapCandidate cand = FindBestSnapCandidate(a, {b}, headPos);
        Check(cand.active && cand.targetIndex == 0 && cand.edge == SnapEdge::LeftToRight,
              "detects LeftToRight horizontal snap");
        Check(Near(cand.snappedWidthM * a.aspect, b.HeightM(), 1e-4f),
              "horizontal snap matches moving window height to target height");

        // Verify exact gap kSnapGapM between B's right edge and A's snapped left edge.
        const Vec3 bRight = b.pose.Transform({b.widthM * 0.5f, 0, 0});
        const Vec3 aLeft = cand.snappedPose.Transform({-cand.snappedWidthM * 0.5f, 0, 0});
        Check(Near(Length(aLeft - bRight), kSnapGapM, 1e-4f),
              "horizontal snap places edges at exact kSnapGapM (1.8 cm)");
        Check(Near(cand.snappedPose.position.y, b.pose.position.y, 1e-4f),
              "horizontal snap vertically centers A with B");

        // RightToLeft snap on B's left edge.
        a.pose = {Quat{}, {-(b.widthM * 0.5f + a.widthM * 0.5f + 0.05f), 1.2f, -1.5f}};
        const SnapCandidate candLeft = FindBestSnapCandidate(a, {b}, headPos);
        Check(candLeft.active && candLeft.edge == SnapEdge::RightToLeft, "detects RightToLeft snap");
        const Vec3 bLeft = b.pose.Transform({-b.widthM * 0.5f, 0, 0});
        const Vec3 aRight = candLeft.snappedPose.Transform({candLeft.snappedWidthM * 0.5f, 0, 0});
        Check(Near(Length(aRight - bLeft), kSnapGapM, 1e-4f), "RightToLeft edge gap is kSnapGapM");

        // Vertical snap (BottomToTop): A above B.
        SnapWindowDesc aVert = a;
        aVert.widthM = 1.1f;
        aVert.pose = {Quat{}, {0.04f, 1.2f + b.HeightM() * 0.5f + aVert.HeightM() * 0.5f + 0.06f, -1.5f}};
        const SnapCandidate candTop = FindBestSnapCandidate(aVert, {b}, headPos);
        Check(candTop.active && candTop.edge == SnapEdge::BottomToTop, "detects BottomToTop vertical snap");
        Check(Near(candTop.snappedWidthM, aVert.widthM, 1e-4f), "vertical snap preserves width");
        const Vec3 bLocalA = b.pose.Inverse().Transform(candTop.snappedPose.position);
        Check(Near(bLocalA.x, 0.0f, 1e-4f), "vertical snap aligns center X");
        const Vec3 bTop = b.pose.Transform({0, b.HeightM() * 0.5f, 0});
        const Vec3 aBot = candTop.snappedPose.Transform({0, -aVert.HeightM() * 0.5f, 0});
        Check(Near(Length(aBot - bTop), kSnapGapM, 1e-4f), "vertical snap edge gap is kSnapGapM");

        // Curved horizontal snap: tangent-continuous along cylinder arc.
        SnapWindowDesc bCurved = b;
        bCurved.curveRadius = 3.0f;
        SnapWindowDesc aCurved = a;
        aCurved.curveRadius = 3.0f;
        Vec3 bRightCurved;
        Quat bRightOri;
        detail::HorizontalEdgeFrame(bCurved, bCurved.widthM, +1, bRightCurved, bRightOri);
        aCurved.pose = {bRightOri, bRightCurved + bRightOri.Rotate({aCurved.widthM * 0.5f + 0.04f, 0, 0})};
        const SnapCandidate candCurved = FindBestSnapCandidate(aCurved, {bCurved}, headPos);
        Check(candCurved.active && candCurved.edge == SnapEdge::LeftToRight, "curved screen snap engages");
        Vec3 aLeftCurved;
        Quat aLeftOri;
        SnapWindowDesc aSized = aCurved;
        aSized.pose = candCurved.snappedPose;
        aSized.widthM = candCurved.snappedWidthM;
        aSized.curveRadius = candCurved.snappedCurveRadius;
        Check(Near(candCurved.snappedCurveRadius, bCurved.curveRadius, 1e-4f),
              "a lone curved screen takes the target's radius when it snaps");
        detail::HorizontalEdgeFrame(aSized, aSized.widthM, -1, aLeftCurved, aLeftOri);
        Check(Near(Length(aLeftCurved - bRightCurved), kSnapGapM, 1e-4f), "curved edge gap equals kSnapGapM");
        Check(Dot(aLeftOri.Rotate({0, 0, 1}), bRightOri.Rotate({0, 0, 1})) > 0.999f,
              "curved snap is tangent-continuous across seam");

        // Rejection tests: too far laterally (> 0.24m), too far in depth (> 0.50m), insufficient overlap (< 20%),
        // or facing away (edge normal dot <= 0.15).
        SnapWindowDesc farA = a;
        farA.pose.position = {b.widthM * 0.5f + farA.widthM * 0.5f + 0.32f, 1.2f, -1.5f};
        Check(!FindBestSnapCandidate(farA, {b}, headPos).active, "rejects lateral gap > kSnapDetectLateralM");

        SnapWindowDesc deepA = a;
        deepA.pose.position = {b.widthM * 0.5f + deepA.widthM * 0.5f + 0.04f, 1.2f, -1.5f + 0.60f};
        Check(!FindBestSnapCandidate(deepA, {b}, headPos).active, "rejects depth offset > kSnapDetectDepthM");

        SnapWindowDesc lowOverlap = a;
        lowOverlap.pose.position = {b.widthM * 0.5f + lowOverlap.widthM * 0.5f + 0.04f, 1.2f + 0.72f, -1.5f};
        Check(!FindBestSnapCandidate(lowOverlap, {b}, headPos).active, "rejects overlap < 20%");

        SnapWindowDesc turnedAway = a;
        turnedAway.pose = {Quat::Yaw(1.7f), {b.widthM * 0.5f + turnedAway.widthM * 0.5f + 0.04f, 1.2f, -1.5f}};
        Check(!FindBestSnapCandidate(turnedAway, {b}, headPos).active, "rejects edge facing dot <= 0.15");

        // VR depth-offset snap: 30 cm depth offset still snaps and aligns depth with B.
        SnapWindowDesc depthOffsetA = a;
        depthOffsetA.pose = {Quat{}, {b.widthM * 0.5f + depthOffsetA.widthM * 0.5f + 0.08f, 1.22f, -1.20f}};
        const SnapCandidate candDepth = FindBestSnapCandidate(depthOffsetA, {b}, headPos);
        Check(candDepth.active && candDepth.edge == SnapEdge::LeftToRight,
              "snaps across 30cm VR depth offset");
        Check(std::fabs(candDepth.snappedPose.position.z - b.pose.position.z) < 0.25f,
              "depth-offset snap pulls moving screen flush with target");

        // Release hysteresis: at 0.27m lateral gap (between 0.24m enter and 0.307m exit),
        // does not engage cold, but stays locked when already previewing the same target+edge.
        SnapWindowDesc hystA = a;
        hystA.pose = {Quat{}, {b.widthM * 0.5f + hystA.widthM * 0.5f + 0.27f, 1.2f, -1.5f}};
        Check(!FindBestSnapCandidate(hystA, {b}, headPos).active, "0.27m does not engage cold");
        Check(FindBestSnapCandidate(hystA, {b}, headPos, 0, SnapEdge::LeftToRight).active,
              "0.27m stays locked under release hysteresis");

        // Regression: RinCast's exact default 2-monitor layout (1.45m wide on a 1.35m arc, ~64 deg apart).
        // Previously rejected by center-dot <= 0.65 (cos 64 deg = 0.438).
        const Pose headDefault{Quat{}, {0.0f, 1.4f, 0.0f}};
        const float defaultDist = 1.35f;
        const float defaultW = 1.45f;
        const float defaultGap = 0.06f;
        const float defaultHalfAngleDeg = ((defaultW + defaultGap) * 0.5f) / defaultDist * 180.0f / kPi;
        for (float curveR : {defaultDist / 0.35f, 0.0f}) {
            SnapWindowDesc leftMon;
            leftMon.widthM = defaultW;
            leftMon.aspect = 9.0f / 16.0f;
            leftMon.curveRadius = curveR;
            leftMon.pose = WindowManager::PlaceInFront(headDefault, defaultDist, -defaultHalfAngleDeg, 0.05f);

            SnapWindowDesc rightMon = leftMon;
            rightMon.pose = WindowManager::PlaceInFront(headDefault, defaultDist, +defaultHalfAngleDeg, 0.05f);

            const SnapCandidate arcCand = FindBestSnapCandidate(rightMon, {leftMon}, headDefault.position);
            Check(arcCand.active && arcCand.edge == SnapEdge::LeftToRight,
                  curveR > 0 ? "default RinCast curved 64-deg arc monitors snap cleanly"
                             : "default RinCast flat 64-deg arc monitors snap cleanly");
        }

        // End-to-end WindowManager grip-drag-to-snap on default curved arc monitors.
        {
            WindowManager wmSnap;
            int snapEvents = 0;
            wmSnap.onSnapChange = [&]() { snapEvents++; };
            Window* monL = wmSnap.Create("mon-l", WindowKind::Video);
            Window* monR = wmSnap.Create("mon-r", WindowKind::Video);
            for (Window* m : {monL, monR}) {
                m->visible = true;
                m->appear = 1.0f;
                m->widthM = defaultW;
                m->aspect = 9.0f / 16.0f;
                m->curveRadius = defaultDist / 0.35f;
            }
            monL->pose = WindowManager::PlaceInFront(headDefault, defaultDist, -defaultHalfAngleDeg, 0.05f);
            monR->pose = WindowManager::PlaceInFront(headDefault, defaultDist, +defaultHalfAngleDeg, 0.05f);

            WindowManager::HandRay hands[2];
            WindowHit hits[2];
            hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
            hands[1].origin = headDefault.position + Vec3{0.2f, -0.1f, -0.2f};
            hands[1].dir = Normalize(monR->pose.position - hands[1].origin);
            hands[1].aim = {LookRotation(hands[1].dir), hands[1].origin};
            wmSnap.Update(hands, headDefault, 0.016f, 0.1f, hits);
            Check(wmSnap.Dragging(), "gripped right monitor on default arc");

            hands[1].gripPressed = false;
            wmSnap.Update(hands, headDefault, 0.016f, 0.116f, hits);
            Check(!wmSnap.SnapVisuals().empty(), "snap preview seam glows during drag on default arc");

            // Release grip -> confirms snap and links both monitors!
            hands[1].gripDown = false;
            wmSnap.Update(hands, headDefault, 0.016f, 0.132f, hits);
            Check(wmSnap.IsLinked(*monL) && wmSnap.IsLinked(*monR) && monL->snapGroup == monR->snapGroup,
                  "releasing grip inside snap preview links default arc monitors");
            Check(snapEvents == 1, "snap confirmation fires onSnapChange");

            for (int i = 0; i < 20; i++) wmSnap.Update(hands, headDefault, 0.016f, 0.15f + i * 0.016f, hits);
            Check(Near(monR->curveRadius, monL->curveRadius, 1e-4f), "snapped curved screens share one radius");

            auto desc = [](const Window* w) {
                SnapWindowDesc d;
                d.pose = w->pose;
                d.widthM = w->widthM;
                d.aspect = w->aspect;
                d.curveRadius = w->curveRadius;
                return d;
            };
            auto seam = [&](Vec3& mid, Vec3& nL, Vec3& nR, float& gap) {
                Vec3 lEdge, rEdge;
                Quat lOri, rOri;
                detail::HorizontalEdgeFrame(desc(monL), monL->widthM, +1, lEdge, lOri);
                detail::HorizontalEdgeFrame(desc(monR), monR->widthM, -1, rEdge, rOri);
                mid = (lEdge + rEdge) * 0.5f;
                nL = lOri.Rotate({0, 0, 1});
                nR = rOri.Rotate({0, 0, 1});
                gap = Length(rEdge - lEdge);
            };

            // Recentering a linked pair centres its seam, facing along the seam's normal.
            Vec3 seamMid, nL, nR;
            float gap0;
            seam(seamMid, nL, nR, gap0);
            const Pose frame = wmSnap.ViewFrame({monL, monR});
            Check(Length(frame.position - seamMid) < 0.01f, "cluster view frame sits on the seam");
            Check(Dot(frame.orientation.Rotate({0, 0, 1}), Normalize(nL + nR)) > 0.999f,
                  "cluster view frame faces along the seam normal");

            Pose turnedHead = headDefault;
            turnedHead.orientation = Quat::Yaw(0.7f);
            const Pose ahead = WindowManager::PlaceInFront(turnedHead, defaultDist, 0, 0.02f);
            const Pose delta = ahead * frame.Inverse();
            monL->pose = delta * monL->pose;
            monR->pose = delta * monR->pose;
            Vec3 seamAfter;
            float gapAfter;
            seam(seamAfter, nL, nR, gapAfter);
            Check(Length(seamAfter - ahead.position) < 0.01f, "recentered seam lands straight ahead");
            Check(Dot(Normalize(nL + nR), ahead.orientation.Rotate({0, 0, 1})) > 0.999f,
                  "recentered seam faces the user");

            // Resizing a linked curved pair scales both radii with it: one shape, seam still tangent.
            const float wL0 = monL->widthM, rL0 = monL->curveRadius, rR0 = monR->curveRadius;
            const Vec3 seamBeforeScale = seamAfter;
            WindowManager::HandRay g[2];
            g[0].valid = g[0].gripDown = g[0].gripPressed = true;
            g[0].origin = turnedHead.position + Vec3{0.0f, -0.2f, 0.0f};
            g[0].dir = Normalize(monL->pose.position - g[0].origin);
            g[0].aim = {LookRotation(g[0].dir), g[0].origin};
            wmSnap.Update(g, turnedHead, 0.016f, 1.0f, hits);
            Check(wmSnap.Dragging(), "gripped linked left monitor");
            g[0].gripPressed = false;
            g[0].stickX = 0.9f;
            for (int i = 0; i < 25; i++) wmSnap.Update(g, turnedHead, 0.016f, 1.02f + i * 0.016f, hits);
            const float k = monL->widthM / wL0;
            Check(k > 1.15f, "stickX grew the linked cluster");
            Check(Near(monL->curveRadius, rL0 * k, 1e-2f) && Near(monR->curveRadius, rR0 * k, 1e-2f),
                  "linked cluster radii scale with its size");
            float gapScaled;
            seam(seamAfter, nL, nR, gapScaled);
            Check(Dot(nL, nR) > 0.999f, "scaled linked cluster stays tangent-continuous at the seam");
            Check(Near(gapScaled, gap0 * k, 3e-3f), "scaled linked cluster keeps its seam gap in proportion");
            Check(Length(seamAfter - seamBeforeScale) < 0.02f,
                  "stick-scaling a linked cluster grows it about its seam, not the held screen");
            g[0].stickX = 0.0f;
            g[0].gripDown = false;
            wmSnap.Update(g, turnedHead, 0.016f, 2.0f, hits);
            Check(!wmSnap.Dragging(), "released the scaled cluster");

            // Corner-resizing a linked cluster also scales about its seam.
            {
                Vec3 seamPre, a0, b0;
                float gapPre;
                seam(seamPre, a0, b0, gapPre);
                const float wPre = monR->widthM, wLPre = monL->widthM;
                // Right corner of the right screen.
                const float yC = -(monR->HeightM() * 0.5f + monR->ChromeGapM() + monR->ChromeHeightM() * 0.5f);
                const float th = monR->widthM * 0.5f / monR->curveRadius;
                const Vec3 cornerLocal{monR->curveRadius * std::sin(th) - 0.02f, yC,
                                       monR->curveRadius * (1.0f - std::cos(th))};
                const Vec3 corner = monR->pose.Transform(cornerLocal);
                WindowManager::HandRay t[2];
                t[1].valid = true;
                t[1].origin = turnedHead.position;
                t[1].dir = Normalize(corner - t[1].origin);
                t[1].aim = {LookRotation(t[1].dir), t[1].origin};
                wmSnap.Update(t, turnedHead, 0.016f, 3.0f, hits);  // hover: chrome fades in
                for (int i = 0; i < 20; i++) wmSnap.Update(t, turnedHead, 0.016f, 3.02f + i * 0.016f, hits);
                Check(hits[1].window == monR && hits[1].zone == HitZone::ResizeRight, "ray finds the right resize corner");
                t[1].triggerDown = t[1].triggerPressed = true;
                wmSnap.Update(t, turnedHead, 0.016f, 3.5f, hits);
                Check(wmSnap.Dragging(), "corner resize started on linked screen");
                t[1].triggerPressed = false;
                // Sweep outward: further from the cluster's middle.
                const Vec3 out = corner + monR->pose.Right() * 0.35f - monR->pose.Up() * 0.15f;
                t[1].dir = Normalize(out - t[1].origin);
                for (int i = 0; i < 40; i++) wmSnap.Update(t, turnedHead, 0.016f, 3.52f + i * 0.016f, hits);
                const float kc = monR->widthM / wPre;
                Check(kc > 1.1f, "corner drag grew the linked cluster");
                Check(Near(monL->widthM / wLPre, kc, 1e-3f), "both linked screens grow together");
                Vec3 seamPost, a1, b1;
                float gapPost;
                seam(seamPost, a1, b1, gapPost);
                Check(Length(seamPost - seamPre) < 0.01f, "corner-resizing a linked cluster keeps its seam in place");
                Check(Dot(a1, b1) > 0.999f, "corner-resized cluster stays tangent at the seam");
                t[1].triggerDown = false;
                t[1].triggerReleased = true;
                wmSnap.Update(t, turnedHead, 0.016f, 4.5f, hits);
            }

            // Linking off: drops the link (saved via onSnapChange) and the magnet no longer engages.
            const int eventsBefore = snapEvents;
            wmSnap.SetSnapEnabled(false);
            Check(!wmSnap.IsLinked(*monL) && !wmSnap.IsLinked(*monR) && monL->snapGroup == 0,
                  "turning linking off drops existing links");
            Check(snapEvents == eventsBefore + 1, "turning linking off fires onSnapChange once");
            WindowManager::HandRay d[2];
            d[1].valid = d[1].gripDown = d[1].gripPressed = true;
            d[1].origin = turnedHead.position + Vec3{0.2f, -0.1f, 0.0f};
            d[1].dir = Normalize(monR->pose.position - d[1].origin);
            d[1].aim = {LookRotation(d[1].dir), d[1].origin};
            wmSnap.Update(d, turnedHead, 0.016f, 5.0f, hits);
            d[1].gripPressed = false;
            for (int i = 0; i < 5; i++) wmSnap.Update(d, turnedHead, 0.016f, 5.02f + i * 0.016f, hits);
            Check(wmSnap.SnapVisuals().empty(), "no snap guide while linking is off");
            d[1].gripDown = false;
            wmSnap.Update(d, turnedHead, 0.016f, 5.2f, hits);
            Check(!wmSnap.IsLinked(*monR), "releasing next to a screen doesn't link while linking is off");
        }
    }

    // =========================================================================
    // 3. Linked Cluster Move & Scale + All 3 Detach Routes
    // =========================================================================
    {
        WindowManager wm;
        int snapChanges = 0;
        wm.onSnapChange = [&]() { snapChanges++; };

        Window* m1 = wm.Create("m1", WindowKind::Video);
        Window* m2 = wm.Create("m2", WindowKind::Video);
        Window* m3 = wm.Create("m3", WindowKind::Video);
        for (Window* w : {m1, m2, m3}) {
            w->visible = true;
            w->appear = 1.0f;
            w->aspect = 0.5625f;
            w->widthM = 1.2f;
        }
        m1->pose = {Quat{}, {0.0f, 1.2f, -1.5f}};
        m2->pose = {Quat{}, {1.218f, 1.2f, -1.5f}};
        m3->pose = {Quat{}, {-1.218f, 1.2f, -1.5f}};
        m1->snapGroup = m2->snapGroup = m3->snapGroup = 7;

        Check(wm.IsLinked(*m1) && wm.ClusterMembers(*m1).size() == 3, "cluster reports all 3 members");

        // Route A: Gripping m1 moves and scales m2 and m3 together.
        WindowManager::HandRay hands[2];
        WindowHit hits[2];
        const Pose rel12Before = m1->pose.Inverse() * m2->pose;
        const Pose rel13Before = m1->pose.Inverse() * m3->pose;

        hands[0].valid = hands[0].gripDown = hands[0].gripPressed = true;
        hands[0].origin = m1->pose.Transform({0, 0, 1.0f});
        hands[0].dir = {0, 0, -1};
        hands[0].aim = {Quat{}, hands[0].origin};
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 0.1f, hits);
        Check(wm.Dragging() && wm.GripGrabbed(0), "hand 0 grips m1 in cluster");

        hands[0].gripPressed = false;
        hands[0].aim.position.x += 0.4f;
        hands[0].aim.orientation = Quat::Yaw(0.25f);
        for (int i = 0; i < 20; i++) wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 0.2f + i * 0.016f, hits);
        Check(Near((m1->pose.Inverse() * m2->pose).position, rel12Before.position, 1e-3f),
              "m2 moves rigidly with m1");
        Check(Near((m1->pose.Inverse() * m3->pose).position, rel13Before.position, 1e-3f),
              "m3 moves rigidly with m1");

        // Scale cluster with thumbstick X.
        const float w1Before = m1->widthM;
        const float dist12Before = Length(m2->pose.position - m1->pose.position);
        hands[0].stickX = 0.8f;
        for (int i = 0; i < 15; i++) wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 1.0f + i * 0.016f, hits);
        const float scale = m1->widthM / w1Before;
        Check(scale > 1.1f, "stickX grew grabbed window");
        Check(Near(m2->widthM, 1.2f * scale, 1e-2f) && Near(m3->widthM, 1.2f * scale, 1e-2f),
              "cluster members scale proportionally");
        Check(Near(Length(m2->pose.position - m1->pose.position), dist12Before * scale, 1e-2f),
              "cluster spacing scales around grabbed center without overlapping");
        hands[0].stickX = 0.0f;

        // Route B: Two-hand pull-apart!
        // Hand 1 grabs m2 while Hand 0 is still gripping m1.
        hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = m2->pose.Transform({0, 0, 1.0f});
        hands[1].dir = Normalize(m2->pose.position - hands[1].origin);
        hands[1].aim = {m2->pose.orientation, hands[1].origin};
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 2.0f, hits);
        Check(wm.GripGrabbed(1), "hand 1 engages pull-apart on m2");

        // Pull less than kDetachPullM (0.05m): elastic resistance (~35%), warning visual, NOT unlinked yet.
        hands[1].gripPressed = false;
        const Pose m2Start = m2->pose;
        hands[1].aim.position = hands[1].aim.position + m2->pose.Right() * 0.05f;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 2.02f, hits);
        Check(wm.IsLinked(*m2), "below 9cm pull threshold stays linked");
        Check(Length(m2->pose.position - m2Start.position) < 0.025f, "elastic resistance limits pull to ~35%");
        Check(!wm.SnapVisuals().empty(), "pull-apart emits warning seam visual");

        // Pull past kDetachPullM (0.14m): SNAP APART, unlink m2, transfer drag to m2, pop haptic!
        hands[1].aim.position = hands[1].aim.position + m2->pose.Right() * 0.12f;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 2.04f, hits);
        Check(!wm.IsLinked(*m2) && wm.IsLinked(*m1) && wm.IsLinked(*m3),
              "pulling past kDetachPullM detaches m2 while keeping {m1,m3} linked");
        Check(snapChanges == 1, "two-hand detach fires onSnapChange");
        Check(wm.ConsumeHaptic() && Near(wm.HapticStrength(), 0.40f), "two-hand detach fires pop haptic");
        Check(wm.Dragging(), "active drag transfers cleanly to detached window");

        // Move detached m2 well clear of {m1, m3} before releasing.
        hands[1].aim.position = hands[1].aim.position + m2->pose.Right() * 0.6f;
        for (int i = 0; i < 10; i++) wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 2.06f + i * 0.016f, hits);
        hands[0].gripDown = false;
        hands[1].gripDown = false;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 2.3f, hits);
        Check(!wm.Dragging(), "all drags ended");

        // Route C: One-hand detachPressed while gripping {m1, m3}.
        hands[0].valid = hands[0].gripDown = hands[0].gripPressed = true;
        hands[0].origin = m1->pose.Transform({0, 0, 1.0f});
        hands[0].dir = Normalize(m1->pose.position - hands[0].origin);
        hands[0].aim = {m1->pose.orientation, hands[0].origin};
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 3.0f, hits);
        Check(wm.Dragging() && wm.IsLinked(*m1), "re-gripped m1 in {m1, m3}");
        hands[0].gripPressed = false;
        hands[0].detachPressed = true;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 3.02f, hits);
        Check(!wm.IsLinked(*m1) && !wm.IsLinked(*m3), "one-hand detachPressed unlinks pair and resets lone survivor");
        Check(snapChanges == 2, "one-hand detach fires onSnapChange");
        Check(wm.ConsumeHaptic() && Near(wm.HapticStrength(), 0.40f), "one-hand detach fires pop haptic");
        Check(wm.Dragging(), "one-hand detach keeps dragging m1");
        hands[0].gripDown = false;
        hands[0].detachPressed = false;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 3.05f, hits);
    }

    // =========================================================================
    // 4. Chrome Pill Raycast Hit Testing at Multiple Widths (0.4m, 1.45m, 4.0m)
    // =========================================================================
    {
        WindowManager wm;
        Window* v1 = wm.Create("v1", WindowKind::Video);
        Window* v2 = wm.Create("v2", WindowKind::Video);
        v1->closable = v1->recenterable = true;
        v1->visible = v2->visible = true;
        v1->appear = v2->appear = 1.0f;
        v1->snapGroup = v2->snapGroup = 3;
        v1->pose = {Quat{}, {0.0f, 1.2f, -1.5f}};
        v2->pose = {Quat{}, {3.0f, 1.2f, -1.5f}};

        int recenterCount = 0, closeCount = 0, unlinkCount = 0;
        wm.onRecenter = [&](Window&) { recenterCount++; };
        wm.onClose = [&](Window&) { closeCount++; };
        wm.onSnapChange = [&]() { unlinkCount++; };

        // Make controller mode active so pill has [Recenter, Unlink, Close] (no handle).
        WindowManager::HandRay r[2];
        WindowHit hits[2];
        r[0].valid = true;
        r[0].origin = v1->pose.Transform({0, 0, 1.0f});
        r[0].dir = {0, 0, -1};
        wm.Update(r, {}, 0.016f, 0.1f, hits);

        for (float width : {0.4f, 1.45f, 4.0f}) {
            v1->widthM = width;
            v1->snapGroup = v2->snapGroup = 3;
            const ChromePillLayout layout = wm.ComputeChromeLayout(*v1);
            Check(layout.items.size() == 3, "pill has 3 buttons when linked");
            const float expectedPillW = (3 * 0.056f + 2 * 0.004f + 2 * 0.012f) * Window::kVideoChromeScale;
            if (width >= 1.0f) {
                Check(Near(layout.pillX1 - layout.pillX0, expectedPillW, 0.004f),
                      "pill width stays fixed in meters across 1.45m, 4.0m");
            } else {
                Check(layout.pillX1 - layout.pillX0 < layout.resizeRightX0 - layout.resizeLeftX1,
                      "pill squeezes to fit between a 0.4m screen's resize corners");
            }
            Check(Near(v1->ChromeHeightM(), 0.060f * Window::kVideoChromeScale, 1e-5f),
                  "monitor chrome is drawn at the larger video scale");

            for (const ChromeItem& item : layout.items) {
                const Vec3 worldPt = v1->ChromePose().Transform({item.cx, 0.0f, 0.0f});
                const WindowHit hit = wm.Raycast(worldPt + Vec3{0, 0, 1.0f}, {0, 0, -1});
                Check(hit.window == v1 && hit.zone == item.zone,
                      "Raycast hits exact Chrome pill button at every width");
            }
            // Resize left and right corner raycasts.
            const WindowHit hitL =
                wm.Raycast(v1->ChromePose().Transform({-width * 0.5f + 0.015f, 0.0f, 1.0f}), {0, 0, -1});
            const WindowHit hitR =
                wm.Raycast(v1->ChromePose().Transform({+width * 0.5f - 0.015f, 0.0f, 1.0f}), {0, 0, -1});
            Check(hitL.window == v1 && hitL.zone == HitZone::ResizeLeft, "left resize corner raycasts cleanly");
            Check(hitR.window == v1 && hitR.zone == HitZone::ResizeRight, "right resize corner raycasts cleanly");
        }

        // Trigger clicks on Recenter, Unlink, Close.
        v1->widthM = 1.45f;
        const ChromePillLayout layout = wm.ComputeChromeLayout(*v1);
        auto triggerClick = [&](float cx, float t) {
            r[0].valid = r[0].triggerDown = r[0].triggerPressed = true;
            r[0].origin = v1->ChromePose().Transform({cx, 0, 1.0f});
            r[0].dir = {0, 0, -1};
            wm.Update(r, {}, 0.016f, t, hits);
        };
        triggerClick(layout.items[0].cx, 1.0f);
        triggerClick(layout.items[2].cx, 2.0f);
        triggerClick(layout.items[1].cx, 3.0f);
        Check(recenterCount == 1 && closeCount == 1 && unlinkCount == 1,
              "Recenter, Close, and Unlink callbacks all fire cleanly");
        Check(!wm.IsLinked(*v1), "Chrome Unlink button unlinks cluster");
    }

    std::puts("Screen snap tests passed");
    return 0;
}
