#include "Renderer.h"
#include "WindowPresenter.h"
#include "SpecializedPresenter.h"
#include "MonitorUtil.h"
#include "Log.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace ds {

namespace {

// One quad, no vertex buffer: positions come from SV_VertexID and the cbuffer.
const char kShaderSource[] =
    "cbuffer QuadCB : register(b0)\n"
    "{\n"
    "    float4 gPos;  // x,y = top-left in NDC, z,w = size in NDC (positive)\n"
    "    float4 gUv;   // x,y = uv origin,       z,w = uv size\n"
    "};\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut VSMain(uint vid : SV_VertexID)\n"
    "{\n"
    "    float2 c = float2((float)(vid & 1u), (float)((vid >> 1u) & 1u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(gPos.x + c.x * gPos.z, gPos.y - c.y * gPos.w, 0.0f, 1.0f);\n"
    "    o.uv  = float2(gUv.x + c.x * gUv.z, gUv.y + c.y * gUv.w);\n"
    "    return o;\n"
    "}\n"
    "Texture2D    gTex : register(t0);\n"
    "SamplerState gSmp : register(s0);\n"
    "float4 PSMain(VSOut i) : SV_Target\n"
    "{\n"
    "    return gTex.Sample(gSmp, i.uv);\n"
    "}\n";

struct QuadCB {
    float pos[4];
    float uv[4];
};

bool CompileShader(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
    ComPtr<ID3DBlob> errors;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
#if defined(_DEBUG)
    flags |= D3DCOMPILE_DEBUG;
#endif
    const HRESULT hr = ::D3DCompile(kShaderSource, sizeof(kShaderSource) - 1,
                                    "dscomp.hlsl", nullptr, nullptr, entry, target,
                                    flags, 0, &blob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            DS_ERR(L"shader '%S' compile failed: %S", entry,
                   static_cast<const char*>(errors->GetBufferPointer()));
        } else {
            DS_ERR(L"shader '%S' compile failed: %s", entry, HrString(hr));
        }
        return false;
    }
    return true;
}

// Finds the adapter that drives 'deviceName'; falls back to adapter 0.
bool PickAdapter(IDXGIFactory5* factory, const std::wstring& deviceName,
                 ComPtr<IDXGIAdapter1>& outAdapter) {
    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(ai, &a) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> o;
            if (a->EnumOutputs(oi, &o) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od = {};
            if (FAILED(o->GetDesc(&od))) continue;
            if (::_wcsicmp(od.DeviceName, deviceName.c_str()) == 0) {
                outAdapter = a;
                return true;
            }
        }
    }
    DS_WARN(L"physical device '%s' not matched to an adapter; using adapter 0",
            deviceName.c_str());
    ComPtr<IDXGIAdapter1> a0;
    if (factory->EnumAdapters1(0, &a0) == DXGI_ERROR_NOT_FOUND) return false;
    outAdapter = a0;
    return true;
}

} // namespace

Renderer::~Renderer() {
    StopThread();
    Shutdown();
}

bool Renderer::InitDevice(const AppConfig& cfg,
                          std::vector<SegmentShared>* segments) {
    m_cfg = cfg;
    m_segments = segments;
    m_cursors.resize(cfg.segments.size());
    m_latchMarginMs = cfg.lateLatchMarginMs;
    ::QueryPerformanceFrequency(&m_qpcFreq);

    m_paceTimer = ::CreateWaitableTimerExW(nullptr, nullptr,
                                           CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_ALL_ACCESS);
    if (!m_paceTimer) {
        m_paceTimer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    return CreateDevice();
}

// Step 2: choose the presenter. No window exists yet, and none is created here.
PresenterKind Renderer::DecidePresenter(bool wantSpecialized, int waitSeconds,
                                        int frameDeadlineSeconds) {
    PresenterInit probe = m_presenterOptions;
    probe.hwnd = nullptr;                 // the specialized path needs no window
    probe.cfg = &m_cfg;
    probe.device = m_gpu.device.Get();
    probe.ctx = m_gpu.ctx.Get();
    probe.factory = m_factory.Get();
    probe.adapter = m_adapter.Get();
    probe.ctxMutex = &m_gpu.mtx;

    SpecializedAvailability avail;
    avail.requested = wantSpecialized;

    if (wantSpecialized) {
        auto specialized = std::make_unique<SpecializedPresenter>();
        if (specialized->TryAcquire(probe, avail, waitSeconds,
                                    frameDeadlineSeconds)) {
            m_acquiredSpecialized = std::move(specialized);
        } else {
            specialized->Shutdown();
        }
    }

    m_selection = ChoosePresenter(avail);
    if (m_selection.kind == PresenterKind::Specialized && !m_acquiredSpecialized) {
        m_selection.kind = PresenterKind::Window;
        m_selection.fellBack = true;
    }
    if (m_selection.kind == PresenterKind::Specialized) {
        DS_LOG(L"presenter: SPECIALIZED - %s", m_selection.reason.c_str());
    } else if (m_selection.fellBack) {
        DS_WARN(L"presenter: falling back to the window path - %s",
                m_selection.reason.c_str());
    } else {
        DS_LOG(L"presenter: window - %s", m_selection.reason.c_str());
    }
    return m_selection.kind;
}

// Step 3: bind the winner to the window (message-only in specialized mode).
bool Renderer::FinishInit(HWND hwnd) {
    m_hwnd = hwnd;

    PresenterInit init = m_presenterOptions;
    init.hwnd = hwnd;
    init.cfg = &m_cfg;
    init.device = m_gpu.device.Get();
    init.ctx = m_gpu.ctx.Get();
    init.factory = m_factory.Get();
    init.adapter = m_adapter.Get();
    init.ctxMutex = &m_gpu.mtx;

    if (m_acquiredSpecialized) {
        m_presenter = std::move(m_acquiredSpecialized);
        if (!m_presenter->Initialize(init)) {
            DS_ERR(L"specialized presenter failed to initialise after acquisition");
            m_presenter->Shutdown();
            m_presenter.reset();
            return false;
        }
    } else {
        m_presenter = std::make_unique<WindowPresenter>();
        if (!m_presenter->Initialize(init)) return false;
    }
    return CreatePipeline();
}

bool Renderer::CreateDevice() {
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
#endif
    HRESULT hr = ::CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory));
    if (FAILED(hr)) {
        // Retry without the debug flag (the DXGI debug layer may be absent).
        hr = ::CreateDXGIFactory2(0, IID_PPV_ARGS(&m_factory));
    }
    if (FAILED(hr)) {
        DS_ERR(L"CreateDXGIFactory2(IDXGIFactory5) failed: %s", HrString(hr));
        return false;
    }

    // Tearing support is queried by WindowPresenter, which is the only path
    // that can use it.

    if (!PickAdapter(m_factory.Get(), m_cfg.physicalDevice, m_adapter)) {
        DS_ERR(L"no DXGI adapter available");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad = {};
    m_adapter->GetDesc1(&ad);
    m_gpu.adapterLuid = ad.AdapterLuid;
    DS_LOG(L"render adapter: %s", ad.Description);

    UINT deviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    deviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
    };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    hr = ::D3D11CreateDevice(m_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             deviceFlags, levels, _countof(levels),
                             D3D11_SDK_VERSION, &m_gpu.device, &got, &m_gpu.ctx);
#if defined(_DEBUG)
    if (FAILED(hr)) {
        deviceFlags &= ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG);
        hr = ::D3D11CreateDevice(m_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 deviceFlags, levels, _countof(levels),
                                 D3D11_SDK_VERSION, &m_gpu.device, &got, &m_gpu.ctx);
    }
#endif
    if (FAILED(hr)) {
        DS_ERR(L"D3D11CreateDevice failed: %s", HrString(hr));
        return false;
    }

    // The same device is handed to IDXGIOutput1::DuplicateOutput on the capture
    // threads, and the duplication object drives the immediate context
    // internally (AcquireNextFrame / ReleaseFrame / GetFramePointerShape). Our
    // own mutex cannot cover those internal uses, so let the runtime serialise
    // context access as well. Without this the driver faults under load.
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(m_gpu.ctx.As(&multithread)) && multithread) {
        multithread->SetMultithreadProtected(TRUE);
        DS_VERB(L"D3D11 multithread protection enabled");
    } else {
        DS_WARN(L"ID3D11Multithread unavailable; capture threads may race");
    }

    return true;
}

bool Renderer::CreatePipeline() {
    ComPtr<ID3DBlob> vsBlob, psBlob;
    if (!CompileShader("VSMain", "vs_4_0", vsBlob)) return false;
    if (!CompileShader("PSMain", "ps_4_0", psBlob)) return false;

    HRESULT hr = m_gpu.device->CreateVertexShader(vsBlob->GetBufferPointer(),
                                                  vsBlob->GetBufferSize(), nullptr, &m_vs);
    if (FAILED(hr)) { DS_ERR(L"CreateVertexShader failed: %s", HrString(hr)); return false; }
    hr = m_gpu.device->CreatePixelShader(psBlob->GetBufferPointer(),
                                          psBlob->GetBufferSize(), nullptr, &m_ps);
    if (FAILED(hr)) { DS_ERR(L"CreatePixelShader failed: %s", HrString(hr)); return false; }

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(QuadCB);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = m_gpu.device->CreateBuffer(&bd, nullptr, &m_cb);
    if (FAILED(hr)) { DS_ERR(L"CreateBuffer(cb) failed: %s", HrString(hr)); return false; }

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    hr = m_gpu.device->CreateSamplerState(&sd, &m_sampler);
    if (FAILED(hr)) { DS_ERR(L"CreateSamplerState failed: %s", HrString(hr)); return false; }

    D3D11_BLEND_DESC bl = {};
    bl.RenderTarget[0].BlendEnable = FALSE;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = m_gpu.device->CreateBlendState(&bl, &m_blendOpaque);
    if (FAILED(hr)) { DS_ERR(L"CreateBlendState(opaque) failed: %s", HrString(hr)); return false; }

    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    hr = m_gpu.device->CreateBlendState(&bl, &m_blendAlpha);
    if (FAILED(hr)) { DS_ERR(L"CreateBlendState(alpha) failed: %s", HrString(hr)); return false; }

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    hr = m_gpu.device->CreateRasterizerState(&rd, &m_raster);
    if (FAILED(hr)) { DS_ERR(L"CreateRasterizerState failed: %s", HrString(hr)); return false; }

    return true;
}

void Renderer::RequestResize(UINT width, UINT height) {
    if (m_presenter) m_presenter->RequestResize(width, height);
}

void Renderer::DrawQuad(ID3D11ShaderResourceView* srv, float px, float py,
                        float pw, float ph) {
    QuadCB cb = {};
    cb.pos[0] = px;
    cb.pos[1] = py;
    cb.pos[2] = pw;
    cb.pos[3] = ph;
    cb.uv[0] = 0.0f;
    cb.uv[1] = 0.0f;
    cb.uv[2] = 1.0f;
    cb.uv[3] = 1.0f;

    D3D11_MAPPED_SUBRESOURCE map = {};
    if (FAILED(m_gpu.ctx->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return;
    memcpy(map.pData, &cb, sizeof(cb));
    m_gpu.ctx->Unmap(m_cb.Get(), 0);

    ID3D11Buffer* cbs[] = { m_cb.Get() };
    m_gpu.ctx->VSSetConstantBuffers(0, 1, cbs);
    ID3D11ShaderResourceView* srvs[] = { srv };
    m_gpu.ctx->PSSetShaderResources(0, 1, srvs);
    m_gpu.ctx->Draw(4, 0);
}

// Render-loop phase timing, reported on the --verbose stats line.
//
// Worth keeping: a frame-rate collapse in this pipeline can come from the
// present path, from GPU-lock contention, or from the D3D11 device lock, and
// those are indistinguishable from an fps number alone. Splitting them is what
// identified the AcquireNextFrame device-lock stall documented in Capture.cpp.
// Cost is four QueryPerformanceCounter calls per frame.
namespace {
std::atomic<long long> g_diagPresentTicks{0};   // time inside Present
std::atomic<long long> g_diagGpuTicks{0};       // GPU-lock block: wait + draws
std::atomic<long long> g_diagLockTicks{0};      // of which: waiting for m_gpu.mtx
std::atomic<long>      g_diagPresentHr{0};      // last Present HRESULT (occlusion shows here)
std::atomic<long long> g_diagLastPresentTicks{0}; // the most recent Present alone
}

void Renderer::RenderFrame() {
    if (!m_presenter) return;
    ID3D11RenderTargetView* rtv = m_presenter->BeginFrame();
    if (!rtv) return;
    const UINT frameW = m_presenter->Width();
    const UINT frameH = m_presenter->Height();
    if (frameW == 0 || frameH == 0) return;

    if (m_testPattern) {
        // Slow colour cycle: proves frames are reaching the panel, and a frozen
        // colour immediately tells you presentation stalled.
        const double t = static_cast<double>(::GetTickCount64()) / 1000.0;
        const float clear[4] = {
            static_cast<float>(0.5 + 0.5 * sin(t * 0.7)),
            static_cast<float>(0.5 + 0.5 * sin(t * 0.7 + 2.09)),
            static_cast<float>(0.5 + 0.5 * sin(t * 0.7 + 4.19)),
            1.0f
        };
        {
            std::lock_guard<std::mutex> lock(m_gpu.mtx);
            ID3D11RenderTargetView* rtvs[] = { rtv };
            m_gpu.ctx->OMSetRenderTargets(1, rtvs, nullptr);
            m_gpu.ctx->ClearRenderTargetView(rtv, clear);
            m_gpu.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        }
        const HRESULT thr = m_presenter->EndFrame();
        g_diagPresentHr.store(static_cast<long>(thr), std::memory_order_relaxed);
        if (FAILED(thr)) {
            const HRESULT reason = m_gpu.device->GetDeviceRemovedReason();
            DS_ERR(L"test-pattern present failed: 0x%08X (our device: %s)",
                   static_cast<unsigned>(thr),
                   SUCCEEDED(reason) ? L"healthy" : L"REMOVED");
            m_fatalRuntimeError.store(true, std::memory_order_release);
            m_stop.store(true, std::memory_order_release);
            if (m_hwnd) ::PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
        }
        return;
    }

    const size_t segCount = m_cfg.segments.size();

    // Snapshot per-segment state without holding the GPU lock.
    struct Snapshot {
        ComPtr<ID3D11ShaderResourceView> srv;
        UINT frameW = 0, frameH = 0;
        bool hasFrame = false;
        bool cursorVisible = false;
        int  cursorX = 0, cursorY = 0;
        UINT cursorW = 0, cursorH = 0;
        int  cursorHotX = 0, cursorHotY = 0;
        uint64_t cursorVersion = 0;
        std::vector<uint8_t> cursorPixels;   // only filled when the shape changed
    };
    std::vector<Snapshot> snaps(segCount);

    for (size_t i = 0; i < segCount; ++i) {
        SegmentShared& s = (*m_segments)[i];
        Snapshot& snap = snaps[i];
        std::lock_guard<std::mutex> lock(s.mtx);
        snap.srv = s.frameSrv;
        snap.frameW = s.frameWidth;
        snap.frameH = s.frameHeight;
        snap.hasFrame = s.hasFrame;
        snap.cursorVisible = s.cursorVisible;
        snap.cursorX = s.cursorX;
        snap.cursorY = s.cursorY;
        snap.cursorW = s.cursorWidth;
        snap.cursorH = s.cursorHeight;
        snap.cursorHotX = s.cursorHotX;
        snap.cursorHotY = s.cursorHotY;
        snap.cursorVersion = s.cursorShapeVersion;
        if (snap.cursorVersion != m_cursors[i].version && !s.cursorBgra.empty()) {
            snap.cursorPixels = s.cursorBgra;
        }
    }

    // Refresh cursor textures whose shape changed (immutable, no context needed).
    for (size_t i = 0; i < segCount; ++i) {
        Snapshot& snap = snaps[i];
        CursorGpu& cg = m_cursors[i];
        if (snap.cursorPixels.empty() || snap.cursorW == 0 || snap.cursorH == 0) continue;
        if (snap.cursorPixels.size() <
            static_cast<size_t>(snap.cursorW) * snap.cursorH * 4) {
            continue;
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = snap.cursorW;
        td.Height = snap.cursorH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init = {};
        init.pSysMem = snap.cursorPixels.data();
        init.SysMemPitch = snap.cursorW * 4;

        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(m_gpu.device->CreateTexture2D(&td, &init, &tex))) continue;
        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(m_gpu.device->CreateShaderResourceView(tex.Get(), nullptr, &srv)))
            continue;
        cg.tex = tex;
        cg.srv = srv;
        cg.width = snap.cursorW;
        cg.height = snap.cursorH;
        cg.hotX = snap.cursorHotX;
        cg.hotY = snap.cursorHotY;
        cg.version = snap.cursorVersion;
    }

    // Live cursor. The position Desktop Duplication reports arrives with the
    // captured frame, i.e. a capture's worth of latency behind the mouse, and
    // presenting on v-blank adds a refresh on top - the cursor felt sluggish.
    // Sampling GetCursorPos right before drawing removes the capture part.
    // Visibility and shape still come from duplication: the segment that owns
    // the cursor reports it visible (an app hiding it reports it hidden), and
    // while the cursor crosses segments the old owner keeps reporting it for a
    // moment, which bridges the gap.
    POINT liveLocal = {};
    const int liveSeg = LiveCursorSegment(liveLocal);
    int shapeSeg = -1;
    if (liveSeg >= 0) {
        if (snaps[static_cast<size_t>(liveSeg)].cursorVisible &&
            m_cursors[static_cast<size_t>(liveSeg)].srv) {
            shapeSeg = liveSeg;
        } else {
            for (size_t i = 0; i < segCount; ++i) {
                if (snaps[i].cursorVisible && m_cursors[i].srv) { shapeSeg = static_cast<int>(i); break; }
            }
        }
    }

    const float fw = static_cast<float>(frameW);
    const float fh = static_cast<float>(frameH);

    LARGE_INTEGER gt0, gtLocked, gt1;
    ::QueryPerformanceCounter(&gt0);
    {
        std::lock_guard<std::mutex> lock(m_gpu.mtx);
        ::QueryPerformanceCounter(&gtLocked);
        g_diagLockTicks.fetch_add(gtLocked.QuadPart - gt0.QuadPart, std::memory_order_relaxed);

        ID3D11RenderTargetView* rtvs[] = { rtv };
        m_gpu.ctx->OMSetRenderTargets(1, rtvs, nullptr);

        D3D11_VIEWPORT vp = {};
        vp.Width = fw;
        vp.Height = fh;
        vp.MaxDepth = 1.0f;
        m_gpu.ctx->RSSetViewports(1, &vp);
        m_gpu.ctx->RSSetState(m_raster.Get());

        const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        D3D11_RECT full = { 0, 0, static_cast<LONG>(frameW), static_cast<LONG>(frameH) };
        m_gpu.ctx->RSSetScissorRects(1, &full);
        m_gpu.ctx->ClearRenderTargetView(rtv, clear);

        m_gpu.ctx->IASetInputLayout(nullptr);
        m_gpu.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        m_gpu.ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        m_gpu.ctx->PSSetShader(m_ps.Get(), nullptr, 0);
        ID3D11SamplerState* samplers[] = { m_sampler.Get() };
        m_gpu.ctx->PSSetSamplers(0, 1, samplers);

        for (size_t i = 0; i < segCount; ++i) {
            const SegmentConfig& sc = m_cfg.segments[i];
            const Snapshot& snap = snaps[i];
            if (!snap.hasFrame || !snap.srv || snap.frameW == 0 || snap.frameH == 0)
                continue;

            const float rx = static_cast<float>(sc.physRect.x);
            const float ry = static_cast<float>(sc.physRect.y);
            const float rw = static_cast<float>(sc.physRect.w);
            const float rh = static_cast<float>(sc.physRect.h);

            D3D11_RECT scissor;
            scissor.left   = std::max<LONG>(0, static_cast<LONG>(sc.physRect.x));
            scissor.top    = std::max<LONG>(0, static_cast<LONG>(sc.physRect.y));
            scissor.right  = std::min<LONG>(static_cast<LONG>(frameW),
                                            static_cast<LONG>(sc.physRect.x + sc.physRect.w));
            scissor.bottom = std::min<LONG>(static_cast<LONG>(frameH),
                                            static_cast<LONG>(sc.physRect.y + sc.physRect.h));
            if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
            m_gpu.ctx->RSSetScissorRects(1, &scissor);

            const float ndcX = (rx / fw) * 2.0f - 1.0f;
            const float ndcY = 1.0f - (ry / fh) * 2.0f;
            const float ndcW = (rw / fw) * 2.0f;
            const float ndcH = (rh / fh) * 2.0f;

            m_gpu.ctx->OMSetBlendState(m_blendOpaque.Get(), nullptr, 0xFFFFFFFF);
            DrawQuad(snap.srv.Get(), ndcX, ndcY, ndcW, ndcH);

            // Cursor, scaled with the segment: at the live position when we
            // have one, else where duplication last reported it.
            const bool useLive = liveSeg >= 0;
            const bool drawHere = useLive ? (static_cast<int>(i) == liveSeg && shapeSeg >= 0)
                                          : snap.cursorVisible;
            const CursorGpu& cg = m_cursors[useLive && shapeSeg >= 0
                                                ? static_cast<size_t>(shapeSeg) : i];
            if (drawHere && cg.srv && cg.width > 0 && cg.height > 0) {
                const float scaleX = rw / static_cast<float>(snap.frameW);
                const float scaleY = rh / static_cast<float>(snap.frameH);
                const int   posX = useLive ? liveLocal.x - cg.hotX : snap.cursorX;
                const int   posY = useLive ? liveLocal.y - cg.hotY : snap.cursorY;
                const float cx = rx + static_cast<float>(posX) * scaleX;
                const float cy = ry + static_cast<float>(posY) * scaleY;
                const float cw = static_cast<float>(cg.width) * scaleX;
                const float ch = static_cast<float>(cg.height) * scaleY;

                const float cNdcX = (cx / fw) * 2.0f - 1.0f;
                const float cNdcY = 1.0f - (cy / fh) * 2.0f;
                const float cNdcW = (cw / fw) * 2.0f;
                const float cNdcH = (ch / fh) * 2.0f;

                m_gpu.ctx->OMSetBlendState(m_blendAlpha.Get(), nullptr, 0xFFFFFFFF);
                DrawQuad(cg.srv.Get(), cNdcX, cNdcY, cNdcW, cNdcH);
            }
        }

        // Unbind SRVs so the next capture CopyResource never hits a bound resource.
        ID3D11ShaderResourceView* nullSrv[] = { nullptr };
        m_gpu.ctx->PSSetShaderResources(0, 1, nullSrv);
        m_gpu.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    ::QueryPerformanceCounter(&gt1);
    g_diagGpuTicks.fetch_add(gt1.QuadPart - gt0.QuadPart, std::memory_order_relaxed);

    HRESULT hr;
    LARGE_INTEGER pt0, pt1;
    ::QueryPerformanceCounter(&pt0);
    hr = m_presenter->EndFrame();
    ::QueryPerformanceCounter(&pt1);
    m_lastPresentEndQpc = pt1.QuadPart;
    g_diagLastPresentTicks.store(pt1.QuadPart - pt0.QuadPart, std::memory_order_relaxed);
    g_diagPresentTicks.fetch_add(pt1.QuadPart - pt0.QuadPart, std::memory_order_relaxed);
    g_diagPresentHr.store(static_cast<long>(hr), std::memory_order_relaxed);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        // Do not blame our D3D device without checking it. A specialized
        // presenter reports the DISPLAY stack's errors through the same
        // HRESULT, and blaming the wrong device sent the last investigation
        // down a blind alley: GetDeviceRemovedReason() returned S_OK because
        // our device was perfectly healthy.
        const HRESULT removedReason = m_gpu.device->GetDeviceRemovedReason();
        if (SUCCEEDED(removedReason)) {
            DS_ERR(L"presenter '%s' returned 0x%08X, but OUR D3D11 device is "
                   L"healthy (GetDeviceRemovedReason = S_OK). The failure is "
                   L"inside the presentation path, not the render device.",
                   m_presenter->Name(), static_cast<unsigned>(hr));
        } else {
            DS_ERR(L"our D3D11 device was removed: %s", HrString(removedReason));
        }
        m_fatalRuntimeError.store(true, std::memory_order_release);
        m_stop.store(true, std::memory_order_release);
        if (m_hwnd) ::PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
    } else if (FAILED(hr)) {
        DS_WARN(L"Present failed: %s", HrString(hr));
    }
}

void Renderer::RefreshSegmentRects() {
    const DWORD now = ::GetTickCount();
    const bool dirty = m_segmentRectsDirty.exchange(false, std::memory_order_acq_rel);
    if (!dirty && !m_segmentRects.empty() && (now - m_segmentRectsTick) < 1000) return;

    m_segmentRects.assign(m_cfg.segments.size(), RECT{});
    for (size_t i = 0; i < m_cfg.segments.size(); ++i) {
        RECT r = {};
        if (FindMonitorRect(m_cfg.segments[i].virtualDevice, r)) m_segmentRects[i] = r;
    }
    m_segmentRectsTick = now;
}

int Renderer::LiveCursorSegment(POINT& local) {
    RefreshSegmentRects();
    POINT pt = {};
    if (!::GetCursorPos(&pt)) return -1;
    for (size_t i = 0; i < m_segmentRects.size(); ++i) {
        const RECT& r = m_segmentRects[i];
        if (r.right <= r.left || r.bottom <= r.top) continue;
        if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom) {
            local.x = pt.x - r.left;
            local.y = pt.y - r.top;
            return static_cast<int>(i);
        }
    }
    return -1;
}

void Renderer::WaitUntilQpc(long long targetQpc) {
    LARGE_INTEGER now = {};
    ::QueryPerformanceCounter(&now);
    const long long waitTicks = targetQpc - now.QuadPart;
    if (waitTicks <= 0) return;
    const long long wait100ns = waitTicks * 10000000LL / m_qpcFreq.QuadPart;
    if (wait100ns <= 0) return;
    if (m_paceTimer) {
        LARGE_INTEGER due;
        due.QuadPart = -wait100ns;
        if (::SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
            ::WaitForSingleObject(m_paceTimer, static_cast<DWORD>((wait100ns / 10000) + 2));
            return;
        }
    }
    ::Sleep(static_cast<DWORD>(wait100ns / 10000));
}

// Late latching. A v-blank synced Present (frame latency 1) returns right as
// the previous frame reaches the screen; drawing immediately after it means the
// composite - and the cursor, sampled at draw time - is a full refresh old by
// the time it is shown. Instead, sleep until shortly before the NEXT v-blank,
// then draw and present: the cursor is only a few milliseconds old.
//
// The margin starts at the configured value (lateLatchMarginMs). With
// lateLatchAuto it adapts:
//  - A missed v-blank (from DXGI frame statistics, or Present blocking for over
//    half a refresh when those are unavailable) adds 1 ms. The statistics lag a
//    few frames behind, so one stall used to be counted on several consecutive
//    frames (one hiccup took 2 ms to 7 ms in 150 ms); further misses within a
//    quarter-second now count as the same stall.
//  - Every 5 s without a miss gives back 0.25 ms, never below the configured
//    value - but for 2 minutes after a miss not down to the margin that missed,
//    so a margin that is genuinely too small stutters once every couple of
//    minutes at most instead of every few seconds.
// Without lateLatchAuto the margin stays exactly as configured. A margin that
// leaves no room disables the wait, which is exactly the old behaviour.
void Renderer::LateLatchWait() {
    if (!m_lateLatch || !m_presenter || !m_presenter->SupportsLateLatch()) return;
    if (m_qpcFreq.QuadPart == 0 || m_lastPresentEndQpc == 0) return;

    const double hz = static_cast<double>(m_cfg.refreshMillihertz) / 1000.0;
    if (hz < 1.0) return;
    const double periodMs = 1000.0 / hz;
    const double freq = static_cast<double>(m_qpcFreq.QuadPart);
    ++m_latchFrames;

    // Missed-v-blank detection.
    bool missed = false;
    UINT presentCount = 0, syncRefresh = 0;
    if (m_presenter->FrameStats(presentCount, syncRefresh)) {
        if (m_latchHaveStats) {
            const UINT presents = presentCount - m_latchPrevPresentCount;
            const UINT refreshes = syncRefresh - m_latchPrevSyncRefresh;
            missed = presents > 0 && refreshes > presents;
        }
        m_latchPrevPresentCount = presentCount;
        m_latchPrevSyncRefresh = syncRefresh;
        m_latchHaveStats = true;
    } else {
        const long long presentTicks = g_diagLastPresentTicks.load(std::memory_order_relaxed);
        const double presentMs = static_cast<double>(presentTicks) * 1000.0 / freq;
        missed = presentMs > m_latchMarginMs + periodMs * 0.5;
    }

    // One stall shows up on several consecutive frames' statistics.
    if (m_latchMissCooldown > 0) {
        --m_latchMissCooldown;
        missed = false;
    }

    // Ignore the warm-up while the wait first engages.
    if (m_latchFrames > 30 && missed) {
        m_latchMissCooldown = std::max(8, static_cast<int>(hz / 4.0));
    }
    if (m_latchFrames > 30 && missed && !m_cfg.lateLatchAuto) {
        DS_VERB(L"late latch: missed a v-blank (margin fixed at %.2f ms)", m_latchMarginMs);
    } else if (m_latchFrames > 30 && m_cfg.lateLatchAuto) {
        const DWORD nowTick = ::GetTickCount();
        double floorMs = m_cfg.lateLatchMarginMs;
        if (m_latchGuardUntil != 0 && static_cast<LONG>(m_latchGuardUntil - nowTick) > 0) {
            floorMs = std::max(floorMs, m_latchGuardMs + 0.25);
        }
        if (missed) {
            m_latchGuardMs = m_latchMarginMs;            // this margin was not enough
            m_latchGuardUntil = nowTick + 120000;
            m_latchMarginMs = std::min(m_latchMarginMs + 1.0, periodMs);
            m_latchSettledFrames = 0;
            DS_VERB(L"late latch: missed a v-blank, margin now %.2f ms", m_latchMarginMs);
        } else if (++m_latchSettledFrames >= static_cast<int>(hz * 5.0) &&
                   m_latchMarginMs > floorMs) {
            m_latchMarginMs = std::max(floorMs, m_latchMarginMs - 0.25);
            m_latchSettledFrames = 0;
            DS_VERB(L"late latch: stable, margin now %.2f ms", m_latchMarginMs);
        }
    }

    const double waitMs = periodMs - m_latchMarginMs;
    if (waitMs <= 0.5) return;
    WaitUntilQpc(m_lastPresentEndQpc + static_cast<long long>(waitMs * freq / 1000.0));
}

void Renderer::PaceFrame() {
    // A self-paced presenter (vsync Present, or scanout with a sync interval)
    // already blocks for the display; pacing on top would only add latency.
    if (!m_presenter || m_presenter->SelfPaced() || m_qpcFreq.QuadPart == 0) return;

    const double hz = static_cast<double>(m_cfg.refreshMillihertz) / 1000.0;
    if (hz < 1.0) return;
    const long long period =
        static_cast<long long>(static_cast<double>(m_qpcFreq.QuadPart) / hz);
    if (period <= 0) return;

    LARGE_INTEGER now = {};
    ::QueryPerformanceCounter(&now);
    if (m_nextPresentQpc == 0) m_nextPresentQpc = now.QuadPart;
    m_nextPresentQpc += period;
    if (m_nextPresentQpc < now.QuadPart) {
        // Fell behind: skip whole periods so the cadence keeps its phase.
        const long long behind = now.QuadPart - m_nextPresentQpc;
        m_nextPresentQpc += ((behind / period) + 1) * period;
        return;
    }

    const long long waitTicks = m_nextPresentQpc - now.QuadPart;
    if (waitTicks <= 0) return;
    const long long wait100ns = waitTicks * 10000000LL / m_qpcFreq.QuadPart;
    if (wait100ns <= 0) return;

    if (m_paceTimer) {
        LARGE_INTEGER due;
        due.QuadPart = -wait100ns;
        if (::SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
            ::WaitForSingleObject(m_paceTimer, static_cast<DWORD>(
                                                   (wait100ns / 10000) + 2));
            return;
        }
    }
    ::Sleep(static_cast<DWORD>(wait100ns / 10000));
}

void Renderer::ThreadMain() {
    ::SetThreadDescription(::GetCurrentThread(), L"dscomp-render");

    DWORD    statsTick = ::GetTickCount();
    uint64_t presented = 0;
    std::vector<uint64_t> lastCaptured(m_segments ? m_segments->size() : 0, 0);

    while (!m_stop.load(std::memory_order_acquire)) {
        RenderFrame();
        ++presented;

        // A presenter that failed after it was already presenting means the
        // display went dark. Stop rather than limping, and make the window
        // thread quit so the process exits with a distinct code.
        if (m_presenter && m_presenter->Failed()) {
            DS_ERR(L"presenter '%s' reported an unrecoverable failure - stopping",
                   m_presenter->Name());
            m_fatalRuntimeError.store(true, std::memory_order_release);
            m_stop.store(true, std::memory_order_release);
            if (m_hwnd) ::PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
            break;
        }

        PaceFrame();
        LateLatchWait();

        if (LogIsVerbose()) {
            const DWORD now = ::GetTickCount();
            const DWORD elapsed = now - statsTick;
            if (elapsed >= 2000) {
                wchar_t caps[256] = L"";
                for (size_t i = 0; i < lastCaptured.size(); ++i) {
                    const uint64_t total =
                        (*m_segments)[i].framesCaptured.load(std::memory_order_relaxed);
                    wchar_t part[64];
                    _snwprintf_s(part, _countof(part), _TRUNCATE, L" seg%zu=%.1f", i,
                                 static_cast<double>(total - lastCaptured[i]) * 1000.0 /
                                     static_cast<double>(elapsed));
                    ::wcscat_s(caps, part);
                    lastCaptured[i] = total;
                }
                const long long pTicks = g_diagPresentTicks.exchange(0, std::memory_order_relaxed);
                const long long gTicks = g_diagGpuTicks.exchange(0, std::memory_order_relaxed);
                const double tickMs = (m_qpcFreq.QuadPart > 0)
                                          ? 1000.0 / static_cast<double>(m_qpcFreq.QuadPart)
                                          : 0.0;
                const long long lTicks = g_diagLockTicks.exchange(0, std::memory_order_relaxed);
                DS_VERB(L"present=%.1f fps capture fps:%s | per-frame: present=%.2fms gpu=%.2fms "
                        L"(lockwait=%.2fms draw=%.2fms) other=%.2fms lastPresentHr=0x%08X",
                        static_cast<double>(presented) * 1000.0 /
                            static_cast<double>(elapsed),
                        caps,
                        presented ? static_cast<double>(pTicks) * tickMs / static_cast<double>(presented) : 0.0,
                        presented ? static_cast<double>(gTicks) * tickMs / static_cast<double>(presented) : 0.0,
                        presented ? static_cast<double>(lTicks) * tickMs / static_cast<double>(presented) : 0.0,
                        presented ? static_cast<double>(gTicks - lTicks) * tickMs / static_cast<double>(presented) : 0.0,
                        presented ? (static_cast<double>(elapsed) / static_cast<double>(presented)) -
                                        (static_cast<double>(pTicks + gTicks) * tickMs /
                                         static_cast<double>(presented))
                                  : 0.0,
                        static_cast<unsigned>(g_diagPresentHr.load(std::memory_order_relaxed)));
                presented = 0;
                statsTick = now;
            }
        }
    }
    DS_VERB(L"render thread exiting");
}

bool Renderer::StartThread() {
    m_stop.store(false, std::memory_order_release);
    m_thread = std::thread([this] { ThreadMain(); });
    return true;
}

void Renderer::StopThread() {
    m_stop.store(true, std::memory_order_release);
    if (m_thread.joinable()) m_thread.join();
}

void Renderer::Shutdown() {
    m_cursors.clear();
    if (m_acquiredSpecialized) {
        // Decided but never bound (startup aborted between steps 2 and 3):
        // release the display promptly so Windows can hand it back.
        m_acquiredSpecialized->Shutdown();
        m_acquiredSpecialized.reset();
    }
    if (m_presenter) {
        m_presenter->Shutdown();
        m_presenter.reset();
    }
    m_raster.Reset();
    m_blendAlpha.Reset();
    m_blendOpaque.Reset();
    m_sampler.Reset();
    m_cb.Reset();
    m_ps.Reset();
    m_vs.Reset();
    if (m_gpu.ctx) {
        m_gpu.ctx->ClearState();
        m_gpu.ctx->Flush();
    }
    m_gpu.ctx.Reset();
    m_gpu.device.Reset();
    m_adapter.Reset();
    m_factory.Reset();
    if (m_paceTimer) {
        ::CloseHandle(m_paceTimer);
        m_paceTimer = nullptr;
    }
}

} // namespace ds
