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

```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release
```

See `docs/BUILD.md` for details.

## Status (First ZIP)

This is the **first high-completeness ZIP**. Core engines, data structures, voice management, SIMD foundations, CMake, and GitHub Actions are implemented with real algorithms.  
Full commercial-grade polish, extensive perceptual validation, and every edge-case piano behavior are iterative post-push work.

See `docs/` for architecture and design documents.

## License

See LICENSE file.
