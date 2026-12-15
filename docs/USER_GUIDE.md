# StreamGuard user guide

## Install

Run `StreamGuard-<version>-Windows-x64-Installer.exe` with OBS closed. It finds
your OBS Studio folder automatically. Or unzip the release zip into the OBS
folder, so that `obs-plugins\64bit\streamguard.dll` lands next to the other
plugins.

Start OBS and open *Docks → StreamGuard*.

## Going live

1. Set up your platform in *Settings → Stream* as you normally would.
   StreamGuard reads the server and stream key from there. **Don't** press
   OBS's own *Start Streaming*: that would send undelayed video to the same
   destination.
2. In the dock, choose a delay (5–120 s). Longer delays give you more time to
   react, but you reply to chat later.
3. Click **Go Live (delayed)**. Viewers see your content after the delay.
4. Click **Stop** to end. Content still in the buffer is discarded, so it
   never airs.

## The timeline

- The right edge (green) is **live**: what you're doing now.
- The red **ON AIR** line is what viewers are seeing now. It moves left to
  right through the buffer. Everything left of it (dark red) is locked.
- Tick marks at the top are keyframes, the points where cuts can start and end.
- Hover anywhere to preview that moment in the small picture on the right.

Drag to select a range. It snaps to keyframes; hold **Shift** to place it
freely. Then:

| Button | Key | What viewers get |
|---|---|---|
| Cut | Del | The range is gone. The stream jumps ahead seamlessly. |
| Mute | M | The picture plays, the sound is silent (exact to ~21 ms). |
| Bleep | B | The picture plays, the sound is a 1 kHz tone. |
| Freeze | F | The sound plays, the picture holds on an earlier frame. |

**Undo / Redo** (Ctrl+Z / Ctrl+Y) work for every edit until it reaches the
on-air line. **Remove** deletes the selected edit from the list.

**PANIC** cuts the last N seconds (10 by default) immediately. Bind it to a
key in *Settings → Hotkeys* ("StreamGuard: emergency cut").

### Delay and refill

Every cut uses up its own length of delay: cut 5 s from a 30 s delay and the
effective delay is 25 s (shown at the top). StreamGuard wins it back for you.
Without re-encoding, the only way to add time is to show viewers something
extra, so it holds the last picture with silence. Choose how in
*Settings → Moderation → Win back delay after cuts*:

- **Gradually, with short pauses** (default): 0.5 s pauses every 5 s until
  the delay is back. They look like brief buffering. Both numbers can be
  changed.
- **Pause where the cut was**: viewers see a pause instead of a jump, and the
  delay never shrinks.
- **Only when I click Refill delay**: you decide when, with the **Refill
  delay** button or its hotkey.

Automatic refills aren't in the undo history. Undo a cut before it airs and
its pause is withdrawn too.

## Flags and keyword rules

Rules live in *Settings → Keywords*. One section per category:

```ini
[profanity]
action = bleep            ; review | cut | mute | bleep
pad_before_ms = 350       ; extra time before each word (default 350)
pad_after_ms  = 200       ; and after it (default 200)
words  = darn, heck*, "oh no"

[personal-info]
action   = review
deadline = cut            ; for review: cut | mute | hold | allow
min_confidence = 0.5
regex    = ^\d{3}-?\d{4}$
```

- `words`: comma separated. `heck*` matches any word starting with "heck".
  Quoted text is a phrase.
- `regex`: matched against each single word (lower case, punctuation removed).
- `match = sounds-like`: compare by sound instead of spelling. Speech
  recognition often mishears or misspells a word, especially outside English
  ("कुत्ते के बच्चे" came out as "गुटी के मच्छे" in a test). With this
  setting, a rule written in Roman letters ("kutte ke bacche") also matches
  the Devanagari spelling and the usual slips (k/g, t/d, b/m, ch/chh, e/i,
  u/o). Short words (under three sounds) still need their exact spelling.
- The dock's **Heard:** line shows the recogniser's latest words. Use it to
  see how it spells things in your language, and write rules to match.
- `action = review` holds the content and lists it under *Flags awaiting a
  decision*, with a countdown to when it would air. Answer with **Allow**,
  **Cut**, **Mute** or **Bleep**, or use the hotkeys "cut all pending flags" /
  "allow all pending flags". If nobody answers, the section's `deadline`
  applies. Without one, the default from *Settings → Moderation* applies.
- **Hold** stalls the stream until you answer: viewers see it buffer, and the
  delay grows by the hold time. A hold ends after *Longest hold* seconds, or
  when the delay would exceed 120 s, and then the content is cut.

### Speech recognition

Builds with speech recognition transcribe your audio on your own machine
(whisper.cpp) and apply the rules to the words. It understands about 100
languages. To use it:

1. In *Settings → Keywords*, enable *Speech recognition*.
2. Pick your **Language**, or *Auto-detect*.
3. Pick a **Whisper model** and click **Download**. For languages other
   than English use `small` or larger: `base` mishears them too often. Models come straight
   from the whisper.cpp project and are checked before use. Models marked
   *English only* understand only English; for any other language pick one
   marked *All languages*. `base` is a good start, and `small` is more
   accurate if your CPU keeps up. You can also pick a model file of your own.
4. Add rules with words in your language. Rules match whole words.
5. The dock shows the recogniser's status under the buttons.

Recognition runs in 5-second windows every 2 seconds. Use a delay of at
least 10 s, so flags arrive well before the content airs.

## Settings

- **Stream**: encoder (any OBS H.264, HEVC or AV1 encoder, including NVENC,
  QSV and AMF), bitrates, keyframe interval (1 s gives the most precise
  cuts), PANIC length, and extra destinations (full RTMP URLs including the
  key, one per line).
- **Moderation**: the default policy for unanswered flags, what happens if a
  bleep/freeze isn't ready in time (drop it, hold, or air the original), the
  longest hold, and auto refill.
- **Memory**: by default everything is in RAM. A 120 s delay at 6 Mbps is
  about 90 MB. Set *Keep in RAM* to spill the rest to disk. *Maximum buffer*
  caps the total, and *When the buffer is full* either stops the stream or
  skips the oldest content.

Most settings apply to the next stream you start.

## Troubleshooting

| Symptom | What to do |
|---|---|
| Plugin manager shows *streamguard* with an error, and the log says `LoadLibrary failed for '...streamguard.dll': The specified module could not be found` | The plugin was built for a different OBS release (each OBS release bundles its own FFmpeg). Install the StreamGuard release built for your OBS version. 0.2.1 and later target OBS 33. |
| Go Live seems to do nothing / the stream stops after a minute | The server can't be reached. StreamGuard keeps buffering and retries every 2 s; the dock lists the destination as "reconnecting" with the reason, and after 60 s it stops and says why. |
| "No stream service is configured" | Set a service and key in *Settings → Stream*, or add an extra destination. |
| "Stop the regular OBS stream first" | OBS's own stream is running. Stop it; StreamGuard sends to the same place. |
| "Could not create the encoders" | The chosen encoder isn't available (for example NVENC without an NVIDIA GPU). Pick another under *Settings → Stream*. |
| Destination shows "reconnecting" | Network or server trouble. StreamGuard retries every 2 s for 60 s. Content that came due meanwhile is skipped, never sent late. |
| "waiting for keyframe" in the status | A cut reaches the live edge and its end isn't captured yet. This clears within one keyframe interval. |
| "HOLDING for a decision" | A flag with the *hold* policy is waiting for you. Answer it in the flag list. |
| Effective delay keeps shrinking | Cuts use up delay. Use **Refill delay** or enable auto refill. |
| "BUFFER FULL" / the stream stopped | Raise *Maximum buffer*, enable disk spill, or switch the overflow policy to *skip the oldest content*. |
| Speech recognition "not included in this build" | Install a build made with `STREAMGUARD_WITH_WHISPER=ON`. |
| Speech recognition "off (see the OBS log)" | The model path is wrong or the model failed to load. Check *Help → Log Files* for `[StreamGuard]` lines. |
| Bleep/freeze shows "failed" | Processing missed its deadline, and the fail-safe was applied. That happens with very short delays; use 10 s or more. |

Log lines from the plugin start with `[StreamGuard]`. Stream keys are never
logged; destinations show only their host.
