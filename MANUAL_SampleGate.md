# SampleGate Manual

Sampler/player of WAV files that converts audio to V/Oct and Gate.

## Usage

- Drag a `.wav` file onto the module panel to load it.
- Right-click module → `Load WAV file` (opens OS file dialog).
- Trigger a sample with the **Gate/Trigger** input or **Clock** input, or send a trigger into **V/Oct** for pitch control.
- Outputs:
  - **Audio L/R**: sample playback.
  - **Gate**: playback state (1 while playing).
  - **V/Oct**: estimated pitch of the input audio or loaded sample.

## Panel

- **LENGTH**: future playback length control.
- **LOOP**: future loop toggle.
- **FREEZE**: future freeze state (MVP: stored in patch).
- "Drag WAV here" hint.

## Future phases

- External sample library browsing/caching.
- Pitch shift and time stretching with Harmonic/Melodic/Rhythmic modes.
- Probability/variation and quantization.
