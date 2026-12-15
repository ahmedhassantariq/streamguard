# Roadmap

Milestones are ordered. Each one builds on the core's guarantees: nothing
unresolved or modified reaches air unless it has been processed, and audio and
video stay in sync.

Legend: [x] done · [~] partly done (see note) · [ ] open

## M1: MVP (v0.1)
- [x] Hybrid A/V packet buffer with GOP index, 5–120 s delay (RAM)
- [x] Custom OBS output, FLV/RTMP(S) via FFmpeg, uses the configured service
- [x] Non-destructive cuts on keyframes, undo/redo, commit horizon
- [x] Dock: timeline, selection, cut, undo/redo, cut list, panic
- [x] Emergency hotkeys
- [x] Core unit tests (sync, continuity, B-frames, soak)
- [~] Verified against a real RTMP ingest. The plugin builds and links against
  the OBS 31.1.1 SDK. The engine and FLV/RTMP sink are verified end to end
  with real x264 + AAC media against a real RTMP server
  (`streamguard_rtmp_e2e` + `tests/rtmp_e2e_check.py`). **Still open:** a
  manual session in a running OBS 31–33 against Twitch/YouTube.

## M2: Manual moderation, complete (v0.2)
- [~] **Buffered preview**: hovering the timeline decodes the buffered GOP
  (FFmpeg + swscale) into the dock. **Open:** audio monitoring of the
  buffered audio.
- [x] **Delay refill**: Insert edits add filler at the next free keyframe. The
  default filler is the last aired keyframe repeated (a frozen picture) plus
  silent AAC frames, aligned to the live audio frame grid. A custom
  `FillerProvider` can supply a pre-encoded holding screen. Refill is manual,
  by hotkey, or automatic after cuts.
- [~] **Partial edits**: `Replace` edits hand processing jobs to a worker,
  validate the result, splice it in, and splice it back out on undo. The
  scheduler holds unprocessed content (*Processing → Ready*), and a fail-safe
  (drop / hold / air original) applies when processing misses its broadcast
  time. Built-in effects: **mute** (silence), **bleep** (1 kHz tone),
  **freeze** (hold an aired picture). **Open:** effects that re-encode video
  (blur a region, holding-screen image). A re-encoder must reproduce the live
  stream's exact SPS/PPS or signal new parameter sets, and the job/splice
  framework is ready for it.
- [x] **Audio-only and video-only deletion**: Mute edits per track. Audio is
  exact to the frame. Video freezes on keyframe boundaries.
- [x] Undo/redo across all edit types (`Edit` with kinds Cut / Mute /
  Replace / Insert).

## M3: Event-driven moderation engine (v0.2)
- [x] Flags: `raiseFlag(range, source, label, confidence, action)` feeds an
  approval queue in the dock, with countdowns.
- [x] Keyword detection with configurable lists, prefixes, phrases, regex,
  confidence thresholds and per-category actions (`RuleSet`).
- [x] whisper.cpp streaming ASR on decoded buffered audio, with word
  timestamps mapped onto the input timeline. This is an optional build
  (`STREAMGUARD_WITH_WHISPER`), with the GPU used where whisper.cpp supports it.
- [x] Rules: `action = review | cut | mute | bleep` per category.
- [x] Streamer approval with a deadline. If a flag is still unresolved at the
  deadline, the policy applies: **cut**, **mute**, **hold** (extend the
  buffer, bounded by `maxHold` and the 120 s maximum), or **allow**. This is
  implemented as a scheduler gate on the `Pending` verdict.

## M4: Output reliability (v0.2)
- [x] Disk spill: payloads beyond a RAM limit go to rolling segment files,
  and a segment is deleted once fully released.
- [x] Configurable fail-safes: overflow policy (stop / drop oldest GOPs), max
  hold, processing fail-safe.
- [~] Encoder fallback: the encoder is selectable (x264, NVENC, QSV, AMF,
  HEVC/AV1). **Open:** automatic fallback when the chosen encoder fails to
  start.
- [x] Reconnect that keeps the server's timestamp continuity, per destination,
  resuming on a keyframe. Multi-destination output.
- [ ] Integration with OBS's own Start Streaming button. Doing this safely
  needs an output that replaces OBS's streaming output before any packet
  leaves. Stopping OBS's stream after it started would leak undelayed
  content.

## M5: Performance and stability
- [ ] Pool packet allocations and avoid copies (ref-counted OBS packets).
  Payloads are already shared by reference inside StreamGuard. The one copy
  is out of OBS's packet.
- [x] GPU encode paths (any OBS H.264/HEVC/AV1 encoder) and HEVC/AV1 over
  enhanced RTMP.
- [~] Soak tests: the randomised 12-hour soak runs weekly in CI in simulated
  time. Network-drop fault injection is covered by the output pump tests.
  **Open:** an encoder-stall fault test and a real-time multi-hour run in OBS.

## M6: Quality and distribution
- [x] CI (GitHub Actions): core tests on Windows, macOS and Linux; the Windows
  plugin build with unit, FFmpeg and real-RTMP end-to-end tests; a
  best-effort Linux plugin build.
- [~] Windows installer (Inno Setup, `installer/streamguard.iss`, built in CI,
  signed when a certificate secret is configured). **Open:** macOS `.pkg`,
  Linux `.deb` / Flatpak, and an OBS version matrix in CI.
- [~] User guide and troubleshooting (`docs/USER_GUIDE.md`). **Open:**
  translations beyond en-US.
