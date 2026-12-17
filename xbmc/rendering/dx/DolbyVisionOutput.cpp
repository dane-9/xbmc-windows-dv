/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DolbyVisionOutput.h"

#include "DeviceResources.h"
#include "RenderContext.h"
#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/VideoPlayer/VideoRenderers/windows/dolby/DvRpuTransport.h"
#include "filesystem/File.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "messaging/ApplicationMessenger.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/StringUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/Resolution.h"
#include "windowing/WinSystem.h"

#include "platform/win32/CharsetConverter.h"
#include "platform/win32/WIN32Util.h"

#ifdef HAVE_NVAPI
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nvapi.h>
#include <NvApiDriverSettings.h>
#include <windows.h>
#include <shellapi.h>
#include <wrl/client.h>
#endif

#ifdef HAVE_NVAPI
namespace
{
// The driver's timings for the Dolby Vision output modes. It reports 24 Hz
// with the nominal 23.976 Hz rrx1k and 59.94 Hz with 60 Hz.
struct HdmiVicFormat
{
  NvU16 width;
  NvU16 height;
  NvU16 hFrontPorch;
  NvU16 hSyncWidth;
  NvU16 hTotal;
  NvU16 vFrontPorch;
  NvU16 vSyncWidth;
  NvU16 vTotal;
  NvU32 pclk;
  NvU32 rrx1k;
  unsigned numerator;
  unsigned denominator;
};

constexpr HdmiVicFormat HDMI_VIC_FORMATS[] = {
    {3840, 2160, 1276, 88, 5500, 8, 10, 2250, 29670, 23976, 24000, 1001},
    {3840, 2160, 1276, 88, 5500, 8, 10, 2250, 29700, 23976, 24, 1},
    {3840, 2160, 1056, 88, 5280, 8, 10, 2250, 29700, 25000, 25, 1},
    {3840, 2160, 176, 88, 4400, 8, 10, 2250, 29670, 29970, 30000, 1001},
    {3840, 2160, 1056, 88, 5280, 8, 10, 2250, 59400, 50000, 50, 1},
    {3840, 2160, 176, 88, 4400, 8, 10, 2250, 59341, 60000, 60000, 1001},
    {3840, 2160, 176, 88, 4400, 8, 10, 2250, 59400, 60000, 60, 1},
    {1920, 1080, 638, 44, 2750, 4, 5, 1125, 7418, 23976, 24000, 1001},
    {1920, 1080, 638, 44, 2750, 4, 5, 1125, 7425, 23976, 24, 1},
    {1920, 1080, 528, 44, 2640, 4, 5, 1125, 7425, 25000, 25, 1},
    {1920, 1080, 88, 44, 2200, 4, 5, 1125, 7418, 29970, 30000, 1001},
    {1920, 1080, 528, 44, 2640, 4, 5, 1125, 14850, 50000, 50, 1},
    {1920, 1080, 88, 44, 2200, 4, 5, 1125, 14835, 60000, 60000, 1001},
    {1920, 1080, 88, 44, 2200, 4, 5, 1125, 14850, 60000, 60, 1},
};

// Low 16 bits of the timing status: subtype 0x1b (the driver's HDMI_VIC timing)
// with HDMI_VIC 0. Current drivers only put the HDMI OUI in the mode-7 vendor
// InfoFrame for an HDMI_VIC timing; with this tag they send the classic Dolby
// Vision InfoFrame (format 0x20, HDMI_VIC byte 0xfe), which names no mode.
// Reverting the timing ends Dolby Vision output. The value is inferred from
// the driver, not documented by NVIDIA.
constexpr NvU32 DOLBY_VISION_TIMING_STATUS = 0x1b00;
} // namespace
#endif

struct DX::CDolbyVisionOutput::Impl
{
  HWND window{};
  bool candidate{};
  bool enableAttempted{};
  bool carrierSwapChain{};
  // Kodi's format of an exclusive fullscreen swapchain used as the carrier.
  DXGI_FORMAT exclusiveFormat{DXGI_FORMAT_UNKNOWN};
  bool suspended{};
  bool pausedForFocus{};
  bool loggedGui{};
  double fps{};
  int width{};
  int height{};
  Microsoft::WRL::ComPtr<ID3D11Texture2D> packedFrame;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> guiFrame;
  std::function<bool(ID3D11Texture2D*, ID3D11Texture2D*)> compositeGui;

#ifdef HAVE_NVAPI
  NvU32 displayId{};
  LUID targetAdapter{};
  UINT32 targetId{};
  NV_HDR_COLOR_DATA originalHdr{};
  // The output colour to restore when entering changed it.
  // Switched on the player's thread, restored on the render thread.
  std::mutex colourLock;
  std::optional<NV_COLOR_DATA> originalColour;
  NvU32 colourDisplayId{};
  bool initialized{};
  bool hdmiVicTiming{};
#endif
  bool active{};
  std::string mode;
};

namespace
{
#ifdef HAVE_NVAPI
const HdmiVicFormat* FormatFor(long width, long height, double refresh)
{
  for (const HdmiVicFormat& format : HDMI_VIC_FORMATS)
  {
    if (format.width == width && format.height == height &&
        std::abs(refresh - static_cast<double>(format.numerator) / format.denominator) < 0.01)
      return &format;
  }
  return nullptr;
}

struct ActiveDisplay
{
  const HdmiVicFormat* format{nullptr};
  double refresh{0.0};
  bool hdmi{false};
};

// A display output. GDI source names can move to another display when modes
// change on a multi-monitor desktop; the adapter and target ID stay.
struct DisplayTarget
{
  LUID adapterId{};
  UINT32 id{};
};

bool QueryActivePaths(std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                      std::vector<DISPLAYCONFIG_MODE_INFO>& modes)
{
  UINT32 pathCount = 0;
  UINT32 modeCount = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) !=
          ERROR_SUCCESS ||
      pathCount == 0)
    return false;
  paths.resize(pathCount);
  modes.resize(modeCount);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                         modes.data(), nullptr) != ERROR_SUCCESS)
    return false;
  paths.resize(pathCount);
  modes.resize(modeCount);
  return true;
}

// The output currently showing the GDI source gdiName.
std::optional<DisplayTarget> FindTarget(const std::wstring& gdiName)
{
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!QueryActivePaths(paths, modes))
    return {};
  for (const DISPLAYCONFIG_PATH_INFO& path : paths)
  {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                     path.sourceInfo.adapterId, path.sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS &&
        _wcsicmp(source.viewGdiDeviceName, gdiName.c_str()) == 0)
      return DisplayTarget{path.targetInfo.adapterId, path.targetInfo.id};
  }
  return {};
}

ActiveDisplay GetActiveDisplay(const DisplayTarget& target)
{
  ActiveDisplay display;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!QueryActivePaths(paths, modes))
    return display;
  for (const DISPLAYCONFIG_PATH_INFO& path : paths)
  {
    if (path.targetInfo.id != target.id ||
        path.targetInfo.adapterId.LowPart != target.adapterId.LowPart ||
        path.targetInfo.adapterId.HighPart != target.adapterId.HighPart)
      continue;

    display.hdmi = path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    if (path.targetInfo.modeInfoIdx >= modes.size() ||
        modes[path.targetInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
      return display;

    const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal =
        modes[path.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    display.refresh = path.targetInfo.refreshRate.Denominator == 0
                          ? 0.0
                          : static_cast<double>(path.targetInfo.refreshRate.Numerator) /
                                path.targetInfo.refreshRate.Denominator;
    display.format = FormatFor(signal.activeSize.cx, signal.activeSize.cy, display.refresh);
    return display;
  }
  return display;
}

ActiveDisplay GetActiveDisplay(const std::wstring& gdiName)
{
  const std::optional<DisplayTarget> target = FindTarget(gdiName);
  return target ? GetActiveDisplay(*target) : ActiveDisplay{};
}

// The tunnel is TV-led ("standard") Dolby Vision. Version 0 and 1 Dolby VSVDBs
// always include it; version 2 sinks state it in the interface field, where 0
// and 1 mean low-latency (player-led) only.
std::optional<NvU32> FindStandardDolbyVisionDisplay(const std::wstring& gdiName, bool log = true)
{
  NvU32 displayId = 0;
  std::string name; // GDI display names are ASCII (\\.\DISPLAYn)
  for (wchar_t c : gdiName)
    name += static_cast<char>(c);
  const NvAPI_Status idStatus = NvAPI_DISP_GetDisplayIdByDisplayName(name.c_str(), &displayId);
  if (idStatus != NVAPI_OK)
  {
    if (log)
      CLog::Log(LOGWARNING, "Dolby Vision output: {} is not an NVIDIA display (status {}).", name,
                static_cast<int>(idStatus));
    return {};
  }

  NV_HDR_CAPABILITIES capabilities{};
  capabilities.version = NV_HDR_CAPABILITIES_VER;
  const NvAPI_Status hdrStatus = NvAPI_Disp_GetHdrCapabilities(displayId, &capabilities);
  if (hdrStatus != NVAPI_OK || !capabilities.isDolbyVisionSupported)
  {
    if (log)
      CLog::Log(LOGWARNING,
                "Dolby Vision output: {} does not report Dolby Vision support (status {}, "
                "flag {}).",
                name, static_cast<int>(hdrStatus),
                static_cast<unsigned>(capabilities.isDolbyVisionSupported));
    return {};
  }
  const auto& dv = capabilities.dv_static_metadata;
  const bool standard = dv.VSVDB_version < 2 || dv.interface_supported_by_sink >= 2;
  if (log)
    CLog::Log(standard ? LOGDEBUG : LOGWARNING,
              "Dolby Vision output: {} reports Dolby VSVDB version {}, interface {}{}.", name,
              static_cast<unsigned>(dv.VSVDB_version),
              static_cast<unsigned>(dv.interface_supported_by_sink),
              standard ? "" : "; only low-latency Dolby Vision, which the tunnel does not send");
  if (!standard)
    return {};
  return displayId;
}

// Initializes NVAPI and finds Kodi's display; on success NVAPI stays
// initialized for the caller.
std::optional<NvU32> OpenDisplay(const std::wstring& gdiName, bool log = true)
{
  const NvAPI_Status init = NvAPI_Initialize();
  if (init != NVAPI_OK)
  {
    if (log)
      CLog::Log(LOGWARNING, "Dolby Vision output: NVAPI initialization failed (status {}).",
                static_cast<int>(init));
    return {};
  }
  const std::optional<NvU32> displayId = FindStandardDolbyVisionDisplay(gdiName, log);
  if (!displayId)
    NvAPI_Unload();
  return displayId;
}

std::optional<NV_HDR_COLOR_DATA> GetHdr(NvU32 displayId)
{
  NV_HDR_COLOR_DATA hdr{};
  hdr.version = NV_HDR_COLOR_DATA_VER;
  hdr.cmd = NV_HDR_CMD_GET;
  if (NvAPI_Disp_HdrColorControl(displayId, &hdr) != NVAPI_OK)
    return {};
  return hdr;
}

NvAPI_Status SetHdrStatus(NvU32 displayId, NV_HDR_COLOR_DATA hdr)
{
  hdr.version = NV_HDR_COLOR_DATA_VER;
  hdr.cmd = NV_HDR_CMD_SET;
  return NvAPI_Disp_HdrColorControl(displayId, &hdr);
}

std::optional<NV_COLOR_DATA> GetColour(NvU32 displayId)
{
  NV_COLOR_DATA colour{};
  colour.version = NV_COLOR_DATA_VER;
  colour.size = sizeof(colour);
  colour.cmd = NV_COLOR_CMD_GET;
  if (NvAPI_Disp_ColorControl(displayId, &colour) != NVAPI_OK)
    return {};
  return colour;
}

NvAPI_Status SetColour(NvU32 displayId, NV_COLOR_DATA colour)
{
  colour.version = NV_COLOR_DATA_VER;
  colour.size = sizeof(colour);
  colour.cmd = NV_COLOR_CMD_SET;
  return NvAPI_Disp_ColorControl(displayId, &colour);
}

// Changing the output colour puts back the mode saved in the registry. The extra
// switch away from Kodi's refresh rate and back can cost the display its signal,
// so the current mode is saved there during the change.
NvAPI_Status SetColourInCurrentMode(const std::wstring& gdiName,
                                    NvU32 displayId,
                                    const NV_COLOR_DATA& colour)
{
  DEVMODEW current{};
  DEVMODEW saved{};
  current.dmSize = saved.dmSize = sizeof(DEVMODEW);
  const auto save = [&gdiName](DEVMODEW& mode)
  {
    mode.dmDriverExtra = 0;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
    return ChangeDisplaySettingsExW(gdiName.c_str(), &mode, nullptr,
                                    CDS_UPDATEREGISTRY | CDS_NORESET,
                                    nullptr) == DISP_CHANGE_SUCCESSFUL;
  };
  const bool switched =
      EnumDisplaySettingsW(gdiName.c_str(), ENUM_CURRENT_SETTINGS, &current) &&
      EnumDisplaySettingsW(gdiName.c_str(), ENUM_REGISTRY_SETTINGS, &saved) && save(current);
  const NvAPI_Status status = SetColour(displayId, colour);
  if (switched && !save(saved))
    CLog::Log(LOGERROR, "Dolby Vision output: restoring the saved display mode failed.");
  return status;
}

// Turns the display off for a moment. Windows has no per-display call for this, so
// every display goes dark.
void PowerCycleDisplay()
{
  Sleep(2000);
  DWORD_PTR result = 0;
  if (!SendMessageTimeoutW(DX::Windowing()->GetHwnd(), WM_SYSCOMMAND, SC_MONITORPOWER, 2,
                           SMTO_ABORTIFHUNG, 2000, &result))
    CLog::Log(LOGWARNING, "Dolby Vision output: turning the display off failed.");
  Sleep(2000);
  // Windows turns the display back on only for input.
  INPUT move[2]{};
  move[0].type = move[1].type = INPUT_MOUSE;
  move[0].mi.dwFlags = move[1].mi.dwFlags = MOUSEEVENTF_MOVE;
  move[0].mi.dx = 1;
  move[1].mi.dx = -1;
  if (SendInput(2, move, sizeof(INPUT)) != 2)
    CLog::Log(LOGWARNING, "Dolby Vision output: turning the display on again failed.");
  Sleep(3000);
}

// False if the display is still in VRR mode when the wait ends.
bool WaitForVrrExit(NvU32 displayId, const std::function<void()>& presentBlack)
{
  const auto start = std::chrono::steady_clock::now();
  bool seen = false;
  bool inVrr = false;
  unsigned clear = 0;
  // The state can drop out briefly while it changes, and the query fails for a
  // moment after a mode change.
  for (unsigned attempt = 0; attempt < 40 && clear < 4; ++attempt)
  {
    NV_GET_VRR_INFO vrr{};
    vrr.version = NV_GET_VRR_INFO_VER;
    const NvAPI_Status status = NvAPI_Disp_GetVRRInfo(displayId, &vrr);
    if (status == NVAPI_NOT_SUPPORTED || status == NVAPI_NO_IMPLEMENTATION ||
        (status == NVAPI_OK && !vrr.bIsVRRPossible))
      return true;
    if (status == NVAPI_OK)
    {
      inVrr = vrr.bIsDisplayInVRRMode;
      seen |= inVrr;
      clear = inVrr ? 0 : clear + 1;
    }
    presentBlack();
    Sleep(50);
  }
  if (inVrr)
    CLog::Log(LOGERROR, "Dolby Vision output: G-SYNC keeps the display in VRR mode. Set Monitor "
                        "Technology to Fixed Refresh for Kodi in the NVIDIA Control Panel, or turn "
                        "G-SYNC off.");
  else if (seen)
    CLog::Log(LOGINFO, "Dolby Vision output: the display left VRR mode after {} ms.",
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count());
  return !inVrr;
}

void CopyDrsString(NvAPI_UnicodeString& target, const wchar_t* text)
{
  static_assert(sizeof(wchar_t) == sizeof(NvU16));
  std::memset(target, 0, sizeof(target));
  std::memcpy(target, text, wcslen(text) * sizeof(wchar_t));
}

constexpr wchar_t FIXED_REFRESH_PROFILE[] = L"Kodi Dolby Vision output";

// G-SYNC used for Kodi's frames keeps the display in VRR mode, where Dolby Vision
// output shows false colours or no picture. The driver reads its application
// profile when the D3D device is created. A profile made by the user or NVIDIA is
// left alone.
void SetFixedRefreshProfile(bool enable)
{
  if (NvAPI_Initialize() != NVAPI_OK)
    return;
  NvDRSSessionHandle session{};
  if (NvAPI_DRS_CreateSession(&session) != NVAPI_OK)
  {
    NvAPI_Unload();
    return;
  }

  const auto update = [&]() -> NvAPI_Status
  {
    NvAPI_Status status = NvAPI_DRS_LoadSettings(session);
    if (status != NVAPI_OK)
      return status;

    NvAPI_UnicodeString executable;
    CopyDrsString(executable, L"kodi.exe");
    NvDRSProfileHandle profile{};
    NVDRS_APPLICATION application{};
    application.version = NVDRS_APPLICATION_VER;
    status = NvAPI_DRS_FindApplicationByName(session, executable, &profile, &application);
    if (status == NVAPI_OK)
    {
      NVDRS_PROFILE info{};
      info.version = NVDRS_PROFILE_VER;
      status = NvAPI_DRS_GetProfileInfo(session, profile, &info);
      if (status != NVAPI_OK || enable ||
          wcscmp(reinterpret_cast<const wchar_t*>(info.profileName), FIXED_REFRESH_PROFILE) != 0)
        return status;
      status = NvAPI_DRS_DeleteProfile(session, profile);
      return status == NVAPI_OK ? NvAPI_DRS_SaveSettings(session) : status;
    }
    if (status != NVAPI_EXECUTABLE_NOT_FOUND)
      return status;
    if (!enable)
      return NVAPI_OK;

    NvDRSProfileHandle base{};
    NVDRS_SETTING gsync{};
    gsync.version = NVDRS_SETTING_VER;
    if (NvAPI_DRS_GetBaseProfile(session, &base) == NVAPI_OK &&
        NvAPI_DRS_GetSetting(session, base, VRR_MODE_ID, &gsync) == NVAPI_OK &&
        gsync.u32CurrentValue == VRR_MODE_DISABLED)
      return NVAPI_OK;

    NVDRS_PROFILE info{};
    info.version = NVDRS_PROFILE_VER;
    CopyDrsString(info.profileName, FIXED_REFRESH_PROFILE);
    info.gpuSupport.geforce = 1;
    info.gpuSupport.quadro = 1;
    status = NvAPI_DRS_CreateProfile(session, &info, &profile);
    if (status != NVAPI_OK)
      return status;
    application = {};
    application.version = NVDRS_APPLICATION_VER;
    CopyDrsString(application.appName, L"kodi.exe");
    CopyDrsString(application.userFriendlyName, L"Kodi");
    status = NvAPI_DRS_CreateApplication(session, profile, &application);
    if (status != NVAPI_OK)
      return status;
    for (const NvU32 id : {VRR_APP_OVERRIDE_ID, VRR_APP_OVERRIDE_REQUEST_STATE_ID})
    {
      NVDRS_SETTING setting{};
      setting.version = NVDRS_SETTING_VER;
      setting.settingId = id;
      setting.settingType = NVDRS_DWORD_TYPE;
      setting.u32CurrentValue = VRR_APP_OVERRIDE_FIXED_REFRESH;
      status = NvAPI_DRS_SetSetting(session, profile, &setting);
      if (status != NVAPI_OK)
        return status;
    }
    status = NvAPI_DRS_SaveSettings(session);
    if (status == NVAPI_OK)
      CLog::Log(LOGINFO, "Dolby Vision output: set Kodi to Fixed Refresh in the NVIDIA settings.");
    return status;
  };

  const NvAPI_Status status = update();
  if (status != NVAPI_OK)
    CLog::Log(LOGWARNING, "Dolby Vision output: updating Kodi's NVIDIA profile failed ({}).",
              static_cast<int>(status));
  NvAPI_DRS_DestroySession(session);
  NvAPI_Unload();
}

// The output colour is a persistent driver setting, so the one to restore is
// also kept on disk for a session that ends during Dolby Vision output.
constexpr char SAVED_COLOUR_FILE[] = "special://temp/dolbyvision-colour.bin";

void SaveColour(const NV_COLOR_DATA& colour)
{
  XFILE::CFile file;
  if (!file.OpenForWrite(SAVED_COLOUR_FILE, true) ||
      file.Write(&colour, sizeof(colour)) != static_cast<ssize_t>(sizeof(colour)))
    CLog::Log(LOGWARNING, "Dolby Vision output: saving the output colour failed.");
}

std::optional<NV_COLOR_DATA> LoadSavedColour()
{
  XFILE::CFile file;
  NV_COLOR_DATA colour{};
  if (!file.Open(SAVED_COLOUR_FILE) ||
      file.Read(&colour, sizeof(colour)) != static_cast<ssize_t>(sizeof(colour)) ||
      colour.version != NV_COLOR_DATA_VER)
    return {};
  return colour;
}

void RestoreColour(NvU32 displayId, NV_COLOR_DATA colour)
{
  if (colour.data.colorSelectionPolicy != NV_COLOR_SELECTION_POLICY_USER)
  {
    colour.data.colorFormat = NV_COLOR_FORMAT_AUTO;
    colour.data.colorimetry = NV_COLOR_COLORIMETRY_AUTO;
    colour.data.dynamicRange = NV_DYNAMIC_RANGE_AUTO;
    colour.data.bpc = NV_BPC_DEFAULT;
  }
  const NvAPI_Status status = SetColour(displayId, colour);
  if (status != NVAPI_OK)
  {
    CLog::Log(LOGWARNING, "Dolby Vision output: restoring the output colour failed ({}).",
              static_cast<int>(status));
    return;
  }
  XFILE::CFile::Delete(SAVED_COLOUR_FILE);
}

constexpr wchar_t EXIT_HELPER_ARGUMENT[] = L"--dv-exit-helper";
constexpr wchar_t EXIT_HELPER_PARTNER[] = L"partner";

// Starts this executable as an exit helper and waits for it to exit.
bool RunExitHelperProcess(NvU32 displayId, bool partner)
{
  wchar_t path[MAX_PATH]{};
  if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0)
    return false;
  std::wstring commandLine = L"\"" + std::wstring(path) + L"\" " + EXIT_HELPER_ARGUMENT + L" " +
                             std::to_wstring(displayId);
  if (partner)
    commandLine += std::wstring(L" ") + EXIT_HELPER_PARTNER;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(path, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      nullptr, &startup, &process))
    return false;
  CloseHandle(process.hThread);
  const bool exited = WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0;
  DWORD exitCode = 1;
  if (exited)
    GetExitCodeProcess(process.hProcess, &exitCode);
  CloseHandle(process.hProcess);
  return exited && exitCode == 0;
}

// The driver ignores an HDR mode OFF request on current Windows, so its Dolby
// Vision output state would stay. Its process-exit cleanup ends that state
// when two processes have set an HDR mode and the later one exits first.
bool EndDriverDolbyVision(NvU32 displayId)
{
  if (RunExitHelperProcess(displayId, false))
  {
    for (unsigned attempt = 0; attempt < 10; ++attempt)
    {
      const std::optional<NV_HDR_COLOR_DATA> hdr = GetHdr(displayId);
      if (hdr && hdr->hdrMode == NV_HDR_MODE_OFF)
        return true;
      Sleep(50);
    }
  }
  CLog::Log(LOGWARNING, "Dolby Vision output: the driver did not end its Dolby Vision state.");
  return false;
}

bool ReportedSdr(NvU32 displayId)
{
  NV_DISPLAY_OUTPUT_MODE mode{};
  return NvAPI_Disp_GetOutputMode(displayId, &mode) == NVAPI_OK &&
         mode == NV_DISPLAY_OUTPUT_MODE_SDR;
}

std::optional<NV_TIMING> GetTiming(NvU32 displayId,
                                   NV_TIMING_OVERRIDE type,
                                   NvU32 width = 0,
                                   NvU32 height = 0,
                                   float refresh = 0.0f)
{
  NV_TIMING_INPUT input{};
  input.version = NV_TIMING_INPUT_VER;
  input.type = type;
  if (type != NV_TIMING_OVERRIDE_CURRENT)
  {
    input.width = width;
    input.height = height;
    input.rr = refresh;
  }
  NV_TIMING timing{};
  if (NvAPI_DISP_GetTiming(displayId, &input, &timing) != NVAPI_OK)
    return {};
  return timing;
}

bool IsMovieTiming(const NV_TIMING& t, const HdmiVicFormat& format)
{
  // Drivers report 1000/1001 rates either at the nominal rate or the exact one;
  // the pixel clock tells those formats apart.
  const NvU32 exactRrx1k = (format.numerator * 1000 + format.denominator / 2) / format.denominator;
  const auto within1 = [](NvU32 value, NvU32 expected)
  { return value + 1 >= expected && value <= expected + 1; };
  return t.HVisible == format.width && t.VVisible == format.height && t.HBorder == 0 &&
         t.VBorder == 0 && t.HTotal == format.hTotal && t.VTotal == format.vTotal &&
         within1(t.pclk, format.pclk) && t.HFrontPorch == format.hFrontPorch &&
         t.HSyncWidth == format.hSyncWidth && t.VFrontPorch == format.vFrontPorch &&
         t.VSyncWidth == format.vSyncWidth && t.HSyncPol == 0 && t.VSyncPol == 0 &&
         t.interlaced == 0 &&
         (within1(t.etc.rrx1k, format.rrx1k) || within1(t.etc.rrx1k, exactRrx1k));
}

std::string DescribeTiming(const std::optional<NV_TIMING>& t)
{
  if (!t)
    return "none";
  return StringUtils::Format(
      "{}x{} total {}x{} front porch {}/{} sync {}/{} polarity {}/{} pclk {} rrx1k {}{}",
      t->HVisible, t->VVisible, t->HTotal, t->VTotal, t->HFrontPorch, t->VFrontPorch,
      t->HSyncWidth, t->VSyncWidth, t->HSyncPol, t->VSyncPol, t->pclk, t->etc.rrx1k,
      t->interlaced ? " interlaced" : "");
}

bool HasHdmiVicTiming(NvU32 displayId, const HdmiVicFormat& format)
{
  const std::optional<NV_TIMING> current = GetTiming(displayId, NV_TIMING_OVERRIDE_CURRENT);
  const bool tagged = current && IsMovieTiming(*current, format) &&
                      (current->etc.status & 0xffff) == DOLBY_VISION_TIMING_STATUS;
  if (!tagged)
    CLog::Log(LOGERROR, "Dolby Vision output: the HDMI_VIC 0 timing is missing (status {:#x}).",
              current ? current->etc.status : 0);
  return tagged;
}

bool ApplyHdmiVicTiming(NvU32 displayId, const HdmiVicFormat& format)
{
  // The EDID lookup can return the 1000/1001 variant; the current mode is the
  // one Kodi switched to.
  const std::optional<NV_TIMING> edid =
      GetTiming(displayId, NV_TIMING_OVERRIDE_EDID, format.width, format.height,
                static_cast<float>(format.numerator) / format.denominator);
  std::optional<NV_TIMING> timing = edid;
  if (!timing || !IsMovieTiming(*timing, format))
    timing = GetTiming(displayId, NV_TIMING_OVERRIDE_CURRENT);
  const std::optional<NV_TIMING> current = timing;
  if (edid && (!timing || !IsMovieTiming(*timing, format)))
  {
    // The display can be back in the desktop mode, after a Windows HDR switch or a
    // focus loss. The 1000/1001 variants differ only in the pixel clock.
    timing = edid;
    if (std::abs(static_cast<double>(edid->pclk) / format.pclk - 1.0) < 0.002)
    {
      timing->pclk = format.pclk;
      timing->etc.rrx1k = format.rrx1k;
      CLog::Log(LOGINFO, "Dolby Vision output: using the EDID timing with pclk {} instead of {}.",
                format.pclk, edid->pclk);
    }
  }
  if (!timing || !IsMovieTiming(*timing, format))
  {
    CLog::Log(
        LOGERROR, "Dolby Vision output: the EDID {}x{}/{:.3f} timing is not the expected one.",
        format.width, format.height, static_cast<double>(format.numerator) / format.denominator);
    CLog::Log(LOGERROR, "Dolby Vision output: EDID timing: {}; current timing: {}.",
              DescribeTiming(edid), DescribeTiming(current));
    return false;
  }
  timing->etc.status = (timing->etc.status & 0xffff0000u) | DOLBY_VISION_TIMING_STATUS;
  NV_CUSTOM_DISPLAY custom{};
  custom.version = NV_CUSTOM_DISPLAY_VER;
  custom.width = format.width;
  custom.height = format.height;
  custom.depth = 32;
  custom.colorFormat = NV_FORMAT_A8R8G8B8;
  custom.srcPartition = {0.0f, 0.0f, 1.0f, 1.0f};
  custom.xRatio = 1.0f;
  custom.yRatio = 1.0f;
  custom.timing = *timing;
  // A trial timing is never saved to the display's mode list.
  NvU32 id = displayId;
  const NvAPI_Status status = NvAPI_DISP_TryCustomDisplay(&id, 1, &custom);
  if (status != NVAPI_OK)
  {
    CLog::Log(LOGERROR, "Dolby Vision output: HDMI_VIC 0 custom timing rejected ({}).",
              static_cast<int>(status));
    return false;
  }
  // The driver applies the timing with a mode set.
  for (unsigned attempt = 0; attempt < 20; ++attempt)
  {
    const std::optional<NV_TIMING> current = GetTiming(displayId, NV_TIMING_OVERRIDE_CURRENT);
    if (current && (current->etc.status & 0xffff) == DOLBY_VISION_TIMING_STATUS)
    {
      CLog::Log(LOGINFO,
                "Dolby Vision output: HDMI_VIC 0 timing applied (status {:#x}, {}x{} at {:.3f} "
                "Hz); the driver sends the HDMI 1.4b Dolby Vision InfoFrame (HDMI_VIC 0xfe).",
                current->etc.status, format.width, format.height,
                static_cast<double>(format.numerator) / format.denominator);
      return true;
    }
    Sleep(100);
  }
  CLog::Log(LOGERROR, "Dolby Vision output: the HDMI_VIC 0 timing was not applied.");
  return false;
}

void RevertHdmiVicTiming(NvU32 displayId)
{
  NvU32 id = displayId;
  const NvAPI_Status status = NvAPI_DISP_RevertCustomDisplayTrial(&id, 1);
  if (status != NVAPI_OK)
    CLog::Log(LOGWARNING, "Dolby Vision output: reverting the HDMI_VIC timing failed ({}).",
              static_cast<int>(status));
}

struct EntryState
{
  const HdmiVicFormat* format{};
  DisplayTarget target{};
  NvU32 displayId{};
  NV_HDR_COLOR_DATA hdr{};
  NV_TIMING timing{};
  bool retainedReplay{};
};

// The entry checks run for every stream and capability query; a refusal is
// logged only when its reason differs from the previous one since the last
// passed check.
std::mutex refusalLock;
std::string lastRefusal;

void LogRefusal(int level, const std::string& reason)
{
  std::unique_lock guard(refusalLock);
  if (reason == lastRefusal)
    return;
  lastRefusal = reason;
  CLog::Log(level, "Dolby Vision output: {}", reason);
}

void ClearRefusal()
{
  std::unique_lock guard(refusalLock);
  lastRefusal.clear();
}

// The read-only conditions for entering Dolby Vision output for a width x height
// stream at fps. On success NVAPI stays initialized for the caller. A query
// (not the entry itself) accepts a Windows HDR desktop that Kodi will switch.
std::optional<EntryState> CheckEntry(const std::wstring& gdiName,
                                     int width,
                                     int height,
                                     double fps,
                                     bool query,
                                     bool* hdrStillOn = nullptr)
{
  if (!DX::CDolbyVisionOutput::IsAllowedBySettings())
    return {};
  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
          CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) == ADJUST_REFRESHRATE_OFF)
  {
    LogRefusal(LOGWARNING, "requires \"Adjust display refresh rate\".");
    return {};
  }
  if (fps <= 0.0)
  {
    LogRefusal(LOGDEBUG, "the stream's frame rate is not known yet.");
    return {};
  }

  EntryState entry;
  const DX::CDolbyVisionOutput::OutputMode mode =
      DX::CDolbyVisionOutput::SelectedMode(width, height, fps);
  entry.format = FormatFor(mode.width, mode.height, mode.refresh);
  if (!entry.format)
  {
    LogRefusal(LOGWARNING,
               StringUtils::Format("no supported display mode for a {}x{} stream ({}x{} {:.3f} Hz "
                                   "selected).",
                                   width, height, mode.width, mode.height, mode.refresh));
    return {};
  }

  const std::optional<DisplayTarget> target = FindTarget(gdiName);
  const ActiveDisplay current = target ? GetActiveDisplay(*target) : ActiveDisplay{};
  if (!current.hdmi)
  {
    LogRefusal(LOGWARNING, "requires an HDMI connection.");
    return {};
  }
  entry.target = *target;

  const std::optional<NvU32> displayId = OpenDisplay(gdiName);
  if (!displayId)
    return {};
  entry.displayId = *displayId;
  const std::optional<NV_HDR_COLOR_DATA> hdr = GetHdr(entry.displayId);
  const std::optional<NV_TIMING> timing = GetTiming(entry.displayId, NV_TIMING_OVERRIDE_CURRENT);
  if (!hdr || !timing)
  {
    LogRefusal(LOGWARNING, StringUtils::Format("NVAPI could not read the display's {}.",
                                               hdr ? "timing" : "HDR state"));
    NvAPI_Unload();
    return {};
  }
  entry.hdr = *hdr;
  entry.timing = *timing;

  const NV_HDR_MODE entryMode = entry.hdr.hdrMode;
  // The driver keeps reporting mode 7 when ending its Dolby Vision state failed.
  // That is accepted on an SDR desktop whose current timing is an untagged movie
  // timing; it can still be the desktop rate while Kodi switches to the stream's.
  entry.retainedReplay = entryMode == NV_HDR_MODE_DOLBY_VISION && ReportedSdr(entry.displayId) &&
                         current.format && IsMovieTiming(entry.timing, *current.format) &&
                         (entry.timing.etc.status & 0xffff) != DOLBY_VISION_TIMING_STATUS;
  const HDR_STATUS windowsHdr = CWIN32Util::GetWindowsHDRStatus();
  // Kodi's renderer turns Windows HDR off for a Dolby Vision stream when it
  // may switch HDR, and back on at the end.
  const bool kodiSwitchesHdr = query && windowsHdr == HDR_STATUS::HDR_ON &&
                               CServiceBroker::GetWinSystem()->IsHDRDisplaySettingEnabled();
  if (!kodiSwitchesHdr &&
      ((entryMode != NV_HDR_MODE_OFF && !entry.retainedReplay) || windowsHdr != HDR_STATUS::HDR_OFF))
  {
    if (hdrStillOn)
      *hdrStillOn = true;
    LogRefusal(LOGWARNING,
               StringUtils::Format("requires an SDR desktop with Windows HDR off, or \"Adjust "
                                   "display HDR mode\" to turn it off (NVAPI mode {}, Windows HDR "
                                   "{}).",
                                   static_cast<int>(entryMode), static_cast<int>(windowsHdr)));
    NvAPI_Unload();
    return {};
  }
  ClearRefusal();
  return entry;
}
#endif

// Recreating an exclusive fullscreen swapchain leaves exclusive fullscreen,
// and DXGI then restores the desktop mode, so its format is changed in place.
bool ResizeExclusiveSwapChain(DX::DeviceResources& resources, DXGI_FORMAT format)
{
  IDXGISwapChain1* swapChain = resources.GetSwapChain();
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (!swapChain || FAILED(swapChain->GetDesc1(&desc)))
    return false;
  resources.ReleaseBackBuffer();
  const HRESULT hr = swapChain->ResizeBuffers(desc.BufferCount, desc.Width, desc.Height, format,
                                              DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
  resources.CreateBackBuffer();
  if (FAILED(hr))
    CLog::Log(LOGERROR, "Dolby Vision output: resizing the exclusive swapchain failed ({:#x}).",
              static_cast<unsigned long>(hr));
  return SUCCEEDED(hr);
}

void PresentBlack(DX::DeviceResources& resources)
{
  CD3DTexture& backBuffer = resources.GetBackBuffer();
  if (!backBuffer.Get() || !resources.GetSwapChain())
    return;
  constexpr float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  resources.GetImmediateContext()->ClearRenderTargetView(backBuffer.GetRenderTarget(), black);
  resources.GetSwapChain()->Present(0, 0);
}

// Only a window on Kodi's screen can be composed into the carrier, so the focus
// moving to another screen keeps the output. Exclusive fullscreen ends whenever
// Kodi loses the foreground.
bool IsCarrierCovered(HWND kodi, DX::DeviceResources& resources)
{
  const HWND foreground = GetForegroundWindow();
  if (foreground == kodi)
    return false;
  BOOL exclusive = FALSE;
  if (resources.GetSwapChain())
    resources.GetSwapChain()->GetFullscreenState(&exclusive, nullptr);
  MONITORINFO screen{sizeof(screen)};
  RECT window{};
  if (exclusive || !foreground || IsIconic(kodi) ||
      !GetMonitorInfoW(MonitorFromWindow(kodi, MONITOR_DEFAULTTONEAREST), &screen) ||
      !GetWindowRect(foreground, &window))
    return true;
  // The desktop spans every screen but stays behind Kodi.
  wchar_t windowClass[16]{};
  GetClassNameW(foreground, windowClass, 16);
  if (std::wcscmp(windowClass, L"Progman") == 0 || std::wcscmp(windowClass, L"WorkerW") == 0)
    return false;
  RECT overlap{};
  return IntersectRect(&overlap, &window, &screen.rcMonitor) != FALSE;
}
} // namespace

DX::CDolbyVisionOutput::CDolbyVisionOutput() : m_impl(std::make_unique<Impl>())
{
}

DX::CDolbyVisionOutput::~CDolbyVisionOutput()
{
  Restore();
}

bool DX::CDolbyVisionOutput::IsAllowedBySettings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_VIDEOPLAYER_DOLBYVISIONOUTPUT);
}

DX::CDolbyVisionOutput::OutputMode DX::CDolbyVisionOutput::SelectedMode(int width,
                                                                        int height,
                                                                        double fps)
{
  const RESOLUTION_INFO target = CDisplaySettings::GetInstance().GetResolutionInfo(
      CResolutionUtils::ChooseBestResolution(static_cast<float>(fps), width, height, false));
  return {static_cast<unsigned>(target.iScreenWidth), static_cast<unsigned>(target.iScreenHeight),
          target.fRefreshRate};
}

bool DX::CDolbyVisionOutput::IsSupportedDisplay(const std::wstring& gdiName)
{
#ifdef HAVE_NVAPI
  auto check = [&gdiName](bool log)
  {
    if (!GetActiveDisplay(gdiName).hdmi)
    {
      if (log)
        CLog::Log(LOGWARNING, "Dolby Vision output: {} is not an active HDMI output.",
                  KODI::PLATFORM::WINDOWS::FromW(gdiName));
      return false;
    }
    if (!OpenDisplay(gdiName, log))
      return false;
    NvAPI_Unload();
    return true;
  };

  // Capability queries are frequent (settings, info labels), so the answer is
  // kept for a while and its reason is logged only when it changes.
  static std::mutex cacheLock;
  static std::wstring cachedName;
  static int cachedResult = -1;
  static std::chrono::steady_clock::time_point checkedAt;
  std::unique_lock lock(cacheLock);
  const auto now = std::chrono::steady_clock::now();
  if (gdiName == cachedName && cachedResult >= 0 && now - checkedAt < std::chrono::seconds(10))
    return cachedResult != 0;

  const bool supported = check(false);
  if (gdiName != cachedName || static_cast<int>(supported) != cachedResult)
    check(true);
  cachedName = gdiName;
  cachedResult = supported;
  checkedAt = now;
  return supported;
#else
  return false;
#endif
}

bool DX::CDolbyVisionOutput::CanEnableOn(const std::wstring& gdiName,
                                         int width,
                                         int height,
                                         double fps)
{
#ifdef HAVE_NVAPI
  if (!CheckEntry(gdiName, width, height, fps, true))
    return false;
  NvAPI_Unload();
  return true;
#else
  return false;
#endif
}

bool DX::CDolbyVisionOutput::Enable(const std::wstring& gdiName,
                                    int width,
                                    int height,
                                    double fps,
                                    const std::function<bool()>& prepareOutput,
                                    const std::function<void()>& presentBlack)
{
#ifdef HAVE_NVAPI
  // The driver and Windows report a Windows HDR switch made for this stream
  // with a delay.
  std::optional<EntryState> entry;
  for (unsigned attempt = 0; attempt < 30; ++attempt)
  {
    bool hdrStillOn = false;
    entry = CheckEntry(gdiName, width, height, fps, false, &hdrStillOn);
    if (entry || !hdrStillOn)
      break;
    Sleep(100);
  }
  if (!entry)
    return false;
  m_impl->initialized = true;
  m_impl->displayId = entry->displayId;
  m_impl->targetAdapter = entry->target.adapterId;
  m_impl->targetId = entry->target.id;
  m_impl->originalHdr = entry->hdr;
  const HdmiVicFormat& format = *entry->format;
  if (entry->retainedReplay)
    m_impl->originalHdr.hdrMode = NV_HDR_MODE_OFF;

  // Normally done when the stream was opened.
  if (!SwitchColour(gdiName, format.rrx1k / 1000.0, true))
  {
    Restore();
    return false;
  }

  m_impl->hdmiVicTiming = true;
  if (!ApplyHdmiVicTiming(m_impl->displayId, format))
  {
    Restore();
    return false;
  }

  NV_HDR_COLOR_DATA dolbyVision = m_impl->originalHdr;
  dolbyVision.hdrMode = NV_HDR_MODE_DOLBY_VISION;
  dolbyVision.hdrColorFormat = NV_COLOR_FORMAT_RGB;
  dolbyVision.hdrDynamicRange = NV_DYNAMIC_RANGE_VESA;
  dolbyVision.hdrBpc = NV_BPC_8;

  // Windows lists the HDMI_VIC timing at the driver's nominal rate; the
  // timing checks below still require the exact pixel clock.
  unsigned numerator = format.numerator;
  unsigned denominator = format.denominator;
  if (std::abs(static_cast<double>(numerator) / denominator - format.rrx1k / 1000.0) >= 0.01)
  {
    numerator = format.rrx1k;
    denominator = 1000;
  }
  // Wait for Kodi's refresh-rate switch to reach the display.
  bool ready = false;
  double refresh = 0.0;
  if (prepareOutput())
  {
    for (unsigned attempt = 0; attempt < 20 && !ready; ++attempt)
    {
      const ActiveDisplay display = GetActiveDisplay(entry->target);
      refresh = display.refresh;
      ready =
          display.format && std::abs(refresh - static_cast<double>(numerator) / denominator) < 0.01;
      if (!ready)
        Sleep(100);
    }
  }
  if (!ready)
  {
    CLog::Log(LOGERROR, "Dolby Vision output: output preparation failed (refresh {:.3f}Hz).",
              refresh);
    Restore();
    return false;
  }

  // With G-SYNC on, the timing switch puts the display in VRR mode for a moment,
  // and it ignores a Dolby Vision signal that starts before it has left. The
  // driver leaves that mode only once frames are presented.
  if (!WaitForVrrExit(m_impl->displayId, presentBlack))
  {
    Restore();
    return false;
  }

  const NvAPI_Status setStatus = SetHdrStatus(m_impl->displayId, dolbyVision);
  const std::optional<NV_HDR_COLOR_DATA> observed = GetHdr(m_impl->displayId);
  m_impl->active = true;
  if (setStatus != NVAPI_OK || !observed || observed->hdrMode != NV_HDR_MODE_DOLBY_VISION ||
      observed->hdrColorFormat != NV_COLOR_FORMAT_RGB ||
      observed->hdrDynamicRange != NV_DYNAMIC_RANGE_VESA || observed->hdrBpc != NV_BPC_8)
  {
    CLog::Log(
        LOGERROR,
        "Dolby Vision output: NVAPI rejected or did not verify mode 7 (set {}, get {}, mode {}).",
        static_cast<int>(setStatus), observed ? "ok" : "failed",
        observed ? static_cast<int>(observed->hdrMode) : -1);
    Restore();
    return false;
  }
  if (!HasHdmiVicTiming(m_impl->displayId, format))
  {
    Restore();
    return false;
  }
  m_impl->mode = StringUtils::Format("{}x{} {:.3f} Hz", format.width, format.height,
                                     static_cast<double>(numerator) / denominator);
  CLog::Log(LOGINFO, "Dolby Vision output: entered at {}.", m_impl->mode);
  const std::optional<NV_COLOR_DATA> active = GetColour(m_impl->displayId);
  if (active && (active->data.bpc != NV_BPC_8 || active->data.colorFormat != NV_COLOR_FORMAT_RGB))
    CLog::Log(LOGWARNING,
              "Dolby Vision output: the output colour is not 8 bpc RGB (format {}, bpc {}).",
              static_cast<int>(active->data.colorFormat), static_cast<int>(active->data.bpc));
  return true;
#else
  CLog::Log(LOGWARNING, "Dolby Vision output: this build has no NVAPI support.");
  return false;
#endif
}

void DX::CDolbyVisionOutput::Restore()
{
#ifdef HAVE_NVAPI
  if (!m_impl->initialized)
    return;

  if (m_impl->active)
  {
    const NvAPI_Status off = SetHdrStatus(m_impl->displayId, m_impl->originalHdr);
    if (off != NVAPI_OK)
      CLog::Log(LOGERROR, "Dolby Vision output: restoring the HDR mode failed ({}).",
                static_cast<int>(off));
    const auto start = std::chrono::steady_clock::now();
    if (EndDriverDolbyVision(m_impl->displayId))
      CLog::Log(LOGINFO, "Dolby Vision output: the driver ended its Dolby Vision state ({} ms).",
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
    m_impl->active = false;
  }
  // Reverting the HDMI_VIC timing stops the Dolby Vision InfoFrame.
  if (m_impl->hdmiVicTiming)
  {
    RevertHdmiVicTiming(m_impl->displayId);
    // Reverting puts back the Windows registry mode, which can differ from the mode Kodi set.
    const double refresh =
        GetActiveDisplay(DisplayTarget{m_impl->targetAdapter, m_impl->targetId}).refresh;
    if (refresh > 0.0 && DX::Windowing())
    {
      CLog::Log(LOGDEBUG, "Dolby Vision output: {:.3f} Hz after reverting the HDMI_VIC timing.",
                refresh);
      DX::Windowing()->SetCurrentRefreshRate(static_cast<float>(refresh));
    }
  }
  m_impl->hdmiVicTiming = false;
  NvAPI_Unload();
  m_impl->initialized = false;
#endif
}

bool DX::CDolbyVisionOutput::SwitchColour(const std::wstring& gdiName,
                                          double refreshRate,
                                          bool refreshSwitched)
{
#ifdef HAVE_NVAPI
  // The output colour stays in force in Dolby Vision mode, and above 8 bpc the
  // display misreads the 8-bit tunnel. The depth can be set in the NVIDIA Control
  // Panel or picked by the driver. A display or receiver can lose its signal when
  // the change comes close to another mode change.
  constexpr DWORD SETTLE_MS = 4000;
  std::unique_lock lock(m_impl->colourLock);
  if (m_impl->originalColour)
    return true;
  const std::optional<NvU32> displayId = OpenDisplay(gdiName);
  if (!displayId)
    return false;
  const std::optional<NV_COLOR_DATA> colour = GetColour(*displayId);
  if (!colour || (colour->data.bpc == NV_BPC_8 && colour->data.colorFormat == NV_COLOR_FORMAT_RGB))
  {
    NvAPI_Unload();
    return true;
  }
  NV_COLOR_DATA tunnel = *colour;
  tunnel.data.colorSelectionPolicy = NV_COLOR_SELECTION_POLICY_USER;
  tunnel.data.colorFormat = NV_COLOR_FORMAT_RGB;
  tunnel.data.colorimetry = NV_COLOR_COLORIMETRY_RGB;
  tunnel.data.dynamicRange = NV_DYNAMIC_RANGE_VESA;
  tunnel.data.bpc = NV_BPC_8;
  if (refreshSwitched)
    Sleep(SETTLE_MS);
  SaveColour(*colour);
  const NvAPI_Status status = SetColourInCurrentMode(gdiName, *displayId, tunnel);
  NvAPI_Unload();
  if (status != NVAPI_OK)
  {
    CLog::Log(LOGERROR, "Dolby Vision output: setting 8 bpc RGB output failed ({}).",
              static_cast<int>(status));
    XFILE::CFile::Delete(SAVED_COLOUR_FILE);
    return false;
  }
  m_impl->originalColour = *colour;
  m_impl->colourDisplayId = *displayId;
  CLog::Log(LOGINFO,
            "Dolby Vision output: switched the output colour (format {}, bpc {}, policy {}) to "
            "8 bpc RGB.",
            static_cast<int>(colour->data.colorFormat), static_cast<int>(colour->data.bpc),
            static_cast<int>(colour->data.colorSelectionPolicy));
  lock.unlock();
  // For a while after an output above 8 bpc, Dolby Vision shows a pink picture,
  // although the driver reports the same state as without one. Turning the display
  // off clears that. 24 Hz is not affected.
  if (colour->data.bpc != NV_BPC_8 && refreshRate > 24.5)
  {
    CLog::Log(LOGINFO, "Dolby Vision output: turning the display off and on for {:.3f} Hz.",
              refreshRate);
    PowerCycleDisplay();
  }
  else
  {
    Sleep(SETTLE_MS);
  }
#endif
  return true;
}

void DX::CDolbyVisionOutput::RestoreSwitchedColour()
{
#ifdef HAVE_NVAPI
  std::unique_lock lock(m_impl->colourLock);
  if (!m_impl->originalColour || NvAPI_Initialize() != NVAPI_OK)
    return;
  RestoreColour(m_impl->colourDisplayId, *m_impl->originalColour);
  m_impl->originalColour.reset();
  NvAPI_Unload();
#endif
}

void DX::CDolbyVisionOutput::PrepareColour(double refreshRate)
{
  const std::wstring display = DisplayName();
  if (!display.empty() && IsAllowedBySettings() && IsSupportedDisplay(display))
    SwitchColour(display, refreshRate, false);
}

std::optional<int> DX::CDolbyVisionOutput::RunExitHelper()
{
#ifdef HAVE_NVAPI
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv)
    return {};
  const bool helper = argc >= 3 && wcscmp(argv[1], EXIT_HELPER_ARGUMENT) == 0;
  const NvU32 displayId = helper ? static_cast<NvU32>(wcstoul(argv[2], nullptr, 10)) : 0;
  const bool partner = helper && argc >= 4 && wcscmp(argv[3], EXIT_HELPER_PARTNER) == 0;
  LocalFree(argv);
  if (!helper)
    return {};

  if (NvAPI_Initialize() != NVAPI_OK)
    return 1;
  NV_HDR_COLOR_DATA hdr{};
  hdr.hdrMode = NV_HDR_MODE_SDR;
  bool ok = SetHdrStatus(displayId, hdr) == NVAPI_OK;
  if (ok && !partner)
    ok = RunExitHelperProcess(displayId, true);
  NvAPI_Unload();
  return ok ? 0 : 1;
#else
  return {};
#endif
}

bool DX::CDolbyVisionOutput::IsActive() const
{
  return m_impl->active;
}

std::string DX::CDolbyVisionOutput::ActiveMode() const
{
  return m_impl->active ? m_impl->mode : std::string{};
}

bool DX::CDolbyVisionOutput::SwitchedColour() const
{
#ifdef HAVE_NVAPI
  std::unique_lock lock(m_impl->colourLock);
  return m_impl->active && m_impl->originalColour.has_value();
#else
  return false;
#endif
}

std::string DX::CDolbyVisionOutput::LastRefusal()
{
#ifdef HAVE_NVAPI
  std::unique_lock guard(refusalLock);
  // Without the log message's full stop.
  return lastRefusal.ends_with('.') ? lastRefusal.substr(0, lastRefusal.size() - 1) : lastRefusal;
#else
  return "this build has no NVAPI support";
#endif
}

void DX::CDolbyVisionOutput::RemoveLeftoverOutput(const std::wstring& gdiName)
{
#ifdef HAVE_NVAPI
  // A Kodi that ended during Dolby Vision playback leaves the driver's Dolby
  // Vision state and the tagged trial timing.
  const std::optional<NvU32> display = OpenDisplay(gdiName, false);
  if (!display)
    return;
  const NvU32 displayId = *display;
  const std::optional<NV_HDR_COLOR_DATA> hdr = GetHdr(displayId);
  if (hdr && hdr->hdrMode == NV_HDR_MODE_DOLBY_VISION)
  {
    CLog::Log(LOGWARNING, "Dolby Vision output: ending a Dolby Vision state left by a previous "
                          "session.");
    EndDriverDolbyVision(displayId);
  }
  const std::optional<NV_TIMING> timing = GetTiming(displayId, NV_TIMING_OVERRIDE_CURRENT);
  if (timing && (timing->etc.status & 0xffff) == DOLBY_VISION_TIMING_STATUS)
  {
    CLog::Log(LOGWARNING, "Dolby Vision output: removing a Dolby Vision timing left by a previous "
                          "session.");
    RevertHdmiVicTiming(displayId);
  }
  if (const std::optional<NV_COLOR_DATA> colour = LoadSavedColour())
  {
    CLog::Log(LOGWARNING, "Dolby Vision output: restoring the output colour a previous session "
                          "changed.");
    RestoreColour(displayId, *colour);
  }
  NvAPI_Unload();
#endif
}

std::wstring DX::CDolbyVisionOutput::DisplayName() const
{
  MONITORINFOEXW monitor{};
  monitor.cbSize = sizeof(monitor);
  if (!GetMonitorInfoW(MonitorFromWindow(m_impl->window, MONITOR_DEFAULTTONEAREST), &monitor))
    return {};
  return monitor.szDevice;
}

void DX::CDolbyVisionOutput::SetWindow(HWND window)
{
  m_impl->window = window;
#ifdef HAVE_NVAPI
  SetFixedRefreshProfile(IsAllowedBySettings());
#endif
  const std::wstring display = DisplayName();
  if (!display.empty())
    RemoveLeftoverOutput(display);
}

bool DX::CDolbyVisionOutput::CanEnable(int width, int height, double fps) const
{
  return IsActive() || CanEnableOn(DisplayName(), width, height, fps);
}

void DX::CDolbyVisionOutput::SetCandidate(bool candidate, double fps, int width, int height)
{
  Impl& d = *m_impl;
  if (candidate && !d.candidate)
  {
    d.enableAttempted = false;
    d.fps = fps;
    d.width = width;
    d.height = height;
    d.suspended = false;
    d.pausedForFocus = false;
    d.loggedGui = false;
  }
  d.candidate = candidate;
  // Renderer replacement can set a new candidate before the next present.
  if (!candidate)
    d.compositeGui = {};
}

bool DX::CDolbyVisionOutput::IsCandidate() const
{
  return m_impl->candidate;
}

void DX::CDolbyVisionOutput::SetFrame(
    ID3D11Texture2D* frame, std::function<bool(ID3D11Texture2D*, ID3D11Texture2D*)> compositeGUI)
{
  if (!m_impl->candidate || !frame)
    return;
  m_impl->packedFrame = frame;
  m_impl->compositeGui = std::move(compositeGUI);
}

bool DX::CDolbyVisionOutput::UsesCarrierSwapChain() const
{
  return m_impl->carrierSwapChain;
}

bool DX::CDolbyVisionOutput::PrepareCarrierSwapChain(DeviceResources& resources,
                                                     unsigned width,
                                                     unsigned height)
{
  BOOL exclusive = FALSE;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (resources.GetSwapChain())
  {
    resources.GetSwapChain()->GetFullscreenState(&exclusive, nullptr);
    resources.GetSwapChain()->GetDesc1(&desc);
  }

  m_impl->carrierSwapChain = true;
  if (exclusive)
  {
    m_impl->exclusiveFormat = desc.Format;
    if (!ResizeExclusiveSwapChain(resources, DXGI_FORMAT_B8G8R8A8_UNORM))
      return false;
  }
  else
  {
    resources.RecreateSwapChain();
  }
  CD3DTexture& backBuffer = resources.GetBackBuffer();
  if (!resources.GetSwapChain() || !backBuffer.Get())
    return false;

  // Kodi's refresh-rate switching and the NVAPI timing set the display mode; the
  // 8-bit swapchain only needs to cover it so Windows flips it unchanged.
  BOOL fullscreen = FALSE;
  resources.GetSwapChain()->GetFullscreenState(&fullscreen, nullptr);
  if (fullscreen != exclusive || backBuffer.GetFormat() != DXGI_FORMAT_B8G8R8A8_UNORM ||
      backBuffer.GetWidth() != width || backBuffer.GetHeight() != height)
  {
    CLog::Log(LOGERROR,
              "Dolby Vision output: {} {}x{} BGRA8 swapchain unavailable (exclusive {}, {}x{} "
              "format {}).",
              exclusive ? "exclusive" : "borderless", width, height, fullscreen != FALSE,
              backBuffer.GetWidth(), backBuffer.GetHeight(),
              static_cast<int>(backBuffer.GetFormat()));
    return false;
  }

  CLog::Log(LOGDEBUG, "Dolby Vision output: {} {}x{} BGRA8 swapchain prepared.",
            exclusive ? "exclusive" : "borderless", width, height);
  return true;
}

void DX::CDolbyVisionOutput::Leave(DeviceResources* resources)
{
  Impl& d = *m_impl;
  d.compositeGui = {};
  d.guiFrame.Reset();
  d.packedFrame.Reset();
  Restore();
  if (d.carrierSwapChain)
  {
    d.carrierSwapChain = false;
    const DXGI_FORMAT exclusiveFormat = std::exchange(d.exclusiveFormat, DXGI_FORMAT_UNKNOWN);
    if (resources)
    {
      // Without the Dolby Vision signal the last carrier frame shows as false
      // colours; blank it while the display resynchronizes.
      PresentBlack(*resources);
      BOOL exclusive = FALSE;
      if (resources->GetSwapChain())
        resources->GetSwapChain()->GetFullscreenState(&exclusive, nullptr);
      if (!exclusive || exclusiveFormat == DXGI_FORMAT_UNKNOWN ||
          !ResizeExclusiveSwapChain(*resources, exclusiveFormat))
        resources->RecreateSwapChain();
    }
  }
}

void DX::CDolbyVisionOutput::Reset()
{
  Leave(nullptr);
  RestoreSwitchedColour();
  m_impl->candidate = false;
}

bool DX::CDolbyVisionOutput::Present(DeviceResources& resources)
{
  Impl& d = *m_impl;
  const bool foreground = GetForegroundWindow() == d.window;
  if (d.suspended && foreground)
  {
    CLog::Log(LOGINFO, "Dolby Vision output: Kodi has the foreground again; re-entering.");
    d.suspended = false;
    d.enableAttempted = false;
  }

  if (d.candidate && d.packedFrame && !IsActive() && !d.enableAttempted && !d.suspended)
  {
    d.enableAttempted = true;
    D3D11_TEXTURE2D_DESC frameDesc{};
    d.packedFrame->GetDesc(&frameDesc);
    if (!Enable(DisplayName(), d.width, d.height, d.fps, [this, &resources, &frameDesc]
                { return PrepareCarrierSwapChain(resources, frameDesc.Width, frameDesc.Height); },
                [&resources] { PresentBlack(resources); }))
    {
      CLog::Log(LOGWARNING,
                "Dolby Vision output: entry failed; falling back to Kodi's HDR renderer.");
      SetCandidate(false);
    }
    if (d.pausedForFocus)
    {
      d.pausedForFocus = false;
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_MEDIA_UNPAUSE);
    }
  }

  if (!d.candidate && (IsActive() || d.carrierSwapChain))
  {
    Leave(&resources);
    return false;
  }
  // Kept until playback ends, so that no other mode change comes close to it.
  if (!d.candidate &&
      !CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->IsPlaying())
    RestoreSwitchedColour();

  if (d.candidate && IsActive() && d.packedFrame)
  {
    if (IsCarrierCovered(d.window, resources))
    {
      Suspend(resources);
      return false;
    }
    PresentFrame(resources);
  }
  return true;
}

// Windows composes other windows into the carrier, which the TV shows as black,
// and without Dolby Vision processing a Profile 5 picture shows false colours. So
// playback pauses and the output is left until Kodi has the foreground again.
void DX::CDolbyVisionOutput::Suspend(DeviceResources& resources)
{
  Impl& d = *m_impl;
  DWORD process = 0;
  wchar_t windowClass[64]{};
  const HWND foreground = GetForegroundWindow();
  GetWindowThreadProcessId(foreground, &process);
  GetClassNameW(foreground, windowClass, 64);
  CLog::Log(LOGINFO,
            "Dolby Vision output: Kodi lost the foreground to process {} ({}); pausing and "
            "leaving the output.",
            process, KODI::PLATFORM::WINDOWS::FromW(windowClass));

  const auto& player = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
  if (player->IsPlaying() && !player->IsPaused())
  {
    d.pausedForFocus = true;
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_MEDIA_PAUSE_IF_PLAYING);
  }

  LeaveForReentry(resources);
  d.suspended = true;
}

void DX::CDolbyVisionOutput::LeaveForReentry(DeviceResources& resources)
{
  Impl& d = *m_impl;
  const Microsoft::WRL::ComPtr<ID3D11Texture2D> frame = d.packedFrame;
  auto compositeGui = d.compositeGui;
  Leave(&resources);
  d.packedFrame = frame;
  d.compositeGui = std::move(compositeGui);
}

bool DX::CDolbyVisionOutput::AllowModeChange(DeviceResources& resources, double fps)
{
  Impl& d = *m_impl;
  if (!d.candidate || fps <= 0.0)
    return true;
  if (!IsActive())
  {
    d.fps = fps;
    return true;
  }
  // Covers the 1000/1001 variants, which uneven timestamps can be taken for.
  if (std::abs(fps / d.fps - 1.0) < 0.002)
  {
    CLog::Log(LOGDEBUG, "Dolby Vision output: keeping {} for {:.3f} fps.", d.mode, fps);
    return false;
  }
  CLog::Log(LOGINFO,
            "Dolby Vision output: the frame rate changed from {:.3f} to {:.3f}; re-entering.", d.fps,
            fps);
  LeaveForReentry(resources);
  d.fps = fps;
  d.enableAttempted = false;
  return true;
}

std::optional<unsigned> DX::CDolbyVisionOutput::DisplayPeakPq() const
{
#ifdef HAVE_NVAPI
  const std::optional<NvU32> displayId = OpenDisplay(DisplayName(), false);
  if (!displayId)
    return {};
  NV_HDR_CAPABILITIES capabilities{};
  capabilities.version = NV_HDR_CAPABILITIES_VER;
  const NvAPI_Status status = NvAPI_Disp_GetHdrCapabilities(*displayId, &capabilities);
  NvAPI_Unload();
  if (status != NVAPI_OK)
    return {};

  // Coded as in the Dolby VSVDB of the Dolby Vision HDMI transmission spec.
  const auto& dv = capabilities.dv_static_metadata;
  const unsigned code = dv.target_max_luminance;
  std::optional<unsigned> pq;
  if (dv.VSVDB_version == 0 && code <= 4095)
    pq = code;
  else if (dv.VSVDB_version == 1 && code <= 127)
    pq = DVTUNNEL::NitsToPq(100.0 + 50.0 * code);
  else if (dv.VSVDB_version == 2 && code <= 31)
    pq = 2055 + 65 * code;
  CLog::Log(LOGINFO, "Dolby Vision output: display peak PQ {} (VSVDB version {}, code {}).",
            pq ? std::to_string(*pq) : "unknown", static_cast<unsigned>(dv.VSVDB_version), code);
  return pq;
#else
  return {};
#endif
}

bool DX::CDolbyVisionOutput::IsGuiVisible()
{
  return CServiceBroker::GetGUI()->GetWindowManager().HasVisibleControls() ||
         CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->HasVisibleOverlay();
}

bool DX::CDolbyVisionOutput::IsWholeCanvasActive()
{
  return IsGuiVisible() ||
         CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->GetSubtitleVisible();
}

void DX::CDolbyVisionOutput::PresentFrame(DeviceResources& resources)
{
  Impl& d = *m_impl;
  CD3DTexture& backBuffer = resources.GetBackBuffer();
  D3D11_TEXTURE2D_DESC frameDesc{};
  d.packedFrame->GetDesc(&frameDesc);
  if (!backBuffer.Get() || frameDesc.Width != backBuffer.GetWidth() ||
      frameDesc.Height != backBuffer.GetHeight())
  {
    CLog::Log(LOGERROR,
              "Dolby Vision output: packed frame does not match the 8-bit swapchain dimensions.");
    d.candidate = false;
    return;
  }

  ID3D11DeviceContext* context = resources.GetImmediateContext();
  resources.GetD3DContext()->OMSetRenderTargets(0, nullptr, nullptr);
  context->OMSetRenderTargets(0, nullptr, nullptr);
  // Fullscreen video usually draws no GUI or subtitles; compositing an empty layer
  // would cost a full-frame copy and pass on every present.
  bool guiReady = false;
  if (d.compositeGui && IsGuiVisible())
  {
    if (!d.guiFrame)
    {
      D3D11_TEXTURE2D_DESC desc = frameDesc;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = desc.MiscFlags = 0;
      resources.GetD3DDevice()->CreateTexture2D(&desc, nullptr, &d.guiFrame);
    }
    if (d.guiFrame)
    {
      context->CopyResource(d.guiFrame.Get(), backBuffer.Get());
      guiReady = true;
    }
  }
  context->CopyResource(backBuffer.Get(), d.packedFrame.Get());
  if (guiReady)
  {
    const bool composited = d.compositeGui(d.guiFrame.Get(), backBuffer.Get());
    if (!d.loggedGui)
    {
      CLog::Log(composited ? LOGDEBUG : LOGWARNING,
                "Dolby Vision output: source-domain GUI composition {}.",
                composited ? "active" : "failed");
      d.loggedGui = true;
    }
  }
}
