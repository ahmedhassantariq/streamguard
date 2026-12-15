# StreamGuard architecture

```
 OBS video/audio ──► OBS encoders (x264/NVENC/QSV/AMF; H.264/HEVC/AV1; AAC)
                          │  encoded_packet()  [encoder thread]
                          ├──────────► Transcriber (whisper.cpp) ─► RuleSet ─► raiseFlag
                          ▼            [ASR thread]
              ┌──────────── DelayEngine (src/core) ──────────────┐
              │ PacketBuffer (+SpillStore)   EditList (all kinds, │◄── dock / hotkeys
              │  GOP index                    undo/redo)          │     [UI / hotkey thread]
              │ Gates (flags)   Replace jobs ──takeJobs()─────────┼──► processing worker
              │ Filler queue    Scheduler: poll(now)  ◄───────────┼─── completeJob()
              └─────────────────┬─────────────────────────────────┘
                                │ due packets, timestamps rewritten
                                ▼  [sender thread, every 2 ms]
                    OutputPump ──► FfmpegSink × N (FLV → RTMP/RTMPS)
```

## Layers

| Layer | Location | Depends on | Purpose |
|---|---|---|---|
| Core | `src/core` | C++20 standard library only | Buffer, spill, edit model, scheduler, flags, processing contract, rules, output pump. Fully unit-tested and portable. |
| Plugin | `src/plugin` | libobs, obs-frontend-api, Qt 6, FFmpeg | OBS output, RTMP sink, dock, hotkeys, settings. |
| Tests | `tests` | core | Simulated encoder plus manual clock. |

The core holds no OBS types. That keeps the hard part (timing and sync)
testable without OBS, and makes macOS and Linux a matter of packaging.

## Timeline model

- All timestamps are integer **microseconds** on the *input* (capture) timeline.
- A **segment** is one GOP: a video keyframe and everything up to the next
  keyframe, plus the audio presented in that span. A segment is the smallest
  unit that can be removed without re-encoding.
- Video packets are classified by **dts**, because decode order defines GOP
  membership. Audio packets are classified by **pts**. A cut stores both the pts
  and the dts of each of its boundary keyframes (`KeyPoint`).

## Cuts

1. **Snapping.** A selection `[a, b)` becomes `[K(a), K'(b))`. `K(a)` is the
   keyframe at or before `a`. If that keyframe is already committed, `K(a)` is
   instead the first editable keyframe before `b`. `K'(b)` is the keyframe at or
   after `b`. If that keyframe hasn't arrived yet (a selection reaching the live
   edge, or the panic cut), the cut stays *open* and is resolved once it arrives.
2. **Merging.** Overlapping cuts merge into `Interval`s. Undo and redo act on
   individual cuts. The scheduler only sees the merged intervals.
3. **Shift.** The removed length is `K'.pts − K.pts`, the same for both tracks.
   For any later packet, output ts = input ts − (sum of removed lengths before
   it) − anchor. Since both tracks get the same shift, A/V offsets after the cut
   match the offsets in the source.
4. **Scheduling.** A packet is due at
   `anchorWall + delay + outputTs`. Removing time pulls every later packet
   forward by the same amount, so when the on-air head reaches a cut, the first
   packet after it is due immediately. The output timeline is continuous, with
   no freeze and no gap. This uses up delay: effective delay = delay − total removed.
5. **Commit horizon.** Packets that have been emitted or dropped are
   *consumed*. A cut may only start at a keyframe more than `commitGuard`
   (250 ms) past the consumed horizon on both tracks. Undo and redo follow the
   same rule. A half-applied edit can't reach viewers.
6. **Retirement.** Once both tracks are past an interval's end, its length is
   folded into a constant `retiredShift` and the cut leaves the edit list and
   history. Memory stays flat on long streams.
7. **Budget.** A cut is refused if it would leave less than
   `minEffectiveDelay` (2 s) of effective delay.
8. **Open intervals.** If an open interval reaches the on-air head, packets
   before the requested end are dropped, and the scheduler holds (reported as
   `stalled`) until the closing keyframe arrives. With a delay of 5 s or more
   and a 1 s GOP this can only happen for cuts that the budget rule already
   refuses.

## Edit kinds

All edits share one history (undo/redo) and the commit horizon rule.

| Kind | Effect | Time removed |
|---|---|---|
| `Cut` | drop A+V in `[K(a), K'(b))` | yes (shift) |
| `Mute` | audio-only: exact frames in `[a, b)` become the silent AAC frame (or are dropped if none is known); with video: video frames in the GOP range are dropped (the picture freezes) | no |
| `Replace` | masked tracks swapped for processor output (`bleep`, `freeze`, `silence`, …) | no |
| `Insert` | `insertLength` of filler at keyframe `K` | negative (adds delay) |

**Replace pipeline.** When the end keyframe is known, `takeJobs()` hands out
a `ProcessingJob` with copies of the packets in range and the keyframe before
it. The worker returns replacement packets, and `validateReplacement` checks
them: the right tracks, everything inside the range, strictly increasing dts,
and the first video packet a keyframe at the range start. Valid results are
spliced into the buffer. The originals are kept so undo can splice them back.
Until then, packets in range classify as `Pending`. If one becomes due first,
the fail-safe applies: `Drop` (the tracks are suppressed), `Hold` (stall up to
`maxHold`, then drop) or `AirOriginal`. The built-in freeze gives its intra
copies presentation times in ascending decode order, so B-frame streams
present them in order.

**Insert / refill.** An insert at keyframe K shifts everything at or after K
(video by dts, audio by pts) *later* by its length. When K is locked or the
scheduler reaches it, the filler is generated, by default from the last aired
keyframe and the silent frame. It is placed on the output timeline: video
from K's dts, audio from the first live audio frame at or after K, so the
filler sits exactly on the AAC grid. Filler video stops one frame interval
before live video resumes. The refill length is rounded up to whole audio
frames.

## Flags (gates)

`raiseFlag` with `action = Review` creates a gate over the keyframe-snapped
range. Every packet it covers classifies as `Pending`, so nothing in it can be
sent. When the first covered packet becomes due:

- `Cut` → converted into a Cut edit. This is safe even at the on-air head,
  since nothing in the range has aired. If the delay budget is exhausted, it
  becomes a Mute of both tracks instead.
- `Mute` → an audio-only Mute over the exact flagged words.
- `Allow` → the gate is removed.
- `Hold` → the output stalls. The stall time becomes `heldExtra` (extra
  delay; the schedule is re-anchored so nothing bursts afterwards). A hold
  ends at `maxHold`, or when it would push the effective delay past 120 s,
  and then falls back to `Cut`. That bound keeps the buffer finite on
  long streams.

A streamer's decision (`resolveFlag`) applies the same conversions at any
time. A Bleep decision becomes a Replace if there is time to process it, and
otherwise a Mute.

## Scheduler lookahead

`poll()` scans past the front of the buffer. Each track's packets still leave
strictly in order, but a due packet of one track may leave before a not-yet-due
packet of another track that arrived earlier. Around inserted filler on
B-frame streams, video K's dts is shifted later while audio just before K is
not. A `Pending` verdict stops the scan entirely, which is the conservative
choice. The returned batch is sorted by output timestamp.

## Memory

`PacketBuffer` spills the newest payloads to rolling segment files once RAM
use passes `ramLimitBytes`. The newest are spilled because they are needed
last. Payloads are read back when a packet leaves (or is copied for a job or a
preview), and a segment file is deleted once it has no live payloads.
`maxBufferBytes` caps RAM plus disk. `StopOutput` stops the stream when the cap
is reached. `DropOldest` discards whole GOPs from the front, unaired.

## Output pump

`OutputPump` polls the engine and delivers the due packets to every `Sink`.
Each destination tracks its own connection. While it is down, packets are
skipped, never queued. It retries every 2 s, gives up after 60 s, and after
reconnecting waits for a keyframe before sending. Timestamps keep running
across reconnects. The pump reports `Failed` only once every destination has
given up.

## Seams

A keyframe-aligned cut cannot also align with the AAC frame grid (1024
samples ≈ 21.3 ms). Because audio and video share one shift (which is what
keeps them in sync), each cut seam can leave an audio hole shorter than one
frame. Decoders bridge it with silence. Refill filler does not add seams,
since it is aligned to the grid.

## Threads

| Thread | Calls |
|---|---|
| Encoder (OBS) | `DelayEngine::push`, `Transcriber::push` |
| Sender (StreamGuard) | `OutputPump::step` → `DelayEngine::poll`, `FfmpegSink::write`, reconnect |
| Processing worker | `takeJobs`, `completeJob` / `failJob`, auto refill |
| ASR (whisper.cpp) | decode AAC → 16 kHz, recognise, `RuleSet::match`, `raiseFlag` |
| UI (Qt) | `snapshot`, edits, `resolveFlag`, `previewGop`, `undo`, `redo` |
| Hotkey (OBS) | `cutLast`, `undo`, `redo`, `refill`, `resolveFlag` |

`DelayEngine` serialises all of these calls with one mutex. Each method's
critical section is short: classification is O(number of active cuts).

## Failure behaviour

- **Network loss.** The schedule keeps running and packets that come due are
  discarded for the affected destination, so nothing is ever aired late or
  unreviewed. Each destination reconnects every 2 s and gives up after 60 s.
  After reconnecting it waits for a keyframe. The output stops only when
  every destination has given up.
- **Processing too slow.** The configured fail-safe applies (see Replace
  pipeline). A late result is refused with `TooLate`.
- **Buffer full.** The overflow policy applies (see Memory).
- **Encoder error.** OBS delivers a null packet. The output stops with
  `OBS_OUTPUT_ENCODE_ERROR`.
- **Stop.** Content still in the buffer is discarded.
