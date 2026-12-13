#include "openvr_driver.h"
#include "shared_ipc.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{
    void DriverLog(const char* fmt, ...)
    {
        if (!vr::VRDriverLog())
            return;
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
        va_end(args);
        strncat_s(buf, sizeof(buf), "\n", _TRUNCATE);
        vr::VRDriverLog()->Log(buf);
    }

    struct DisplayMatch
    {
        IDXGIAdapter1* adapter = nullptr;
        int32_t x = 0;
        int32_t y = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t refreshHz = censor_ipc::kDefaultRefreshHz;
        uint64_t adapterLuid = 0;
        std::string adapterName;
    };

    bool FindExtendedOutput(IDXGIFactory1* factory, uint32_t targetW, uint32_t targetH, DisplayMatch& out)
    {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT ai = 0; SUCCEEDED(factory->EnumAdapters1(ai, &adapter)) && adapter; ++ai)
        {
            IDXGIOutput* output = nullptr;
            for (UINT oi = 0; SUCCEEDED(adapter->EnumOutputs(oi, &output)) && output; ++oi)
            {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop)
                {
                    const uint32_t w = static_cast<uint32_t>(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
                    const uint32_t h = static_cast<uint32_t>(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
                    if (w == targetW && h == targetH)
                    {
                        DXGI_ADAPTER_DESC1 ad{};
                        adapter->GetDesc1(&ad);

                        uint32_t hz = censor_ipc::kDefaultRefreshHz;
                        DEVMODEW dm{};
                        dm.dmSize = sizeof(dm);
                        if (EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0)
                        {
                            hz = dm.dmDisplayFrequency;
                        }

                        char descBuf[128]{};
                        wcstombs_s(nullptr, descBuf, sizeof(descBuf), ad.Description, _TRUNCATE);

                        out.adapter = adapter; // keep ref
                        out.x = od.DesktopCoordinates.left;
                        out.y = od.DesktopCoordinates.top;
                        out.width = w;
                        out.height = h;
                        out.refreshHz = hz;
                        out.adapterLuid = *reinterpret_cast<const uint64_t*>(&ad.AdapterLuid);
                        out.adapterName = descBuf;

                        output->Release();
                        return true;
                    }
                }
                censor_ipc::SafeRelease(output);
            }
            censor_ipc::SafeRelease(adapter);
        }
        return false;
    }

    std::wstring GetDllDirectory()
    {
        HMODULE hMod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&GetDllDirectory),
                &hMod))
        {
            return L"";
        }
        wchar_t path[MAX_PATH]{};
        DWORD len = GetModuleFileNameW(hMod, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
            return L"";
        std::wstring s(path, len);
        size_t pos = s.find_last_of(L"\\/");
        return (pos != std::wstring::npos) ? s.substr(0, pos) : L"";
    }
}

class CCensorDisplayRedirect : public vr::ITrackedDeviceServerDriver, public vr::IVRVirtualDisplay
{
public:
    enum class InitStatus
    {
        Ok,
        Inactive,
        Failed,
    };

    CCensorDisplayRedirect() = default;

    ~CCensorDisplayRedirect()
    {
        Shutdown();
    }

    InitStatus Initialize()
    {
        const char* kSection = "driver_censor_display";
        vr::VRSettings()->GetString(kSection, "serialNumber", m_serial, sizeof(m_serial));
        vr::VRSettings()->GetString(kSection, "modelNumber", m_model, sizeof(m_model));
        if (m_serial[0] == '\0') strcpy_s(m_serial, "CD-001");
        if (m_model[0] == '\0') strcpy_s(m_model, "Censor Virtual Display");

        vr::EVRSettingsError setErr = vr::VRSettingsError_None;
        float cfgLatency = vr::VRSettings()->GetFloat(kSection, "additionalLatencyInSeconds", &setErr);
        m_additionalLatencySec = (setErr == vr::VRSettingsError_None && cfgLatency >= 0.0f) ? cfgLatency : censor_ipc::kDefaultAdditionalLatencySec;

        int32_t cfgW = vr::VRSettings()->GetInt32(kSection, "displayWidth");
        int32_t cfgH = vr::VRSettings()->GetInt32(kSection, "displayHeight");
        int32_t cfgHzNum = vr::VRSettings()->GetInt32(kSection, "displayRefreshRateNumerator");
        int32_t cfgHzDen = vr::VRSettings()->GetInt32(kSection, "displayRefreshRateDenominator");
        if (cfgW <= 0) cfgW = static_cast<int32_t>(censor_ipc::kDefaultDisplayWidth);
        if (cfgH <= 0) cfgH = static_cast<int32_t>(censor_ipc::kDefaultDisplayHeight);
        if (cfgHzDen <= 0) cfgHzDen = 1;

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        {
            DriverLog("CensorDisplay: CreateDXGIFactory1 failed");
            return InitStatus::Failed;
        }

        DisplayMatch match{};
        bool found = FindExtendedOutput(factory, static_cast<uint32_t>(cfgW), static_cast<uint32_t>(cfgH), match);
        factory->Release();

        if (!found)
        {
            DriverLog("CensorDisplay: No Extended Mode %dx%d monitor found (Direct Mode is likely ON). Staying inactive.", cfgW, cfgH);
            return InitStatus::Inactive;
        }

        m_adapterLuid = match.adapterLuid;
        uint32_t refreshNum = (cfgHzNum > 0) ? static_cast<uint32_t>(cfgHzNum) : match.refreshHz;
        uint32_t refreshDen = static_cast<uint32_t>(cfgHzDen);
        m_desktopIntervalSec = 1.0 / static_cast<double>(match.refreshHz);
        m_hmdIntervalSec = static_cast<double>(refreshDen) / static_cast<double>(refreshNum);
        m_hzLockedFromConfig = (cfgHzNum > 0);

        DriverLog("CensorDisplay: Found %ux%u at (%d,%d) @ %u/%u Hz on %s",
            match.width, match.height, match.x, match.y, refreshNum, refreshDen, match.adapterName.c_str());

        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            match.adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            0,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &m_device,
            &fl,
            &m_context);
        censor_ipc::SafeRelease(match.adapter);

        if (FAILED(hr) || !m_device || !m_context)
        {
            DriverLog("CensorDisplay: D3D11CreateDevice failed (0x%08X)", static_cast<unsigned>(hr));
            return InitStatus::Failed;
        }

        m_qpcFreq = censor_ipc::QueryQpcFreq();
        m_qpcBase = censor_ipc::QueryQpcNow();
        if (m_qpcFreq == 0)
        {
            DriverLog("CensorDisplay: QueryPerformanceFrequency returned 0");
            return InitStatus::Failed;
        }

        const DWORD selfPid = GetCurrentProcessId();
        const std::wstring sessionSuffix = std::to_wstring(selfPid) + L"_" + std::to_wstring(m_qpcBase);
        const censor_ipc::IpcNames ipcNames = censor_ipc::MakeIpcNames(sessionSuffix);

        // Create session-scoped IPC objects so crashed orphan instances cannot collide
        m_hMap = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(censor_ipc::SharedDisplayState), ipcNames.sharedMem.c_str());
        if (!m_hMap)
        {
            DriverLog("CensorDisplay: CreateFileMappingW failed (%lu)", GetLastError());
            return InitStatus::Failed;
        }

        m_state = static_cast<censor_ipc::SharedDisplayState*>(
            MapViewOfFile(m_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(censor_ipc::SharedDisplayState)));
        if (!m_state)
        {
            DriverLog("CensorDisplay: MapViewOfFile failed (%lu)", GetLastError());
            return InitStatus::Failed;
        }

        ZeroMemory(m_state, sizeof(*m_state));
        m_state->displayX = match.x;
        m_state->displayY = match.y;
        m_state->displayW = match.width;
        m_state->displayH = match.height;
        m_state->refreshNum = refreshNum;
        m_state->refreshDen = refreshDen;
        m_state->qpcFreq = m_qpcFreq;
        m_state->qpcBaseTicks = m_qpcBase;
        MemoryBarrier();
        m_state->magic = censor_ipc::kStateMagic;

        m_hNewFrameEvent = CreateEventW(nullptr, FALSE, FALSE, ipcNames.newFrameEvent.c_str());
        m_hTimingMutex = CreateMutexW(nullptr, FALSE, ipcNames.timingMutex.c_str());
        if (!m_hNewFrameEvent || !m_hTimingMutex)
        {
            DriverLog("CensorDisplay: Failed to create sync objects");
            return InitStatus::Failed;
        }

        // Launch censor_display.exe from the same win64 directory
        std::wstring dir = GetDllDirectory();
        if (dir.empty())
        {
            DriverLog("CensorDisplay: Failed to resolve driver DLL directory");
            return InitStatus::Failed;
        }
        std::wstring exePath = dir + L"\\censor_display.exe";
        std::wstring cmdLine =
            L"\"" + exePath + L"\" --session " + sessionSuffix + L" --parent-pid " + std::to_wstring(selfPid);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(exePath.c_str(), &cmdLine[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &m_procInfo))
        {
            DriverLog("CensorDisplay: Failed to launch censor_display.exe (%lu)", GetLastError());
            return InitStatus::Failed;
        }

        DriverLog("CensorDisplay: Launched censor_display.exe (pid=%lu)", m_procInfo.dwProcessId);
        m_valid.store(true, std::memory_order_release);
        return InitStatus::Ok;
    }

    void Shutdown()
    {
        m_valid.store(false, std::memory_order_release);

        if (m_state)
        {
            InterlockedExchange(&m_state->shutdown, 1);
            if (m_hNewFrameEvent) SetEvent(m_hNewFrameEvent);
        }

        if (m_procInfo.hProcess)
        {
            if (WaitForSingleObject(m_procInfo.hProcess, 800) == WAIT_TIMEOUT)
            {
                TerminateProcess(m_procInfo.hProcess, 0);
            }
            CloseHandle(m_procInfo.hProcess);
            CloseHandle(m_procInfo.hThread);
            ZeroMemory(&m_procInfo, sizeof(m_procInfo));
        }

        std::lock_guard<std::mutex> lock(m_lifecycleMutex);

        for (auto& entry : m_sharedCache)
        {
            if (entry.tex) entry.tex->Release();
        }
        m_sharedCache.clear();

        censor_ipc::SafeRelease(m_relayTex);
        censor_ipc::SafeRelease(m_flushTex);
        censor_ipc::SafeRelease(m_context);
        censor_ipc::SafeRelease(m_device);

        if (m_state)
        {
            UnmapViewOfFile(m_state);
            m_state = nullptr;
        }
        if (m_hMap) { CloseHandle(m_hMap); m_hMap = nullptr; }
        if (m_hNewFrameEvent) { CloseHandle(m_hNewFrameEvent); m_hNewFrameEvent = nullptr; }
        if (m_hTimingMutex) { CloseHandle(m_hTimingMutex); m_hTimingMutex = nullptr; }
    }

    bool IsValid() const { return m_valid.load(std::memory_order_acquire); }
    const char* GetSerialNumber() const { return m_serial; }

    // ITrackedDeviceServerDriver
    vr::EVRInitError Activate(uint32_t unObjectId) override
    {
        m_objectId = unObjectId;
        vr::PropertyContainerHandle_t container = vr::VRProperties()->TrackedDeviceToPropertyContainer(unObjectId);
        vr::VRProperties()->SetStringProperty(container, vr::Prop_ModelNumber_String, m_model);
        vr::VRProperties()->SetFloatProperty(container, vr::Prop_SecondsFromVsyncToPhotons_Float, m_additionalLatencySec);
        vr::VRProperties()->SetUint64Property(container, vr::Prop_GraphicsAdapterLuid_Uint64, m_adapterLuid);
        return vr::VRInitError_None;
    }

    void Deactivate() override
    {
        m_objectId = vr::k_unTrackedDeviceIndexInvalid;
    }

    void EnterStandby() override {}

    void* GetComponent(const char* pchComponentNameAndVersion) override
    {
        if (!pchComponentNameAndVersion)
            return nullptr;
        if (_stricmp(pchComponentNameAndVersion, vr::IVRVirtualDisplay_Version) == 0)
        {
            return static_cast<vr::IVRVirtualDisplay*>(this);
        }
        return nullptr;
    }

    void DebugRequest(const char* /*pchRequest*/, char* pchResponseBuffer, uint32_t unResponseBufferSize) override
    {
        if (unResponseBufferSize >= 1) pchResponseBuffer[0] = '\0';
    }

    vr::DriverPose_t GetPose() override
    {
        vr::DriverPose_t pose{};
        pose.poseIsValid = true;
        pose.result = vr::TrackingResult_Running_OK;
        pose.deviceIsConnected = true;
        pose.qWorldFromDriverRotation.w = 1.0;
        pose.qDriverFromHeadRotation.w = 1.0;
        return pose;
    }

    // IVRVirtualDisplay (v002)
    void Present(const vr::PresentInfo_t* pPresentInfo, uint32_t unPresentInfoSize) override
    {
        if (!m_valid.load(std::memory_order_acquire) || !pPresentInfo || unPresentInfoSize < sizeof(vr::PresentInfo_t))
            return;

        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (!m_valid.load(std::memory_order_acquire) || !m_device || !m_context)
            return;

        m_frameCopied = false;

        ID3D11Texture2D* srcTex = GetOrOpenSharedTexture(reinterpret_cast<HANDLE>(pPresentInfo->backbufferTextureHandle));
        if (!srcTex)
            return;

        IDXGIKeyedMutex* srcMutex = nullptr;
        if (SUCCEEDED(srcTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&srcMutex))))
        {
            if (srcMutex->AcquireSync(0, 10) != S_OK)
            {
                srcMutex->Release();
                return;
            }
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);

        if (!EnsureFlushTexture(srcDesc) || !EnsureRelayTexture(srcDesc))
        {
            if (srcMutex)
            {
                srcMutex->ReleaseSync(0);
                srcMutex->Release();
            }
            return;
        }

        // Copy 1x1 pixel so WaitForPresent can wait for compositor GPU rendering completion,
        // and copy the full stereo texture to the shared relay texture in one GPU flush
        D3D11_BOX box{0, 0, 0, 1, 1, 1};
        m_context->CopySubresourceRegion(m_flushTex, 0, 0, 0, 0, srcTex, 0, &box);

        IDXGIKeyedMutex* relayMutex = nullptr;
        if (SUCCEEDED(m_relayTex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&relayMutex))))
        {
            HRESULT hrRelay = relayMutex->AcquireSync(0, 10);
            if (hrRelay == S_OK)
            {
                m_context->CopyResource(m_relayTex, srcTex);
                m_context->Flush();
                relayMutex->ReleaseSync(0);
                m_frameCopied = true;
            }
            else
            {
                m_relayLockFails++;
                if (m_relayLockFails <= 5 || m_relayLockFails % 120 == 0)
                {
                    DriverLog("CensorDisplay: relay AcquireSync failed hr=0x%08X (count=%llu)",
                        static_cast<unsigned>(hrRelay), static_cast<unsigned long long>(m_relayLockFails));
                }
            }
            relayMutex->Release();
        }
        else
        {
            m_context->CopyResource(m_relayTex, srcTex);
            m_context->Flush();
            m_frameCopied = true;
        }

        if (srcMutex)
        {
            srcMutex->ReleaseSync(0);
            srcMutex->Release();
        }
    }

    void WaitForPresent() override
    {
        if (!m_valid.load(std::memory_order_acquire))
            return;

        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (!m_valid.load(std::memory_order_acquire) || !m_state || !m_context)
            return;

        bool gpuReady = true;
        if (m_frameCopied && m_flushTex)
        {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            HRESULT hrMap = m_context->Map(m_flushTex, 0, D3D11_MAP_READ, 0, &mapped);
            if (SUCCEEDED(hrMap))
            {
                m_context->Unmap(m_flushTex, 0);
            }
            else
            {
                gpuReady = false;
                m_flushMapFails++;
                if (m_flushMapFails <= 5 || m_flushMapFails % 120 == 0)
                {
                    DriverLog("CensorDisplay: flush Map failed hr=0x%08X (count=%llu)",
                        static_cast<unsigned>(hrMap), static_cast<unsigned long long>(m_flushMapFails));
                }
            }
        }

        // Wake censor_display.exe immediately after compositor GPU copy completes
        if (m_frameCopied && gpuReady)
        {
            InterlockedIncrement64(&m_state->frameSeq);
            if (m_hNewFrameEvent)
                SetEvent(m_hNewFrameEvent);
        }
        m_frameCopied = false;

        SyncHmdFrequencyIfAvailable();

        const double nowSec = censor_ipc::NowSeconds(m_qpcBase, m_qpcFreq);
        if (!m_timingInit)
        {
            m_lastVirtualVsyncSec = nowSec + m_hmdIntervalSec;
            m_virtualVsyncCounter = 1;
            m_timingInit = true;
            return;
        }

        // Gently align phase toward real monitor VBlank only when desktop and HMD rates match,
        // without touching the strictly monotonic virtual vsync counter
        if (std::abs(m_desktopIntervalSec - m_hmdIntervalSec) < 0.0002)
        {
            double hwLastVsync = 0.0;
            if (m_hTimingMutex && WaitForSingleObject(m_hTimingMutex, 0) == WAIT_OBJECT_0)
            {
                hwLastVsync = m_state->lastVsyncSec;
                ReleaseMutex(m_hTimingMutex);
            }
            if (hwLastVsync > 0.0)
            {
                const double targetPhaseSec = hwLastVsync - m_additionalLatencySec;
                const double cycles = std::round((m_lastVirtualVsyncSec - targetPhaseSec) / m_hmdIntervalSec);
                const double phaseErr = (targetPhaseSec + cycles * m_hmdIntervalSec) - m_lastVirtualVsyncSec;
                const double maxNudge = 0.00025;
                const double nudge = (std::max)(-maxNudge, (std::min)(maxNudge, phaseErr * 0.1));
                m_lastVirtualVsyncSec += nudge;
            }
        }

        int64_t advance = static_cast<int64_t>(std::floor((nowSec - m_lastVirtualVsyncSec) / m_hmdIntervalSec)) + 1;
        if (advance < 1) advance = 1;

        m_lastVirtualVsyncSec += m_hmdIntervalSec * static_cast<double>(advance);
        m_virtualVsyncCounter += static_cast<uint64_t>(advance);
    }

    bool GetTimeSinceLastVsync(float* pfSecondsSinceLastVsync, uint64_t* pulFrameCounter) override
    {
        if (!m_timingInit || !pfSecondsSinceLastVsync || !pulFrameCounter)
            return false;
        const double nowSec = censor_ipc::NowSeconds(m_qpcBase, m_qpcFreq);
        *pfSecondsSinceLastVsync = static_cast<float>(nowSec - m_lastVirtualVsyncSec);
        *pulFrameCounter = m_virtualVsyncCounter;
        return true;
    }

private:
    void SyncHmdFrequencyIfAvailable()
    {
        if (m_hzLockedFromConfig || m_hmdHzSynced || !vr::VRProperties())
            return;

        vr::PropertyContainerHandle_t hmdContainer =
            vr::VRProperties()->TrackedDeviceToPropertyContainer(vr::k_unTrackedDeviceIndex_Hmd);
        if (hmdContainer == vr::k_ulInvalidPropertyContainer)
            return;

        vr::ETrackedPropertyError err = vr::TrackedProp_Success;
        float hmdHz = vr::VRProperties()->GetFloatProperty(hmdContainer, vr::Prop_DisplayFrequency_Float, &err);
        if (err == vr::TrackedProp_Success && hmdHz >= 30.0f && hmdHz <= 240.0f)
        {
            m_hmdIntervalSec = 1.0 / static_cast<double>(hmdHz);
            m_hmdHzSynced = true;
            DriverLog("CensorDisplay: Synced virtual vsync rate to HMD Prop_DisplayFrequency_Float=%.2f Hz", hmdHz);
        }
    }

    struct SharedTexEntry
    {
        HANDLE handle;
        ID3D11Texture2D* tex;
    };

    ID3D11Texture2D* GetOrOpenSharedTexture(HANDLE hShared)
    {
        if (!hShared) return nullptr;
        for (const auto& e : m_sharedCache)
        {
            if (e.handle == hShared) return e.tex;
        }
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(m_device->OpenSharedResource(hShared, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))))
        {
            if (m_sharedCache.size() >= 32)
            {
                if (m_sharedCache.front().tex) m_sharedCache.front().tex->Release();
                m_sharedCache.erase(m_sharedCache.begin());
            }
            m_sharedCache.push_back({hShared, tex});
            return tex;
        }
        return nullptr;
    }

    bool EnsureFlushTexture(const D3D11_TEXTURE2D_DESC& srcDesc)
    {
        if (m_flushTex && m_flushFmt == srcDesc.Format) return true;
        censor_ipc::SafeRelease(m_flushTex);
        m_flushFmt = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC d{};
        d.Width = censor_ipc::kFlushTextureSize;
        d.Height = censor_ipc::kFlushTextureSize;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = srcDesc.Format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_device->CreateTexture2D(&d, nullptr, &m_flushTex)) || !m_flushTex)
            return false;
        m_flushFmt = srcDesc.Format;
        return true;
    }

    bool EnsureRelayTexture(const D3D11_TEXTURE2D_DESC& srcDesc)
    {
        if (m_relayTex && m_relayW == srcDesc.Width && m_relayH == srcDesc.Height && m_relayFmt == srcDesc.Format)
            return true;

        censor_ipc::SafeRelease(m_relayTex);
        m_relayW = 0;
        m_relayH = 0;
        m_relayFmt = DXGI_FORMAT_UNKNOWN;
        if (m_state) m_state->sharedRelayHandle = 0;

        D3D11_TEXTURE2D_DESC d{};
        d.Width = srcDesc.Width;
        d.Height = srcDesc.Height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = srcDesc.Format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        if (FAILED(m_device->CreateTexture2D(&d, nullptr, &m_relayTex)) || !m_relayTex)
        {
            DriverLog("CensorDisplay: CreateTexture2D for relay texture failed (fmt=%d)", static_cast<int>(srcDesc.Format));
            return false;
        }

        IDXGIResource* res = nullptr;
        HANDLE hShared = nullptr;
        if (FAILED(m_relayTex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))) ||
            FAILED(res->GetSharedHandle(&hShared)))
        {
            censor_ipc::SafeRelease(res);
            censor_ipc::SafeRelease(m_relayTex);
            DriverLog("CensorDisplay: GetSharedHandle failed");
            return false;
        }
        censor_ipc::SafeRelease(res);

        m_relayW = srcDesc.Width;
        m_relayH = srcDesc.Height;
        m_relayFmt = srcDesc.Format;

        m_state->texWidth = m_relayW;
        m_state->texHeight = m_relayH;
        m_state->texFormat = static_cast<uint32_t>(m_relayFmt);
        m_state->sharedRelayHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hShared));
        DriverLog("CensorDisplay: Relay texture ready %ux%u fmt=%u", m_relayW, m_relayH, m_state->texFormat);
        return true;
    }

    std::atomic<bool> m_valid{false};
    std::mutex m_lifecycleMutex;
    uint32_t m_objectId = vr::k_unTrackedDeviceIndexInvalid;
    char m_serial[128]{};
    char m_model[128]{};
    float m_additionalLatencySec = censor_ipc::kDefaultAdditionalLatencySec;
    uint64_t m_adapterLuid = 0;

    double m_desktopIntervalSec = 1.0 / static_cast<double>(censor_ipc::kDefaultRefreshHz);
    double m_hmdIntervalSec = 1.0 / static_cast<double>(censor_ipc::kDefaultRefreshHz);
    bool m_hzLockedFromConfig = false;
    bool m_hmdHzSynced = false;
    bool m_timingInit = false;
    bool m_frameCopied = false;
    uint64_t m_relayLockFails = 0;
    uint64_t m_flushMapFails = 0;
    uint64_t m_qpcFreq = 0;
    uint64_t m_qpcBase = 0;
    double m_lastVirtualVsyncSec = 0.0;
    uint64_t m_virtualVsyncCounter = 0;

    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11Texture2D* m_flushTex = nullptr;
    DXGI_FORMAT m_flushFmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* m_relayTex = nullptr;
    uint32_t m_relayW = 0;
    uint32_t m_relayH = 0;
    DXGI_FORMAT m_relayFmt = DXGI_FORMAT_UNKNOWN;
    std::vector<SharedTexEntry> m_sharedCache;

    HANDLE m_hMap = nullptr;
    censor_ipc::SharedDisplayState* m_state = nullptr;
    HANDLE m_hNewFrameEvent = nullptr;
    HANDLE m_hTimingMutex = nullptr;
    PROCESS_INFORMATION m_procInfo{};
};

class CServerDriver_CensorDisplay : public vr::IServerTrackedDeviceProvider
{
public:
    vr::EVRInitError Init(vr::IVRDriverContext* pDriverContext) override
    {
        VR_INIT_SERVER_DRIVER_CONTEXT(pDriverContext);

        m_device = new CCensorDisplayRedirect();
        const CCensorDisplayRedirect::InitStatus status = m_device->Initialize();
        if (status == CCensorDisplayRedirect::InitStatus::Ok)
        {
            vr::VRServerDriverHost()->TrackedDeviceAdded(
                m_device->GetSerialNumber(),
                vr::TrackedDeviceClass_DisplayRedirect,
                m_device);
            return vr::VRInitError_None;
        }

        delete m_device;
        m_device = nullptr;
        // Stay dormant silently when Direct Mode is enabled; surface real init failures.
        return (status == CCensorDisplayRedirect::InitStatus::Inactive)
            ? vr::VRInitError_None
            : vr::VRInitError_Driver_Failed;
    }

    void Cleanup() override
    {
        delete m_device;
        m_device = nullptr;
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char* const* GetInterfaceVersions() override
    {
        return vr::k_InterfaceVersions;
    }

    void RunFrame() override {}
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    CCensorDisplayRedirect* m_device = nullptr;
};

static CServerDriver_CensorDisplay g_serverDriver;

extern "C" __declspec(dllexport)
void* HmdDriverFactory(const char* pInterfaceName, int* pReturnCode)
{
    if (pInterfaceName && std::strcmp(vr::IServerTrackedDeviceProvider_Version, pInterfaceName) == 0)
    {
        if (pReturnCode)
        {
            *pReturnCode = vr::VRInitError_None;
        }
        return &g_serverDriver;
    }
    if (pReturnCode)
    {
        *pReturnCode = vr::VRInitError_Init_InterfaceNotFound;
    }
    return nullptr;
}
