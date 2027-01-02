// Floating, movable, resizable windows in 3D.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "../gfx/gl.h"
#include "../gfx/scene.h"
#include "screen_snap.h"
#include "ui.h"

namespace rv {

enum class WindowKind { Ui, Video };
enum class ChromeEdge { Bottom, Top, Right, Left };
enum class HitZone { None, Content, Handle, ResizeLeft, ResizeRight, Close, Tilt, Pin, Recenter, Unlink };

struct Window {
    std::string id;
    std::string title;
    WindowKind kind = WindowKind::Ui;
    bool visible = false;
    float baseWidthM = 0;  // before the interface size setting
    float appear = 0;      // 0..1 animated visibility
    Pose pose;             // centre of the content area
    float widthM = 1.0f;   // content width in meters
    float aspect = 0.75f;  // content height / width
    float minWidthM = 0.35f, maxWidthM = 5.f;
    float curveRadius = 0;       // meters, 0 = flat
    bool movable = true;
    bool resizable = true;
    bool showChrome = true;
    ChromeEdge chromeEdge = ChromeEdge::Bottom;  // free edge for the pill and resize handles
    bool pinnable = false;
    bool pinned = false;         // legacy dock-pinning; kept for backwards compatibility
    bool closable = false;       // a close (hide) button on the chrome pill (WindowManager::onClose)
    bool recenterable = false;   // a recenter button on the chrome pill (WindowManager::onRecenter)
    bool movementAnchor = false; // the desktop menu bar
    int snapGroup = 0;           // 0 = unlinked; >0 = shared cluster ID among linked video windows
    Window* grabProxy = nullptr; // optional redirect target when gripped
    std::string grabRedirectId;  // optional window id to grab instead when gripped (e.g. dock-popup -> dock)
    bool layerBacked = false;    // content shown by a compositor layer (hole punched)
    bool canvasLayer = false;    // UI drawn by the app into a compositor layer of its own, not the eye images
    bool chromeLayerBacked = false;   // chrome pill shown by a compositor quad layer (hole punched)
    bool chromeLayerCurrent = false;  // its chrome compositor layer already shows chromeRt, fully faded in
    bool chromeRedrawn = false;       // chromeRt was redrawn this frame
    bool removed = false;        // Remove() was called; freed at the next Update()
    // A window that does its own pointing (the keyboard): it gets both hands every frame, so one
    // can hold Shift while the other types, and says what each part of its canvas is. None lets
    // the ray through; Handle, ResizeRight and Tilt move, size and turn it like its chrome would.
    bool twoHands = false;
    PointerState hands[2];
    std::function<HitZone(Vec2 canvasPx)> zoneAt;
    float roll = 0;        // radians, turned around the way it faces (the keyboard's tilt handle)
    float chromeShow = 1;  // 0..1 animated: fades in when hovered or resizing

    // UI content (kind == Ui)
    int canvasW = 900, canvasH = 680;
    float rtScale = 1.6f;
    std::function<void(Ui&, const Rect&)> build;
    RenderTarget rt;
    RenderTarget chromeRt;
    uint64_t chromeHash = 0;
    bool needsRedraw = true;
    uint64_t lastHash = 0;
    // When the canvas was last drawn and pointed at (WindowManager::RenderCanvases), the time
    // since that its next drawing animates by, and whether it was drawn this frame.
    float lastRedrawTime = -1e9f, lastPointedTime = -1e9f, pendingDt = 0;
    bool canvasRedrawn = false;
    bool layerCurrent = false;  // its compositor layer already shows the canvas, fully faded in

    // Video content (kind == Video)
    GLuint videoTexture = 0;
    float videoCrop[4] = {0, 0, 1, 1};  // visible part of the decoder buffer
    bool videoReady = false;

    float HeightM() const { return widthM * aspect; }
    // PC monitors are big and sit further away than menus: their chrome (the pill and resize
    // corners) is drawn larger so it is as easy to read and hit. A fixed physical size
    // all the same: it doesn't stretch as the screen is resized.
    static constexpr float kVideoChromeScale = 1.5f;
    float ChromeScale() const { return kind == WindowKind::Video ? kVideoChromeScale : 1.0f; }
    float ChromeGapM() const { return 0.022f * ChromeScale(); }
    float ChromeHeightM() const { return 0.060f * ChromeScale(); }
    bool SideChrome() const { return chromeEdge == ChromeEdge::Right || chromeEdge == ChromeEdge::Left; }
    float ChromeSpanM() const { return SideChrome() ? HeightM() : widthM; }
    Pose ChromePose() const;
};

struct WindowHit {
    Window* window = nullptr;
    HitZone zone = HitZone::None;
    float distance = 1e9f;
    Vec2 uv;      // content uv (0..1, top-left origin)
    Vec3 point;   // world hit
    Vec3 normal;
};

struct SnapVisual {
    bool active = false;
    Vec3 a, b;
    Color color;
    float intensity = 0;
};

struct ChromeButton {
    HitZone zone = HitZone::None;
    const char* icon = nullptr;
    bool danger = false;   // subtle red hover highlight (Close / Unlink)
    bool active = false;   // accent tint when active
};

struct ChromeItem {
    HitZone zone = HitZone::None;
    const char* icon = nullptr;
    float x0 = 0, x1 = 0;  // physical meters from ChromePose() center
    float cx = 0;
    bool danger = false;
    bool active = false;
};

struct ChromePillLayout {
    float pillX0 = 0, pillX1 = 0;     // physical meters
    float pillPanelWidthM = 0;        // pill width + anti-aliasing margin (meters)
    float resizeLeftX1 = 0;           // -ChromeSpanM()/2 .. resizeLeftX1
    float resizeRightX0 = 0;          // resizeRightX0 .. +ChromeSpanM()/2
    float resizeWidthM = 0;
    bool hasHandle = false;
    std::vector<ChromeItem> items;
};

class WindowManager {
   public:
    bool Init(UiRenderer* ui, SceneRenderer* scene);
    Window* Create(const std::string& id, WindowKind kind, bool pinByDefault = false);
    // Apply an anchor's translation and rotation without changing any relative layout.
    void FollowAnchorMove(const Window& anchor, const Pose& before);
    Window* Find(const std::string& id);
    const Window* Find(const std::string& id) const;
    void Remove(const std::string& id);
    std::vector<std::unique_ptr<Window>>& All() { return m_windows; }

    // Data-driven chrome pill button list & physical-meter layout.
    std::vector<ChromeButton> ChromeButtons(const Window& w) const;
    ChromePillLayout ComputeChromeLayout(const Window& w) const;
    HitZone ChromeZoneAt(const Window& w, float u) const;
    bool HasVisibleChrome(const Window& w) const;

    // Magnetic screen-to-screen cluster management & animations.
    bool IsLinked(const Window& w) const;
    void UnlinkWindow(Window& w);
    std::vector<Window*> ClusterMembers(const Window& w) const;
    // `targetCurveRadius` < 0 keeps the window's curve radius.
    void AnimateWindowTo(Window& w, const Pose& targetPose, float targetWidthM, float durationS = 0.18f,
                         float targetCurveRadius = -1.0f);
    // Where `w` will settle (the active animation's target if one is running, else its current pose/width).
    Pose SettledPose(const Window& w) const;
    float SettledWidthM(const Window& w) const;
    float SettledCurveRadius(const Window& w) const;
    // The frame `members` are seen through as one display (ClusterViewFrame), from where they settle.
    Pose ViewFrame(const std::vector<Window*>& members) const;
    std::vector<SnapVisual> SnapVisuals() const;
    // Magnetic screen linking on or off (the "link screens" setting). Turning it off drops every
    // link (onSnapChange fires) and no snap preview pulls a dragged screen anywhere.
    void SetSnapEnabled(bool enabled);
    bool SnapEnabled() const { return m_snapEnabled; }
    // Level snap (the "snap level" setting): a window held by the grip settles level when its tilt
    // comes within 5 degrees, and leaves it past 7. Off: it tilts exactly as the hand does.
    void SetLevelSnapEnabled(bool enabled) { m_levelSnapEnabled = enabled; }
    bool LevelSnapEnabled() const { return m_levelSnapEnabled; }
    // Scales `w`'s whole linked cluster (or `w` alone) by `k` about `pivot`: positions, widths and
    // curve radii together, one rigid body. `k` is limited so no member leaves its width range;
    // returns the factor applied.
    float ScaleCluster(Window& w, float k, const Vec3& pivot);

    // Called from Update() when the close button is pressed; the window stays where it is (the
    // owner decides whether to hide or remove it).
    std::function<void(Window&)> onClose;
    // Called from Update() when the recenter button is pressed.
    std::function<void(Window&)> onRecenter;
    // Called from Update() when a move, resize or tilt of a window ends (the trigger/grip let go).
    std::function<void(Window&, HitZone)> onDragEnd;
    // Called when magnetic screen cluster membership changes (snap confirm or unlink).
    std::function<void()> onSnapChange;

    // Places a window in front of the head at `distance`, offset in head-yaw space.
    static Pose PlaceInFront(const Pose& head, float distance, float yawOffsetDeg = 0, float heightOffset = 0,
                             float pitchDeg = 0);
    // `headOrientation` or `refUp` is used when the window is right above or below the head.
    static Quat FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation = nullptr,
                            const Vec3* refUp = nullptr);

    WindowHit Raycast(const Vec3& origin, const Vec3& dir) const;

    struct HandRay {
        bool valid = false;
        Vec3 origin, dir;
        bool triggerDown = false;
        bool triggerPressed = false;
        bool triggerReleased = false;
        float scroll = 0;        // thumbstick y (for UI scrolling)
        float push = 0;          // thumbstick y while dragging (distance)
        float stickX = 0;        // thumbstick x while holding a window (its size)
        Pose aim;                // unsmoothed, for a window held in the hand
        bool isHand = false;     // a tracked hand: no grip, windows move by their handle
        bool gripDown = false;
        bool gripPressed = false;
        bool detachPressed = false;  // B/Y tap while gripping a linked screen to unlink
    };
    // Handles move/resize and routes pointers to UI windows.
    // Returns per hand the hit (for laser drawing / video pointer).
    void Update(const HandRay hands[2], const Pose& head, float dt, float time, WindowHit hits[2]);
    // Redraws dirty UI canvases.
    void RenderCanvases(float dt, float time);
    // Draws a UI window's content into another target (a compositor layer's image).
    void RenderCanvasTo(Window& w, GLuint fbo, int width, int height, float dt, float time);
    // Back to front from the head, once per frame, for both eyes and the compositor layers alike.
    // A window only moves past another when it's clearly nearer, so two at about the same
    // distance don't swap from frame to frame.
    void SortForDrawing(const Vec3& head);
    const std::vector<Window*>& DrawOrder() const { return m_order; }
    // Overlaps are settled per pixel by depth, so windows that cross look right too. Video windows
    // (PC monitors) drawn here, not as layers, go through `videoPost`.
    void Draw(SceneRenderer& scene, const DesktopPostProcess& videoPost = {});
    bool Dragging() const { return m_drag.window != nullptr; }
    void CancelDrag();
    // This hand's grip press took hold of a window, and the grip is still held.
    bool GripGrabbed(int hand) const { return m_gripGrabbed[hand]; }
    Ui& UiContext() { return *m_ui; }
    bool ConsumeHaptic() {
        const bool h = m_hapticPending;
        m_hapticPending = false;
        return h;
    }
    int HapticHand() const { return m_hapticHand; }
    float HapticStrength() const { return m_hapticStrength; }
    float HapticDuration() const { return m_hapticDuration; }

   private:
    void RenderChrome(Window& w, HitZone hover);
    void EnsureResizeCornerTextures();
    void PurgeRemoved();
    void TriggerHaptic(int hand, float strength = 0.15f, float duration = 0.015f);
    Window* ResolveGrabTarget(Window* w);
    void UpdateChromeEdges();
    Pose ResizeCornerPose(const Window& w, bool left, float cornerWidthM) const;
    // Applies `mover`'s move to the rest of its legacy dock/pinned group.
    void MoveGroup(const Window& mover, const Pose& before);
    // Applies `mover`'s rigid delta and proportional width scale to the rest of its snapGroup cluster.
    // A size change scales every member's curve radius too (the mover's included), so the cluster
    // keeps one shape instead of each screen bending on its own.
    void MoveCluster(Window& mover, const Pose& before, float widthBefore, const Window* skip = nullptr);
    void FinishClusterAnimations(const Window& w);
    SnapWindowDesc SettledSnapDesc(const Window& w) const;
    // Evaluates magnetic screen-to-screen snap preview with hysteresis and applies tactile detent pull.
    void UpdateSnapPreview(Window& w, Pose& targetPose, float& desiredWidth, const Vec3& headPos);
    // With controllers the grip moves any window from anywhere on it, so the center handle bar is hidden
    // on all non-twoHands windows; tracked hands have no grip and keep the handle bar.
    bool ReducedChrome(const Window& w) const { return m_controllers && !w.twoHands; }

    UiRenderer* m_r = nullptr;
    SceneRenderer* m_scene = nullptr;
    std::unique_ptr<Ui> m_ui;
    std::vector<std::unique_ptr<Window>> m_windows;
    std::vector<std::string> m_orderIds;  // last frame's order
    std::vector<Window*> m_order;
    std::unordered_map<std::string, PointerState> m_pointers;
    std::unordered_map<std::string, HitZone> m_chromeHover;
    RenderTarget m_resizeLeftRt;
    RenderTarget m_resizeRightRt;

    struct Drag {
        Window* window = nullptr;
        int hand = -1;
        HitZone zone = HitZone::None;
        float distance = 1;
        Vec3 offsetLocal;      // window centre relative to the grab point, in window space
        float startWidth = 1;
        float startSpan = 1;
        float unpreviewedWidthM = 1;
        float angle0 = 0, roll0 = 0;  // tilting
        bool grip = false;     // held by the grip, not the trigger
        bool rigid = false;    // follows the controller's aim in 6DoF, at `offset` from it
        bool group = false;    // legacy dock/pinned group move
        bool cluster = false;  // linked video snapGroup cluster move
        bool rollSnapped = true;
        Pose pivot;            // a linked cluster's corner resize scales about its middle (ViewFrame)
        Pose offset;
        std::vector<Window*> detachIgnore;
    } m_drag;

    struct SnapPreviewState {
        bool active = false;
        Window* target = nullptr;
        SnapEdge edge = SnapEdge::None;
        Pose snappedPose;
        float snappedWidthM = 1.0f;
        float snappedCurveRadius = 0.0f;
        Vec3 seamA, seamB;
    } m_snapPreview;

    struct PullApartState {
        Window* anchor = nullptr;
        Window* pullWindow = nullptr;
        int hand = -1;
        Pose aimOffset;
        Pose clusterRelPose;
        Vec3 seamA, seamB;
        float pullDist = 0.0f;
        bool hapticWarned = false;
    } m_pullApart;

    struct WindowAnim {
        Window* window = nullptr;
        Pose startPose, targetPose;
        float startWidth = 1.0f, targetWidth = 1.0f;
        float startRadius = 0.0f, targetRadius = 0.0f;
        float elapsed = 0.0f;
        float duration = 0.18f;
    };
    std::vector<WindowAnim> m_anims;

    Vec3 m_snapFlashA, m_snapFlashB;
    Color m_snapFlashColor;
    float m_snapFlashTimer = 0.0f;
    float m_snapFlashDuration = 0.35f;
    float m_snapVisualTime = 0.0f;

    int m_nextSnapGroup = 1;
    bool m_snapEnabled = true;
    bool m_levelSnapEnabled = true;
    bool m_gripGrabbed[2] = {false, false};
    bool m_controllers = false;  // a controller is pointing (not only tracked hands)
    bool m_hapticPending = false;
    int m_hapticHand = 1;
    float m_hapticStrength = 0.15f;
    float m_hapticDuration = 0.015f;
    int m_pressHand = -1;  // the hand whose press on a UI window is still held (it owns the pointer)
};

}  // namespace rv
