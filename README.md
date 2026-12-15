# Source Record Pro (macOS Apple Silicon / OBS Studio 33.0.3)

A lean, 100% locally audited and compiled OBS Studio plugin that records individual OBS sources (Facecam, Display Capture, Scenes, etc.) into separate, frame-synchronized files—with lower laptop load and more workflow power than upstream Source Record.

## Why It's Lighter & More Powerful on M-Series Macs

- **Zero Idle Load (Lazy Render Pipeline):** Allocates its private `obs_view_t` only while actively recording and tears it down immediately when stopped (`0%` idle GPU/CPU drain).
- **Apple Media Engine Hardware Encoding:** Defaults to `com.apple.videotoolbox.videoencoder.ave.avc` (Apple VT H.264 Hardware) + `CoreAudio_aac`, with 1-click switching to Apple VT HEVC or ProRes.
- **Per-Source FPS Divisor & GPU Rescale:** Record your Screen at 60fps while capping Facecam at 30fps (`Half OBS FPS`) or rescaling in GPU hardware—cutting disk I/O and Media Engine load in half.
- **Synced Session Folders + Auto Source Prefix:** Every recording take automatically groups paired files (`2026-12-05_14-10-00/Facecam_*.mp4` and `Display_Capture_*.mp4`) ready for DaVinci Resolve or SilenceCut.
- **Crash-Safe Hybrid MP4 Default:** Uses OBS 33.0.3's native `mp4_output` (survives crashes like MKV, edits natively in DaVinci Resolve with zero remuxing).
- **Safe Async Teardown:** Stops outputs on a detached worker thread with 5s graceful / 10s force-stop guards so OBS never hangs on "Stopping Recording".
- **100% Local & Audited:** Single clean C11 source file (`src/source-record-pro.c`), zero network calls, zero telemetry, zero external binaries.

## Build & Install

```bash
chmod +x build.sh install.sh
./build.sh
./install.sh
```

Then **restart OBS Studio 33.0.3**.

## Quick Setup in OBS Studio

1. Right-click your **Facecam** source -> **Filters** -> **Effect Filters (`+`)** -> **Source Record Pro**.
   - **Record Mode:** `Recording`
   - **FPS Divisor:** `Half OBS FPS (2x)` (optional, saves battery & disk space)
   - **Audio Mode:** `OBS Audio Track` (Track 1)
2. Right-click your **Display Capture / Screen** source -> **Filters** -> **Effect Filters (`+`)** -> **Source Record Pro**.
   - **Record Mode:** `Recording`
   - **FPS Divisor:** `Full OBS FPS (1x)`
   - **Audio Mode:** `No Audio` (or Track 1 if you want mic audio on both files)
3. Press OBS's normal **Start Recording** button—both sources record simultaneously into the same timestamped session folder!
