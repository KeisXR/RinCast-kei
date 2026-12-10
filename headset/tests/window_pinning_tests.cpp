#include "../app/src/main/cpp/ui/window.h"
#include "../app/src/main/cpp/app/settings.h"
#include "rc/platform.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace rv;
// Purging a removed window is exercised without creating graphics resources.
namespace rv { void RenderTarget::Destroy() {} }
namespace rc { void Log(LogLevel, const char*, ...) {} }
static void Check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) < eps; }
static bool Near(Vec3 a, Vec3 b, float eps = 1e-4f) { return Length(a - b) < eps; }
static bool SamePose(const Pose& a, const Pose& b) {
    return Near(a.position, b.position) && Near(a.Forward(), b.Forward()) && Near(a.Up(), b.Up());
}
static void CheckPose(const Pose& a, const Pose& b, const char* message) {
    Check(Near(a.position, b.position) && Near(a.Forward(), b.Forward()) && Near(a.Up(), b.Up()), message);
}

static float ItemCenterU(const WindowManager& wm, const Window& w, HitZone zone) {
    const ChromePillLayout layout = wm.ComputeChromeLayout(w);
    for (const ChromeItem& it : layout.items) {
        if (it.zone == zone) return it.cx / w.widthM + 0.5f;
    }
    return -1.0f;
}

int main() {
    HeadsetSettings settings, restored;
    Check(!settings.pinWindowsByDefault, "existing settings default to free windows");
    settings.pinWindowsByDefault = true;
    restored.FromJson(settings.ToJson());
    Check(restored.pinWindowsByDefault, "default pin setting survives serialization");

    // ---- Legacy anchor move (FollowAnchorMove) stays compatible ----
    {
        WindowManager wm;
        Window* dock = wm.Create("dock", WindowKind::Ui);
        dock->movementAnchor = true;
        dock->resizable = false;
        Window* pinned = wm.Create("monitor-1", WindowKind::Video, true);
        Window* free = wm.Create("monitor-2", WindowKind::Video);
        Window* hidden = wm.Create("monitor-3", WindowKind::Video, true);
        pinned->pose.position = {0.2f, 1, -2};
        hidden->pose.position = {-1, 0.5f, -1.5f};
        free->pose.position = {1, 1, -2};
        const Pose freeBefore = free->pose, hiddenBefore = hidden->pose;
        Check(pinned->pinnable && pinned->pinned && !free->pinned, "new windows honor default");
        Check(wm.Create("monitor-1", WindowKind::Video, false)->pinned, "stream reconfiguration preserves manual pin");
        Pose before = dock->pose;
        const Pose relative = before.Inverse() * pinned->pose;
        dock->pose = {Quat::Yaw(0.8f), {0.5f, 0.3f, -0.2f}};
        wm.FollowAnchorMove(*dock, before);
        CheckPose(dock->pose.Inverse() * pinned->pose, relative, "translation and rotation preserve relative layout");
        CheckPose(free->pose, freeBefore, "unpinned screen stays in world space");
        Check(!Near(hidden->pose.position, hiddenBefore.position), "hidden pinned screen follows too");

        // Tracked-hand dragging of the dock handle carries pinned windows.
        dock->visible = true;
        dock->appear = 1;
        WindowManager::HandRay drag[2];
        WindowHit dragHits[2];
        drag[0].valid = drag[0].isHand = drag[0].triggerDown = drag[0].triggerPressed = true;
        drag[0].origin = dock->ChromePose().Transform({0, 0, 1});
        drag[0].dir = dock->pose.Forward();
        const Pose dragRelative = dock->pose.Inverse() * hidden->pose;
        wm.Update(drag, {}, 0.016f, 1, dragHits);
        Check(wm.Dragging(), "tracked hand dock handle starts dragging");
        drag[0].triggerPressed = false;
        drag[0].origin.x += 0.2f;
        wm.Update(drag, {}, 0.016f, 2, dragHits);
        CheckPose(dock->pose.Inverse() * hidden->pose, dragRelative, "dragging dock carries pinned windows");
    }

    // ---- Controller chrome fades to 0 on UI-only handle bars (dock, stats, vr-overlay) ----
    {
        WindowManager wm;
        Window* dock = wm.Create("dock", WindowKind::Ui);
        dock->visible = true;
        dock->appear = 1;
        dock->resizable = false;
        dock->movementAnchor = true;

        Window* stats = wm.Create("stats", WindowKind::Ui);
        stats->visible = true;
        stats->appear = 1;
        stats->resizable = false;
        stats->pinnable = true;
        stats->pose.position = {1.0f, 0.0f, -1.0f};

        WindowManager::HandRay ctrl[2];
        WindowHit hits[2];
        ctrl[0].valid = true;
        ctrl[0].isHand = false;
        ctrl[0].origin = dock->pose.Transform({0, 0, 1});
        ctrl[0].dir = {0, 0, -1};
        for (int i = 0; i < 60; i++) wm.Update(ctrl, {}, 0.03f, float(i) * 0.03f, hits);
        Check(dock->chromeShow < 0.01f, "dock chrome fades to 0 on controllers");
        Check(stats->chromeShow < 0.01f, "stats chrome fades to 0 on controllers");
    }

    // ---- Universal 6DoF grip on twoHands keyboard & grabRedirectId (dock-popup -> dock) ----
    {
        WindowManager wm;
        Window* dock = wm.Create("dock", WindowKind::Ui);
        dock->visible = true;
        dock->appear = 1;
        dock->resizable = false;
        dock->pose = {Quat{}, {0.0f, -0.4f, -1.0f}};

        Window* popup = wm.Create("dock-popup", WindowKind::Ui);
        popup->visible = true;
        popup->appear = 1;
        popup->movable = false;
        popup->showChrome = false;
        popup->grabRedirectId = "dock";
        popup->pose = {Quat{}, {0.0f, -0.15f, -1.0f}};

        Window* kb = wm.Create("keyboard", WindowKind::Ui);
        kb->visible = true;
        kb->appear = 1;
        kb->twoHands = true;
        kb->showChrome = false;
        kb->pose = {Quat{}, {0.8f, -0.2f, -0.9f}};

        // Gripping dock-popup redirects seamlessly to dock.
        WindowManager::HandRay hands[2];
        WindowHit hits[2];
        const Pose dockBefore = dock->pose;
        hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = popup->pose.Transform({0, 0, 0.8f});
        hands[1].dir = {0, 0, -1};
        hands[1].aim = {Quat{}, hands[1].origin};
        wm.Update(hands, {}, 0.016f, 0.1f, hits);
        Check(wm.Dragging() && wm.GripGrabbed(1), "gripping dock-popup grabs dock");
        hands[1].gripPressed = false;
        hands[1].aim.position.x += 0.3f;
        wm.Update(hands, {}, 0.016f, 0.2f, hits);
        Check(!Near(dock->pose.position, dockBefore.position), "dock moves when dock-popup is gripped");
        hands[1].gripDown = false;
        wm.Update(hands, {}, 0.016f, 0.3f, hits);
        Check(!wm.Dragging(), "releasing grip stops dock drag");

        // Gripping twoHands keyboard moves and tilts it in 6DoF.
        const Pose kbBefore = kb->pose;
        hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = kb->pose.Transform({0, 0, 0.8f});
        hands[1].dir = {0, 0, -1};
        hands[1].aim = {Quat{}, hands[1].origin};
        wm.Update(hands, {}, 0.016f, 0.4f, hits);
        Check(wm.Dragging(), "grip grabs twoHands keyboard");
        hands[1].gripPressed = false;
        hands[1].aim.position.y += 0.2f;
        hands[1].aim.orientation = Quat::AxisAngle({0, 0, 1}, 0.35f);  // > 7 deg roll
        for (int i = 0; i < 20; i++) wm.Update(hands, {}, 0.016f, 0.5f + i * 0.016f, hits);
        Check(kb->pose.position.y > kbBefore.position.y + 0.1f, "keyboard moved with 6DoF grip");
        Check(std::fabs(kb->roll) > 0.25f, "keyboard tilts freely past 7 deg");
    }

    // ---- Sleek Chrome pill hit testing & buttons (Recenter, Unlink, Close) ----
    {
        WindowManager wm;
        Window* mon = wm.Create("monitor-1", WindowKind::Video);
        Window* mon2 = wm.Create("monitor-2", WindowKind::Video);
        mon->closable = true;
        mon->recenterable = true;
        mon->visible = mon2->visible = true;
        mon->appear = mon2->appear = 1;
        mon->snapGroup = mon2->snapGroup = 1;
        mon->pose = {Quat::Yaw(0.3f), {0.2f, 1.1f, -1.4f}};
        mon->widthM = 1.2f;
        mon2->pose = {Quat::Yaw(0.3f), {1.5f, 1.1f, -1.4f}};

        // Put controller ray active so ReducedChrome applies (no handle bar, only pill buttons).
        WindowManager::HandRay probe[2];
        WindowHit probeHits[2];
        probe[1].valid = true;
        probe[1].isHand = false;
        probe[1].origin = mon->pose.Transform({0, 0, 1});
        probe[1].dir = mon->pose.Forward();
        wm.Update(probe, {}, 0.016f, 0.1f, probeHits);

        for (float width : {0.4f, 1.45f, 4.0f}) {
            mon->widthM = width;
            const ChromePillLayout layout = wm.ComputeChromeLayout(*mon);
            Check(layout.items.size() == 3, "linked video window has Recenter, Unlink, Close");
            const float uRec = ItemCenterU(wm, *mon, HitZone::Recenter);
            const float uUnlink = ItemCenterU(wm, *mon, HitZone::Unlink);
            const float uClose = ItemCenterU(wm, *mon, HitZone::Close);
            Check(wm.ChromeZoneAt(*mon, uRec) == HitZone::Recenter, "Recenter hit zone matches layout");
            Check(wm.ChromeZoneAt(*mon, uUnlink) == HitZone::Unlink, "Unlink hit zone matches layout");
            Check(wm.ChromeZoneAt(*mon, uClose) == HitZone::Close, "Close hit zone matches layout");
            const float uEdge = 0.015f / width;
            Check(wm.ChromeZoneAt(*mon, uEdge) == HitZone::ResizeLeft, "left corner resizes");
            Check(wm.ChromeZoneAt(*mon, 1.0f - uEdge) == HitZone::ResizeRight, "right corner resizes");
            // Fixed physical width: pill does not stretch with window width (a narrow screen squeezes
            // it to fit between its resize corners).
            const float pillW = layout.pillX1 - layout.pillX0;
            const float fullW = (3 * 0.056f + 2 * 0.004f + 2 * 0.012f) * Window::kVideoChromeScale;
            if (width >= 1.0f) Check(Near(pillW, fullW, 0.005f), "chrome pill keeps fixed physical size");
            else Check(pillW <= fullW + 1e-4f && pillW < layout.resizeRightX0 - layout.resizeLeftX1,
                       "chrome pill fits a narrow screen between its resize corners");
        }
        mon->widthM = 1.2f;

        int closed = 0, recentered = 0, snapChanges = 0, dragEnds = 0;
        HitZone endedZone = HitZone::None;
        wm.onClose = [&](Window& w) { closed++; w.visible = false; };
        wm.onRecenter = [&](Window&) { recentered++; };
        wm.onSnapChange = [&]() { snapChanges++; };
        wm.onDragEnd = [&](Window&, HitZone z) { dragEnds++; endedZone = z; };

        const Pose before = mon->pose;
        const float widthBefore = mon->widthM;
        const ChromePillLayout layout = wm.ComputeChromeLayout(*mon);
        auto clickChromeX = [&](float localX, float timeS) {
            WindowManager::HandRay r[2];
            WindowHit h[2];
            r[1].valid = r[1].triggerDown = r[1].triggerPressed = true;
            r[1].origin = mon->ChromePose().Transform({localX, 0, 1});
            r[1].dir = mon->pose.Forward();
            wm.Update(r, {}, 0.016f, timeS, h);
            return h[1];
        };

        // Click Recenter
        Check(clickChromeX(layout.items[0].cx, 1.0f).zone == HitZone::Recenter, "ray hits Recenter");
        Check(recentered == 1, "Recenter callback fires once");

        // Click Unlink
        Check(clickChromeX(layout.items[1].cx, 2.0f).zone == HitZone::Unlink, "ray hits Unlink");
        Check(!wm.IsLinked(*mon) && !wm.IsLinked(*mon2) && snapChanges == 1, "Unlink detaches cluster");

        // Click Close (note: Unlink is now gone, so Close is at index 1 in updated layout)
        const ChromePillLayout afterUnlink = wm.ComputeChromeLayout(*mon);
        Check(afterUnlink.items.size() == 2, "unlinked video window hides Unlink button");
        Check(clickChromeX(afterUnlink.items[1].cx, 3.0f).zone == HitZone::Close, "ray hits Close");
        Check(closed == 1 && !wm.Dragging(), "pressing Close calls onClose once without dragging");
        Check(SamePose(mon->pose, before) && mon->widthM == widthBefore, "closing preserves layout");
        Check(dragEnds == 0, "chrome button clicks are not drags");

        // Tracked hand handle drag still works and reports onDragEnd.
        mon->visible = true;
        mon->appear = 1;
        WindowManager::HandRay r[2];
        WindowHit h[2];
        r[1].valid = r[1].isHand = r[1].triggerDown = r[1].triggerPressed = true;
        r[1].origin = mon->ChromePose().Transform({0, 0, 1});
        r[1].dir = mon->pose.Forward();
        wm.Update(r, {}, 0.016f, 4.0f, h);
        Check(wm.Dragging(), "tracked hand handle starts drag");
        r[1].triggerPressed = false;
        r[1].origin.x += 0.3f;
        wm.Update(r, {}, 0.016f, 4.1f, h);
        Check(dragEnds == 0, "no end while held");
        r[1].triggerDown = false;
        r[1].triggerReleased = true;
        wm.Update(r, {}, 0.016f, 4.2f, h);
        Check(!wm.Dragging() && dragEnds == 1 && endedZone == HitZone::Handle, "releasing tracked-hand handle ends drag");

        // Removal cleans up safely.
        wm.Remove("monitor-1");
        wm.Update(r, {}, 0.016f, 5.0f, h);
        Check(!wm.Find("monitor-1"), "removed windows are purged safely");
    }

    // ---- Magnetic snapping quick smoke test ----
    {
        WindowManager wm;
        Window* a = wm.Create("a", WindowKind::Video);
        Window* b = wm.Create("b", WindowKind::Video);
        a->visible = b->visible = true;
        a->appear = b->appear = 1;
        b->widthM = 1.4f;
        b->aspect = 0.5625f;
        b->pose = {Quat{}, {0.0f, 1.2f, -1.5f}};
        a->widthM = 1.0f;
        a->aspect = 0.75f;
        // Position A's left edge 5 cm from B's right edge.
        a->pose = {Quat{}, {b->widthM * 0.5f + a->widthM * 0.5f + 0.05f, 1.2f, -1.5f}};

        WindowManager::HandRay hands[2];
        WindowHit hits[2];
        hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = a->pose.Transform({0, 0, 1.0f});
        hands[1].dir = {0, 0, -1};
        hands[1].aim = {Quat{}, hands[1].origin};
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 1.0f, hits);
        hands[1].gripPressed = false;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 1.016f, hits);
        Check(wm.Dragging() && !wm.SnapVisuals().empty(), "magnetic snap preview engages");
        hands[1].gripDown = false;
        wm.Update(hands, {{}, {0, 1.2f, 0}}, 0.016f, 1.032f, hits);
        Check(wm.IsLinked(*a) && wm.IsLinked(*b), "releasing inside snap zone links screens");
        WindowManager::HandRay idle[2];
        for (int i = 0; i < 20; i++) wm.Update(idle, {{}, {0, 1.2f, 0}}, 0.016f, 1.1f + i * 0.016f, hits);
        Check(Near(a->HeightM(), b->HeightM(), 1e-3f), "horizontal snap matches height");
    }

    // ---- Decoupled dock & CancelDrag ----
    {
        WindowManager wm;
        Window* dock = wm.Create("dock", WindowKind::Ui, false);
        dock->visible = true;
        dock->appear = 1;
        dock->resizable = false;
        dock->pose = {Quat{}, {0.0f, -0.4f, -0.9f}};

        Window* mon = wm.Create("monitor-1", WindowKind::Video, false);
        mon->visible = true;
        mon->appear = 1;
        mon->pose = {Quat{}, {0.0f, 1.2f, -1.5f}};
        const Pose monInitial = mon->pose;
        const Pose dockInitial = dock->pose;

        // Grip-dragging the decoupled dock leaves monitors unmoved.
        WindowManager::HandRay hands[2];
        WindowHit hits[2];
        hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = dock->pose.Transform({0, 0, 0.8f});
        hands[1].dir = {0, 0, -1};
        hands[1].aim = {Quat{}, hands[1].origin};
        wm.Update(hands, {}, 0.016f, 0.1f, hits);
        Check(wm.Dragging() && wm.GripGrabbed(1), "grip starts dock drag");
        hands[1].gripPressed = false;
        hands[1].aim.position.x += 0.4f;
        wm.Update(hands, {}, 0.016f, 0.2f, hits);
        Check(!Near(dock->pose.position, dockInitial.position), "dock moves on grip drag");
        CheckPose(mon->pose, monInitial, "decoupled dock drag does not move monitor");

        // CancelDrag cleanly clears active drag state.
        wm.CancelDrag();
        Check(!wm.Dragging() && !wm.GripGrabbed(0) && !wm.GripGrabbed(1), "CancelDrag clears active drag");

        // Tracked-hand dragging the decoupled dock handle also leaves monitors unmoved.
        hands[1] = {};
        hands[1].valid = hands[1].isHand = hands[1].triggerDown = hands[1].triggerPressed = true;
        hands[1].origin = dock->ChromePose().Transform({0, 0, 1});
        hands[1].dir = dock->pose.Forward();
        wm.Update(hands, {}, 0.016f, 0.3f, hits);
        Check(wm.Dragging(), "tracked hand handle starts dock drag");
        hands[1].triggerPressed = false;
        hands[1].origin.x -= 0.3f;
        wm.Update(hands, {}, 0.016f, 0.4f, hits);
        CheckPose(mon->pose, monInitial, "tracked-hand decoupled dock drag does not move monitor");
        wm.CancelDrag();

        // Moving the monitor leaves the dock unmoved.
        const Pose dockBeforeMonDrag = dock->pose;
        hands[1] = {};
        hands[1].valid = hands[1].gripDown = hands[1].gripPressed = true;
        hands[1].origin = mon->pose.Transform({0, 0, 1.0f});
        hands[1].dir = {0, 0, -1};
        hands[1].aim = {Quat{}, hands[1].origin};
        wm.Update(hands, {}, 0.016f, 0.5f, hits);
        hands[1].gripPressed = false;
        hands[1].aim.position.y += 0.3f;
        wm.Update(hands, {}, 0.016f, 0.6f, hits);
        Check(!Near(mon->pose.position, monInitial.position), "monitor moves on grip drag");
        CheckPose(dock->pose, dockBeforeMonDrag, "moving monitor leaves dock unmoved");
    }

    std::puts("Window pinning tests passed");
}
