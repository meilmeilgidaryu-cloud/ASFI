# Advanced Sample-Free Instrument Modeling & Synthesis Platform

**Windows x64 | Standalone + VST3**  
**C++20 | Advanced DSP | Measurement Engine | Synthesis Engine**

## Project Goal

A professional virtual instrument that:

- Measures existing sample libraries (WAV, AIFF/AIF, selected AIFC PCM/float, FLAC + SFZ/Kontakt mapping).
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

See `docs/BUILD.md` and `docs/DEVELOPMENT.md` for details.

The Windows CI distribution includes the matching MSVC 14.x runtime files beside
the standalone executable and in the VST3 binary directory. Keep these files
with their binaries when installing or moving the instrument.

## Standalone Interface

The Windows standalone opens in a compact performance workspace (1120 x 780
client area on a typical desktop) with four tabs: **Play**, **Sound**,
**Measurement**, and **Settings**. The Play page includes a three-octave
on-screen piano (C3-B5); click or drag across its keys to play, use the octave
buttons or mouse wheel to shift the displayed range, and click Sustain to latch
the pedal.

The computer keyboard can also play chromatic notes: the lower row
`Z S X D C V G B H N J M` maps one octave, and
`Q 2 W 3 E R 5 T 6 Y 7 U` maps the next. Hold Space for sustain.
F1-F4 switch between the four pages. The Sound page organizes the full
parameter set into envelope, resonance/space, and microphone sections. The
Measurement page provides folder selection, progress, and recent analysis log.
The Settings page lets you select a Windows WASAPI output endpoint, a WinMM
MIDI input, and a polyphony limit of 64, 128, 256, or 384 voices (or use the
custom polyphony slider). The Windows folder picker runs in its own STA thread
so it does not block the audio/UI thread, which is already initialized for
WASAPI COM services. The standalone is built as a Windows GUI-subsystem
application and does not open a console window.

## VST3 Interface

The VST3 editor contains **Play** and **Sound** workspaces. The Play page provides a three-octave C3-B5 virtual keyboard, click-and-drag note entry, octave navigation, sustain latch, and four quick tone controls. The Sound page exposes all 13 VST3 parameters in grouped controls. Parameter gestures call the VST3 edit-controller automation API; virtual keyboard note and pedal events are sent to the processor with VST3 component messages and consumed at the audio block boundary.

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

The Windows measurement input decodes RIFF/WAVE PCM (8/16/24/32-bit) and IEEE float
(32/64-bit), WAVE_FORMAT_EXTENSIBLE PCM/float with speaker-mask-aware mono fold-down,
RF64 files with a ds64 size chunk, big-endian RIFX PCM/float, AIFF/AIFC PCM and float,
and FLAC. When a file uses a codec outside the native decoders, a Windows
Media Foundation Source Reader fallback requests 32-bit float audio and supports
formats exposed by the installed Windows codecs, including common MP3, AAC/M4A,
WMA, and compressed-WAV streams. This compressed-format support is dependent on
the Windows edition and installed media codecs. Audio discovery accepts .wav,
.wave, .rf64, .aif, .aiff, .aifc, .flac, .mp3, .m4a, .aac, .wma, and .mp4
extensions case-insensitively. FLAC decoding uses the pinned single-header
dr_flac implementation under its included Unlicense/MIT-0 terms.

The SFZ measurement mapper accepts multiple opcodes and section tags on one line,
quoted sample paths containing spaces, and inherited `<control>`, `<global>`, and `<group>`
settings for sample paths, velocity layers, group IDs, and articulation. It also
uses the center of a lokey/hikey range when no explicit key center is provided.
This is a measurement-oriented SFZ subset, not a complete SFZ virtual machine:
macros, advanced modulators, controller logic, and arbitrary script features are
not evaluated. Windows/MSVC Debug and Release CI builds and Steinberg VST3 validation
are configured for every main-branch change. CI does not provide a dependable
physical audio endpoint, so WASAPI playback, device changes, MIDI hardware, and
latency still require testing on real Windows hardware.

The project now contains a host-loadable VST3 processor/controller target with MIDI note input,
controller handling, sample-offset parameter automation, mono/stereo rendering, and state save/restore.
The VST3 plugin now provides a native Windows editor with the same dark performance-oriented visual language, a 36-key virtual piano, computer-keyboard note input, octave shifting, sustain, and a dedicated Sound page. All 13 VST3 controls are host-automatable; editor note and pedal actions are passed to the audio processor through a bounded lock-free queue.
Physical DAW/host validation, standalone Windows hardware validation, realtime stress testing,
measurement fixture coverage, and perceptual validation are still required before calling the instrument production-ready.

See `docs/` for architecture, design, and the current development roadmap.

## License

See LICENSE file.


## Velocity, Take, and Mechanical Event Measurements

Each successfully analyzed sustain recording is retained as an independent take
under its MIDI key (21–108), rather than being collapsed into a single averaged
velocity layer. A take records its inclusive MIDI velocity interval (1–127),
measured center velocity, microphone slot, take/Round Robin/group identifiers,
source path, and its own extracted synthesis parameters. The legacy per-key
profile remains available as a compatibility summary for the current voice
renderer.

Velocity provenance is explicit. SFZ `lovel`/`hivel` ranges are retained as
source-defined MIDI velocity bounds. When a mapped SFZ region omits velocity
bounds or microphone position, matching physical filenames can supply those
missing hints. Filename tags such as `vel64`, `layer_3`, or dynamic markings
such as `mf` are stored as inferred hints, not represented as exact physical
velocity measurements. When no mapping is present, the take
is marked unmapped, its measured-velocity field remains zero (unmeasured), and
its analysis interval retains the full 1–127 fallback range; the software does
not claim that the sample was recorded at every velocity in that range.

Release, hammer/action, damper, sustain-pedal, soft-pedal, staccato, harmonic,
and other mechanical recordings are kept as separate event records. Their
source identity and audio feature measurements are persisted independently.
Pitch-bearing event recordings can additionally retain partial, envelope,
inharmonicity, and decay analysis. The analysis now separates onset delay from
attack rise time, estimates eight frequency-band decay slopes, and identifies
non-harmonic resonance candidates. Per-key body-mode candidates are stored
with the take; frequencies recurring across multiple independent note/take
analyses are promoted into the instrument-level soundboard-mode profile. Each
candidate's Q is estimated from its local half-power bandwidth, and its decay
time is fitted from its post-peak spectral envelope.

Instrument profile binary format v2 persists the new take/event data and the
per-microphone key data. The loader continues to accept v1 profiles and
populates their original single-key representation.

WAV and AIFF decoders accumulate front-left/front-right energy statistics
alongside the mono analysis signal without retaining duplicate channel buffers. Per-key stereo position is derived from the left/right
energy balance; width is derived from the side-to-mid energy ratio. Resonance
modes are spectral estimates from the available sample recordings, not
calibrated measurements from a dedicated impulse-response capture. Other
decoder paths (including FLAC and Media Foundation fallback) do not yet expose
stereo channels and therefore leave the stereo-measurement flag unset.
Sample-library event labels also do not provide raw MIDI pedal-controller
curves or note-off controller velocities; those require separate captured
MIDI/audio event recordings. These limits remain visible rather than being
filled with inferred values.
