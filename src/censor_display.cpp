#include "shared_ipc.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

namespace
{
    FILE* g_logFile = nullptr;

    void OpenLog()
    {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash) wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>((slash + 1) - path), L"censor_display.log");
        _wfopen_s(&g_logFile, path, L"w");
    }

    void AppLog(const char* fmt, ...)
    {
        if (!g_logFile) return;
        va_list args;
        va_start(args, fmt);
        vfprintf(g_logFile, fmt, args);
        va_end(args);
        fprintf(g_logFile, "\n");
        fflush(g_logFile);
    }

    template <typename T>
    void SafeRelease(T*& ptr)
    {
        if (ptr)
        {
            ptr->Release();
            ptr = nullptr;
        }
    }

    const char* kShaderSrc = R"(
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

Texture2D srcTex : register(t0);
SamplerState linSamp : register(s0);

float4 PSMain(VSOut i) : SV_TARGET {
    return float4(srcTex.Sample(linSamp, i.uv).rgb, 1.0);
}
)";

    bool IsSrgbFormat(DXGI_FORMAT fmt)
    {
        return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    }

    DXGI_FORMAT ResolveSrvFormat(DXGI_FORMAT fmt)
    {
        switch (fmt)
        {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
        }
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_DESTROY)
        {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    IDXGIAdapter1* FindAdapterForPoint(IDXGIFactory1* factory, int32_t x, int32_t y)
    {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter) != DXGI_ERROR_NOT_FOUND; ++ai)
        {
            IDXGIOutput* output = nullptr;
            for (UINT oi = 0; adapter->EnumOutputs(oi, &output) != DXGI_ERROR_NOT_FOUND; ++oi)
            {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(output->GetDesc(&od)))
                {
                    if (od.DesktopCoordinates.left == x && od.DesktopCoordinates.top == y)
                    {
                        output->Release();
                        return adapter;
                    }
                }
                output->Release();
            }
            adapter->Release();
        }
        // Fallback to adapter 0
        factory->EnumAdapters1(0, &adapter);
        return adapter;
    }

    class PresenterApp
    {
    public:
        bool Init(HWND hwnd, censor_ipc::SharedDisplayState* state, HANDLE hNewFrame, HANDLE hMutex)
        {
            m_hwnd = hwnd;
            m_state = state;
            m_hNewFrame = hNewFrame;
            m_hTimingMutex = hMutex;

            IDXGIFactory1* factory1 = nullptr;
            if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory1))))
                return false;

            IDXGIAdapter1* adapter = FindAdapterForPoint(factory1, m_state->displayX, m_state->displayY);
            D3D_FEATURE_LEVEL fl{};
            HRESULT hr = D3D11CreateDevice(
                adapter,
                adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                0,
                nullptr,
                0,
                D3D11_SDK_VERSION,
                &m_device,
                &fl,
                &m_context);
            SafeRelease(adapter);
            if (FAILED(hr) || !m_device || !m_context)
            {
                AppLog("D3D11CreateDevice failed hr=0x%08X", static_cast<unsigned>(hr));
                SafeRelease(factory1);
                return false;
            }

            IDXGIFactory2* factory2 = nullptr;
            hr = factory1->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2));
            SafeRelease(factory1);
            if (FAILED(hr) || !factory2)
            {
                AppLog("QueryInterface IDXGIFactory2 failed hr=0x%08X", static_cast<unsigned>(hr));
                return false;
            }

            DXGI_SWAP_CHAIN_DESC1 scDesc{};
            scDesc.Width = m_state->displayW;
            scDesc.Height = m_state->displayH;
            scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            scDesc.SampleDesc.Count = 1;
            scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scDesc.BufferCount = 2;
            scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scDesc.Scaling = DXGI_SCALING_STRETCH;
            scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

            hr = factory2->CreateSwapChainForHwnd(m_device, hwnd, &scDesc, nullptr, nullptr, &m_swapChain);
            factory2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
            SafeRelease(factory2);
            if (FAILED(hr) || !m_swapChain)
            {
                AppLog("CreateSwapChainForHwnd failed hr=0x%08X", static_cast<unsigned>(hr));
                return false;
            }

            IDXGIDevice1* dxgiDev = nullptr;
            if (SUCCEEDED(m_device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev))))
            {
                dxgiDev->SetMaximumFrameLatency(1);
                dxgiDev->Release();
            }

            if (!CreateBackbufferRTVs() || !CreatePipeline())
            {
                AppLog("CreateBackbufferRTVs or CreatePipeline failed");
                return false;
            }

            AppLog("PresenterApp Init OK (%ux%u at %d,%d)", m_state->displayW, m_state->displayH, m_state->displayX, m_state->displayY);
            return true;
        }

        void Start()
        {
            m_thread = std::thread(&PresenterApp::RenderLoop, this);
        }

        void Stop()
        {
            m_exiting = true;
            if (m_hNewFrame) SetEvent(m_hNewFrame);
            if (m_thread.joinable()) m_thread.join();

            SafeRelease(m_srv);
            SafeRelease(m_sharedTex);
            SafeRelease(m_sampler);
            SafeRelease(m_ps);
            SafeRelease(m_vs);
            SafeRelease(m_rtvLinear);
            SafeRelease(m_rtvSrgb);
            SafeRelease(m_swapChain);
            SafeRelease(m_context);
            SafeRelease(m_device);
        }

    private:
        bool CreateBackbufferRTVs()
        {
            ID3D11Texture2D* backbuffer = nullptr;
            if (FAILED(m_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer))))
                return false;

            D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            HRESULT hr1 = m_device->CreateRenderTargetView(backbuffer, &rtvDesc, &m_rtvLinear);

            rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            HRESULT hr2 = m_device->CreateRenderTargetView(backbuffer, &rtvDesc, &m_rtvSrgb);

            backbuffer->Release();
            return SUCCEEDED(hr1) && SUCCEEDED(hr2);
        }

        bool CreatePipeline()
        {
            ID3DBlob* vsBlob = nullptr;
            ID3DBlob* psBlob = nullptr;
            ID3DBlob* errBlob = nullptr;

            if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, &errBlob)))
            {
                AppLog("VS compile failed: %s", errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
                SafeRelease(errBlob);
                return false;
            }
            if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob)))
            {
                AppLog("PS compile failed: %s", errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
                SafeRelease(vsBlob);
                SafeRelease(errBlob);
                return false;
            }

            HRESULT hr1 = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
            HRESULT hr2 = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps);
            SafeRelease(vsBlob);
            SafeRelease(psBlob);
            if (FAILED(hr1) || FAILED(hr2))
                return false;

            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            return SUCCEEDED(m_device->CreateSamplerState(&sd, &m_sampler));
        }

        void EnsureSharedView()
        {
            const uint64_t hVal = m_state->sharedRelayHandle;
            if (hVal == 0 || hVal == m_openedHandle)
                return;

            SafeRelease(m_srv);
            SafeRelease(m_sharedTex);
            m_openedHandle = 0;

            HANDLE hShared = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(hVal));
            HRESULT hr = m_device->OpenSharedResource(hShared, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_sharedTex));
            if (FAILED(hr) || !m_sharedTex)
            {
                AppLog("OpenSharedResource(0x%llX) failed hr=0x%08X", static_cast<unsigned long long>(hVal), static_cast<unsigned>(hr));
                return;
            }

            D3D11_TEXTURE2D_DESC td{};
            m_sharedTex->GetDesc(&td);
            m_srcIsSrgb = IsSrgbFormat(td.Format);

            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = ResolveSrvFormat(td.Format);
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            hr = m_device->CreateShaderResourceView(m_sharedTex, &srvDesc, &m_srv);
            if (FAILED(hr))
            {
                AppLog("CreateShaderResourceView failed hr=0x%08X (fmt=%u)", static_cast<unsigned>(hr), static_cast<unsigned>(td.Format));
                SafeRelease(m_sharedTex);
                return;
            }
            m_openedHandle = hVal;
            AppLog("Opened shared relay texture 0x%llX (%ux%u fmt=%u)", static_cast<unsigned long long>(hVal), td.Width, td.Height, static_cast<unsigned>(td.Format));
        }

        void RenderLoop()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            // Initial clear + present to prime vsync stats (dark blue briefly so we can tell presenter initialized)
            const float clearCol[4] = {0.0f, 0.05f, 0.12f, 1.0f};
            m_context->ClearRenderTargetView(m_rtvLinear, clearCol);
            HRESULT hrPres = m_swapChain->Present(1, 0);
            AppLog("Initial Present hr=0x%08X", static_cast<unsigned>(hrPres));
            RecordVsync();

            uint64_t drawnFrames = 0;
            uint64_t lockFails = 0;
            while (!m_exiting)
            {
                DWORD waitRes = WaitForSingleObject(m_hNewFrame, 100);
                if (m_exiting || m_state->shutdown)
                {
                    PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
                    break;
                }
                if (waitRes != WAIT_OBJECT_0)
                    continue;

                EnsureSharedView();
                if (m_sharedTex && m_srv)
                {
                    IDXGIKeyedMutex* km = nullptr;
                    bool locked = false;
                    if (SUCCEEDED(m_sharedTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&km))))
                    {
                        HRESULT hrLock = km->AcquireSync(0, 10);
                        locked = (hrLock == S_OK);
                        if (!locked)
                        {
                            lockFails++;
                            if (lockFails <= 5 || lockFails % 120 == 0)
                                AppLog("AcquireSync failed hr=0x%08X (count=%llu)", static_cast<unsigned>(hrLock), static_cast<unsigned long long>(lockFails));
                        }
                    }

                    if (locked || !km)
                    {
                        ID3D11RenderTargetView* rtv = m_srcIsSrgb ? m_rtvSrgb : m_rtvLinear;
                        m_context->OMSetRenderTargets(1, &rtv, nullptr);

                        D3D11_VIEWPORT vp{};
                        vp.Width = static_cast<float>(m_state->displayW);
                        vp.Height = static_cast<float>(m_state->displayH);
                        vp.MaxDepth = 1.0f;
                        m_context->RSSetViewports(1, &vp);

                        m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        m_context->IASetInputLayout(nullptr);
                        m_context->VSSetShader(m_vs, nullptr, 0);
                        m_context->PSSetShader(m_ps, nullptr, 0);
                        m_context->PSSetShaderResources(0, 1, &m_srv);
                        m_context->PSSetSamplers(0, 1, &m_sampler);
                        m_context->Draw(3, 0);

                        ID3D11ShaderResourceView* nullSrv[1] = {nullptr};
                        m_context->PSSetShaderResources(0, 1, nullSrv);
                        m_context->Flush();

                        if (locked && km) km->ReleaseSync(0);
                        drawnFrames++;
                        if (drawnFrames == 1 || drawnFrames % 300 == 0)
                            AppLog("Drawn frame #%llu", static_cast<unsigned long long>(drawnFrames));
                    }
                    SafeRelease(km);
                }

                // Wait until target vsync window (capped at 12ms so we never stall)
                const double targetSec = m_state->targetVsyncSec;
                const double nowSec = censor_ipc::NowSeconds(m_state->qpcBaseTicks, m_state->qpcFreq);
                const double waitSec = targetSec - nowSec;
                if (waitSec > 0.001 && waitSec < 0.012)
                {
                    Sleep(static_cast<DWORD>(waitSec * 1000.0));
                }

                m_swapChain->Present(1, 0);
                RecordVsync();
            }
        }

        void RecordVsync()
        {
            double vsyncSec = censor_ipc::NowSeconds(m_state->qpcBaseTicks, m_state->qpcFreq);
            uint32_t refreshCount = m_fallbackCount++;

            UINT lastPresent = 0;
            DXGI_FRAME_STATISTICS stats{};
            if (SUCCEEDED(m_swapChain->GetLastPresentCount(&lastPresent)))
            {
                for (int tries = 0; tries < 2; ++tries)
                {
                    if (SUCCEEDED(m_swapChain->GetFrameStatistics(&stats)) && stats.SyncRefreshCount > 0)
                    {
                        if (stats.PresentCount >= lastPresent)
                        {
                            vsyncSec = censor_ipc::QpcTicksToSeconds(
                                static_cast<uint64_t>(stats.SyncQPCTime.QuadPart),
                                m_state->qpcBaseTicks,
                                m_state->qpcFreq);
                            refreshCount = stats.SyncRefreshCount;
                            break;
                        }
                    }
                    Sleep(1);
                }
            }

            if (m_hTimingMutex && WaitForSingleObject(m_hTimingMutex, 2) == WAIT_OBJECT_0)
            {
                m_state->lastVsyncSec = vsyncSec;
                m_state->vsyncCounter = refreshCount;
                ReleaseMutex(m_hTimingMutex);
            }
        }

        HWND m_hwnd = nullptr;
        censor_ipc::SharedDisplayState* m_state = nullptr;
        HANDLE m_hNewFrame = nullptr;
        HANDLE m_hTimingMutex = nullptr;

        ID3D11Device* m_device = nullptr;
        ID3D11DeviceContext* m_context = nullptr;
        IDXGISwapChain1* m_swapChain = nullptr;
        ID3D11RenderTargetView* m_rtvLinear = nullptr;
        ID3D11RenderTargetView* m_rtvSrgb = nullptr;
        ID3D11VertexShader* m_vs = nullptr;
        ID3D11PixelShader* m_ps = nullptr;
        ID3D11SamplerState* m_sampler = nullptr;

        uint64_t m_openedHandle = 0;
        ID3D11Texture2D* m_sharedTex = nullptr;
        ID3D11ShaderResourceView* m_srv = nullptr;
        bool m_srcIsSrgb = false;

        std::atomic<bool> m_exiting{false};
        std::thread m_thread;
        uint32_t m_fallbackCount = 1;
    };
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    SetProcessDPIAware();
    OpenLog();
    AppLog("censor_display starting...");

    HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, censor_ipc::kSharedMemName);
    if (!hMap)
        return 1;

    auto* state = static_cast<censor_ipc::SharedDisplayState*>(
        MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(censor_ipc::SharedDisplayState)));
    if (!state || state->magic != censor_ipc::kStateMagic)
    {
        if (state) UnmapViewOfFile(state);
        CloseHandle(hMap);
        return 2;
    }

    HANDLE hNewFrame = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, censor_ipc::kNewFrameEventName);
    HANDLE hMutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, censor_ipc::kTimingMutexName);
    if (!hNewFrame || !hMutex)
    {
        if (hNewFrame) CloseHandle(hNewFrame);
        if (hMutex) CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        return 3;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"CensorVRDisplayClass";
    RegisterClassExW(&wc);

    // Borderless window (NOT WS_EX_TOPMOST) so Pure Vision Overlay can render on top of it
    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"Censor VR Display",
        WS_POPUP | WS_VISIBLE,
        state->displayX,
        state->displayY,
        static_cast<int>(state->displayW),
        static_cast<int>(state->displayH),
        nullptr,
        nullptr,
        hInstance,
        nullptr);

    if (!hwnd)
    {
        CloseHandle(hNewFrame);
        CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        return 4;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    PresenterApp app;
    if (!app.Init(hwnd, state, hNewFrame, hMutex))
    {
        DestroyWindow(hwnd);
        CloseHandle(hNewFrame);
        CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        return 5;
    }

    app.Start();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app.Stop();
    AppLog("censor_display exiting cleanly");
    if (g_logFile) fclose(g_logFile);
    CloseHandle(hNewFrame);
    CloseHandle(hMutex);
    UnmapViewOfFile(state);
    CloseHandle(hMap);
    return 0;
}
