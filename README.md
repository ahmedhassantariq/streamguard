# StreamGuard

Delayed-stream moderation for OBS Studio. StreamGuard holds your stream in a
5–120 second buffer and gives you a dock where you can see what is about to go
out, select a range, and cut it before viewers ever see it. Audio and video are
removed together, so they stay in sync, and the stream doesn't stall.

**Status: MVP (v0.1).** The goal for this milestone: a 30-second delayed stream
where you can remove a 5-second audio/video segment before broadcast, without
interrupting the stream or knocking audio and video out of sync.

## What works in v0.1

- A custom OBS output (`streamguard_output`) that takes encoded H.264/AAC from
  OBS, delays it, and sends it as FLV over RTMP/RTMPS through FFmpeg. It uses
  the server and key from *Settings → Stream*.
- A delay you can set from 5 to 120 s. The buffer is held in RAM.
- The **StreamGuard** dock, with:
  - a live timeline of the buffer showing keyframes, the on-air head, the live
    edge, the locked zone, and your cuts
  - drag-to-select, which snaps to keyframes (hold Shift to place freely)
  - **Cut selection** (Del), **Undo** (Ctrl+Z), **Redo** (Ctrl+Y), and
    removing a cut from the list
  - a **PANIC** button that cuts the last N seconds (10 s by default)
- Hotkeys for the emergency cut, undo and redo. Set them in *Settings → Hotkeys*.
- Safety guarantees:
  - An edit is refused, or trimmed, if any part of it is already on air or
    within 250 ms of going out.
  - Undo is refused once a cut has started going out.
  - A cut can't reduce the effective delay below 2 s.

### How a cut works (and its one trade-off)

Cuts land on keyframe boundaries (StreamGuard's encoder uses a 1 s keyframe
interval), so nothing has to be re-encoded. When the on-air head reaches a cut,
the cut packets are dropped. Every later packet, audio and video alike, has its
timestamps moved back by exactly the cut length, so viewers get one continuous
stream with no freeze and no A/V offset.

The trade-off: each cut uses up its own length of delay. After a 5 s cut in a
30 s delay, the effective delay is 25 s. The dock shows the effective delay.
Refilling the delay (inserting a holding screen) is on the roadmap.

## Building

Prerequisites (Windows): Visual Studio 2022, CMake 3.28 or later, an OBS Studio
30+ source build (it provides the `libobs` and `obs-frontend-api` CMake
packages), Qt 6, and the obs-deps FFmpeg. Easiest is to build OBS from source
first and point StreamGuard at that build and its deps.

```powershell
$env:OBS_BUILD_DIR = "C:\src\obs-studio\build_x64"
$env:OBS_DEPS_DIR  = "C:\src\obs-studio\.deps\obs-deps-2024-XX-XX-x64"
$env:QT_DIR        = "C:\src\obs-studio\.deps\obs-deps-qt6-2024-XX-XX-x64"
cmake --preset windows-x64
cmake --build --preset windows-x64
cmake --install build_x64 --config RelWithDebInfo --prefix "C:\Program Files\obs-studio"
```

### Core tests only (no OBS, Qt or FFmpeg needed)

```powershell
cmake --preset core-tests
cmake --build --preset core-tests
ctest --preset core-tests
```

These tests run the real engine against a simulated 30 fps + 48 kHz encoder
with a manual clock. They check the MVP properties: the cut content is never
emitted, timestamps are continuous and monotonic, A/V shift is identical,
emission is wall-clock continuous, and edits are refused once content is
committed. They also cover B-frame streams and a 10-minute soak test.

## Using it

1. Set up your service in *Settings → Stream* as usual. Don't press OBS's own
   *Start Streaming*. StreamGuard sends to the same destination.
2. Open *Docks → StreamGuard*, choose a delay, and click **Go Live (delayed)**.
3. The live edge (green) is the right side of the timeline. Drag over anything
   you don't want broadcast, then press **Cut selection** (or Del). The red ON
   AIR line moves from left to right. Anything to its left is locked.
4. **PANIC** (or its hotkey) removes the last 10 seconds right away.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design and
[docs/ROADMAP.md](docs/ROADMAP.md) for the planned features.
