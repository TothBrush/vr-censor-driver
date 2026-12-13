#include "shared_ipc.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <mmsystem.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")

namespace
{
    FILE* g_logFile = nullptr;

    void OpenLog()
    {
        wchar_t path[MAX_PATH]{};
        DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
        {
            OutputDebugStringA("censor_display: GetModuleFileNameW failed\n");
            return;
        }
        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash)
        {
            wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>((slash + 1) - path), L"censor_display.log");
        }
        if (_wfopen_s(&g_logFile, path, L"w") != 0 || !g_logFile)
        {
            g_logFile = nullptr;
            OutputDebugStringA("censor_display: failed to open censor_display.log\n");
        }
    }

    void AppLog(const char* fmt, ...)
    {
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
        va_end(args);

        if (g_logFile)
        {
            fprintf(g_logFile, "%s\n", buf);
            fflush(g_logFile);
        }
        else
        {
            OutputDebugStringA(buf);
            OutputDebugStringA("\n");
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

    IDXGIAdapter1* FindAdapterForPoint(IDXGIFactory1* factory, int32_t x, int32_t y, uint32_t targetW, uint32_t targetH)
    {
        IDXGIAdapter1* posFallback = nullptr;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT ai = 0; SUCCEEDED(factory->EnumAdapters1(ai, &adapter)) && adapter; ++ai)
        {
            IDXGIOutput* output = nullptr;
            for (UINT oi = 0; SUCCEEDED(adapter->EnumOutputs(oi, &output)) && output; ++oi)
            {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop)
                {
                    if (od.DesktopCoordinates.left == x && od.DesktopCoordinates.top == y)
                    {
                        const uint32_t ow = static_cast<uint32_t>(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
                        const uint32_t oh = static_cast<uint32_t>(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
                        if ((targetW == 0 && targetH == 0) || (ow == targetW && oh == targetH))
                        {
                            censor_ipc::SafeRelease(output);
                            censor_ipc::SafeRelease(posFallback);
                            return adapter;
                        }
                        if (!posFallback)
                        {
                            posFallback = adapter;
                            posFallback->AddRef();
                        }
                    }
                }
                censor_ipc::SafeRelease(output);
            }
            censor_ipc::SafeRelease(adapter);
        }
        if (posFallback)
        {
            AppLog("FindAdapterForPoint: using position-only adapter match for (%d,%d)", x, y);
            return posFallback;
        }
        // Fallback to adapter 0
        if (FAILED(factory->EnumAdapters1(0, &adapter)))
        {
            AppLog("FindAdapterForPoint: fallback EnumAdapters1(0) failed; using default hardware device");
            return nullptr;
        }
        AppLog("FindAdapterForPoint: no attached output matched (%d,%d); falling back to adapter 0", x, y);
        return adapter;
    }

    class PresenterApp
    {
    public:
        bool Init(HWND hwnd, censor_ipc::SharedDisplayState* state, HANDLE hNewFrame, HANDLE hMutex, HANDLE hParentProcess)
        {
            m_hwnd = hwnd;
            m_state = state;
            m_hNewFrame = hNewFrame;
            m_hTimingMutex = hMutex;
            m_hParentProcess = hParentProcess;

            IDXGIFactory1* factory1 = nullptr;
            if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory1))))
                return false;

            IDXGIAdapter1* adapter = FindAdapterForPoint(
                factory1, m_state->displayX, m_state->displayY, m_state->displayW, m_state->displayH);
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
            censor_ipc::SafeRelease(adapter);
            if (FAILED(hr) || !m_device || !m_context)
            {
                AppLog("D3D11CreateDevice failed hr=0x%08X", static_cast<unsigned>(hr));
                censor_ipc::SafeRelease(factory1);
                return false;
            }

            IDXGIFactory2* factory2 = nullptr;
            hr = factory1->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2));
            censor_ipc::SafeRelease(factory1);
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
            scDesc.BufferCount = 3; // triple-buffered flip-discard so Present(0, 0) never stalls on DWM
            scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scDesc.Scaling = DXGI_SCALING_STRETCH;
            scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

            hr = factory2->CreateSwapChainForHwnd(m_device, hwnd, &scDesc, nullptr, nullptr, &m_swapChain);
            if (SUCCEEDED(hr))
            {
                HRESULT hrAssoc = factory2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
                if (FAILED(hrAssoc))
                {
                    AppLog("MakeWindowAssociation failed hr=0x%08X", static_cast<unsigned>(hrAssoc));
                }
            }
            censor_ipc::SafeRelease(factory2);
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

            censor_ipc::SafeRelease(m_srv);
            censor_ipc::SafeRelease(m_sharedTex);
            censor_ipc::SafeRelease(m_sampler);
            censor_ipc::SafeRelease(m_ps);
            censor_ipc::SafeRelease(m_vs);
            censor_ipc::SafeRelease(m_rtvLinear);
            censor_ipc::SafeRelease(m_rtvSrgb);
            censor_ipc::SafeRelease(m_swapChain);
            censor_ipc::SafeRelease(m_context);
            censor_ipc::SafeRelease(m_device);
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
                censor_ipc::SafeRelease(errBlob);
                return false;
            }
            if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob)))
            {
                AppLog("PS compile failed: %s", errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
                censor_ipc::SafeRelease(vsBlob);
                censor_ipc::SafeRelease(errBlob);
                return false;
            }

            HRESULT hr1 = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
            HRESULT hr2 = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps);
            censor_ipc::SafeRelease(vsBlob);
            censor_ipc::SafeRelease(psBlob);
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

        bool EnsureSharedView()
        {
            const uint64_t hVal = m_state->sharedRelayHandle;
            if (hVal == 0)
            {
                censor_ipc::SafeRelease(m_srv);
                censor_ipc::SafeRelease(m_sharedTex);
                m_openedHandle = 0;
                return false;
            }
            if (hVal == m_openedHandle && m_sharedTex && m_srv)
                return true;

            censor_ipc::SafeRelease(m_srv);
            censor_ipc::SafeRelease(m_sharedTex);
            m_openedHandle = 0;

            HANDLE hShared = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(hVal));
            HRESULT hr = m_device->OpenSharedResource(hShared, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&m_sharedTex));
            if (FAILED(hr) || !m_sharedTex)
            {
                m_openFails++;
                if (m_openFails <= 5 || m_openFails % 120 == 0)
                {
                    AppLog("OpenSharedResource(0x%llX) failed hr=0x%08X (count=%llu)",
                        static_cast<unsigned long long>(hVal), static_cast<unsigned>(hr), static_cast<unsigned long long>(m_openFails));
                }
                return false;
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
                m_openFails++;
                if (m_openFails <= 5 || m_openFails % 120 == 0)
                {
                    AppLog("CreateShaderResourceView failed hr=0x%08X (fmt=%u, count=%llu)",
                        static_cast<unsigned>(hr), static_cast<unsigned>(td.Format), static_cast<unsigned long long>(m_openFails));
                }
                censor_ipc::SafeRelease(m_sharedTex);
                return false;
            }
            m_openFails = 0;
            m_openedHandle = hVal;
            AppLog("Opened shared relay texture 0x%llX (%ux%u fmt=%u)", static_cast<unsigned long long>(hVal), td.Width, td.Height, static_cast<unsigned>(td.Format));
            return true;
        }

        void RenderLoop()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            // Initial clear + non-blocking flip to initialize swapchain without Sleep stalls
            const float clearCol[4] = {0.0f, 0.05f, 0.12f, 1.0f};
            m_context->ClearRenderTargetView(m_rtvLinear, clearCol);
            HRESULT hrPres = m_swapChain->Present(0, 0);
            AppLog("Initial Present hr=0x%08X", static_cast<unsigned>(hrPres));
            SampleVsyncTimestamp();

            uint64_t drawnFrames = 0;
            uint64_t lockFails = 0;
            uint64_t presentFails = 0;
            int64_t lastDrawnSeq = 0;
            while (!m_exiting)
            {
                // Draw immediately if a newer frame arrived while we were presenting
                if (InterlockedCompareExchange64(&m_state->frameSeq, 0, 0) == lastDrawnSeq)
                {
                    if (m_hParentProcess)
                    {
                        HANDLE waits[2] = {m_hNewFrame, m_hParentProcess};
                        WaitForMultipleObjects(2, waits, FALSE, 50);
                    }
                    else
                    {
                        WaitForSingleObject(m_hNewFrame, 50);
                    }
                }
                if (m_exiting || InterlockedCompareExchange(&m_state->shutdown, 0, 0) != 0)
                {
                    PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
                    break;
                }
                if (m_hParentProcess && WaitForSingleObject(m_hParentProcess, 0) == WAIT_OBJECT_0)
                {
                    AppLog("Parent driver process exited; closing presenter");
                    PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
                    break;
                }

                const int64_t curSeq = InterlockedCompareExchange64(&m_state->frameSeq, 0, 0);
                if (curSeq == lastDrawnSeq)
                    continue;

                if (!EnsureSharedView())
                {
                    // Back off so a persistent shared-handle open failure does not spin 100% CPU
                    if (m_hParentProcess)
                        WaitForSingleObject(m_hParentProcess, 25);
                    else
                        Sleep(25);
                    continue;
                }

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

                    bool relOk = true;
                    if (locked && km)
                    {
                        HRESULT hrRel = km->ReleaseSync(0);
                        if (FAILED(hrRel))
                        {
                            relOk = false;
                            AppLog("ReleaseSync failed hr=0x%08X; resetting shared texture view", static_cast<unsigned>(hrRel));
                            censor_ipc::SafeRelease(m_srv);
                            censor_ipc::SafeRelease(m_sharedTex);
                            m_openedHandle = 0;
                        }
                    }

                    // Present immediately with FLIP_DISCARD so DWM picks the newest frame at scanout
                    if (relOk)
                    {
                        HRESULT hrPresent = m_swapChain->Present(0, 0);
                        if (SUCCEEDED(hrPresent))
                        {
                            lastDrawnSeq = curSeq;
                            SampleVsyncTimestamp();
                            drawnFrames++;
                            if (drawnFrames == 1 || drawnFrames % 600 == 0)
                                AppLog("Drawn frame #%llu", static_cast<unsigned long long>(drawnFrames));
                        }
                        else
                        {
                            presentFails++;
                            if (presentFails <= 5 || presentFails % 120 == 0)
                                AppLog("SwapChain Present failed hr=0x%08X (count=%llu)", static_cast<unsigned>(hrPresent), static_cast<unsigned long long>(presentFails));
                        }
                    }
                }
                censor_ipc::SafeRelease(km);
            }
            AppLog("RenderLoop exiting (drawn=%llu lockFails=%llu presentFails=%llu)",
                static_cast<unsigned long long>(drawnFrames),
                static_cast<unsigned long long>(lockFails),
                static_cast<unsigned long long>(presentFails));
        }

        void SampleVsyncTimestamp()
        {
            // Non-blocking DWM/DXGI sample; never Sleep() inside presenter loop
            DXGI_FRAME_STATISTICS stats{};
            if (FAILED(m_swapChain->GetFrameStatistics(&stats)) || stats.SyncQPCTime.QuadPart <= 0)
                return;

            const double vsyncSec = censor_ipc::QpcTicksToSeconds(
                static_cast<uint64_t>(stats.SyncQPCTime.QuadPart),
                m_state->qpcBaseTicks,
                m_state->qpcFreq);

            if (m_hTimingMutex && WaitForSingleObject(m_hTimingMutex, 0) == WAIT_OBJECT_0)
            {
                m_state->lastVsyncSec = vsyncSec;
                ReleaseMutex(m_hTimingMutex);
            }
        }

        HWND m_hwnd = nullptr;
        censor_ipc::SharedDisplayState* m_state = nullptr;
        HANDLE m_hNewFrame = nullptr;
        HANDLE m_hTimingMutex = nullptr;
        HANDLE m_hParentProcess = nullptr;

        ID3D11Device* m_device = nullptr;
        ID3D11DeviceContext* m_context = nullptr;
        IDXGISwapChain1* m_swapChain = nullptr;
        ID3D11RenderTargetView* m_rtvLinear = nullptr;
        ID3D11RenderTargetView* m_rtvSrgb = nullptr;
        ID3D11VertexShader* m_vs = nullptr;
        ID3D11PixelShader* m_ps = nullptr;
        ID3D11SamplerState* m_sampler = nullptr;

        uint64_t m_openedHandle = 0;
        uint64_t m_openFails = 0;
        ID3D11Texture2D* m_sharedTex = nullptr;
        ID3D11ShaderResourceView* m_srv = nullptr;
        bool m_srcIsSrgb = false;

        std::atomic<bool> m_exiting{false};
        std::thread m_thread;
    };

    std::wstring ParseArgValue(const wchar_t* cmdLine, const wchar_t* flag)
    {
        if (!cmdLine || !flag) return L"";
        const wchar_t* pos = wcsstr(cmdLine, flag);
        if (!pos) return L"";
        pos += wcslen(flag);
        while (*pos == L' ' || *pos == L'\t') ++pos;
        const wchar_t* end = pos;
        while (*end && *end != L' ' && *end != L'\t') ++end;
        return std::wstring(pos, static_cast<size_t>(end - pos));
    }
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int)
{
    SetProcessDPIAware();
    OpenLog();
    AppLog("censor_display starting...");

    const std::wstring sessionSuffix = ParseArgValue(lpCmdLine, L"--session");
    const std::wstring parentPidStr = ParseArgValue(lpCmdLine, L"--parent-pid");
    const DWORD parentPid = parentPidStr.empty() ? 0 : static_cast<DWORD>(wcstoul(parentPidStr.c_str(), nullptr, 10));
    HANDLE hParentProcess = (parentPid != 0) ? OpenProcess(SYNCHRONIZE, FALSE, parentPid) : nullptr;
    const censor_ipc::IpcNames ipcNames = censor_ipc::MakeIpcNames(sessionSuffix);

    HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ipcNames.sharedMem.c_str());
    if (!hMap)
    {
        AppLog("OpenFileMappingW failed (%lu)", GetLastError());
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 1;
    }

    auto* state = static_cast<censor_ipc::SharedDisplayState*>(
        MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(censor_ipc::SharedDisplayState)));
    if (!state || state->magic != censor_ipc::kStateMagic)
    {
        AppLog("Invalid shared display state");
        if (state) UnmapViewOfFile(state);
        CloseHandle(hMap);
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 2;
    }

    HANDLE hNewFrame = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ipcNames.newFrameEvent.c_str());
    HANDLE hMutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, ipcNames.timingMutex.c_str());
    if (!hNewFrame || !hMutex)
    {
        AppLog("Failed to open sync objects (%lu)", GetLastError());
        if (hNewFrame) CloseHandle(hNewFrame);
        if (hMutex) CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 3;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"CensorVRDisplayClass";
    if (!RegisterClassExW(&wc))
    {
        AppLog("RegisterClassExW failed (%lu)", GetLastError());
        CloseHandle(hNewFrame);
        CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 4;
    }

    // Borderless window (NOT WS_EX_TOPMOST) so Pure Vision Overlay can render on top of it
    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"Censor VR Display",
        WS_POPUP,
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
        AppLog("CreateWindowExW failed (%lu)", GetLastError());
        CloseHandle(hNewFrame);
        CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 4;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    PresenterApp app;
    if (!app.Init(hwnd, state, hNewFrame, hMutex, hParentProcess))
    {
        DestroyWindow(hwnd);
        CloseHandle(hNewFrame);
        CloseHandle(hMutex);
        UnmapViewOfFile(state);
        CloseHandle(hMap);
        if (hParentProcess) CloseHandle(hParentProcess);
        if (g_logFile) fclose(g_logFile);
        return 5;
    }

    timeBeginPeriod(1);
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
    timeEndPeriod(1);
    if (hParentProcess) CloseHandle(hParentProcess);
    CloseHandle(hNewFrame);
    CloseHandle(hMutex);
    UnmapViewOfFile(state);
    CloseHandle(hMap);
    return 0;
}
