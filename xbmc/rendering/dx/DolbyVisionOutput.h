/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <d3d11.h>

namespace DX
{
class DeviceResources;

/*!
 * \brief TV-led Dolby Vision output on NVIDIA HDMI displays.
 *
 * The renderer offers carrier frames packed by CDoviTunnel; DeviceResources
 * presents them through this class on the render thread. Entering applies an
 * HDMI_VIC 0 trial timing and the driver's Dolby Vision mode; leaving reverts
 * both.
 */
class CDolbyVisionOutput
{
public:
  struct Impl;

  CDolbyVisionOutput();
  ~CDolbyVisionOutput();

  CDolbyVisionOutput(const CDolbyVisionOutput&) = delete;
  CDolbyVisionOutput& operator=(const CDolbyVisionOutput&) = delete;

  /*!
   * \brief Sets the window Kodi presents to.
   *
   * Also ends the Dolby Vision state and reverts the timing and output colour
   * that a previous Kodi session left on the window's display.
   */
  void SetWindow(HWND window);

  /*!
   * \brief Checks the read-only conditions for entering Dolby Vision output.
   *
   * Requires the setting, refresh-rate switching, a supported display mode and
   * display, and an SDR desktop. Called before playback renders, so a refusal
   * still lets the stream start as plain HDR. Dolby Vision is signalled at the
   * mode Kodi's refresh-rate switching selects for the stream, even before the
   * switch reaches the display.
   *
   * \param width picture width of the stream
   * \param height picture height of the stream
   * \param fps frame rate of the stream
   * \return true if Dolby Vision output can be entered
   */
  bool CanEnable(int width, int height, double fps) const;

  /*!
   * \brief Switches the output colour to 8 bpc RGB if it is different.
   *
   * Called when a Dolby Vision stream is opened, before the refresh rate changes.
   * Waits for the display to settle after a switch. The colour is restored when
   * playback ends.
   *
   * \param refreshRate the refresh rate the stream will play at
   */
  void PrepareColour(double refreshRate);

  /*!
   * \brief Offers Dolby Vision output for a stream, or withdraws the offer.
   *
   * Output is entered on the next present after the first frame is set.
   */
  void SetCandidate(bool candidate, double fps = 0.0, int width = 0, int height = 0);
  bool IsCandidate() const;
  bool IsActive() const;

  /*!
   * \brief The resolution and refresh rate of the active output, for example
   * "3840x2160 23.976 Hz", or empty while inactive.
   */
  std::string ActiveMode() const;

  /*!
   * \brief True while the output colour is switched to 8 bpc RGB for the output.
   */
  bool SwitchedColour() const;

  /*!
   * \brief Why the last entry check refused the output, or empty.
   */
  static std::string LastRefusal();

  /*!
   * \brief Sets the carrier frame to present next.
   *
   * \param frame the packed carrier frame
   * \param compositeGUI blends Kodi's GUI (first texture) into the presented
   *        frame (second texture); false when the GUI cannot be blended
   */
  void SetFrame(ID3D11Texture2D* frame,
                std::function<bool(ID3D11Texture2D*, ID3D11Texture2D*)> compositeGUI);

  /*!
   * \brief True when GUI controls or a video overlay will be blended over the
   * next frame.
   */
  static bool IsGuiVisible();

  /*!
   * \brief True when the whole canvas is the active area: GUI controls or an
   * overlay are visible, or subtitles are on. Uses the subtitle setting rather
   * than the current line because the display re-maps on every change.
   */
  static bool IsWholeCanvasActive();

  /*!
   * \brief The display's peak luminance from its Dolby Vision capabilities, as
   * a 12-bit PQ code value.
   */
  std::optional<unsigned> DisplayPeakPq() const;

  /*!
   * \brief True while the output needs the 8-bit carrier swapchain instead of
   * Kodi's own.
   */
  bool UsesCarrierSwapChain() const;

  /*!
   * \brief Enters, maintains or leaves Dolby Vision output before a present.
   *
   * When a window on Kodi's screen takes the foreground, playback is paused
   * and the output left; both resume when Kodi has the foreground again.
   *
   * \return false when the caller must not present Kodi's back buffer
   */
  bool Present(DeviceResources& resources);

  /*!
   * \brief Called on the render thread before the display mode changes to suit
   * a new frame rate.
   *
   * A mode change ends the Dolby Vision signal, so the mode is kept for a small
   * correction of the rate. For another rate the output is left, and entered
   * again in the new mode by the next present.
   *
   * \return false to keep the display mode
   */
  bool AllowModeChange(DeviceResources& resources, double fps);

  /*!
   * \brief Leaves Dolby Vision output without recreating the swapchain, for
   * device loss and release.
   */
  void Reset();

  /*!
   * \brief Checks whether a display accepts standard (TV-led) Dolby Vision.
   *
   * \param gdiName the display's GDI device name
   * \return true for an NVIDIA HDMI display whose Dolby VSVDB allows TV-led
   *         Dolby Vision
   */
  static bool IsSupportedDisplay(const std::wstring& gdiName);

  /*!
   * \brief True when the "Send Dolby Vision to the display" setting is enabled.
   */
  static bool IsAllowedBySettings();

  struct OutputMode
  {
    unsigned width{0};
    unsigned height{0};
    double refresh{0.0};
  };

  /*!
   * \brief Returns the display mode Kodi's refresh-rate switching selects for a
   * stream.
   *
   * Dolby Vision is sent at this mode, and the picture is scaled to fit it.
   */
  static OutputMode SelectedMode(int width, int height, double fps);

  /*!
   * \brief Runs the helper process that leaving the output starts, when this
   * process was started as one.
   *
   * \return the process exit code for a helper process, nothing otherwise
   */
  static std::optional<int> RunExitHelper();

private:
  static bool CanEnableOn(const std::wstring& gdiName, int width, int height, double fps);
  // gdiName is Kodi's display (\\.\DISPLAYn). prepareOutput readies the
  // presentation for the selected mode.
  bool Enable(const std::wstring& gdiName,
              int width,
              int height,
              double fps,
              const std::function<bool()>& prepareOutput,
              const std::function<void()>& presentBlack);
  void Restore();
  // refreshSwitched: the refresh rate changed just before. False on failure.
  bool SwitchColour(const std::wstring& gdiName, double refreshRate, bool refreshSwitched);
  void RestoreSwitchedColour();
  static void RemoveLeftoverOutput(const std::wstring& gdiName);
  std::wstring DisplayName() const;
  bool PrepareCarrierSwapChain(DeviceResources& resources, unsigned width, unsigned height);
  // Leaves the output; with resources, the swapchain returns to Kodi's format.
  void Leave(DeviceResources* resources);
  // Leaves the output but keeps the packed frame: entering again needs one, and
  // a paused renderer may not render again.
  void LeaveForReentry(DeviceResources& resources);
  void PresentFrame(DeviceResources& resources);
  // Leaves the output while Kodi is not in the foreground.
  void Suspend(DeviceResources& resources);

  std::unique_ptr<Impl> m_impl;
};
} // namespace DX
