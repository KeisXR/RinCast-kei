// RGB -> NV12 / P010 conversion on the GPU (BT.709, limited range), so every
// encoder backend receives identical YUV input and the bitstream can signal
// its colour space precisely.
#pragma once

#include <d3d11_4.h>

#include <cstdint>
#include <memory>

#include "../util.h"

namespace rcs {

struct SharedTextureHandle {
    HANDLE handle = nullptr;
    bool ntHandle = false;  // true: owned NT handle (CloseHandle + OpenSharedResource1); false: KMT handle (OpenSharedResource)
    SharedTextureHandle() = default;
    SharedTextureHandle(HANDLE h, bool nt) : handle(h), ntHandle(nt) {}
    ~SharedTextureHandle() {
        if (ntHandle && handle) CloseHandle(handle);
    }
    SharedTextureHandle(const SharedTextureHandle&) = delete;
    SharedTextureHandle& operator=(const SharedTextureHandle&) = delete;
};

class ColorConverter {
   public:
    // Creates the YUV target (NV12 or P010) of the given size. When `shared` is true, creates a
    // cross-device shareable target (NT handle, or legacy KMT handle fallback) exposed via SharedHandle().
    bool Init(ID3D11Device* device, UINT width, UINT height, bool tenBit, bool shared = false);
    // Converts `rgb` (any size; scaled to fit) into the YUV target.
    // preBlurPx > 0 applies a gentle eye-clamped low-pass blur before YUV conversion
    // (used for low-bitrate background VR to suppress high-frequency blocking artifacts).
    bool Convert(ID3D11DeviceContext* ctx, ID3D11Texture2D* rgb, float preBlurPx = 0.f);
    // Foveated encoding (see Foveator, whose squeeze this is): `frame` holds both eyes side by
    // side at eyeWidth x eyeHeight each; the YUV target (Init's size) is the squeezed frame.
    // One pass straight from the game's frame to YUV, without the squeezed RGB copy in between.
    // foveaStart: per eye, where the full-density square starts (x, y from the top, 0..1).
    bool ConvertFoveated(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, uint32_t eyeWidth, uint32_t eyeHeight,
                         float fovea, const float foveaStart[2][2], float preBlurPx = 0.f);
    ID3D11Texture2D* Output() const { return m_yuv.Get(); }
    std::shared_ptr<SharedTextureHandle> SharedHandle() const { return m_sharedHandle; }
    DXGI_FORMAT Format() const { return m_tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12; }
    // Clears cached input SRVs (e.g. when shared VR bridge textures are recreated).
    void ResetInputCache();

   private:
    // Input texture SRV cache (4 entries covers the 3-slot VR bridge without churn).
    bool CacheInput(ID3D11Texture2D* rgb);
    // Draws the Y plane with psY, then the UV plane with psUV.
    void DrawPlanes(ID3D11DeviceContext* ctx, ID3D11PixelShader* psY, ID3D11PixelShader* psUV);

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11Texture2D> m_yuv;
    std::shared_ptr<SharedTextureHandle> m_sharedHandle;
    ComPtr<ID3D11RenderTargetView> m_rtvY;
    ComPtr<ID3D11RenderTargetView> m_rtvUV;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_psY;
    ComPtr<ID3D11PixelShader> m_psUV;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11RasterizerState> m_raster;
    // Foveated conversion, created on its first use.
    ComPtr<ID3D11PixelShader> m_fovPsY;
    ComPtr<ID3D11PixelShader> m_fovPsUV;
    ComPtr<ID3D11Buffer> m_fovParams;
    // Low-pass pre-blur conversion for low-bitrate background VR, created on first use.
    ComPtr<ID3D11PixelShader> m_blurPsY;
    ComPtr<ID3D11PixelShader> m_blurPsUV;
    ComPtr<ID3D11Buffer> m_blurParams;
    struct InputCacheEntry {
        ID3D11Texture2D* tex = nullptr;
        ComPtr<ID3D11ShaderResourceView> srv;
        UINT width = 0, height = 0;
    };
    InputCacheEntry m_inputCache[4];
    size_t m_inputCacheNext = 0;
    ID3D11ShaderResourceView* m_activeSrv = nullptr;
    UINT m_inputWidth = 0, m_inputHeight = 0;
    UINT m_width = 0, m_height = 0;
    bool m_tenBit = false;
};

}  // namespace rcs
