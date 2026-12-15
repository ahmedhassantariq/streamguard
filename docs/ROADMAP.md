# Roadmap

Milestones are ordered. Each one builds on the core's guarantees: nothing
unresolved or modified reaches air unless it has been processed, and audio and
video stay in sync.

## M1: MVP (this version)
- [x] Hybrid A/V packet buffer with GOP index, 5–120 s delay (RAM)
- [x] Custom OBS output, FLV/RTMP(S) via FFmpeg, uses the configured service
- [x] Non-destructive cuts on keyframes, undo/redo, commit horizon
- [x] Dock: timeline, selection, cut, undo/redo, cut list, panic
- [x] Emergency hotkeys
- [x] Core unit tests (sync, continuity, B-frames, soak)
- [ ] Verified in OBS 30/31 on Windows against a real RTMP ingest

## M2: Manual moderation, complete
- **Buffered preview**: decode the buffered GOPs (FFmpeg) into a `QImage`
  preview with scrubbing, and play audio through a monitoring device.
- **Delay refill / buffer extension**: after a cut, restore the configured
  delay by inserting a pre-encoded holding screen (same SPS/PPS and AAC config
  as the live encoders), or by pausing output with a slate.
- **Partial edits that need re-encoding**: mute, bleep, blur a region, holding
  screen in place of a segment. Pipeline: decode the affected GOPs, apply the
  filter (FFmpeg filtergraph or a libobs GPU effect), then re-encode with
  matching parameters and splice at the keyframes. The scheduler gets a
  per-segment state, *Processing → Ready*, and a fail-safe if processing misses
  its deadline.
- **Audio-only and video-only deletion**: replace one track with silence, or
  with frozen or holding frames, for the same span.
- Undo/redo across all edit types: generalise `Cut` into an `Edit` variant.

## M3: Event-driven moderation engine
- Event bus: `FlagRaised{range, source, confidence}` flows to an approval queue
  in the dock.
- Keyword detection on transcripts, with configurable lists, regex and
  per-word actions.
- whisper.cpp streaming ASR on decoded buffered audio (GPU where available),
  with word timestamps mapped onto the input timeline.
- Rules: `if keyword in category X → auto-bleep | auto-cut | flag for approval`.
- Streamer approval with a deadline. Policy when the deadline passes with a flag
  still unresolved: **cut**, **bleep**, **hold** (extend the buffer), or
  **allow**. This is a scheduler gate that already fits the `Pending` verdict.

## M4: Output reliability
- Disk spill for long delays or high bitrates: memory-mapped segment files,
  with RAM only as a window.
- Configurable fail-safes: max stall, overflow policy, encoder fallback.
- Reconnect that keeps the server's timestamp continuity, and multi-destination
  output.
- Integration with OBS's own Start Streaming button (service-aware output
  selection).

## M5: Performance and stability
- Pool packet allocations, avoid copies (ref-counted OBS packets).
- GPU encode paths (NVENC, QSV, AMF) and HEVC/AV1 over enhanced RTMP.
- 12-hour soak tests and fault injection (network drop, encoder stall).

## M6: Quality and distribution
- CI (GitHub Actions) on Windows, macOS and Linux; OBS version matrix.
- Windows installer (Inno Setup or WiX), signed. macOS `.pkg`. Linux `.deb`
  and Flatpak extension.
- User guide, troubleshooting, and localisation.
