# SampleGate Manual

SampleGate is an 18 HP sampler/player and audio-to-CV converter. It can record
up to 30 seconds of stereo audio, load a WAV file, play it once or loop it,
and derive a V/Oct pitch CV and a Gate from the audio.

## Loading and recording

- **Drag a `.wav` file** onto the panel, or right-click the module and choose
  **Load WAV file**.
- **REC** records the signal patched to **IN L / IN R** (up to 30 seconds).
  A new recording replaces the current sample.
- If only one input is patched, it is copied to both channels.
- **Normalize audio** is the checkbox in the bottom-left corner of the audio
  display. When enabled, the current sample is peak-normalized to full scale
  immediately, and every new recording or loaded WAV is normalized too.
  Unchecking it restores the original audio level: normalization is
  non-destructive and the source samples are kept untouched. Both channels
  share one gain, so the stereo balance is preserved. Silent samples are left
  untouched. The setting is stored in the patch.
- **Reverse** is the checkbox immediately to the right of **Normalize audio**.
  When enabled, the playback head travels from **END** to **START** and the
  region is heard backwards. It works in Tape, Drums (WSOLA) and Slice, follows
  clock sync, and is stored in the patch. RESET returns the head to the
  direction's beginning (END when reverse is on).
- **F. in** and **F. out** are the text controls to the right of **Reverse**.
  They set the audio fade-in and fade-out times in milliseconds (0–5000 ms;
  0 means no fade). Drag up or down over the label or number to change the
  value: 10 ms per pixel, **Shift** for 1 ms steps and **Ctrl/Cmd** for 100 ms
  steps; double-click resets to 0. The fades follow the audible pass, so with
  **Reverse** on **F. in** applies at END and **F. out** at START. With
  **LOOP** on they are applied on every pass; use both fades (or neither) for
  a click-free loop boundary. In Slice+Groove the envelope follows the whole
  pattern, not each individual slice. When either fade is non-zero, a thin
  cyan envelope is drawn over the active region in the waveform, following the
  playback direction (in Reverse the fade-in curve is at END). Fades affect the
  audio outputs only: the audio-to-CV converter still analyzes the unfaded
  signal, and the editor audition is not faded. The values are stored in the
  patch.
- By default, recorded samples are kept only for the current session. Enable
  **Save recording with patch** in the context menu to export each REC capture
  as a standard stereo **24-bit WAV** and store its path in the patch. The first
  time you enable it, SampleGate asks for a **recordings folder**; it can be an
  external drive or any directory you prefer. Captures are grouped in a
  subfolder named after the current patch, and the destination can be changed
  later with **Recordings folder...**. These are ordinary WAV files, so they can
  be reused in other patches or audio applications. If the destination is not
  available, the recording stays in memory for the session and a warning is
  shown.
- This export applies **only to REC recordings**. Loaded or dropped WAV files
  are never copied or overwritten: the patch keeps referencing their original
  path, and Normalize only affects the loaded sample in memory, not the file on
  disk.
- Loaded WAV files and exported recordings are restored from their path when
  the patch is reopened.

Supported WAV formats: 8/16/24/32-bit PCM and 32-bit float.

## Display and transport

- The display shows the filename, the waveform, the **START** and **END**
  marker lines, and the playback head.
- **START / END** move the playback region. Playback starts at the yellow
  line and stops or wraps at the orange line; with **Reverse** on, it starts at
  END and travels back to START.
- **REC / PLAY / LOOP / FREEZE** are toggles and light up while active.
- **PLAY** starts playback. It plays the region once, or loops it while
  **LOOP** is on.
- **LOOP** enables loop mode. It never starts playback by itself: arm it and
  press **PLAY** to start a looped playback.
- **FREEZE** arms a capture: the next complete START→END cycle is recorded and
  frozen. The compact template view then shows the captured cycle, and **EDIT**
  opens the full piano-roll editor. The sample keeps playing, so it can be used
  as a guide while editing. While the capture is armed or running, the converter
  stays live; once frozen, the V/OCT, GATE and VELOCITY outputs come from the
  captured template instead.
- **REC** is mutually exclusive with **PLAY** so the recorder cannot pick up
  its own output.
- The inputs under **REC / PLAY / LOOP** toggle the same states on a rising
  edge. The top **RESET** input returns the playback head to the start of the
  current direction (START normally, END with **Reverse** on), and the
  bottom **GATE** input retriggers playback.
- **CLOCK** measures the incoming tempo and, in Tempo sync mode, changes the
  playback speed so the selected region lasts the chosen number of beats
  (1 beat, 2 beats, 1 bar, 2 bars or 4 bars). It does not restart playback;
  use PLAY or RESET for that. In Tape mode tempo sync uses varispeed, so pitch
  follows the speed change; Drums (WSOLA) preserves pitch. If the clock stops,
  the last tempo is held (the display shows HOLD and the BPM readout dims) so
  the loop does not jump in pitch. The last measured tempo is also stored in
  the patch, so a reopened patch starts at the right speed before the first
  clock pulse arrives and then follows the clock as usual.
- Clock PPQN (1, 2, 4, 8 or 24), the sync length and the clock mode are set in
  the module context menu. **Retrigger** restores the old per-pulse restart
  behavior; **Ignore** disables the clock.
- **Quantize Record** (context menu) replaces a count-in with a quantized
  capture. With a clock patched, pressing **REC** arms the recorder: the
  display border turns gold and shows `Q-REC: next bar`. Recording starts on
  the next bar (time 1) and stops automatically after the selected **Sync
  length**, so the captured sample is exactly that number of beats/bars.
  While recording, the display shows the bar/beat progress next to the
  Normalize checkbox. Pressing **REC** again cancels the wait or stops the
  capture early. **RESET** marks time 1: if the clock is already high there
  (Clocked holds its output high at time 1), recording starts at RESET itself;
  otherwise it starts on the next clock edge. Without RESET, bars are counted
  from the first clock edge the module receives. With no clock connected,
  **REC** records immediately as usual. The setting is stored in the patch.
- The playback engine can run in **Tape** (varispeed, pitch follows the tempo),
  **Drums (WSOLA)** (time-stretch, pitch is preserved) or **Slice** (continuous
  clock-synced audio with slice-driven onsets). The context menu selects the
  mode and the display shows the active tag (for example `SYNC 4 BARS [WSOLA]`).
  **Tonal (phase vocoder)** is present in the engine but disabled in the menu
  while it is still being validated.
- The bottom **TRANX** input is a CV-only transpose of ±4 V. It is summed to
  the final V/Oct output and never changes the playback speed of the sample.
  It follows the input continuously and returns to 0 V when disconnected.

## Slice mode

Choose **Time stretch → Slice** in the context menu. Slice keeps the audio
continuous in Melody/Harmony and during live capture, using editable slice
markers as the onsets for the converter and the CV template. With a clock, the
continuous loop and the Groove event timing follow the selected sync length and
tempo; without a clock they use the natural region duration. Pitch and Harmony
voicing still come from the normal analyzer during playback.

With **Slice + Groove**, finishing a **FREEZE** capture instead builds a
staircase template directly from the markers in the START/END region. The frozen
template then sequences the audio itself:

- Events start at **C0** and rise chromatically, one event per slice (up to 96).
- An event's **horizontal position** determines when the slice plays; its
  **pitch** determines which slice is heard. Move horizontally to retime or
  reorder, vertically to select another slice, and Ctrl+drag to repeat slices.
- The selected slice starts at its marker and plays at its **natural pitch**,
  never past its original next marker. Clock sync changes when events start,
  not the pitch inside each slice. A shorter event cuts it; a longer event
  leaves silence after the slice until the next event. With **Reverse** on, the
  selected slice is read backwards from its end to its marker; the template
  still decides the event order.
- **PLAY**, the **PLAY** input and **RESET** restart the pattern from its first
  event (time 1) instead of resuming in the middle or in a silent gap.
- Only one slice plays at a time. With **LOOP** off, playback stops after one
  pass through the template. All the normal editor snap, group and undo tools
  remain available.

- Markers are detected automatically when a sample is loaded or recorded while
  Slice is active.
- **Slice sensitivity** (context-menu slider, shown in Slice mode) adjusts the
  onset threshold and cooldown. Changes are debounced and re-detect only while
  the markers have not been edited manually.
- **Recalculate slices** explicitly replaces the markers, including manual
  edits. The menu warns `discards edits` when manual changes exist.
- In the audio window, **mouse wheel** zooms around the cursor and
  **Shift+wheel** scrolls. With the waveform zoomed, **dragging empty space**
  also scrolls the loop. Slice numbers appear when there is enough zoom.
- **Drag** a marker to move it; **double-click** empty waveform space to add a
  marker, or double-click a marker to delete it. Marker positions are normalized
  to the whole sample, so zoom and START/END changes do not move them.
- Sensitivity, markers and the manual-edit state are saved in the patch. An
  intentionally edited set is not overwritten by automatic detection on reload.

## Gate/CV mode switch

The **Gate/CV mode** is a three-position switch: **Melody**, **Harmony** and
**Groove**. Clicking the switch cycles it **Melody → Harmony → Groove →
Melody**. The selected position is shown by the handle position on the track.

Changing the mode resets the converter state (gate/envelope/pitch/groove) so no
envelope or pitch configuration from the previous mode is kept.

## Gate/CV converter

The converter follows sample playback while the sample is sounding; when no
sample is playing it follows the live signal on IN L / IN R. The detected
pitch is available at **V/OCT** and the activity/transient gate at **GATE**.

- **MELODY**: monophonic pitch tracking (YIN). Each detected note onset emits
  a gate/trigger whose length is set by **Gate duration** in the context menu
  (default 12 ms). **Envelope (Melody)** follows the audio level for sustained
  notes and inserts a short retrigger gap on new onsets so ADSRs react. Pitch moves smaller than the deadband are ignored so waveform
  oscillation is not heard as a new note.
- **HARMONY**: chord-oriented mode. Detects the strongest spectral peaks and
  outputs up to **Harmony voices** (context menu, 1–4, default 1) as polyphonic V/Oct and
  GATE channels. The gate is global and fires on the same transient detector as
  Groove, with detected pitches quantized to semitone. This is a peak-based
  chord detector: it works best with clear, simultaneous notes.
- **GROOVE**: transient detection. Each detected attack emits a short gate
  pulse, while the V/Oct output holds the last detected pitch while the gate is
  open.
- **S&H** is an input jack, not a knob. Its voltage is sampled on every onset
  accepted by **PROB** and added to the V/Oct output. The range of the effect
  is defined by the incoming signal, so it can be used for pitch jitter,
  controlled randomization or external modulation. The held offset is reset
  to 0 V when the cable is disconnected, restoring the original pitch.
- **PROB** sets the probability (0–100%) that a note or transient produces a
  gate. At 0% no gates are emitted; at 100% every event is passed. In **Groove**
  the same probability rolls the transient gate and the pitch jitter.
- **Gate duration** (context menu) sets the onset gate length for
  Melody/Harmony/Groove: from 12 ms up to 2 s, or **Envelope (Melody)** to
  follow the audio level for sustained notes.

The Gate output is 0/10 V. The V/Oct output is relative to C4 and follows the
standard 1 V/octave convention. **VELOCITY** outputs 0–10 V proportional to the
event velocity: it is estimated at each onset, shared by the whole chord in
Harmony, stored in the template and editable in the editor's gate lane.

## CV template and editor

While **PLAY** runs with **FREEZE off**, the converter records one full
START→END cycle as a **CV template**: a list of note/chord events with their
real start time, duration and pitch, plus a gate. With a fixed **Gate
duration**, the gate length follows that setting; with **Envelope (Melody)**,
the template stores the moment the live envelope gate actually closed,
including the short retrigger gaps on legato notes. In **Harmony**, each event
stores the complete settled chord (up to four voices), not just its main note.

Pressing **FREEZE** *arms* the capture instead of freezing the cycle that is
already in progress. The display shows **ARMED / Waiting for START**; at the
next START the capture begins (**RECORDING**) and the template freezes when
the sample reaches END. This way the template always contains exactly one
complete cycle, no matter when the button was pressed. If playback is stopped,
pressing **PLAY** starts the capture at START.

Once frozen, the compact view in the lower half of the display shows a
read-only overview of the template. Press **EDIT** in its top-right corner to
open the full piano-roll editor; **CLOSE** or **Esc** returns to the module.
The sample keeps playing, so you can compare the captured CV against the audio.

- **Template length** initially follows the START/END region, capped at **16
  bars**. The editor's **BARS** menu can instead choose an independent length
  from 1 to 16 bars. Notes keep their positions in beats: growing adds empty
  bars at the end, while shrinking clips or removes events beyond the new end.
  An independent template follows the connected clock's tempo, or the captured
  bar duration without a clock, and deliberately does not restart with the
  audio loop. Choose **Audio loop (synced)** in the same menu to link it back.
  Changing the length is undoable and is saved with the template.
- **Playback**, when linked to the audio loop, follows the sample position, so
  the template and the audio loop start and end at exactly the same point.
- **Turning FREEZE off** clears the template and returns to live conversion,
  so a new capture never overlaps with the previous one.
- **PROB** also applies to template playback: each event is accepted or skipped
  at its onset, and the decision is re-rolled on every loop. In Harmony the
  decision, gate, TRANX and S&H are shared by the whole chord, while V/Oct uses
  one polyphonic channel per voice.

The piano-roll editor draws the captured events as note bars, with a gate and
velocity strip below:

- Drag a note **vertically** to change its pitch (snap to semitones, Alt for
  free pitch). In a Harmony chord this edits only the selected voice.
- Drag a note **horizontally** to move its start, using the temporal snap
  selected with **SNAP** in the editor header (also available in the module
  context menu). **Off** is the default; choose 1/32, 1/16, 1/8, 1/4, 1/2 or
  1 bar to quantize starts. All voices in the chord move together.
- Dragging any note in a selection moves the whole group: selected voices move
  vertically together, and their events move horizontally together. Hold
  **Ctrl while starting the drag** to copy instead. A horizontal copy is
  inserted only if its destination does not overlap existing events; a
  vertical copy in **Harmony** adds the copied voices to the same chord, up to
  four voices. Cyan ghosts show a valid copy; red means the drop is invalid.
- Drag its **right edge** to change its musical duration. With SNAP enabled,
  the end follows the selected grid; the gate edge in the velocity lane snaps
  the same way. With SNAP off, both are free. If several notes are selected,
  dragging any selected note's right edge shortens or lengthens **all selected
  events by the same amount**, stopping each one at its own next onset. Only
  the **upper half** of a note's right edge shows the resize cursor; the lower
  half keeps the normal cursor for moving the note.
- The bottom strip shows each event's **velocity** as the bar height and its
  **gate** as the bar width. Drag a bar vertically to change velocity; with a
  selection, all selected velocities change by the same amount. Drag its right
  edge to change the gate end; with a selection, all selected gates change by
  the same amount and stop at their own note end. Duration, gate and velocity
  are shared by all voices in the chord.
- **Select**: Shift+click toggles a note/voice; drag on empty roll space to draw
  a marquee (Shift adds to the current selection); Ctrl+A selects everything.
  Clicking a gate bar selects the whole event.
- **Delete / Backspace** removes the selected voices. Double-click on empty roll
  space adds a note, double-click a note removes that voice, and double-click a
  gate bar removes the whole event.
- **Audition a note**: click a note or a gate bar and the module briefly sends
  its pitch, gate and velocity through the CV outputs, so a patched synth
  sounds. In a Harmony chord only the clicked voice opens; the other voices stay
  closed. It does not change the template, the transport or the position.
- **Undo / redo**: Ctrl+Z undoes; Ctrl+Shift+Z or Ctrl+Y redoes, and the
  **UNDO** / **REDO** buttons in the editor do the same. Adds, deletes, pitch
  nudges, drags and pastes are recorded. The history survives closing and
  reopening the editor, is not saved in the patch, and is reset when the
  template is captured or cleared. While the editor is open, these shortcuts
  take precedence over Rack's global undo.
- **Clipboard**: Ctrl+C copies, Ctrl+X cuts and Ctrl+V pastes. It keeps pitch,
  relative position, duration, gate and velocity. Paste lands at the mouse
  position when it is over the roll, otherwise at the playhead (or at the start
  when stopped); it snaps and is refused if it does not fit in the region or
  would overlap an existing event.
- **Audition loop**: drag in the ruler above the roll to set a range, drag its
  edges to resize it, and double-click the ruler to reset it to the full
  region. **LOOP** turns the preview on or off. This loop is only for listening
  while editing: it does not change START/END, LOOP or PLAY, is not saved in the
  patch, and stops when the editor closes.
- **Ctrl+mouse wheel** zooms in/out around the cursor; the mouse wheel scrolls
  pitch, and Shift+mouse wheel scrolls bars.

The context menu offers **Record one cycle**, **Clear template**, **Snap pitch
to semitones** (also quantizes newly captured pitches) and **Snap note start**
(Off, 1/32, 1/16, 1/8, 1/4, 1/2,
1 bar). The editor's **SNAP** button mirrors the same setting. The frozen
template and the snap settings are saved in the patch. When a
patch with **FREEZE on** is reopened, its template is restored and frozen again;
the editor's undo history is not part of the patch.

## Tips

- Short, clearly pitched samples work best for Melody/Harmony tracking.
- The pitch detector uses YIN over a 4096-sample window (FFT-accelerated), so
  harmonic-rich instruments and sustained low notes track more reliably than
  with plain autocorrelation.
- **Gate duration** (context-menu slider) sets the output gate length, from
  **Envelope** follow at the far left to 2 s at the right. The range is
  logarithmic, so the short trigger and pluck lengths keep useful resolution.
  Double-click the slider to reset it to the default 12 ms trigger.
- **Pitch sensitivity** (context-menu slider, 0–100 %) trades tracking speed
  against stability: low values use a median of 5 estimates and reject more
  octave errors; high values use fewer estimates and follow short octave jumps
  and quick plucks better, at the cost of letting more octave errors through on
  noisy timbres. Default 100 % (Fast).
- Sustained low notes (e.g. bass) are tracked too: the window resolves sub-94 Hz
  fundamentals and small (four-semitone) pitch moves.
- Use Groove with drum loops or percussive material.
- If the converter tracks the live input instead of the sample, unplug the
  top audio inputs or wait until the sample finishes playing.
- The module is currently a development build (2.14.0) and is not yet in the
  VCV Library.
