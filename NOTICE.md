# Notice and provenance

Tethercam Mono is a modified edition of **Tethercam**:

- Upstream: <https://github.com/kshitizwagle/tethercam> (releases are also published under <https://github.com/duhbinci/tethercam>)
- Upstream commit used as the base: `534c7a21efc07ad66834837ae50f93f056fac778` (v0.1.19-era tree)
- License: GNU General Public License v3.0 (see `LICENSE`)
- iPhone companion binary: `dist/iphone/Tethercam-unsigned.ipa` is an unsigned build of this edition's iOS sources (0.1.24, with Cinematic Video), built with Xcode in GitHub Actions from the fork <https://github.com/Tabbzel/tethercam> (branch `cinematic`).

The original Tethercam is an independent, clean-room project built on public Apple and Microsoft APIs. This edition is not affiliated with Apple, Reincubate (Camo), or the upstream authors.

## Changes in this edition

- New monochrome preview window (`windows/agent/preview.cpp`, `preview.h`): full-bleed video with square corners, overlay branding/status/controls on top of the picture with square corners on every element, idle fade, Russian interface, grey-only palette.
- New square monochrome app icon (`scripts/make_icon.py`, `windows/agent/tethercam.ico`) and greyscale tray badges/menu in Russian (`windows/agent/tray.cpp`).
- Normal (non-advertised) Start menu shortcut and a desktop shortcut (`Tethercam Mono`), plus a Startup-folder shortcut for tray auto-start; the icon and desktop shortcut are created by the installer (`windows/installer/Tethercam.wxs`).
- Installer identity updated to "Tethercam Mono" (`windows/installer/Tethercam.wxs`, `build.ps1`); the virtual camera name stays "Tethercam" for compatibility with the companion app and existing tools.
- Sign-in entry starts the agent in the tray with `--tray-only`; starting the shortcut opens the window, and a second launch brings the running window to the front (`windows/agent/main.cpp`).
- Preview copy raised from 1280x720 to a 1920x1080 fit (`windows/agent/engine.cpp`), and measured bitrate added to the UI snapshot (`agent_state.h`).
- `image::TestPattern` (simulator only) changed from colour bars to a neutral monochrome moving light band.
- `fakephone` advertises a second back lens so the lens selector can be exercised without a phone.
- Cinematic Video (iOS 26+): `SetCinematic` (0x17) / `Cinematic` (0x32) protocol messages, a «КИНО» toggle with an aperture slider in the PC preview (`windows/agent/preview.cpp`), and `AVCaptureDeviceInput.isCinematicVideoCaptureEnabled` / `simulatedAperture` in the iPhone app (`ios/Tethercam/Capture/CameraController.swift`, `Net/Session.swift`). The back virtual camera (Triple/Dual Wide) and the front TrueDepth camera provide the Cinematic formats, as Apple documents; frames arrive with the bokeh baked in. The device sends the aperture range even while Cinematic is off, and the host trusts the device's support flag, so the «КИНО» toggle appears before Cinematic is enabled.
- Background streaming (0.1.24): `UIBackgroundModes` = `audio` + `voip`, `AVCaptureSession.isMultitaskingCameraAccessEnabled`, a Picture in Picture window fed from an `AVSampleBufferDisplayLayer` (`ios/Tethercam/Capture/VideoPreviewRenderer.swift`), and silent audio keep-alive (`ios/Tethercam/Capture/BackgroundKeepAlive.swift`). Leaving the app on iOS 18+ keeps the camera and stream running in PiP; older iOS pauses capture as before.
- README, dist packaging and dev helper scripts for this edition.

All upstream source files remain under GPL-3.0. The full corresponding source for this edition is this workspace; the IPA is accompanied by its upstream source in `ios/`.
