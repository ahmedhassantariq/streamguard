# StreamGuard

Delayed-stream moderation for OBS Studio. StreamGuard holds your stream in a
5–120 second buffer and gives you a dock where you can see what is about to go
out, select a range, and cut, mute, bleep or freeze it before viewers ever see
it. Keyword rules (optionally fed by on-device speech recognition) can flag
content for you; anything flagged is held until you decide, or until a policy
you chose applies. Audio and video stay in sync, and the stream doesn't stall.

![StreamGuard demo: the delay buffer, automatic bleeping in about 100 languages, one-click cuts and automatic delay refill](docs/media/streamguard-demo.gif)

*Want the voiceover? [Watch the video with sound](docs/media/streamguard-demo.mp4).*

**Status: v0.3.** Download it from [Releases](../../releases/latest). See [docs/ROADMAP.md](docs/ROADMAP.md) for what is done and
what is still open.

## Features

- **Delayed output.** A custom OBS output (`streamguard_output`) takes encoded
  H.264, HEVC or AV1 video plus AAC from OBS, delays it, and sends FLV over
  RTMP/RTMPS through FFmpeg (HEVC/AV1 as enhanced FLV). It uses the server and
  key from *Settings → Stream*, plus any number of extra destinations.
- **Edits** on the buffered timeline. All of them can be undone and redone
  until they reach air.
  - **Cut** (Del): removes audio and video; later content moves up.
  - **Mute** (M): replaces the selected audio with silence, exact to the
    audio frame.
  - **Bleep** (B): replaces the selected audio with a 1 kHz tone.
  - **Freeze** (F): holds an already-aired picture over the selected GOPs.
  - **PANIC**: cuts the last N seconds (10 s by default).
  - **Delay refill**: cuts use up delay. StreamGuard wins it back
    automatically with short pauses (a held picture with silence), by
    pausing where the cut was, or when you click **Refill delay**.
- **Flags and approvals.** Rules or the speech recogniser raise flags. A flag
  either acts immediately (cut / mute / bleep) or waits for review. Reviewed
  content is held by the scheduler, never sent as is. The dock shows a
  countdown, and you answer Allow / Cut / Mute / Bleep. If nobody answers in
  time, your policy applies: cut, mute, hold (extend the delay, up to a limit),
  or allow.
- **Keyword rules** in a small INI format: words, prefix wildcards, phrases,
  regular expressions, confidence thresholds, padding, per-category actions.
- **Speech recognition** (optional build): whisper.cpp transcribes the
  buffered audio on your machine. Words are mapped onto the stream timeline
  and matched against the rules.
- **Preview**: hover over the timeline to see the buffered picture there.
- **Memory**: RAM-only by default. Optionally spill to disk beyond a RAM limit,
  and cap the total buffer, with a policy for when it fills up.
- **Reliability**: each destination reconnects on its own and resumes on a
  keyframe. Content that came due during an outage is skipped, never sent
  late. If processing (bleep/freeze) misses its broadcast time, a fail-safe
  applies (drop, hold, or air the original).
- **Hotkeys** (*Settings → Hotkeys*): panic, undo, redo, refill, cut all
  pending flags, allow all pending flags.

### Safety guarantees

- An edit is refused, or trimmed, if any part of it is already on air or
  within 250 ms of going out. Undo follows the same rule.
- Content under an unanswered flag, or under a bleep/freeze that hasn't been
  processed yet, is never sent unprocessed.
- A cut can't reduce the effective delay below 2 s. Holds can't push it past
  120 s, so the buffer stays bounded.

### How a cut works (and its trade-offs)

Cuts land on keyframe boundaries (StreamGuard's encoder uses a 1 s keyframe
interval), so nothing has to be re-encoded. When the on-air head reaches a cut,
the cut packets are dropped. Every later packet, audio and video alike, has its
timestamps moved back by exactly the cut length, so viewers get one continuous
stream with no freeze and no A/V offset.

- Each cut uses up its own length of delay. After a 5 s cut in a 30 s delay,
  the effective delay is 25 s. Use **Refill delay** (or auto refill) to get it
  back.
- Because video cuts follow keyframes and AAC frames have their own 21 ms
  grid, a cut seam can leave a gap shorter than one audio frame. Players
  bridge it with silence. A/V sync is unaffected.

## Building

### Windows (plugin + tests)

You need Visual Studio 2022 or later with the C++ workload, CMake 3.28 or
later, and PowerShell. The script downloads (hash-checked) the OBS 33.0.3
sources and the matching prebuilt obs-deps and Qt 6, then builds the libobs and
obs-frontend-api SDK. Keep the folder path short:

> **Build against the OBS release you run.** StreamGuard uses the FFmpeg and Qt
> DLLs that OBS ships, and their names change between OBS releases. OBS 31
> ships FFmpeg 7 (`avcodec-61.dll`), OBS 33 ships FFmpeg 8 (`avcodec-62.dll`).
> A plugin built for one won't load in the other: OBS logs "LoadLibrary failed
> ... The specified module could not be found". To target another OBS release,
> change the versions and hashes in `scripts/fetch-obs-deps.ps1` to the ones in
> that release's `CMakePresets.json`.

```powershell
.\scripts\fetch-obs-deps.ps1 -Dest C:\sgdeps
cmake -S . -B build_x64 -A x64 "-DCMAKE_PREFIX_PATH=C:/sgdeps/sdk;C:/sgdeps/deps;C:/sgdeps/qt6" -DFFMPEG_ROOT=C:/sgdeps/deps
cmake --build build_x64 --config RelWithDebInfo
cmake --install build_x64 --config RelWithDebInfo --prefix "C:\Program Files\obs-studio"
```

(Or put the deps in `.deps` and use `cmake --preset windows-x64-deps`.)

Speech recognition is an option, because it downloads whisper.cpp at
configure time: add `-DSTREAMGUARD_WITH_WHISPER=ON`. At runtime, pick a ggml
model (for example `ggml-base.en.bin` from the whisper.cpp project) in the
settings.

To build the installer, run `iscc /DAppVersion=0.3.0 /DStageDir=..\stage
installer\streamguard.iss` after `cmake --install ... --prefix stage`. CI does
this too (see [.github/workflows/build.yml](.github/workflows/build.yml)).

### Core tests only (no OBS, Qt or FFmpeg needed)

```powershell
cmake --preset core-tests
cmake --build --preset core-tests
ctest --preset core-tests
```

These tests run the real engine against a simulated 30 fps + 48 kHz encoder
with a manual clock. They check that cut content is never emitted, timestamps
stay continuous and monotonic, A/V shift is identical, and emission stays
wall-clock continuous. They cover mutes, bleep/freeze processing with every
fail-safe, flags with every deadline policy, refill, disk spill, overflow,
keyword rules, the output pump (reconnect, multi-destination), B-frame streams
and a randomised soak. `STREAMGUARD_SOAK_MINUTES=720` runs the 12-hour soak
(about 10 s of real time).

### End-to-end against a real RTMP ingest (no OBS needed)

`streamguard_rtmp_e2e` encodes real H.264 (with B-frames) and AAC, runs them
through the engine on the wall clock with a cut, mute, bleep, freeze and
refill, and streams to an RTMP server. `tests/rtmp_e2e_check.py` then verifies
the recording: continuity, length, decodability, and the audio content of
every edited region.

```powershell
ffmpeg -y -listen 1 -i rtmp://127.0.0.1:19350/live/test -c copy out.flv   # in a second terminal
build_x64\RelWithDebInfo\streamguard_rtmp_e2e.exe
python tests\rtmp_e2e_check.py out.flv
```

## Using it

See [docs/USER_GUIDE.md](docs/USER_GUIDE.md). In short:

1. Set up your service in *Settings → Stream* as usual. Don't press OBS's own
   *Start Streaming*. StreamGuard sends to the same destination.
2. Open *Docks → StreamGuard*, choose a delay, and click **Go Live (delayed)**.
3. Drag over anything you don't want broadcast, then press **Cut**, **Mute**,
   **Bleep** or **Freeze**. The red ON AIR line moves from left to right.
   Anything to its left is locked.
4. **PANIC** (or its hotkey) removes the last 10 seconds right away.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design.

## License

StreamGuard is free software, released under the **GNU General Public License, version 2 or (at your option) any later version** — see [LICENSE](LICENSE). OBS plugins link against libobs, which is GPL-2.0-or-later, so the plugin uses the same terms. The speech-recognition build includes [whisper.cpp](https://github.com/ggml-org/whisper.cpp) (MIT). See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for every component and its licence.