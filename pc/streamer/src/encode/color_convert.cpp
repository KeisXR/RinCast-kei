#include "color_convert.h"

#include <cstring>

#include "../gpu.h"
#include "rc/platform.h"

namespace rcs {

// BT.709 limited range. Chroma is sampled at the centre of each 2x2 block
// (bilinear tap at the shared corner averages the four source pixels).
static const char* kShader = R"(
Texture2D src : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;
}
static const float3 kY = float3(0.2126, 0.7152, 0.0722);
static const float3 kU = float3(-0.1146, -0.3854, 0.5);
static const float3 kV = float3(0.5, -0.4542, -0.0458);
float psY(V i) : SV_Target {
    float3 rgb = saturate(src.Sample(samp, i.uv).rgb);
    return dot(rgb, kY) * (219.0 / 255.0) + 16.0 / 255.0;
}
float2 psUV(V i) : SV_Target {
    float3 rgb = saturate(src.Sample(samp, i.uv).rgb);
    return float2(dot(rgb, kU), dot(rgb, kV)) * (224.0 / 255.0) + 128.0 / 255.0;
}
// P010 stores 10-bit samples shifted left by 6 in 16-bit UNORM (64..940 -> 4096..60160,
// neutral chroma 512 -> 32768, chroma 64..960 -> 4096..61440).
float psY10(V i) : SV_Target {
    float3 rgb = saturate(src.Sample(samp, i.uv).rgb);
    return dot(rgb, kY) * (56064.0 / 65535.0) + 4096.0 / 65535.0;
}
float2 psUV10(V i) : SV_Target {
    float3 rgb = saturate(src.Sample(samp, i.uv).rgb);
    return float2(dot(rgb, kU), dot(rgb, kV)) * (57344.0 / 65535.0) + 32768.0 / 65535.0;
}
)";

// Foveated: the same Y and UV as Foveator::Squeeze into an RGB frame and kShader from that,
// in one pass from the game's frame. Squeezed() is Foveator's pixel shader (keep the two in
// step), evaluated at a squeezed-frame position; saturate() stands for its 8-bit target's
// clamp. Y takes it at its own pixel; UV averages it at the four Y pixels of its 2x2 block,
// as kShader's bilinear tap at their shared corner averaged the four squeezed pixels.
// SampleLevel 0 is Sample on this single-mip input, without derivatives in branches.
static const char* kFoveatedShader = R"(
Texture2D src : register(t0);
SamplerState samp : register(s0);
cbuffer Params : register(b0) {
    float4 start;    // left eye x, y, right eye x, y
    float4 layout;   // F, density x, density y
    float4 texel;    // 1 / full frame width, 1 / height, 1 / squeezed frame width, 1 / height
};
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
static const float3 kY = float3(0.2126, 0.7152, 0.0722);
static const float3 kU = float3(-0.1146, -0.3854, 0.5);
static const float3 kV = float3(0.5, -0.4542, -0.0458);
// Full-picture position (0..1) of a squeezed position e, along one axis of an eye.
float Unsqueeze(float e, float a, float s) {
    float F = layout.x;
    float p = e * (F + (1 - F) * s);
    if (p < a * s) return p / s;
    if (p < a * s + F) return a + (p - a * s);
    return a + F + (p - a * s - F) / s;
}
// The squeezed frame's colour at e (0..1 over both eyes).
float3 Squeezed(float2 e) {
    float eye = e.x < 0.5 ? 0 : 1;
    float2 a = eye < 0.5 ? start.xy : start.zw;
    float ux = Unsqueeze(e.x * 2 - eye, a.x, layout.y);
    float uy = Unsqueeze(e.y, a.y, layout.z);
    // Stay inside this eye's half.
    float2 uv = float2(clamp((ux + eye) * 0.5, eye * 0.5 + texel.x, eye * 0.5 + 0.5 - texel.x), uy);
    // Taps a quarter of the covered stretch either side of the centre.
    float2 o = float2(ux < a.x || ux >= a.x + layout.x ? 0.25 * texel.x / layout.y : 0,
                      uy < a.y || uy >= a.y + layout.x ? 0.25 * texel.y / layout.z : 0);
    float3 c;
    if (o.x == 0 && o.y == 0) {
        c = src.SampleLevel(samp, uv, 0).rgb;
    } else {
        c = 0.25 * (src.SampleLevel(samp, uv + float2(-o.x, -o.y), 0).rgb + src.SampleLevel(samp, uv + float2(o.x, -o.y), 0).rgb +
                    src.SampleLevel(samp, uv + float2(-o.x, o.y), 0).rgb + src.SampleLevel(samp, uv + float2(o.x, o.y), 0).rgb);
    }
    return saturate(c);
}
float psY(V i) : SV_Target {
    return dot(Squeezed(i.uv), kY) * (219.0 / 255.0) + 16.0 / 255.0;
}
float2 psUV(V i) : SV_Target {
    float2 h = 0.5 * texel.zw;  // half a squeezed pixel: the block's four pixel centres
    float3 rgb = 0.25 * (Squeezed(i.uv + float2(-h.x, -h.y)) + Squeezed(i.uv + float2(h.x, -h.y)) +
                         Squeezed(i.uv + float2(-h.x, h.y)) + Squeezed(i.uv + float2(h.x, h.y)));
    return float2(dot(rgb, kU), dot(rgb, kV)) * (224.0 / 255.0) + 128.0 / 255.0;
}
float psY10(V i) : SV_Target {
    return dot(Squeezed(i.uv), kY) * (56064.0 / 65535.0) + 4096.0 / 65535.0;
}
float2 psUV10(V i) : SV_Target {
    float2 h = 0.5 * texel.zw;
    float3 rgb = 0.25 * (Squeezed(i.uv + float2(-h.x, -h.y)) + Squeezed(i.uv + float2(h.x, -h.y)) +
                         Squeezed(i.uv + float2(-h.x, h.y)) + Squeezed(i.uv + float2(h.x, h.y)));
    return float2(dot(rgb, kU), dot(rgb, kV)) * (57344.0 / 65535.0) + 32768.0 / 65535.0;
}
)";

namespace {

struct FoveatedParams {
    float start[4];
    float layout[4];
    float texel[4];
};
static_assert(sizeof(FoveatedParams) % 16 == 0, "constant buffers are whole 16-byte registers");

}  // namespace

bool ColorConverter::Init(ID3D11Device* device, UINT width, UINT height, bool tenBit, bool shared) {
    if (m_device.Get() != device || m_tenBit != tenBit) {
        m_fovPsY.Reset();
        m_fovPsUV.Reset();
        m_fovParams.Reset();
    }
    m_device = device;
    m_width = width;
    m_height = height;
    m_tenBit = tenBit;
    m_sharedHandle.reset();
    m_rtvY.Reset();
    m_rtvUV.Reset();
    m_yuv.Reset();
    ResetInputCache();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = E_FAIL;
    if (shared) {
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        hr = device->CreateTexture2D(&td, nullptr, &m_yuv);
        if (SUCCEEDED(hr)) {
            ComPtr<IDXGIResource1> res;
            HANDLE h = nullptr;
            if (SUCCEEDED(m_yuv.As(&res)) &&
                SUCCEEDED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                  nullptr, &h)) &&
                h) {
                m_sharedHandle = std::make_shared<SharedTextureHandle>(h, true);
            } else {
                m_yuv.Reset();
            }
        }
        if (!m_yuv) {
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            hr = device->CreateTexture2D(&td, nullptr, &m_yuv);
            if (SUCCEEDED(hr)) {
                ComPtr<IDXGIResource> res;
                HANDLE h = nullptr;
                if (SUCCEEDED(m_yuv.As(&res)) && SUCCEEDED(res->GetSharedHandle(&h)) && h) {
                    m_sharedHandle = std::make_shared<SharedTextureHandle>(h, false);
                } else {
                    m_yuv.Reset();
                }
            }
        }
        if (!m_yuv) {
            RC_LOGW("Create shared YUV texture failed; falling back to non-shared");
            td.MiscFlags = 0;
            hr = device->CreateTexture2D(&td, nullptr, &m_yuv);
        }
    } else {
        hr = device->CreateTexture2D(&td, nullptr, &m_yuv);
    }
    if (FAILED(hr) || !m_yuv) {
        RC_LOGE("Create YUV texture failed: %s", HResultString(hr).c_str());
        return false;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    if (FAILED(device->CreateRenderTargetView(m_yuv.Get(), &rd, &m_rtvY))) return false;
    rd.Format = tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(device->CreateRenderTargetView(m_yuv.Get(), &rd, &m_rtvUV))) return false;

    auto vs = CompileShader(kShader, "vs", "vs_5_0");
    auto psY = CompileShader(kShader, tenBit ? "psY10" : "psY", "ps_5_0");
    auto psUV = CompileShader(kShader, tenBit ? "psUV10" : "psUV", "ps_5_0");
    if (!vs || !psY || !psUV) return false;
    device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs);
    device->CreatePixelShader(psY->GetBufferPointer(), psY->GetBufferSize(), nullptr, &m_psY);
    device->CreatePixelShader(psUV->GetBufferPointer(), psUV->GetBufferSize(), nullptr, &m_psUV);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    device->CreateSamplerState(&sd, &m_sampler);
    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    device->CreateRasterizerState(&rs, &m_raster);
    return true;
}

void ColorConverter::ResetInputCache() {
    for (auto& e : m_inputCache) {
        e.tex = nullptr;
        e.srv.Reset();
    }
    m_inputCacheNext = 0;
    m_activeSrv = nullptr;
}

bool ColorConverter::CacheInput(ID3D11Texture2D* rgb) {
    for (const auto& e : m_inputCache) {
        if (e.tex == rgb && e.srv) {
            m_activeSrv = e.srv.Get();
            return true;
        }
    }
    D3D11_TEXTURE2D_DESC desc;
    rgb->GetDesc(&desc);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    // Shared VR textures are typeless; read the raw (gamma-encoded) values.
    sd.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS   ? DXGI_FORMAT_R8G8B8A8_UNORM
                : desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                               : desc.Format;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(m_device->CreateShaderResourceView(rgb, &sd, &srv))) return false;
    InputCacheEntry& slot = m_inputCache[m_inputCacheNext];
    m_inputCacheNext = (m_inputCacheNext + 1) % std::size(m_inputCache);
    slot.tex = rgb;
    slot.srv = srv;
    m_activeSrv = srv.Get();
    return true;
}

void ColorConverter::DrawPlanes(ID3D11DeviceContext* ctx, ID3D11PixelShader* psY, ID3D11PixelShader* psUV) {
    // The input may still be bound as a render target (e.g. by the capture
    // compositor); D3D11 would silently drop the SRV binding in that case.
    ctx->OMSetRenderTargets(1, m_rtvY.GetAddressOf(), nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &m_activeSrv);
    ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    ctx->RSSetState(m_raster.Get());
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(nullptr, 0);

    D3D11_VIEWPORT vp{0, 0, float(m_width), float(m_height), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, m_rtvY.GetAddressOf(), nullptr);
    ctx->PSSetShader(psY, nullptr, 0);
    ctx->Draw(3, 0);

    vp.Width = float(m_width / 2);
    vp.Height = float(m_height / 2);
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, m_rtvUV.GetAddressOf(), nullptr);
    ctx->PSSetShader(psUV, nullptr, 0);
    ctx->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
}

bool ColorConverter::Convert(ID3D11DeviceContext* ctx, ID3D11Texture2D* rgb) {
    if (!CacheInput(rgb)) return false;
    DrawPlanes(ctx, m_psY.Get(), m_psUV.Get());
    return true;
}

bool ColorConverter::ConvertFoveated(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, uint32_t eyeWidth,
                                     uint32_t eyeHeight, float fovea, const float foveaStart[2][2]) {
    if (!eyeWidth || !eyeHeight || !(fovea > 0 && fovea < 1) || m_width < 2 || m_height < 2) return false;
    if (!m_fovParams) {
        // Compiled once for the process: every converter (one per YUV target and size) shares it.
        // Kept to the end of the process, never released from a static destructor.
        static ID3DBlob* const psY8 = CompileShader(kFoveatedShader, "psY", "ps_5_0").Detach();
        static ID3DBlob* const psUV8 = CompileShader(kFoveatedShader, "psUV", "ps_5_0").Detach();
        static ID3DBlob* const psY10 = CompileShader(kFoveatedShader, "psY10", "ps_5_0").Detach();
        static ID3DBlob* const psUV10 = CompileShader(kFoveatedShader, "psUV10", "ps_5_0").Detach();
        ID3DBlob* const psY = m_tenBit ? psY10 : psY8;
        ID3DBlob* const psUV = m_tenBit ? psUV10 : psUV8;
        if (!psY || !psUV) return false;
        if (FAILED(m_device->CreatePixelShader(psY->GetBufferPointer(), psY->GetBufferSize(), nullptr, &m_fovPsY)) ||
            FAILED(m_device->CreatePixelShader(psUV->GetBufferPointer(), psUV->GetBufferSize(), nullptr, &m_fovPsUV)))
            return false;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(FoveatedParams);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_fovParams))) return false;
    }
    if (!CacheInput(frame)) return false;

    // As Foveator::Squeeze: the squeezed eye is half the YUV target's width.
    const float F = fovea;
    FoveatedParams p{};
    std::memcpy(p.start, foveaStart, sizeof(float) * 4);
    p.layout[0] = F;
    p.layout[1] = (float(m_width / 2) / eyeWidth - F) / (1 - F);
    p.layout[2] = (float(m_height) / eyeHeight - F) / (1 - F);
    p.texel[0] = 1.f / (eyeWidth * 2);
    p.texel[1] = 1.f / eyeHeight;
    p.texel[2] = 1.f / m_width;
    p.texel[3] = 1.f / m_height;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(ctx->Map(m_fovParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    std::memcpy(mapped.pData, &p, sizeof(p));
    ctx->Unmap(m_fovParams.Get(), 0);

    ctx->PSSetConstantBuffers(0, 1, m_fovParams.GetAddressOf());
    DrawPlanes(ctx, m_fovPsY.Get(), m_fovPsUV.Get());
    ID3D11Buffer* nullBuffer = nullptr;
    ctx->PSSetConstantBuffers(0, 1, &nullBuffer);
    return true;
}

}  // namespace rcs
