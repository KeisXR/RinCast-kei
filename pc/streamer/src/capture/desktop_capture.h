// DXGI Desktop Duplication of one monitor, composed with the mouse cursor
// and scaled into an encoder-ready BGRA texture. An HDR desktop (scRGB, FP16)
// is tone mapped to SDR on the way.
#pragma once

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <vector>

#include "../gpu.h"
#include "monitors.h"

namespace rcs {

class DesktopCapture {
   public:
    // ModeChanged: the monitor's size, rotation or colour format is no longer what the stream was
    // set up for (reported once per change). Capture carries on, scaled into the old output size,
    // and a frame was composed if one came: the caller should set the stream up again.
    enum class Result { NewFrame, NoChange, Lost, Error, ModeChanged };

    // `device` must live on the monitor's adapter.
    bool Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight);
    void Shutdown();

    // Waits up to timeoutMs for a desktop or cursor update.
    Result Capture(UINT timeoutMs);
    // Re-renders the last frame (used to produce a keyframe without changes).
    void Recompose();

    ID3D11Texture2D* Output() const { return m_output.Get(); }
    UINT Width() const { return m_outWidth; }
    UINT Height() const { return m_outHeight; }
    // Cursor in output pixels, (-1, -1) when hidden.
    POINT CursorPosition() const;
    const MonitorInfo& Monitor() const { return m_monitor; }
    bool HasDesktop() const { return m_haveDesktop; }

   private:
    bool CreateDuplication();
    bool CreateDesktopTexture(UINT width, UINT height, DXGI_FORMAT format);
    void NoteMode();
    void UpdateCursorShape(const DXGI_OUTDUPL_FRAME_INFO& info);
    void Compose();

    MonitorInfo m_monitor;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<IDXGIOutputDuplication> m_dup;
    DXGI_OUTDUPL_DESC m_dupDesc{};
    UINT m_frameWidth = 0, m_frameHeight = 0;  // the duplicated frames' size (unrotated)
    DXGI_FORMAT m_frameFormat = DXGI_FORMAT_B8G8R8A8_UNORM;  // FP16 (scRGB) while Windows HDR is on
    int m_rotation = 0;                        // 0/90/180/270, from the duplication
    UINT m_logicalWidth = 0, m_logicalHeight = 0;  // the desktop as it appears (rotated): cursor space
    float m_sdrScale = 1.f;                    // HDR: scRGB value of SDR white (hdr::SdrScale)
    DXGI_FORMAT m_lastFrameFormat = DXGI_FORMAT_UNKNOWN;  // of the last frame taken, for format changes
    bool m_modeChanged = false;                // to report from the next Capture
    uint64_t m_reportedMode = 0;               // the last mode reported, so each is said once
    QuadRenderer m_quad;

    ComPtr<ID3D11Texture2D> m_desktop;  // last full desktop image (source orientation)
    ComPtr<ID3D11ShaderResourceView> m_desktopSrv;
    ComPtr<ID3D11Texture2D> m_output;
    ComPtr<ID3D11RenderTargetView> m_outputRtv;
    UINT m_outWidth = 0, m_outHeight = 0;
    bool m_haveDesktop = false;
    uint32_t m_dupFailures = 0;

    // Cursor
    ComPtr<ID3D11ShaderResourceView> m_cursorColor;   // BGRA with alpha
    ComPtr<ID3D11ShaderResourceView> m_cursorInvert;  // white where pixels invert
    bool m_cursorHasInvert = false;
    int m_cursorW = 0, m_cursorH = 0;
    POINT m_cursorHotspot{};
    POINT m_cursorPos{};   // monitor-local desktop pixels (top-left of shape)
    bool m_cursorVisible = false;
    std::vector<uint8_t> m_shapeBuffer;
};

}  // namespace rcs
