// Pure host-testable 6DoF orientation, Parallel Transport, and magnetic screen-to-screen snapping math.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "../gfx/math.h"

namespace rv {

inline constexpr float kSnapGapM = 0.018f;
inline constexpr float kSnapDetectLateralM = 0.24f;  // in-plane edge proximity (24 cm)
inline constexpr float kSnapDetectDepthM = 0.50f;    // perpendicular depth tolerance (50 cm)
inline constexpr float kSnapHysteresisScale = 1.28f; // hold-zone multiplier once preview is active
inline constexpr float kSnapDetectM = kSnapDetectLateralM;
inline constexpr float kDetachPullM = 0.09f;
inline constexpr float kRollSnapEnterRad = 5.0f * kPi / 180.0f;
inline constexpr float kRollSnapExitRad = 7.0f * kPi / 180.0f;
inline constexpr float kOverheadThreshold = 0.78f;
inline constexpr float kParallelTransportThreshold = 0.75f;
inline constexpr float kMinOverlapFrac = 0.20f;
inline constexpr float kMinEdgeFacingDot = 0.15f;    // ~81 deg between edge normals (supports 64+ deg viewing arcs)
inline constexpr float kMinAxisAlignDot = 0.35f;     // reject upside-down / orthogonal edge mismatches
inline constexpr float kMaxInwardCurveRad = 22.0f * kPi / 180.0f;
inline constexpr float kVerticalErgonomicTiltRad = 8.0f * kPi / 180.0f;

enum class SnapEdge { None, LeftToRight, RightToLeft, BottomToTop, TopToBottom };

struct SnapWindowDesc {
    Pose pose;
    float widthM = 1.0f;
    float aspect = 0.75f;
    float minWidthM = 0.35f;
    float maxWidthM = 5.0f;
    float curveRadius = 0.0f;
    int snapGroup = 0;
    bool visible = true;

    float HeightM() const { return widthM * aspect; }
};

struct SnapCandidate {
    bool active = false;
    int targetIndex = -1;
    SnapEdge edge = SnapEdge::None;
    Pose snappedPose;
    float snappedWidthM = 1.0f;
    float snappedCurveRadius = 0.0f;  // the moving window's curve radius once snapped (SnappedCurveRadius)
    float edgeDistanceM = 1e9f;
    Vec3 seamA;
    Vec3 seamB;
};

// Projects `prevUp` onto the plane orthogonal to `newFwd` (Parallel Transport).
inline Vec3 ParallelTransportUp(const Vec3& newFwd, const Vec3& prevUp, const Vec3* prevRightHint = nullptr) {
    const Vec3 f = Normalize(newFwd);
    Vec3 proj = prevUp - f * Dot(prevUp, f);
    if (Length(proj) > 1e-4f) return Normalize(proj);
    if (prevRightHint) {
        const Vec3 fromRight = Cross(-f, *prevRightHint);
        if (Length(fromRight) > 1e-4f) return Normalize(fromRight);
    }
    for (const Vec3& fallback : {Vec3{0, 0, -1}, Vec3{1, 0, 0}, Vec3{0, 1, 0}}) {
        const Vec3 cand = fallback - f * Dot(fallback, f);
        if (Length(cand) > 1e-4f) return Normalize(cand);
    }
    return {0, 1, 0};
}

// Computes an upright-biased orientation along `newFwd` using Parallel Transport when steeply overhead,
// smoothly blending back toward world-up (0, 1, 0) when |fwd.y| drops below `kParallelTransportThreshold`.
inline Quat ParallelTransportOrientation(const Vec3& newFwd, const Vec3& prevUp, const Vec3* prevRightHint = nullptr) {
    const Vec3 f = Normalize(newFwd);
    const Vec3 proj = ParallelTransportUp(f, prevUp, prevRightHint);
    const float ay = std::fabs(f.y);
    if (ay >= kParallelTransportThreshold) return LookRotation(f, proj);

    const Vec3 worldUpOrtho = ParallelTransportUp(f, {0, 1, 0}, prevRightHint);
    const float pull = 1.0f - SmoothStep(0.45f, kParallelTransportThreshold, ay);
    const float sinA = Dot(worldUpOrtho, Cross(-f, proj));
    const float cosA = Dot(worldUpOrtho, proj);
    const float angle = std::atan2(sinA, cosA);
    const Vec3 up = Quat::AxisAngle(-f, angle * pull).Rotate(proj);
    return LookRotation(f, up);
}

// Applies Option B 6DoF roll snap with hysteresis:
// - When |fwd.y| >= 0.78, keeps full 6DoF orientation without flipping or jumping.
// - Below 0.78, snaps roll to 0 within +-5 deg (leaving at > 7 deg), allowing free tilt past 7 deg.
// With `enabled` false (the "level snap" setting off) nothing snaps: the roll is only measured.
inline Quat ApplySixDofRollSnap(const Quat& orientation, bool& rollSnappedInOut, float* outRollRad = nullptr,
                                bool enabled = true) {
    const Vec3 fwd = orientation.Rotate({0, 0, -1});
    if (std::fabs(fwd.y) >= kOverheadThreshold) {
        rollSnappedInOut = false;
        if (outRollRad) *outRollRad = 0.0f;
        return orientation;
    }
    const Quat level = LookRotation(fwd, {0, 1, 0});
    const Vec3 levelUp = level.Rotate({0, 1, 0});
    const Vec3 curRight = orientation.Rotate({1, 0, 0});
    const Vec3 curUp = orientation.Rotate({0, 1, 0});
    const float roll = std::atan2(Dot(curRight, levelUp), Dot(curUp, levelUp));
    if (!enabled) {
        rollSnappedInOut = false;
        if (outRollRad) *outRollRad = roll;
        return orientation;
    }
    const float threshold = rollSnappedInOut ? kRollSnapExitRad : kRollSnapEnterRad;
    const bool snapped = std::fabs(roll) <= threshold;
    rollSnappedInOut = snapped;
    if (outRollRad) *outRollRad = snapped ? 0.0f : roll;
    return snapped ? level : orientation;
}

namespace detail {

// Tangent frame (position + orientation) on a window's Left (-1) or Right (+1) edge in world space.
inline void HorizontalEdgeFrame(const SnapWindowDesc& w, float widthM, int sideSign, Vec3& outPos, Quat& outOri) {
    const float hw = widthM * 0.5f;
    Vec3 localPos{sideSign * hw, 0.0f, 0.0f};
    Quat localOri;
    if (w.curveRadius > 0.0f) {
        const float theta = std::min(hw / w.curveRadius, kPi * 0.45f);
        localPos = {sideSign * w.curveRadius * std::sin(theta), 0.0f, w.curveRadius * (1.0f - std::cos(theta))};
        // Left edge (-1) normal turns toward +X (Yaw +theta); Right edge (+1) normal turns toward -X (Yaw -theta).
        localOri = Quat::Yaw(-sideSign * theta);
    }
    outPos = w.pose.Transform(localPos);
    outOri = w.pose.orientation * localOri;
}

inline void VerticalEdgeFrame(const SnapWindowDesc& w, int sideSign, Vec3& outPos, Quat& outOri) {
    outPos = w.pose.Transform({0.0f, sideSign * w.HeightM() * 0.5f, 0.0f});
    outOri = w.pose.orientation;
}

struct EdgeSnapMetric {
    float lateralM = 1e9f;
    float depthM = 1e9f;
    float overlapFrac = 0.0f;
    float Score() const { return lateralM + 0.28f * depthM; }
};

inline EdgeSnapMetric MeasureEdgePair(const Vec3& pA, const Vec3& dirA, float halfA, const Vec3& pB, const Vec3& dirB,
                                      float halfB, const Vec3& edgeFwdB) {
    EdgeSnapMetric m;
    const float cA = Dot(pA - pB, dirB);
    const float halfAProj = halfA * std::max(0.2f, std::fabs(Dot(dirA, dirB)));
    const float ovStart = std::max(cA - halfAProj, -halfB);
    const float ovEnd = std::min(cA + halfAProj, halfB);
    const float overlap = ovEnd - ovStart;
    const float minLen = std::min(2.0f * halfAProj, 2.0f * halfB);
    m.overlapFrac = minLen > 1e-5f ? (overlap / minLen) : 0.0f;
    if (overlap <= 0.0f) return m;

    const float tMid = 0.5f * (ovStart + ovEnd);
    const Vec3 qB = pB + dirB * tMid;
    const float tA = std::clamp(Dot(qB - pA, dirA), -halfA, halfA);
    const Vec3 qA = pA + dirA * tA;
    const Vec3 delta = qA - qB;
    const float signedDepth = Dot(delta, edgeFwdB);
    m.depthM = std::fabs(signedDepth);
    m.lateralM = Length(delta - edgeFwdB * signedDepth);
    return m;
}

}  // namespace detail

// The curve radius `a` gets when it snaps onto `b` at `newWidthM`, so the joined screens read as
// one curved surface:
// - `a` already linked to others: its cluster resizes as one rigid body, so the radius scales with
//   the width (the arc keeps its angle and the cluster's other seams stay tangent).
// - `a` alone and both curved: it takes `b`'s radius, one curvature across the seam.
inline float SnappedCurveRadius(const SnapWindowDesc& a, const SnapWindowDesc& b, float newWidthM) {
    if (a.curveRadius <= 0.0f) return 0.0f;
    if (a.snapGroup > 0) return a.widthM > 1e-4f ? a.curveRadius * (newWidthM / a.widthM) : a.curveRadius;
    return b.curveRadius > 0.0f ? b.curveRadius : a.curveRadius;
}

// Computes the exact snapped pose, height-matched width (for Left/Right), and seam line for `a` snapping onto `b`.
inline void ComputeSnappedPlacement(const SnapWindowDesc& a, const SnapWindowDesc& b, SnapEdge edge, const Vec3& headPos,
                                    Pose& outPose, float& outWidthM, Vec3& outSeamA, Vec3& outSeamB,
                                    float* outCurveRadius = nullptr) {
    if (edge == SnapEdge::LeftToRight || edge == SnapEdge::RightToLeft) {
        const float aspectA = std::max(a.aspect, 0.05f);
        outWidthM = std::clamp(b.HeightM() / aspectA, a.minWidthM, a.maxWidthM);
        const float aRadius = SnappedCurveRadius(a, b, outWidthM);
        if (outCurveRadius) *outCurveRadius = aRadius;

        // bSide: +1 if A snaps to B's right (LeftToRight), -1 if A snaps to B's left (RightToLeft).
        const int bSide = (edge == SnapEdge::LeftToRight) ? +1 : -1;
        const int aSide = -bSide;

        Vec3 edgeBPos;
        Quat edgeBOri;
        detail::HorizontalEdgeFrame(b, b.widthM, bSide, edgeBPos, edgeBOri);

        Quat aOri;
        if (aRadius > 0.0f) {
            const float thetaA = std::min((outWidthM * 0.5f) / aRadius, kPi * 0.45f);
            // A's edge frame (aOri * Yaw(-aSide * thetaA)) matches edgeBOri.
            aOri = edgeBOri * Quat::Yaw(aSide * thetaA);
        } else if (b.curveRadius > 0.0f) {
            // Tangent-continuous with curved target edge.
            aOri = edgeBOri;
        } else {
            // Gentle inward wrap around the user for flat monitors.
            const Vec3 toB = b.pose.position - headPos;
            const float distToHead = std::max(0.5f, Length(toB) > 1e-4f ? Length(toB) : 1.35f);
            const float inward =
                std::clamp(std::atan2(outWidthM * 0.5f + b.widthM * 0.5f + kSnapGapM, distToHead) * 0.5f, 0.0f, kMaxInwardCurveRad);
            aOri = edgeBOri * Quat::Yaw(-bSide * inward);
        }

        const Vec3 bOut = edgeBOri.Rotate({float(bSide), 0.0f, 0.0f});
        Vec3 aEdgeInWorld;
        Quat aEdgeLocalOri;
        SnapWindowDesc aSized = a;
        aSized.pose = {aOri, {}};
        aSized.curveRadius = aRadius;
        detail::HorizontalEdgeFrame(aSized, outWidthM, aSide, aEdgeInWorld, aEdgeLocalOri);
        const Vec3 aGapDir = aEdgeLocalOri.Rotate({float(bSide), 0.0f, 0.0f});
        const Vec3 gapDir = Normalize(bOut + aGapDir);
        const Vec3 edgeAPos = edgeBPos + gapDir * kSnapGapM;

        outPose.orientation = aOri;
        outPose.position = edgeAPos - aEdgeInWorld;

        const Vec3 seamMid = (edgeBPos + edgeAPos) * 0.5f;
        const Vec3 seamDir = b.pose.Up();
        const float seamHalf = std::min(b.HeightM(), outWidthM * aspectA) * 0.5f;
        outSeamA = seamMid - seamDir * seamHalf;
        outSeamB = seamMid + seamDir * seamHalf;
        return;
    }

    // Vertical snap: BottomToTop (A above B) or TopToBottom (A below B).
    outWidthM = a.widthM;
    if (outCurveRadius) *outCurveRadius = SnappedCurveRadius(a, b, outWidthM);
    const int bSide = (edge == SnapEdge::BottomToTop) ? +1 : -1;
    const int aSide = -bSide;

    Vec3 edgeBPos;
    Quat edgeBOri;
    detail::VerticalEdgeFrame(b, bSide, edgeBPos, edgeBOri);

    // Subtle ergonomic inward pitch toward the user when B isn't already pitched steeply.
    const float tilt = (std::fabs(b.pose.Forward().y) < 0.65f) ? (bSide * kVerticalErgonomicTiltRad) : 0.0f;
    const Quat aOri = edgeBOri * Quat::AxisAngle({1, 0, 0}, tilt);

    const Vec3 bUp = edgeBOri.Rotate({0.0f, float(bSide), 0.0f});
    const Vec3 aUp = aOri.Rotate({0.0f, float(bSide), 0.0f});
    const Vec3 gapDir = Normalize(bUp + aUp);
    const Vec3 edgeAPos = edgeBPos + gapDir * kSnapGapM;

    outPose.orientation = aOri;
    outPose.position = edgeAPos - aOri.Rotate({0.0f, aSide * (outWidthM * a.aspect * 0.5f), 0.0f});

    const Vec3 seamMid = (edgeBPos + edgeAPos) * 0.5f;
    const Vec3 seamDir = b.pose.Right();
    const float seamHalf = std::min(b.widthM, outWidthM) * 0.5f;
    outSeamA = seamMid - seamDir * seamHalf;
    outSeamB = seamMid + seamDir * seamHalf;
}

// Finds the closest valid snap candidate for `moving` across `candidates`.
// Pass `preferredTargetIndex` and `preferredEdge` when a snap preview is already active to apply
// release hysteresis so slight hand tremor doesn't drop the snap right before grip release.
inline SnapCandidate FindBestSnapCandidate(const SnapWindowDesc& moving, const std::vector<SnapWindowDesc>& candidates,
                                           const Vec3& headPos, int preferredTargetIndex = -1,
                                           SnapEdge preferredEdge = SnapEdge::None) {
    SnapCandidate best;
    float bestScore = 1e9f;
    const Vec3 upA = moving.pose.Up();
    const Vec3 rightA = moving.pose.Right();
    const float halfHA = moving.HeightM() * 0.5f;
    const float halfWA = moving.widthM * 0.5f;

    for (size_t i = 0; i < candidates.size(); i++) {
        const SnapWindowDesc& b = candidates[i];
        if (!b.visible) continue;
        if (moving.snapGroup > 0 && b.snapGroup == moving.snapGroup) continue;

        const Vec3 upB = b.pose.Up();
        const Vec3 rightB = b.pose.Right();
        const float halfHB = b.HeightM() * 0.5f;
        const float halfWB = b.widthM * 0.5f;

        struct Pair {
            SnapEdge edge;
            bool horizontal;
            int aSide;
            int bSide;
        };
        constexpr Pair kPairs[4] = {
            {SnapEdge::LeftToRight, true, -1, +1},
            {SnapEdge::RightToLeft, true, +1, -1},
            {SnapEdge::BottomToTop, false, -1, +1},
            {SnapEdge::TopToBottom, false, +1, -1},
        };

        for (const Pair& p : kPairs) {
            Vec3 eA, eB;
            Quat qA, qB;
            if (p.horizontal) {
                if (Dot(upA, upB) <= kMinAxisAlignDot) continue;
                detail::HorizontalEdgeFrame(moving, moving.widthM, p.aSide, eA, qA);
                detail::HorizontalEdgeFrame(b, b.widthM, p.bSide, eB, qB);
            } else {
                if (Dot(rightA, rightB) <= kMinAxisAlignDot) continue;
                detail::VerticalEdgeFrame(moving, p.aSide, eA, qA);
                detail::VerticalEdgeFrame(b, p.bSide, eB, qB);
            }

            const Vec3 edgeFwdA = qA.Rotate({0, 0, -1});
            const Vec3 edgeFwdB = qB.Rotate({0, 0, -1});
            if (Dot(edgeFwdA, edgeFwdB) <= kMinEdgeFacingDot) continue;

            const detail::EdgeSnapMetric metric =
                p.horizontal ? detail::MeasureEdgePair(eA, upA, halfHA, eB, upB, halfHB, edgeFwdB)
                             : detail::MeasureEdgePair(eA, rightA, halfWA, eB, rightB, halfWB, edgeFwdB);

            const bool isPreferred = int(i) == preferredTargetIndex && p.edge == preferredEdge;
            const float hyst = isPreferred ? kSnapHysteresisScale : 1.0f;
            if (metric.overlapFrac < kMinOverlapFrac / hyst || metric.lateralM > kSnapDetectLateralM * hyst ||
                metric.depthM > kSnapDetectDepthM * hyst)
                continue;

            const float score = metric.Score() - (isPreferred ? 0.015f : 0.0f);
            if (score < bestScore) {
                bestScore = score;
                best.active = true;
                best.targetIndex = int(i);
                best.edge = p.edge;
                best.edgeDistanceM = metric.lateralM;
                ComputeSnappedPlacement(moving, b, p.edge, headPos, best.snappedPose, best.snappedWidthM, best.seamA,
                                        best.seamB, &best.snappedCurveRadius);
            }
        }
    }
    return best;
}

namespace detail {

// Ray against a window's content surface (flat or cylindrical); `outT` is the distance along `dir`.
inline bool RaySurface(const SnapWindowDesc& w, const Vec3& origin, const Vec3& dir, float& outT) {
    const float hw = w.widthM * 0.5f, hh = w.HeightM() * 0.5f;
    const Quat inv = w.pose.orientation.Conjugate();
    const Vec3 o = inv.Rotate(origin - w.pose.position);
    const Vec3 d = inv.Rotate(dir);
    if (w.curveRadius <= 0.0f) {
        if (std::fabs(d.z) < 1e-6f) return false;
        const float t = -o.z / d.z;
        const Vec3 p = o + d * t;
        if (t < 0.0f || std::fabs(p.x) > hw || std::fabs(p.y) > hh) return false;
        outT = t;
        return true;
    }
    const float R = w.curveRadius;
    const float a = d.x * d.x + d.z * d.z;
    const float b = 2.0f * (o.x * d.x + (o.z - R) * d.z);
    const float c = o.x * o.x + (o.z - R) * (o.z - R) - R * R;
    const float disc = b * b - 4.0f * a * c;
    if (a < 1e-8f || disc < 0.0f) return false;
    const float sq = std::sqrt(disc);
    for (float t : {(-b - sq) / (2.0f * a), (-b + sq) / (2.0f * a)}) {
        if (t < 0.0f) continue;
        const Vec3 p = o + d * t;
        if (p.z > R) continue;
        if (std::fabs(std::atan2(p.x, R - p.z) * R) > hw || std::fabs(p.y) > hh) continue;
        outT = t;
        return true;
    }
    return false;
}

}  // namespace detail

// The frame a set of screens (a linked cluster, or every screen shown) is seen through as one
// display: facing their area-weighted mean direction, at the point on their surface in the middle
// of their extent. For two linked screens of the same size that is the seam, so recentering puts
// the seam straight ahead instead of one screen's centre.
inline Pose ClusterViewFrame(const std::vector<SnapWindowDesc>& members) {
    if (members.empty()) return {};
    if (members.size() == 1) return members[0].pose;

    Vec3 fwd{}, up{}, mean{};
    float total = 0.0f;
    for (const SnapWindowDesc& m : members) {
        const float area = std::max(1e-4f, m.widthM * m.HeightM());
        fwd = fwd + m.pose.Forward() * area;
        up = up + m.pose.Up() * area;
        mean = mean + m.pose.position * area;
        total += area;
    }
    mean = mean * (1.0f / total);
    fwd = Length(fwd) > 1e-4f ? Normalize(fwd) : members[0].pose.Forward();
    const Vec3 upOrtho = ParallelTransportUp(fwd, Length(up) > 1e-4f ? up : members[0].pose.Up());
    const Pose frame{LookRotation(fwd, upOrtho), mean};
    const Pose toLocal = frame.Inverse();

    // The cluster's extent in the frame: every screen's edges, top and bottom (curved ones bend
    // their side edges towards the viewer, which doesn't change their x much but is exact).
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (const SnapWindowDesc& m : members) {
        const float hh = m.HeightM() * 0.5f;
        for (int side : {-1, +1}) {
            Vec3 edge;
            Quat edgeOri;
            detail::HorizontalEdgeFrame(m, m.widthM, side, edge, edgeOri);
            for (float dy : {-hh, +hh}) {
                const Vec3 p = toLocal.Transform(edge + m.pose.Up() * dy);
                x0 = std::min(x0, p.x), x1 = std::max(x1, p.x);
                y0 = std::min(y0, p.y), y1 = std::max(y1, p.y);
            }
        }
    }
    const float cx = 0.5f * (x0 + x1), cy = 0.5f * (y0 + y1);

    // Depth: where a ray through that middle meets the screens. It can pass through a seam's gap,
    // so rings a little further out are tried, and the hits around it averaged.
    const Vec3 dirWorld = frame.orientation.Rotate({0, 0, -1});
    constexpr float kStep = 0.03f;
    float zSum = 0.0f;
    int zCount = 0;
    for (int ring = 0; ring <= 4 && zCount == 0; ring++) {
        const float r = ring * kStep;
        const Vec2 offsets[4] = {{-r, 0}, {r, 0}, {0, -r}, {0, r}};
        for (int k = 0; k < (ring == 0 ? 1 : 4); k++) {
            const Vec3 originLocal{cx + offsets[k].x, cy + offsets[k].y, 10.0f};
            const Vec3 origin = frame.Transform(originLocal);
            float best = 1e9f;
            for (const SnapWindowDesc& m : members) {
                float t;
                if (detail::RaySurface(m, origin, dirWorld, t)) best = std::min(best, t);
            }
            if (best < 1e8f) {
                zSum += 10.0f - best;
                zCount++;
            }
        }
    }
    const float cz = zCount > 0 ? zSum / float(zCount) : 0.0f;
    return {frame.orientation, frame.Transform({cx, cy, cz})};
}

}  // namespace rv
