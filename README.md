# Advanced Sample-Free Instrument Modeling & Synthesis Platform

**Windows x64 | Standalone + VST3**  
**C++20 | Advanced DSP | Measurement Engine | Synthesis Engine**

## Project Goal

A professional virtual instrument that:

- Measures existing sample libraries (WAV/AIFF/FLAC + mapping)
- Extracts mathematical instrument models (no PCM retained)
- Synthesizes sound in real-time using pure algorithmic DSP only
- Never plays back samples, wavetables, grains, or recorded audio

First target instrument: **88-key Acoustic Piano**  
Architecture is instrument-agnostic (guitar, strings, winds, percussion, organ expandable via Instrument Profile).

## Core Principles

1. **Measurement Engine** – Fixed, universal analysis pipeline (CQT/VQT, HPSS, Partial Tracking, Inharmonicity, Multi-stage Decay, Noise statistics, Modal analysis, etc.)
2. **Synthesis Engine** – Fixed, universal pure-DSP engine (Harmonic Additive + Complex Resonator Bank + Digital Waveguide + Modal Resonator + Procedural Exciter + Sympathetic Resonance + Mechanical Noise + FDN)
3. **Instrument Profile** – All instrument character stored as numerical parameters only
4. No sample playback of any kind during performance

## Build Requirements

- Windows 10/11 x64
- Visual Studio 2022 (MSVC)
- CMake 3.24+
- GitHub-hosted `windows-2022` runner for CI

## Building

Windows (Visual Studio 2022):

```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
ctest --preset windows-msvc-release -C Release
```

Cross-platform core/standalone smoke build (for example, Linux):

```bash
cmake -S . -B build -DSFS_BUILD_STANDALONE=ON -DSFS_ENABLE_AVX2=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

See `docs/BUILD.md` and `docs/DEVELOPMENT.md` for details.

## Development Status

This repository starts from the v0.1.0 project archive. The first development pass has
removed several compile blockers, restored the missing scalar voice-rendering path,
fixed a dangling `KeyProfile` reference in `VoiceManager`, and enabled CTest-based smoke tests.
The non-Windows standalone build and the core/voice smoke test pass in the current
Linux/GCC validation environment. Windows/MSVC CI and real audio-device operation still
need verification on a Windows runner.

The project is an evolving prototype, not yet a production-ready commercial instrument.
In particular, full WASAPI streaming, a real MIDI input callback, a complete GUI, a host-loadable
VST3 wrapper, and broader perceptual validation remain development work.

See `docs/` for architecture, design, and the current development roadmap.

## License

See LICENSE file.
