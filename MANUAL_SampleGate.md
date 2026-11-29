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
- Recorded samples are kept only for the current session: they are not stored
  in the patch. Loaded WAV files are restored from their path when the patch
  is reopened.

Supported WAV formats: 8/16/24/32-bit PCM and 32-bit float.

## Display and transport

- The display shows the filename, the waveform, the **START** and **END**
  marker lines, and the playback head.
- **START / END** move the playback region. Playback starts at the yellow
  line and stops or wraps at the orange line.
- **REC / PLAY / LOOP / FREEZE** are toggles and light up while active.
- **PLAY** starts playback. It plays the region once, or loops it while
  **LOOP** is on.
- **LOOP** enables loop mode. It never starts playback by itself: arm it and
  press **PLAY** to start a looped playback.
- **FREEZE** holds the playback head. The current sample is held while the
  gate/converter continues to operate.
- **REC** is mutually exclusive with **PLAY** so the recorder cannot pick up
  its own output.
- The inputs under **REC / PLAY / LOOP** toggle the same states on a rising
  edge. The top **RESET** input returns the playback head to START, and the
  bottom **GATE** input retriggers playback.
- **CLOCK** measures the incoming tempo and, in Tempo sync mode, changes the
  playback speed so the selected region lasts the chosen number of beats
  (1 beat, 2 beats, 1 bar, 2 bars or 4 bars). It does not restart playback;
  use PLAY or RESET for that. In Tape mode tempo sync uses varispeed, so pitch
  follows the speed change; Drums (WSOLA) preserves pitch. If the clock stops,
  the last tempo is held (the display shows HOLD and the BPM readout dims) so
  the loop does not jump in pitch.
- Clock PPQN (1, 2, 4, 8 or 24), the sync length and the clock mode are set in
  the module context menu. **Retrigger** restores the old per-pulse restart
  behavior; **Ignore** disables the clock.
- The playback engine can run in two tempo modes: **Tape** (varispeed, pitch
  follows the tempo) or **Drums (WSOLA)** (time-stretch, pitch is preserved by
  resampling). The context menu selects the mode and the display shows the
  active tag (for example `SYNC 4 BARS [WSOLA]`). **Tonal (phase vocoder)** is
  present in the engine but disabled in the menu while it is still being
  validated.
- The bottom **V/OCT** input transposes sample playback over a ±4 octave range.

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
  outputs up to **Harmony voices** (context menu, 1–4) as polyphonic V/Oct and
  GATE channels. The gate is global and fires on the same transient detector as
  Groove, with detected pitches quantized to semitone. This is a peak-based
  chord detector: it works best with clear, simultaneous notes.
- **GROOVE**: transient detection. Each detected attack emits a short gate
  pulse, while the V/Oct output holds the last detected pitch while the gate is
  open.
- **S&H** adds random pitch jitter to the **V/Oct** output while the converter
  is sounding (gate open or sample playing). The knob scales the jitter
  amplitude and the jitter rate; **PROB** sets the probability that each jitter
  event fires. With **S&H** at 0% the V/Oct output carries the detected pitch
  directly.
- **PROB** sets the probability (0–100%) that a note or transient produces a
  gate. At 0% no gates are emitted; at 100% every event is passed. In **Groove**
  the same probability rolls the transient gate and the pitch jitter.
- **Gate duration** (context menu) sets the onset gate length for
  Melody/Harmony/Groove: from 12 ms up to 2 s, or **Envelope (Melody)** to
  follow the audio level for sustained notes.

The Gate output is 0/10 V. The V/Oct output is relative to C4 and follows the
standard 1 V/octave convention.

## Tips

- Short, clearly pitched samples work best for Melody/Harmony tracking.
- The pitch detector uses YIN over a 4096-sample window (FFT-accelerated), so
  harmonic-rich instruments and sustained low notes track more reliably than
  with plain autocorrelation.
- Sustained low notes (e.g. bass) are tracked too: the window resolves sub-94 Hz
  fundamentals and small (four-semitone) pitch moves.
- Use Groove with drum loops or percussive material.
- If the converter tracks the live input instead of the sample, unplug the
  top audio inputs or wait until the sample finishes playing.
- The module is currently a development build (2.13.4) and is not yet in the
  VCV Library.
