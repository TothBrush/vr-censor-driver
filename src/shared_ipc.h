#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <string>

namespace censor_ipc
{
    static constexpr uint32_t kStateMagic = 0x43565231; // 'CVR1'
    static constexpr const wchar_t* kSharedMemName = L"Local\\CensorVRDisplay_State_v1";
    static constexpr const wchar_t* kNewFrameEventName = L"Local\\CensorVRDisplay_NewFrame_v1";
    static constexpr const wchar_t* kTimingMutexName = L"Local\\CensorVRDisplay_TimingMutex_v1";

    static constexpr uint32_t kDefaultDisplayWidth = 2880;
    static constexpr uint32_t kDefaultDisplayHeight = 1600;
    static constexpr uint32_t kDefaultRefreshHz = 90;
    static constexpr float kDefaultAdditionalLatencySec = 0.002f;
    static constexpr uint32_t kFlushTextureSize = 32;

    struct SharedDisplayState
    {
        uint32_t magic;
        int32_t displayX;
        int32_t displayY;
        uint32_t displayW;
        uint32_t displayH;
        uint32_t refreshNum;
        uint32_t refreshDen;
        uint64_t qpcFreq;
        uint64_t qpcBaseTicks;

        // Shared D3D11 relay texture handle (valid across 64-bit processes on the same GPU)
        uint64_t sharedRelayHandle;
        uint32_t texWidth;
        uint32_t texHeight;
        uint32_t texFormat;

        volatile LONG shutdown;
        volatile LONG64 frameSeq;

        // Updated by censor_display.exe from Monitor DXGI frame statistics
        volatile double lastVsyncSec;
    };

    template <typename T>
    inline void SafeRelease(T*& ptr)
    {
        if (ptr)
        {
            ptr->Release();
            ptr = nullptr;
        }
    }

    struct IpcNames
    {
        std::wstring sharedMem;
        std::wstring newFrameEvent;
        std::wstring timingMutex;
    };

    inline IpcNames MakeIpcNames(const std::wstring& sessionSuffix)
    {
        if (sessionSuffix.empty())
        {
            return {kSharedMemName, kNewFrameEventName, kTimingMutexName};
        }
        return {
            std::wstring(kSharedMemName) + L"_" + sessionSuffix,
            std::wstring(kNewFrameEventName) + L"_" + sessionSuffix,
            std::wstring(kTimingMutexName) + L"_" + sessionSuffix,
        };
    }

    inline uint64_t QueryQpcNow()
    {
        LARGE_INTEGER li{};
        if (!QueryPerformanceCounter(&li) || li.QuadPart < 0)
            return 0;
        return static_cast<uint64_t>(li.QuadPart);
    }

    inline uint64_t QueryQpcFreq()
    {
        LARGE_INTEGER li{};
        if (!QueryPerformanceFrequency(&li) || li.QuadPart <= 0)
            return 0;
        return static_cast<uint64_t>(li.QuadPart);
    }

    inline double QpcTicksToSeconds(uint64_t ticks, uint64_t baseTicks, uint64_t freq)
    {
        if (freq == 0) return 0.0;
        const int64_t delta = static_cast<int64_t>(ticks) - static_cast<int64_t>(baseTicks);
        return static_cast<double>(delta) / static_cast<double>(freq);
    }

    inline double NowSeconds(uint64_t baseTicks, uint64_t freq)
    {
        return QpcTicksToSeconds(QueryQpcNow(), baseTicks, freq);
    }
}
