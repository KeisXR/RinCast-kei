// OpenXR session management for the RinCast headset app (OpenGL ES).
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <time.h>
#ifdef __ANDROID__
#include <jni.h>
#endif

#include "xr_loader.h"  // OpenXR itself, from the loader picked at run time

#include <mutex>
#include <string>
#include <vector>

#include "../gfx/gl.h"
#include "../gfx/math.h"
#include "swapchain_state.h"

struct android_app;

namespace rv {

inline Pose ToPose(const XrPosef& p) {
    return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
            {p.position.x, p.position.y, p.position.z}};
}
inline XrPosef ToXr(const Pose& p) {
    XrPosef x;
    x.orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    x.position = {p.position.x, p.position.y, p.position.z};
    return x;
}

// A swapchain with one FBO (+ shared depth) per image.
struct XrSwapchainGl {
    XrSwapchain handle = XR_NULL_HANDLE;
    int width = 0, height = 0;
    std::vector<GLuint> images;
    std::vector<GLuint> fbos;
    GLuint depth = 0;
    uint32_t acquired = 0;
    bool hasAcquired = false;
    SwapchainAcquireState acquireState;
};

struct EyeView {
    Pose pose;
    XrFovf fov;
    Mat4 projection;
    Mat4 view;
};

struct FrameState {
    XrTime predictedDisplayTime = 0;
    XrDuration period = 0;
    bool shouldRender = false;
    bool viewsValid = false;
    XrViewStateFlags viewFlags = 0;
    EyeView eyes[2];
    Pose head;
    bool headValid = false;
};

class XrContext {
   public:
    // In two steps, so the headset's family is known before the session starts: `extensions`
    // are turned on where the runtime has them.
    bool Init(android_app* app, const std::vector<const char*>& extensions);
    // The stage first instead of the local floor; velocities from poses rather than the runtime's.
    bool StartSession(bool preferStage, bool velocitiesFromPoses);
    void Shutdown();
    const std::string& RuntimeName() const { return m_runtimeName; }

    // Returns false if the app should exit.
    bool PollEvents();
    bool Running() const { return m_running; }
    bool Focused() const { return m_state == XR_SESSION_STATE_FOCUSED; }
    bool Visible() const { return m_state == XR_SESSION_STATE_VISIBLE || m_state == XR_SESSION_STATE_FOCUSED; }
    uint32_t ResumeGeneration() const { return m_resumeGeneration; }

    bool BeginFrame(FrameState& frame);
    // Renders into the eye swapchain image; returns false if acquisition failed.
    bool BindEye(int eye);
    XrResult EndFrame(const FrameState& frame, const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                      bool projectionHasAlpha, const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                      bool eyeLayer = true);

    bool CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth, XrSwapchainGl& out,
                         int mipCount = 1);
    void DestroySwapchain(XrSwapchainGl& sc);
    GLuint AcquireImage(XrSwapchainGl& sc, XrDuration timeout = 100'000'000LL);   // returns FBO
    bool ReleaseImage(XrSwapchainGl& sc);

    bool LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel = nullptr, Vec3* angVel = nullptr);

    // Display refresh rate (XR_FB_display_refresh_rate)
    std::vector<float> RefreshRates() const { return m_refreshRates; }
    float RefreshRate() const;
    void SetRefreshRate(float hz);
    void KeepRefreshRate();  // once a frame: asks again while the display isn't at the rate asked for

    // Passthrough (XR_FB_passthrough)
    bool PassthroughSupported() const { return m_passthrough != XR_NULL_HANDLE || m_alphaBlend; }
    void SetPassthrough(bool enable);
    bool PassthroughMaskSupported() const {
        return m_passthrough && HasExtension(XR_FB_TRIANGLE_MESH_EXTENSION_NAME) &&
               HasExtension(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME);
    }
    // App-space projected camera geometry, composited above the game and all UI layers.
    bool UpdatePassthroughMask(const std::vector<XrVector3f>& vertices, const std::vector<uint32_t>& indices, XrTime time);
    bool PassthroughMaskActive() const { return m_maskActive; }
    const std::string& PassthroughMaskError() const { return m_maskError; }
    // The lowest CPU and GPU levels the headset scales up from as needed (see the .cpp):
    // sustained low, or sustained high while `highPerformance` (a VR stream, where decode and
    // compositor wake-up latency matter more than heat). Remembered until the session runs, and
    // asked of the runtime only when it changes, so calling it every frame costs nothing.
    void SetPerformanceLevels(bool highPerformance = false);
    // Tells the runtime (XR_KHR_android_thread_settings) that `tid` is one of the app's worker
    // threads, so it schedules it like the render thread's helpers. A no-op off Android or
    // before the session runs. Call from the thread that runs the session (the GL thread).
    void RegisterWorkerThread(int32_t tid);
    bool PassthroughActive() const { return m_passthroughActive; }
    bool PassthroughLayerActive() const { return m_passthroughActive && m_passthroughLayer != XR_NULL_HANDLE; }
    uint32_t MaxLayerCount() const { return m_maxLayerCount; }

    XrInstance Instance() const { return m_instance; }
    XrSession Session() const { return m_session; }
    XrSpace AppSpace() const { return m_appSpace; }
    // The stage rather than the local floor, when the runtime has one. Between frames only.
    void SetPreferStage(bool stage);
    XrSpace ViewSpace() const { return m_viewSpace; }
    XrSystemId System() const { return m_system; }
    int EyeWidth() const { return m_eyes[0].width; }
    int EyeHeight() const { return m_eyes[0].height; }
    uint32_t RecommendedWidth() const { return m_recommendedWidth; }
    uint32_t RecommendedHeight() const { return m_recommendedHeight; }
    bool HasExtension(const char* name) const;
    bool CylinderLayers() const { return m_cylinder; }
    bool LayerSettings() const { return m_layerSettings; }
    bool HandTracking() const { return m_handTracking; }
    // Recentering / boundary changes: incremented whenever the app space moves.
    int SpaceGeneration() const { return m_spaceGeneration; }
    int RecenterGeneration() const { return m_recenterGeneration; }
    XrTime RecenterChangeTime() const { return m_recenterChangeTime; }
    int64_t ToMonotonicNs(XrTime t) const;
    XrTime FromMonotonicNs(int64_t ns) const;
    bool HeadsetMounted() const { return m_mounted; }

   private:
    bool InitEgl();
    bool CreateInstance(android_app* app, const std::vector<const char*>& extra);
    bool CreateSession(bool preferStage);
    bool CreateAppSpace();
    void HandleStateChange(XrSessionState state);

    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    EGLSurface m_surface = EGL_NO_SURFACE;
    EGLConfig m_config = nullptr;

    XrInstance m_instance = XR_NULL_HANDLE;
    XrSystemId m_system = XR_NULL_SYSTEM_ID;
    XrSession m_session = XR_NULL_HANDLE;
    XrSpace m_appSpace = XR_NULL_HANDLE;
    // LocateSpace runs on the app's pose thread as well: the app space isn't replaced under it.
    std::mutex m_spaceMutex;
    XrReferenceSpaceType m_appSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    bool m_preferStage = false;
    XrSpace m_viewSpace = XR_NULL_HANDLE;
    XrSpace m_localSpace = XR_NULL_HANDLE;
    XrSessionState m_state = XR_SESSION_STATE_UNKNOWN;
    uint32_t m_resumeGeneration = 0;
    bool m_userPresent = true;
    bool m_running = false;
    bool m_mounted = true;
    int m_spaceGeneration = 0;
    int m_recenterGeneration = 0;
    XrTime m_recenterChangeTime = 0;
    int64_t m_lastRecenterEventNs = 0;
    bool m_haveLocalInApp = false;
    Pose m_lastLocalInApp;
    std::vector<std::string> m_extensions;
    std::string m_runtimeName;
    uint32_t m_recommendedWidth = 0, m_recommendedHeight = 0;
    uint32_t m_maxLayerCount = XR_MIN_COMPOSITION_LAYERS_SUPPORTED;
    XrSwapchainGl m_eyes[2];
    EyeView m_lastEyes[2]{};
    bool m_haveLastEyes = false;
    int64_t m_lastInvalidViewsLogNs = 0;
    void ApplyPendingWorkers();

    std::vector<float> m_refreshRates;
    float m_requestedHz = 0;
    float m_targetHz = 0;  // the supported rate nearest m_requestedHz
    int64_t m_refreshCheckNs = 0;
    bool m_rateLoweredBySystem = false;  // the headset moved the display off the rate asked for (heat)
    bool m_cpuThermalThrottled = false;  // XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT (CPU / THERMAL)
    bool m_gpuThermalThrottled = false;  // XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT (GPU / THERMAL)
    bool m_cylinder = false;
    // Linux: the runtime takes the GL ES context under XR_KHR_opengl_enable (no ES extension).
    bool m_glNotEs = false;
    bool m_layerSettings = false;
    bool m_handTracking = false;
    bool m_velocitiesFromPoses = false;
    bool m_highPerformance = false;  // asked for by SetPerformanceLevels
    int m_perfApplied = -1;          // what the runtime was last told: -1 nothing yet, 0 low, 1 high
    // Worker thread IDs registered before the session became READY are applied once it does.
    std::mutex m_workerThreadsMutex;
    std::vector<int32_t> m_workerThreads;
    bool m_workersDirty = false;

    XrPassthroughFB m_passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB m_passthroughLayer = XR_NULL_HANDLE;
    bool m_passthroughActive = false;
    void DestroyPassthroughMask();
    friend struct PassthroughMaskTest;
    XrPassthroughLayerFB m_maskLayer = XR_NULL_HANDLE;
    XrTriangleMeshFB m_maskMesh = XR_NULL_HANDLE;
    XrGeometryInstanceFB m_maskGeometry = XR_NULL_HANDLE;
    bool m_maskActive = false;
    int64_t m_maskRetryNs = 0;
    std::string m_maskError;
    uint32_t m_maskVertexCapacity = 0, m_maskTriangleCapacity = 0, m_maskVertexCount = 0;
    std::vector<uint32_t> m_maskIndices;
    PFN_xrTriangleMeshBeginUpdateFB m_maskBegin = nullptr;
    PFN_xrTriangleMeshGetVertexBufferFB m_maskGetVertices = nullptr;
    PFN_xrTriangleMeshGetIndexBufferFB m_maskGetIndices = nullptr;
    PFN_xrTriangleMeshEndUpdateFB m_maskEnd = nullptr;
    PFN_xrTriangleMeshBeginVertexBufferUpdateFB m_maskBeginVertices = nullptr;
    PFN_xrTriangleMeshEndVertexBufferUpdateFB m_maskEndVertices = nullptr;
    PFN_xrGeometryInstanceSetTransformFB m_maskTransform = nullptr;
    // Runtimes without XR_FB_passthrough (Android XR) show the cameras behind a frame submitted
    // with the alpha-blend environment mode instead.
    bool m_alphaBlend = false;

    PFN_xrConvertTimespecTimeToTimeKHR m_fromTimespec = nullptr;
    PFN_xrConvertTimeToTimespecTimeKHR m_toTimespec = nullptr;
};

const char* XrResultString(XrResult r);

}  // namespace rv
