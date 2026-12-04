// Per-PC monitor layouts: settings.json round trip, damaged entries, and the pose math that
// keeps an arrangement around the dock wherever the dock is placed next.
#include "../app/src/main/cpp/app/monitor_layout.h"
#include "../app/src/main/cpp/app/settings.h"
#include "rc/platform.h"

#include <cstdio>
#include <cstdlib>

using namespace rv;
namespace rc { void Log(LogLevel, const char*, ...) {} }

static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
static bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) < eps; }
static bool Near(Vec3 a, Vec3 b) { return Length(a - b) < 1e-4f; }
static bool SamePose(const Pose& a, const Pose& b) {
    return Near(a.position, b.position) && Near(a.Forward(), b.Forward()) && Near(a.Up(), b.Up());
}
static Pose MakePose(float yaw, float pitch, float roll, Vec3 p) {
    return {Quat::Yaw(yaw) * Quat::AxisAngle({1, 0, 0}, pitch) * Quat::AxisAngle({0, 0, 1}, roll), p};
}

int main() {
    // ---- old settings files have no layouts; they load as nothing saved ----
    {
        HeadsetSettings s;
        s.FromJson(nlohmann::json{{"curvature", 0.5f}});
        Check(s.monitorLayouts.empty(), "settings without monitorLayouts load empty");
        Check(VisibleMonitorIds(nullptr, {"A", "B"}) == std::vector<std::string>({"A", "B"}),
              "with nothing saved every monitor is shown");
    }

    // ---- round trip through settings.json ----
    const Pose dock = MakePose(0.7f, -0.1f, 0, {0.4f, 0.9f, -0.6f});
    const Pose left = MakePose(1.1f, 0.05f, 0, {-0.9f, 1.3f, -1.2f});
    const Pose right = MakePose(0.2f, 0, 0.03f, {0.6f, 1.25f, -1.6f});
    HeadsetSettings saved;
    auto& pc1 = saved.monitorLayouts["pc-one"];
    CaptureMonitorLayout(pc1["\\\\.\\DISPLAY1"], dock, left, 1.45f, 3.8f);
    CaptureMonitorLayout(pc1["\\\\.\\DISPLAY2"], dock, right, 0.92f, 0.f);
    pc1["\\\\.\\DISPLAY2"].visible = false;
    pc1["\\\\.\\DISPLAY3"].visible = false;  // hidden, never moved
    saved.monitorLayouts["pc-two"]["\\\\.\\DISPLAY1"].visible = true;

    HeadsetSettings loaded;
    loaded.FromJson(nlohmann::json::parse(saved.ToJson().dump(2)));
    Check(loaded.monitorLayouts.size() == 2, "both PCs survive the round trip");
    const auto& l1 = loaded.monitorLayouts.at("pc-one");
    Check(l1.size() == 3, "every monitor of a PC survives");
    const MonitorLayout& d1 = l1.at("\\\\.\\DISPLAY1");
    const MonitorLayout& d2 = l1.at("\\\\.\\DISPLAY2");
    const MonitorLayout& d3 = l1.at("\\\\.\\DISPLAY3");
    Check(d1.visible && d1.hasLayout && Near(d1.widthM, 1.45f) && Near(d1.curveRadius, 3.8f), "layout fields survive");
    Check(!d2.visible && d2.hasLayout && Near(d2.widthM, 0.92f) && d2.curveRadius == 0, "a hidden monitor keeps its layout");
    Check(!d3.visible && !d3.hasLayout, "hidden without a layout stays that way");
    Check(loaded.monitorLayouts.at("pc-two").at("\\\\.\\DISPLAY1").visible, "another PC's entry is separate");
    // A monitor saved for one PC means nothing to another.
    Check(VisibleMonitorIds(&l1, {"\\\\.\\DISPLAY1", "\\\\.\\DISPLAY2", "\\\\.\\DISPLAY3", "\\\\.\\DISPLAY4"}) ==
              std::vector<std::string>({"\\\\.\\DISPLAY1", "\\\\.\\DISPLAY4"}),
          "hidden monitors are left out, new ones shown, order kept");
    std::map<std::string, MonitorLayout> allHidden;
    allHidden["A"].visible = false;
    Check(VisibleMonitorIds(&allHidden, {"A"}).empty(), "all hidden: nothing to stream");

    // ---- pose math: same dock gives the same place; another dock carries the arrangement ----
    Check(SamePose(RestoreMonitorPose(d1, dock), left), "restoring at the same dock gives the same pose");
    Check(SamePose(RestoreMonitorPose(d2, dock), right), "restoring a rolled monitor gives the same pose");
    const Pose dockLater = MakePose(-2.3f, 0, 0, {3.f, 1.1f, 2.f});  // another day, facing elsewhere
    const Pose leftLater = RestoreMonitorPose(d1, dockLater), rightLater = RestoreMonitorPose(d2, dockLater);
    Check(SamePose(dockLater.Inverse() * leftLater, dock.Inverse() * left), "the arrangement around the dock is kept");
    Check(SamePose(dockLater.Inverse() * rightLater, dock.Inverse() * right), "for every monitor");
    Check(Near(Length(leftLater.position - rightLater.position), Length(left.position - right.position)),
          "monitors keep their distance from each other");
    // Captured again where they were restored: nothing drifts.
    MonitorLayout again;
    CaptureMonitorLayout(again, dockLater, leftLater, d1.widthM, d1.curveRadius);
    for (int i = 0; i < 3; i++) Check(Near(again.position[i], d1.position[i]), "recapturing doesn't drift (position)");
    Check(SamePose(RestoreMonitorPose(again, dock), left), "recapturing doesn't drift (pose)");

    // ---- damaged entries: the visibility is kept where it can be, a bad layout is dropped ----
    {
        HeadsetSettings s;
        s.FromJson(nlohmann::json::parse(R"({"monitorLayouts": {
            "pc": {
                "bad-quat": {"visible": false, "hasLayout": true, "widthM": 1, "curveRadius": 0,
                             "position": [0, 0, -1], "orientation": [0, 0, 0, 0]},
                "short": {"visible": true, "hasLayout": true, "widthM": 1, "curveRadius": 0,
                          "position": [0, 0], "orientation": [0, 0, 0, 1]},
                "strings": {"visible": "yes", "hasLayout": true, "widthM": "wide"},
                "unnormalized": {"hasLayout": true, "widthM": 1.2, "curveRadius": 2,
                                 "position": [0.1, 0.2, -1.5], "orientation": [0, 0, 0, 2]},
                "not-an-object": 7
            },
            "empty-pc": [],
            "": {"x": {"visible": false}}
        }})"));
        const auto& pc = s.monitorLayouts.at("pc");
        Check(!pc.at("bad-quat").visible && !pc.at("bad-quat").hasLayout, "a zero orientation drops the layout only");
        Check(!pc.at("short").hasLayout, "a short position is dropped");
        Check(pc.at("strings").visible && !pc.at("strings").hasLayout, "wrong types fall back to defaults");
        const MonitorLayout& u = pc.at("unnormalized");
        Check(u.hasLayout && Near(u.orientation[3], 1.f) && u.visible, "orientations are normalized on load");
        Check(!pc.count("not-an-object"), "an entry that isn't an object is skipped");
        Check(!s.monitorLayouts.count("empty-pc") && !s.monitorLayouts.count(""), "bad PCs are skipped");
    }
    {
        HeadsetSettings s;
        s.FromJson(nlohmann::json{{"monitorLayouts", "nonsense"}});
        Check(s.monitorLayouts.empty(), "a monitorLayouts that isn't an object loads empty");
    }
    std::puts("Monitor layout tests passed");
}
