// Floating, movable, resizable windows in 3D.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../gfx/gl.h"
#include "../gfx/scene.h"
#include "ui.h"

namespace rv {

enum class WindowKind { Ui, Video };
enum class HitZone { None, Content, Handle, ResizeLeft, ResizeRight, Close, Tilt, Pin };

struct Window {
    std::string id;
    std::string title;
    WindowKind kind = WindowKind::Ui;
    bool visible = false;
    float baseWidthM = 0;  // before the interface size setting
    float appear = 0;           // 0..1 animated visibility
    Pose pose;                  // centre of the content area
    float widthM = 1.0f;        // content width in meters
    float aspect = 0.75f;       // content height / width
    float minWidthM = 0.35f, maxWidthM = 5.f;
    float curveRadius = 0;      // meters, 0 = flat
    bool movable = true;
    bool resizable = true;
    bool showChrome = true;     // handle bar under the window
    bool pinnable = false;
    bool pinned = false;        // follows the desktop menu bar; still independently movable
    bool closable = false;      // a close (hide) button on the handle bar (WindowManager::onClose)
    bool movementAnchor = false; // the desktop menu bar
    bool layerBacked = false;   // content shown by a compositor layer (hole punched)
    bool canvasLayer = false;   // UI drawn by the app into a compositor layer of its own, not the eye images
    bool removed = false;       // Remove() was called; freed at the next Update()
    // A window that does its own pointing (the keyboard): it gets both hands every frame, so one
    // can hold Shift while the other types, and says what each part of its canvas is. None lets
    // the ray through; Handle, ResizeRight and Tilt move, size and turn it like its chrome would.
    bool twoHands = false;
    PointerState hands[2];
    std::function<HitZone(Vec2 canvasPx)> zoneAt;
    float roll = 0;             // radians, turned around the way it faces (the keyboard's tilt handle)
    float chromeShow = 1;       // 0..1 animated: an unlinked window's cut-down bar shows only while pointed at

    // UI content (kind == Ui)
    int canvasW = 900, canvasH = 680;
    float rtScale = 1.6f;
    std::function<void(Ui&, const Rect&)> build;
    RenderTarget rt;
    RenderTarget chromeRt;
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
    float ChromeGapM() const { return std::max(0.022f, widthM * 0.025f); }
    float ChromeHeightM() const { return std::max(0.045f, widthM * 0.05f); }
    Pose ChromePose() const;
};

struct WindowHit {
    Window* window = nullptr;
    HitZone zone = HitZone::None;
    float distance = 1e9f;
    Vec2 uv;          // content uv (0..1, top-left origin)
    Vec3 point;       // world hit
    Vec3 normal;
};

class WindowManager {
   public:
    bool Init(UiRenderer* ui, SceneRenderer* scene);
    Window* Create(const std::string& id, WindowKind kind, bool pinByDefault = false);
    // Apply an anchor's translation and rotation without changing any relative layout.
    void FollowAnchorMove(const Window& anchor, const Pose& before);
    Window* Find(const std::string& id);
    void Remove(const std::string& id);
    std::vector<std::unique_ptr<Window>>& All() { return m_windows; }

    // What a point on a window's handle bar is, from its left (u = 0) to its right edge (u = 1).
    // The close button sits on the left, mirroring the pin on the right; both stay clear of the
    // resize corners and the handle in the middle.
    static constexpr float kCloseLeft = 0.13f, kCloseRight = 0.27f;
    static constexpr float kPinLeft = 0.73f, kPinRight = 0.87f;
    static HitZone ChromeZoneAt(const Window& w, float u);

    // Called from Update() when the close button is pressed; the window stays where it is (the
    // owner decides whether to hide or remove it).
    std::function<void(Window&)> onClose;
    // Called from Update() when a move, resize or tilt of a window ends (the trigger let go).
    std::function<void(Window&, HitZone)> onDragEnd;

    // Places a window in front of the head at `distance`, offset in head-yaw space.
    static Pose PlaceInFront(const Pose& head, float distance, float yawOffsetDeg = 0, float heightOffset = 0,
                             float pitchDeg = 0);
    // `headOrientation` is used when the window is right above or below the head.
    static Quat FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation = nullptr);

    WindowHit Raycast(const Vec3& origin, const Vec3& dir);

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
    // This hand's grip press took hold of a window, and the grip is still held.
    bool GripGrabbed(int hand) const { return m_gripGrabbed[hand]; }
    Ui& UiContext() { return *m_ui; }
    bool ConsumeHaptic() {
        const bool h = m_hapticPending;
        m_hapticPending = false;
        return h;
    }
    int HapticHand() const { return m_hapticHand; }

   private:
    void RenderChrome(Window& w, HitZone hover);
    void PurgeRemoved();
    // Applies `mover`'s move to the rest of its linked group: the dock and every pinned window.
    void MoveGroup(const Window& mover, const Pose& before);
    // With controllers the grip moves a window from anywhere on it, so an unlinked window's bar
    // is cut down to its pin and resize edges. Hands have no grip and keep the handle.
    bool ReducedChrome(const Window& w) const { return m_controllers && w.pinnable && !w.pinned; }

    UiRenderer* m_r = nullptr;
    SceneRenderer* m_scene = nullptr;
    std::unique_ptr<Ui> m_ui;
    std::vector<std::unique_ptr<Window>> m_windows;
    std::vector<std::string> m_orderIds;  // last frame's order
    std::vector<Window*> m_order;
    std::unordered_map<std::string, PointerState> m_pointers;
    std::unordered_map<std::string, HitZone> m_chromeHover;

    struct Drag {
        Window* window = nullptr;
        int hand = -1;
        HitZone zone = HitZone::None;
        float distance = 1;
        Vec3 offsetLocal;     // window centre relative to the grab point, in window space
        float startWidth = 1;
        float startSpan = 1;
        float angle0 = 0, roll0 = 0;  // tilting
        bool grip = false;    // held by the grip, not the trigger
        bool rigid = false;   // follows the controller's aim in 6DoF, at `offset` from it
        bool group = false;   // a linked window's handle: the whole group moves with it
        Pose offset;
    } m_drag;
    bool m_gripGrabbed[2] = {false, false};
    bool m_controllers = false;  // a controller is pointing (not only tracked hands)
    bool m_hapticPending = false;
    int m_hapticHand = 1;
    int m_pressHand = -1;  // the hand whose press on a UI window is still held (it owns the pointer)
};

}  // namespace rv
