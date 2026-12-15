# StreamGuard architecture

```
 OBS video/audio ──► OBS encoders (x264/NVENC, AAC)
                          │  encoded_packet()  [encoder thread]
                          ▼
              ┌──────── DelayEngine (src/core) ─────────┐
              │ PacketBuffer   EditList (cuts, undo)    │◄── dock / hotkeys
              │  GOP index      merged intervals        │     [UI / hotkey thread]
              │        Scheduler: poll(now)             │
              └─────────────────┬───────────────────────┘
                                │ due packets, timestamps rewritten
                                ▼  [sender thread, every 2 ms]
                       FfmpegSink (FLV → RTMP/RTMPS)
```

## Layers

| Layer | Location | Depends on | Purpose |
|---|---|---|---|
| Core | `src/core` | C++20 standard library only | Buffer, edit model, scheduler. Fully unit-tested and portable. |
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

## Threads

| Thread | Calls |
|---|---|
| Encoder (OBS) | `DelayEngine::push` |
| Sender (StreamGuard) | `DelayEngine::poll`, `FfmpegSink::write`, reconnect |
| UI (Qt) | `snapshot`, `addCut`, `undo`, `redo`, `removeCut` |
| Hotkey (OBS) | `cutLast`, `undo`, `redo` |

`DelayEngine` serialises all of these calls with one mutex. Each method's
critical section is short: classification is O(number of active cuts).

## Failure behaviour (v0.1)

- **Network loss.** The schedule keeps running and packets that come due are
  discarded, so nothing is ever aired late or unreviewed. The sender reconnects
  every 2 s and gives up after 60 s. After reconnecting it waits for a keyframe.
- **Encoder error.** OBS delivers a null packet. The output stops with
  `OBS_OUTPUT_ENCODE_ERROR`.
- **Stop.** Content still in the buffer is discarded.
