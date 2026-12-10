// encode-bench: measures the streamer's encoder on this GPU with a moving picture
// (the first monitor's current image, panned like a turning head) and checks loss
// recovery by reference invalidation.
//
//   encode-bench [--codec hevc|av1|h264] [--size 3664x1920] [--fps 90] [--mbps 150]
//                [--frames 300] [--desktop] [--no-split] [--foveated] [--ten-bit]
//                [--no-aq] [--two-pass] [--one-pass]
//                [--loss <frame>] [--out <bitstream>] [--yuv <nv12 file>] [--compare-foveated]
//
// --loss F drops frames F..F+3 from --out (as if lost on the network) and answers the
// loss the way the streamer does: InvalidateAfter(F-1), then the next frame is a
// recovery frame. Decode --out with ffmpeg to check that it decodes cleanly.
// --yuv writes the encoder input, for PSNR comparisons with ffmpeg.
// --compare-foveated also encodes every frame with foveation into <out>.fov, from the
// identical input, so centre and edge quality can be compared with and without it.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "../../pc/streamer/src/capture/desktop_capture.h"
#include "../../pc/streamer/src/capture/monitors.h"
#include "../../pc/streamer/src/encode/color_convert.h"
#include "../../pc/streamer/src/encode/encoder.h"
#include "../../pc/streamer/src/gpu.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"
#include "rc/platform.h"

using namespace rcs;

int main(int argc, char** argv) {
    EncoderConfig ec;
    ec.codec = rc::VideoCodec::HEVC;
    ec.width = 3664;
    ec.height = 1920;
    ec.fps = 90;
    ec.bitrateKbps = 150000;
    int frames = 300;
    int lossAt = -1;
    int lossCount = 4;
    std::string outPath, yuvPath;
    bool moving = false;           // every pixel changes, like a turning head in a game
    std::string imagePath;         // pan over this picture instead of the desktop
    bool compareFoveated = false;  // also encode every frame with foveation, into <out>.fov
    bool onePass = false;          // --desktop without the streamer's second pass
    bool synthetic = false;        // generate synthetic high-detail frame without Desktop Duplication
    bool syncConv = false;         // wait on GPU color conversion before timing Encode()
    bool splitDevice = false;      // encode on a separate ID3D11Device via shared YUV + ID3D11Fence
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--codec") {
            const std::string c = next();
            ec.codec = c == "av1" ? rc::VideoCodec::AV1 : c == "h264" ? rc::VideoCodec::H264 : rc::VideoCodec::HEVC;
        } else if (a == "--size") {
            std::sscanf(next().c_str(), "%ux%u", &ec.width, &ec.height);
        } else if (a == "--fps") {
            ec.fps = std::stof(next());
        } else if (a == "--mbps") {
            ec.bitrateKbps = uint32_t(std::stoi(next()) * 1000);
        } else if (a == "--frames") {
            frames = std::stoi(next());
        } else if (a == "--desktop") {
            ec.desktop = true;
        } else if (a == "--no-split") {
            ec.splitFrame = false;
        } else if (a == "--no-aq") {
            ec.adaptiveQuant = false;
        } else if (a == "--no-hrd") {
            ec.enforceHrd = false;
        } else if (a == "--vbv-frames") {
            ec.vbvFrames = std::stoi(next());
        } else if (a == "--multi-hw") {
            ec.multiHwInstance = true;
        } else if (a == "--two-pass") {
            ec.twoPass = true;
        } else if (a == "--one-pass") {
            onePass = true;
        } else if (a == "--foveated") {
            ec.foveated = true;
        } else if (a == "--moving") {
            moving = true;
        } else if (a == "--synthetic") {
            synthetic = true;
        } else if (a == "--sync-conv") {
            syncConv = true;
        } else if (a == "--split-device") {
            splitDevice = true;
        } else if (a == "--image") {
            imagePath = next();
        } else if (a == "--compare-foveated") {
            compareFoveated = true;
        } else if (a == "--ten-bit") {
            ec.tenBit = true;
        } else if (a == "--loss") {
            lossAt = std::stoi(next());
        } else if (a == "--lost") {
            lossCount = std::stoi(next());
        } else if (a == "--out") {
            outPath = next();
        } else if (a == "--yuv") {
            yuvPath = next();
        } else {
            std::printf("unknown option %s\n", a.c_str());
            return 2;
        }
    }
    // As the streamer does: desktop streams always take two passes.
    if (ec.desktop && !onePass) ec.twoPass = true;
    if (onePass) ec.twoPass = false;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto monitors = EnumerateMonitors();
    ComPtr<IDXGIAdapter1> adapter = !monitors.empty() ? AdapterByLuid(monitors[0].adapterLuid) : PreferredAdapter();
    if (!adapter) {
        std::printf("no DXGI adapter\n");
        return 1;
    }
    DXGI_ADAPTER_DESC ad{};
    adapter->GetDesc(&ad);
    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateDevice(adapter.Get(), &ctx);
    if (!dev) return 1;

    D3D11_TEXTURE2D_DESC sd{};
    ID3D11Texture2D* panSource = nullptr;
    DesktopCapture cap;
    bool haveCap = false;
    if (imagePath.empty() && !synthetic && !monitors.empty()) {
        if (cap.Init(dev.Get(), monitors[0], monitors[0].width, monitors[0].height)) {
            for (int i = 0; i < 40; i++) {
                if (cap.Capture(50) == DesktopCapture::Result::NewFrame) {
                    haveCap = true;
                    break;
                }
            }
        }
        if (haveCap) {
            cap.Recompose();
            cap.Output()->GetDesc(&sd);
            panSource = cap.Output();
        } else {
            std::printf("Desktop Duplication unavailable; falling back to synthetic source texture\n");
            synthetic = true;
        }
    }
    ComPtr<ID3D11Texture2D> image;
    if (!imagePath.empty()) {
        int iw = 0, ih = 0, comp = 0;
        stbi_uc* px = stbi_load(imagePath.c_str(), &iw, &ih, &comp, 4);
        if (!px) {
            std::printf("can't read %s\n", imagePath.c_str());
            return 1;
        }
        for (int p = 0; p < iw * ih; p++) std::swap(px[p * 4], px[p * 4 + 2]);
        sd.Width = UINT(iw);
        sd.Height = UINT(ih);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.SampleDesc = {1, 0};
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{px, UINT(iw) * 4, 0};
        if (FAILED(dev->CreateTexture2D(&sd, &init, &image))) {
            std::printf("can't create the image texture\n");
            return 1;
        }
        stbi_image_free(px);
        panSource = image.Get();
    } else if (synthetic || !panSource) {
        const UINT sw = std::max(ec.width, 2560u);
        const UINT sh = std::max(ec.height, 1440u);
        std::vector<uint8_t> px(size_t(sw) * sh * 4);
        for (UINT y = 0; y < sh; y++) {
            uint8_t* row = px.data() + size_t(y) * sw * 4;
            uint32_t rng = 0x9E3779B9u ^ (y * 2654435761u);
            for (UINT x = 0; x < sw; x++) {
                rng = rng * 1664525u + 1013904223u;
                const uint8_t checker = (((x >> 4) ^ (y >> 4)) & 1) ? 40 : 0;
                const uint8_t noise = uint8_t((rng >> 24) & 0x3F);
                const uint8_t r = uint8_t(((x * 255u) / sw + checker + noise) & 0xFF);
                const uint8_t g = uint8_t(((y * 255u) / sh + ((x + y) & 0x3F) + noise) & 0xFF);
                const uint8_t b = uint8_t((((x ^ y) & 0xFF) + noise) & 0xFF);
                row[x * 4 + 0] = b;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = r;
                row[x * 4 + 3] = 255;
            }
        }
        sd.Width = sw;
        sd.Height = sh;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.SampleDesc = {1, 0};
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{px.data(), sw * 4, 0};
        if (FAILED(dev->CreateTexture2D(&sd, &init, &image))) {
            std::printf("can't create synthetic texture\n");
            return 1;
        }
        panSource = image.Get();
    }
    D3D11_TEXTURE2D_DESC cd = sd;
    cd.Width = sd.Width * 3 / 4;
    cd.Height = sd.Height * 3 / 4;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    cd.MiscFlags = 0;
    if (moving) cd.BindFlags |= D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> crop;
    dev->CreateTexture2D(&cd, nullptr, &crop);
    // --moving: draws the picture into the crop, rotating and zooming it a little.
    ComPtr<ID3D11RenderTargetView> cropRtv;
    ComPtr<ID3D11ShaderResourceView> panSrv;
    ComPtr<ID3D11VertexShader> moveVs;
    ComPtr<ID3D11PixelShader> movePs;
    ComPtr<ID3D11Buffer> moveCb;
    ComPtr<ID3D11SamplerState> moveSampler;
    if (moving) {
        static const char* kMove = R"(
Texture2D src : register(t0);
SamplerState samp : register(s0);
cbuffer C : register(b0) { float2 shift; float angle; float zoom; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;
}
float4 ps(V i) : SV_Target {
    float2 p = (i.uv - 0.5) * zoom;
    float s = sin(angle), c = cos(angle);
    return src.Sample(samp, 0.5 + shift + float2(c * p.x - s * p.y, s * p.x + c * p.y));
}
)";
        auto vsb = CompileShader(kMove, "vs", "vs_5_0");
        auto psb = CompileShader(kMove, "ps", "ps_5_0");
        if (!vsb || !psb) return 1;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &moveVs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &movePs);
        dev->CreateRenderTargetView(crop.Get(), nullptr, &cropRtv);
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Format = sd.Format;
        dev->CreateShaderResourceView(panSource, &srv, &panSrv);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dev->CreateBuffer(&bd, nullptr, &moveCb);
        D3D11_SAMPLER_DESC samp{};
        samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_MIRROR;
        dev->CreateSamplerState(&samp, &moveSampler);
    }

    struct BenchWddmGuard {
        UINT prevGpu = 2;
        bool changed = false;
        LONG(WINAPI* setFn)(HANDLE, UINT) = nullptr;
        void Apply() {
            using GetFn = LONG(WINAPI*)(HANDLE, UINT*);
            using SetFn = LONG(WINAPI*)(HANDLE, UINT);
            HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
            if (!gdi) return;
            auto getFn = reinterpret_cast<GetFn>(GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"));
            setFn = reinterpret_cast<SetFn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
            if (getFn) getFn(GetCurrentProcess(), &prevGpu);
            if (!setFn) return;
            UINT target = 4;
            LONG st = setFn(GetCurrentProcess(), target);
            if (st < 0) {
                target = 3;
                st = setFn(GetCurrentProcess(), target);
            }
            if (st >= 0) changed = (target != prevGpu);
            std::printf("WDDM GPU priority: target=%u (was %u) status=0x%08lx\n", target, prevGpu,
                        static_cast<unsigned long>(st));
        }
        ~BenchWddmGuard() {
            if (changed && setFn) setFn(GetCurrentProcess(), prevGpu);
        }
    } wddmGuard;
    if (splitDevice) wddmGuard.Apply();

    ColorConverter conv;
    if (!conv.Init(dev.Get(), ec.width, ec.height, ec.tenBit, splitDevice)) return 1;
    ec.inputFormat = conv.Format();

    ComPtr<ID3D11Device> encDev;
    ComPtr<ID3D11Texture2D> sharedInputTex;
    ComPtr<ID3D11Fence> convFence;
    ComPtr<ID3D11DeviceContext4> ctx4;
    HANDLE convFenceEvent = nullptr;
    struct BenchEventGuard {
        HANDLE* h = nullptr;
        ~BenchEventGuard() {
            if (h && *h) CloseHandle(*h), *h = nullptr;
        }
    } convFenceEventGuard{&convFenceEvent};
    ID3D11Device* encoderDev = dev.Get();
    ID3D11Texture2D* encInput = conv.Output();
    if (splitDevice) {
        auto sh = conv.SharedHandle();
        std::printf("shared YUV mode: %s\n", !sh || !sh->handle ? "fallback (non-shared)" : sh->ntHandle ? "NT handle" : "KMT handle");
        if (!sh || !sh->handle) return 1;
        encDev = CreateDevice(adapter.Get());
        if (!encDev) return 1;
        ComPtr<IDXGIDevice> dxgi;
        if (SUCCEEDED(encDev.As(&dxgi))) dxgi->SetGPUThreadPriority(7);
        HRESULT openHr = E_FAIL;
        if (sh->ntHandle) {
            ComPtr<ID3D11Device1> encDev1;
            if (SUCCEEDED(encDev.As(&encDev1))) openHr = encDev1->OpenSharedResource1(sh->handle, IID_PPV_ARGS(&sharedInputTex));
        } else {
            openHr = encDev->OpenSharedResource(sh->handle, IID_PPV_ARGS(&sharedInputTex));
        }
        if (FAILED(openHr) || !sharedInputTex) {
            std::printf("OpenSharedResource failed (0x%08lx)\n", static_cast<unsigned long>(openHr));
            return 1;
        }
        ComPtr<ID3D11Device5> dev5;
        if (FAILED(dev.As(&dev5)) || FAILED(ctx.As(&ctx4)) ||
            FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&convFence)))) {
            std::printf("CreateFence failed\n");
            return 1;
        }
        convFenceEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!convFenceEvent) return 1;
        encoderDev = encDev.Get();
        encInput = sharedInputTex.Get();
    }

    auto encoder = CreateEncoder(encoderDev, ad.VendorId, ec);
    if (!encoder) return 1;
    // --compare-foveated: a second, foveated encoder gets exactly the same frames, so the
    // two outputs can be compared region by region (the panned desktop isn't repeatable).
    std::unique_ptr<VideoEncoder> fovEncoder;
    std::ofstream fovOut;
    if (compareFoveated) {
        EncoderConfig fc = ec;
        fc.foveated = true;
        fovEncoder = CreateEncoder(encoderDev, ad.VendorId, fc);
        if (!fovEncoder) return 1;
        if (!outPath.empty()) fovOut.open(outPath + ".fov", std::ios::binary);
    }
    // Quest 3 field of view (left, right, up, down tangents per eye).
    const float fov[2][4] = {{1.376f, 0.839f, 0.966f, 1.428f}, {0.839f, 1.376f, 0.966f, 1.428f}};
    encoder->SetFoveation(fov);
    if (fovEncoder) fovEncoder->SetFoveation(fov);

    std::ofstream out, yuv;
    if (!outPath.empty()) out.open(outPath, std::ios::binary);
    if (!yuvPath.empty()) yuv.open(yuvPath, std::ios::binary);
    ComPtr<ID3D11Texture2D> staging;
    if (yuv) {
        D3D11_TEXTURE2D_DESC yd;
        conv.Output()->GetDesc(&yd);
        yd.Usage = D3D11_USAGE_STAGING;
        yd.BindFlags = 0;
        yd.MiscFlags = 0;
        yd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&yd, nullptr, &staging);
    }

    std::vector<double> times;
    std::vector<double> convTimes;
    std::vector<size_t> sizes;
    ComPtr<ID3D11Query> convEvent;
    if (syncConv) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        dev->CreateQuery(&qd, &convEvent);
    }
    size_t keyBytes = 0, recoveryBytes = 0;
    bool recoveryWasKey = false;
    uint64_t lastGoodTs = 0;
    uint64_t convFenceSeq = 0;
    EncodedFrame ef;
    const UINT panW = sd.Width - cd.Width, panH = sd.Height - cd.Height;
    for (int i = 0; i < frames; i++) {
        // Smooth pan: a few pixels per frame, like a slowly turning head.
        const double t = i / double(ec.fps);
        const UINT x = UINT((0.5 + 0.5 * std::sin(t * 1.3)) * panW);
        const UINT y = UINT((0.5 + 0.5 * std::sin(t * 0.7)) * panH);
        D3D11_BOX box{x, y, 0, x + cd.Width, y + cd.Height, 1};
        if (moving) {
            const float c[4] = {float(std::sin(t * 1.7) * 0.15), float(std::sin(t * 1.1) * 0.1), float(std::sin(t * 0.9) * 0.05),
                                1.0f + float(std::sin(t * 1.3)) * 0.04f};
            ctx->UpdateSubresource(moveCb.Get(), 0, nullptr, c, 0, 0);
            ctx->OMSetRenderTargets(1, cropRtv.GetAddressOf(), nullptr);
            D3D11_VIEWPORT mv{0, 0, float(cd.Width), float(cd.Height), 0, 1};
            ctx->RSSetViewports(1, &mv);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetInputLayout(nullptr);
            ctx->VSSetShader(moveVs.Get(), nullptr, 0);
            ctx->PSSetShader(movePs.Get(), nullptr, 0);
            ctx->PSSetShaderResources(0, 1, panSrv.GetAddressOf());
            ctx->PSSetSamplers(0, 1, moveSampler.GetAddressOf());
            ctx->PSSetConstantBuffers(0, 1, moveCb.GetAddressOf());
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* noSrv = nullptr;
            ctx->PSSetShaderResources(0, 1, &noSrv);
            ID3D11RenderTargetView* noRtv = nullptr;
            ctx->OMSetRenderTargets(1, &noRtv, nullptr);
        } else {
            ctx->CopySubresourceRegion(crop.Get(), 0, 0, 0, 0, panSource, 0, &box);
        }
        const int64_t tc0 = rc::NowNs();
        conv.Convert(ctx.Get(), crop.Get());
        if (convFence && ctx4) {
            const uint64_t fenceVal = ++convFenceSeq;
            ctx4->Signal(convFence.Get(), fenceVal);
            ctx->Flush();
            if (convFence->GetCompletedValue() < fenceVal) {
                while (convFence->GetCompletedValue() < fenceVal) {
                    ResetEvent(convFenceEvent);
                    if (FAILED(convFence->SetEventOnCompletion(fenceVal, convFenceEvent))) break;
                    WaitForSingleObject(convFenceEvent, 25);
                }
            }
            convTimes.push_back(rc::NsToMs(rc::NowNs() - tc0));
        } else if (convEvent) {
            ctx->End(convEvent.Get());
            ctx->Flush();
            while (ctx->GetData(convEvent.Get(), nullptr, 0, 0) == S_FALSE) std::this_thread::yield();
            convTimes.push_back(rc::NsToMs(rc::NowNs() - tc0));
        }
        if (yuv) {
            ctx->CopyResource(staging.Get(), conv.Output());
            D3D11_MAPPED_SUBRESOURCE m{};
            ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
            const UINT bpp = ec.tenBit ? 2 : 1;
            for (UINT r = 0; r < ec.height * 3 / 2; r++)
                yuv.write(static_cast<const char*>(m.pData) + size_t(r) * m.RowPitch, ec.width * bpp);
            ctx->Unmap(staging.Get(), 0);
        }

        const bool lost = lossAt >= 0 && i >= lossAt && i < lossAt + lossCount;
        const bool recover = lossAt >= 0 && i == lossAt + lossCount;
        bool key = i == 0;
        if (recover && !encoder->InvalidateAfter(lastGoodTs)) {
            std::printf("InvalidateAfter refused: forcing a keyframe\n");
            key = true;
        }
        const int64_t t0 = rc::NowNs();
        if (!encoder->Encode(encInput, key, ef)) {
            std::printf("encode failed at frame %d\n", i);
            return 1;
        }
        times.push_back(rc::NsToMs(rc::NowNs() - t0));
        sizes.push_back(ef.data.size());
        if (ef.keyframe && i == 0) keyBytes = ef.data.size();
        if (recover) {
            recoveryBytes = ef.data.size();
            recoveryWasKey = ef.keyframe;
        }
        if (lossAt < 0 || i < lossAt) lastGoodTs = ef.timestamp;
        if (out && !lost) out.write(reinterpret_cast<const char*>(ef.data.data()), std::streamsize(ef.data.size()));
        if (fovEncoder) {
            EncodedFrame ff;
            if (!fovEncoder->Encode(encInput, key, ff)) return 1;
            if (fovOut) fovOut.write(reinterpret_cast<const char*>(ff.data.data()), std::streamsize(ff.data.size()));
        }
    }

    // Skip the first frames (session warm-up, keyframe) for the averages.
    const size_t skip = std::min<size_t>(10, times.size() / 2);
    std::vector<double> t(times.begin() + skip, times.end());
    std::sort(t.begin(), t.end());
    double sum = 0;
    for (double v : t) sum += v;
    size_t bytes = 0, maxBytes = 0;
    for (size_t i = skip; i < sizes.size(); i++) {
        bytes += sizes[i];
        maxBytes = std::max(maxBytes, sizes[i]);
    }
    const double avgBytes = double(bytes) / double(sizes.size() - skip);
    std::printf("%s %ux%u @%.0f, %u Mbps%s%s%s%s%s%s\n", encoder->Name(), ec.width, ec.height, ec.fps,
                ec.bitrateKbps / 1000, ec.desktop ? ", desktop" : "", ec.foveated ? ", foveated" : "",
                ec.splitFrame ? "" : ", no split", ec.enforceHrd ? "" : ", no HRD",
                ec.multiHwInstance ? ", multi-hw" : "", splitDevice ? ", split-device" : "");
    if (convTimes.size() > skip) {
        std::vector<double> ct(convTimes.begin() + skip, convTimes.end());
        std::sort(ct.begin(), ct.end());
        double csum = 0;
        for (double v : ct) csum += v;
        std::printf("conv ms:   avg %.2f  p50 %.2f  p95 %.2f  max %.2f\n", csum / double(ct.size()),
                    ct[ct.size() / 2], ct[ct.size() * 95 / 100], ct.back());
    }
    std::printf("encode ms: avg %.2f  p50 %.2f  p95 %.2f  max %.2f\n", sum / double(t.size()), t[t.size() / 2],
                t[t.size() * 95 / 100], t.back());
    std::printf("frame KB: avg %.1f  max %.1f  keyframe %.1f\n", avgBytes / 1024, double(maxBytes) / 1024,
                double(keyBytes) / 1024);
    if (lossAt >= 0)
        std::printf("recovery frame: %.1f KB (%s, %.1fx average)\n", double(recoveryBytes) / 1024,
                    recoveryWasKey ? "intra" : "inter", double(recoveryBytes) / avgBytes);
    return 0;
}
