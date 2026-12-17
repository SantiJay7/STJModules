# STJ

Collection of modules for VCV Rack 2 by STJ (Santi Jay) — https://github.com/SantiJay7

## Manuals

- [Manual index](MANUALS.md)
- [SampleGate manual](MANUAL_SampleGate.md)
- [Wizar Matrix manual](MANUAL.md)

## Modules

### Balatube (`Balatube`)
Physically-modeled percussion voice: MATERIAL sweeps from balafon / marimba bar (wood) to a closed-pipe PVC tube (odd harmonics 1:3:5…). Six-mode modal resonator, jet flanger, overdrive/crunch, full per-knob CV, stereo external-audio processing bus.

### Wizar Matrix (`wizarkeyboard`)
Keyboard mapper: 46 assignable keys, momentary/toggle, fader/knob with height & velocity (0–60s), Morse and Random modes, 3-unit expander, localized overlay. Full guide: [MANUAL.md](MANUAL.md).

### Membrane (`Membrane`)
Morphing modal drum: MATERIAL slides from a double leather patch to a plastic patch. 4 voices with a per-channel rotor, stereo out, Exciter for the attack and Harmonics for saturation.

### SampleGate (`SampleGate`)
18 HP sampler/player and audio-to-CV converter. Records up to 30 seconds or loads a WAV, with start/end markers, one-shot/loop, reverse playback, non-destructive normalize, per-pass audio fades, CV-only transpose, real S&H input, and Melody/Harmony/Groove pitch and gate extraction. Tempo sync uses varispeed, pitch-preserving WSOLA or the Slice engine with editable onset markers; Slice+Groove turns captured slices into a sequenced, staircase-pitch template. FREEZE captures one loop cycle as a CV template (up to 16 bars) that plays back in sync with the sample, with a note corrector, group editing, undo/redo and temporal snap. Full guide: [MANUAL_SampleGate.md](MANUAL_SampleGate.md).

## Build

```bash
make -j$(nproc)
```

## Install

Copy `plugin.so`, `plugin.json`, `res/` to `~/.local/share/Rack2/plugins-lin-x64/STJ/`

## License

GPL-3.0-or-later
