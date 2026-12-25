# Architecture Overview – SampleFreeSynth v0.1.0

## Philosophy

- **Measurement Engine** (instrument-agnostic) → numerical Instrument Profile only
- **Synthesis Engine** (instrument-agnostic) → pure realtime DSP, zero sample playback
- All instrument character lives in the Profile data

## Current Implemented Modules

### Core
- Types, Math, SIMD detection
- InstrumentProfile (serialize + default 88-key piano with realistic inharmonicity curve)

### DSP
- Complex Resonator / ResonatorBank
- Digital Waveguide
- ModalBank
- FDN Reverb (4-line energy-preserving)
- Pink Noise + Xoshiro128
- Oscillator (phasor)

### Synthesis
- Voice (partials + modal + waveguide + mechanical noise + residual)
- Sympathetic Resonance (pedal-aware)
- Mechanical Noise (key-on / key-off / pedal)

### Voice Manager
- Up to 384 voices
- Quietest-voice stealing
- Sustain pedal
- Sympathetic injection

### Measurement
- AnalysisPipeline (envelope → attack/decay + simplified spectral peaks)
- InharmonicityEstimator
- DecayFitter
- MeasurementEngine (note → KeyProfile)

### Audio / MIDI
- WasapiDevice (enumeration + offline processing path; full streaming next)
- MidiHandler (enumeration + injection API)

### Standalone
- Headless demo that exercises the full chain (note on → synthesis → reverb)

## Still Planned / Next Iterations
- Full high-resolution CQT/VQT + HPSS
- Complete WASAPI Shared/Exclusive streaming thread
- Real Windows MIDI input callback
- GUI (JUCE or native)
- VST3 wrapper
- More extensive unit/integration tests
- Preset browser + Measurement Studio UI

## Build
```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release
```
