# Advanced Sample-Free Instrument Modeling & Synthesis Platform

**Windows x64 | Standalone + VST3**  
**C++20 | Advanced DSP | Measurement Engine | Synthesis Engine**

## Project Goal

A professional virtual instrument that:

- Measures existing sample libraries (WAV, AIFF/AIF, selected AIFC PCM/float + SFZ/Kontakt mapping). FLAC decoding is not included yet.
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
- CMake 3.25+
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
cmake -S . -B build -DSFS_BUILD_STANDALONE=ON -DSFS_BUILD_VST3=ON -DSFS_ENABLE_AVX2=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

See `docs/BUILD.md` and `docs/DEVELOPMENT.md` for details.

## Development Status

This repository is based on the `ASFI-v0.1.0-initialized.zip` source baseline. The initial
stabilization pass fixes the CMake targets, Windows MIDI character handling, Win32 mouse
coordinate macros, and the Windows stack overflow caused by the large voice arrays.
A scalar and block voice-rendering path, stable per-voice key storage, and CTest smoke tests
are included.

The standalone now has an event-driven WASAPI shared-mode renderer with endpoint mix-format
detection and float/PCM output conversion. It also opens native Windows WinMM MIDI inputs and
decodes Note On, Note Off, Control Change, and Pitch Bend messages. MIDI and GUI events are
routed through separate single-producer/single-consumer queues; GUI model updates are handed
back to the UI thread. The synthesis engine is prepared at the endpoint's actual sample rate
before the audio thread starts.

The portable measurement input now decodes RIFF/WAVE PCM and IEEE float, WAVE_FORMAT_EXTENSIBLE
PCM/float, AIFF PCM, and common AIFC PCM/float encodings. FLAC is discovered by some third-party
metadata tools but is not yet decoded by this built-in reader. Linux/GCC and Windows/MSVC
Debug/Release CI builds and Steinberg VST3 validation are configured for every main-branch change. CI does not provide a dependable physical audio endpoint, so WASAPI playback,
device changes, MIDI hardware, and latency still require testing on real Windows hardware.

The project now contains a host-loadable VST3 processor/controller target with MIDI note input,
controller handling, sample-offset parameter automation, mono/stereo rendering, and state save/restore.
The VST3 editor currently relies on the host's generic parameter view; a custom editor is not included.
Physical DAW/host validation, standalone Windows hardware validation, realtime stress testing,
measurement fixture coverage, and perceptual validation are still required before calling the instrument production-ready.

See `docs/` for architecture, design, and the current development roadmap.

## License

See LICENSE file.
