# vr-censor-driver

## What This Is (In Plain English)

This SteamVR driver lets you run **Windows desktop screen-censoring / overlay apps** (like real-time AI censor bars) **directly inside a wired PCVR headset** without modifying VR games or triggering Easy Anti-Cheat.

Normally, if you try to put any Windows overlay on top of a headset screen, SteamVR immediately aborts with **`Headset Error (-202)`** because SteamVR locks the headset display in exclusive fullscreen. This driver avoids that by showing the headset's left/right image inside a normal borderless Windows window (`Censor VR Display`) positioned on your headset's Extended Mode monitor—so a desktop censor app can read that window and draw censor boxes right on top of what your eyes see.

## Will This Work With My Headset?

**Only for wired PCVR headsets connected via DisplayPort or HDMI that support SteamVR Extended Mode** (*Disable Direct Display Mode* in SteamVR Developer settings).

| Headset Type | Works? | Notes |
| --- | --- | --- |
| **Valve Index** | **Yes (Tested)** | Works out of the box with the default `2880x1600` settings. |
| **Other wired DisplayPort / HDMI SteamVR headsets** (HTC Vive, Vive Pro / Pro 2, Bigscreen Beyond / Beyond 2, etc.) | **Should work (requires Extended Mode + resolution edit)** | Disable Direct Display Mode in SteamVR, check the headset monitor's resolution in Windows Display Settings, and set `displayWidth` / `displayHeight` in `resources\settings\default.vrsettings` (or `steamvr.vrsettings`) to match. *(Note: Only Valve Index has been directly tested; some GPU drivers or DSC headsets may behave differently in Extended Mode.)* |
| **Standalone / USB / Wi-Fi headsets** (Meta Quest 2 / Quest 3 / Quest 3S / Quest Pro via Link, Air Link, Virtual Desktop, Steam Link; PICO; etc.) | **No** | These headsets stream compressed video over USB or Wi-Fi rather than acting as a Windows DisplayPort/HDMI monitor. There is no Windows Extended Mode display for this driver to attach to. |

---

## How It Works (Technical Summary)

OpenVR `DisplayRedirect` (`IVRVirtualDisplay`) driver and borderless Direct3D 11 presenter window for running desktop screen-overlay applications (such as real-time AI censor overlays) inside **Extended Mode** VR headsets on Windows without triggering SteamVR `Headset Error (-202)` and without hooking or modifying VR games (EAC-safe).

## Why this exists

In SteamVR's normal **Extended Mode** (`Direct Display Mode` disabled), `vrcompositor.exe` puts its `Headset Window` into DXGI Exclusive Fullscreen on the headset monitor. If any third-party overlay window renders on top of that monitor, SteamVR immediately drops out of exclusive fullscreen and fills the headset with a red `Headset Error (-202): make sure your headset's display is in fullscreen mode` screen.

`vr-censor-driver` solves this cleanly via OpenVR's `TrackedDeviceClass_DisplayRedirect` + `IVRVirtualDisplay` interface:

1. `driver_censor_display.dll` runs inside `vrserver.exe` and checks whether Windows has an active Extended Mode display matching the configured resolution (default `2880x1600`, Valve Index). If **Direct Display Mode** is enabled, it stays inactive so normal VR works untouched.
2. When active, SteamVR renders distorted stereo frames to a virtual offscreen surface (`Headset display is virtual`) instead of requiring DXGI Exclusive Fullscreen.
3. The driver copies each presented stereo texture on the GPU to a shared `ID3D11Texture2D` relay texture and launches `censor_display.exe`.
4. `censor_display.exe` displays those frames in a borderless, non-topmost (`WS_POPUP`) D3D11 flip-model window titled **`Censor VR Display`** on the headset's Extended Mode monitor, allowing desktop overlay apps to capture it and draw overlays directly on top inside the headset.

## Requirements

- **Windows 10 / 11** (64-bit)
- **SteamVR** with a **wired DisplayPort / HDMI headset** and **Direct Display Mode disabled**
- *(Only if building from source)* **Visual Studio** or **Visual Studio Build Tools** with the Desktop C++ (`x64`) workload and **OpenVR SDK** headers ([ValveSoftware/openvr](https://github.com/ValveSoftware/openvr))

## Quick Start (Prebuilt Release)

1. Download and extract the release `.zip` (for example `vr-censor-driver-v1.1-win64.zip`) to a permanent folder.
2. If you are **not** on a `2880x1600` headset (e.g., Valve Index / Vive Pro), edit `resources\settings\default.vrsettings` and set `displayWidth` and `displayHeight` to match your headset monitor's Extended Mode resolution in Windows Display Settings.
3. Follow the **Install & Usage** steps below (skip **Build from Source**).

## Build from Source

1. Clone the OpenVR SDK into `third_party\openvr`:

   ```bat
   git clone https://github.com/ValveSoftware/openvr.git third_party\openvr
   ```

2. Run `build.bat` (auto-detects Visual Studio via `vswhere.exe`):

   ```bat
   build.bat
   ```

   This compiles:
   - `bin\win64\driver_censor_display.dll`
   - `bin\win64\censor_display.exe`

## Install & Usage

1. Make sure multiple SteamVR drivers are allowed in `C:\Program Files (x86)\Steam\config\steamvr.vrsettings` (under `"steamvr"`):

   ```json
   "activateMultipleDrivers": true
   ```

2. In SteamVR settings, turn **OFF** **Direct Display Mode** (**Developer → Disable Direct Display Mode**) so Windows sees your headset as an Extended Mode monitor.
   - Make sure the HMD monitor matches the configured resolution (`2880x1600` by default for Valve Index). Setting the headset monitor to **90 Hz** in Windows Display Settings is recommended so desktop scanout matches SteamVR's Extended Mode rate 1:1.
3. **Close SteamVR**, then run:

   ```bat
   install_driver.bat
   ```

   *(If SteamVR is installed outside `C:\Program Files (x86)\Steam`, the installer auto-checks `%LOCALAPPDATA%\openvr\openvrpaths.vrpath`, or you can set `STEAMVR_DIR` to your SteamVR folder.)*
   Confirm `censor_display` appears under **External Drivers** in the `vrpathreg` output.
4. **Start SteamVR**.
   - **Valve Index note:** If the headset panels start black in Extended Mode even though Windows shows the monitor and VR View renders on desktop, click **Restart Headset** once inside SteamVR's menu to hardware-wake the Index display pipeline.
5. Point your desktop overlay app at the **`Censor VR Display`** window (recommended) or the HMD's Extended Mode monitor.

## Configuration

Settings live in `resources\settings\default.vrsettings` under `"driver_censor_display"` (and can also be overridden in `steamvr.vrsettings`):

| Key | Default | Description |
| --- | --- | --- |
| `serialNumber` | `"CD-001"` | Virtual display tracked device serial |
| `modelNumber` | `"Censor Virtual Display"` | Model name shown in SteamVR logs |
| `displayWidth` | `2880` | Extended Mode desktop width to match (pixels) |
| `displayHeight` | `1600` | Extended Mode desktop height to match (pixels) |
| `displayRefreshRateNumerator` | `0` | Refresh numerator (`0` = auto-detect from Windows display mode) |
| `displayRefreshRateDenominator` | `1` | Refresh denominator |
| `additionalLatencyInSeconds` | `0.002` | Extra pose prediction offset reported to compositor |

## Uninstall / Revert to Direct Mode

1. Close SteamVR.
2. Run:

   ```bat
   uninstall_driver.bat
   ```

3. Re-enable **Direct Display Mode** in SteamVR (**Developer → Enable Direct Display Mode**).

## Troubleshooting

- **SteamVR logs:** Check `C:\Program Files (x86)\Steam\logs\vrserver.txt` (look for `censor_display:`) and `vrcompositor.txt` (look for `Headset display is virtual`).
- **Presenter log:** Check `bin\win64\censor_display.log` (created when `censor_display.exe` runs).
- **Driver doesn't activate:** Verify `"activateMultipleDrivers": true` in `steamvr.vrsettings`, verify Direct Display Mode is disabled, and verify the HMD desktop resolution matches `displayWidth` × `displayHeight`.
