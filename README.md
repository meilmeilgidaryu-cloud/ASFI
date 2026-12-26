# Advanced Sample Instrument Modeling & Hybrid Synthesis Platform

**Windows x64 | Standalone + VST3**  
**C++20 | Advanced DSP | Measurement Engine | Synthesis Engine**

## Project Goal

A professional Windows virtual instrument that:

- Measures source libraries (WAV, AIFF/AIF, selected AIFC PCM/float, FLAC + SFZ/Kontakt mapping).
- Preserves measured note, velocity, round-robin, microphone, and event mappings.
- Plays original PCM recordings for measured zones, with algorithmic DSP for modeled fallback, resonance, and instruments without source zones.
- Keeps decoding and sample loading outside the real-time audio callback.

First target instrument: **88-key Acoustic Piano**  
Architecture is instrument-agnostic (guitar, strings, winds, percussion, organ expandable via Instrument Profile).

## Core Principles

1. **Measurement Engine** – CQT/VQT, HPSS, partial tracking, inharmonicity, multi-stage decay, stereo analysis, and acoustic-event profiling.
2. **PCM/Hybrid Synthesis Engine** – Original note recordings are the primary source where a measured Take exists; DSP supplies modeled fallback, resonances, and supporting behavior.
3. **Instrument Profile** – Stores numeric acoustic models and portable source-Take references; runtime PCM is loaded into immutable memory assets before publication to the audio thread.
4. **Real-time safety** – No disk reads, sample decoding, heap allocation, or shared-pointer ownership changes in the audio callback.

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
client area on a typical desktop) with five tabs: **Play**, **Sound**,
**Measurement**, **Settings**, and **Presets**. The Play page includes a
three-octave on-screen piano (C3-B5); click or drag across its keys to play,
use the octave buttons or mouse wheel to shift the displayed range, and click
Sustain to latch the pedal.

The computer keyboard can also play chromatic notes: the lower row
`Z S X D C V G B H N J M` maps one octave, and
`Q 2 W 3 E R 5 T 6 Y 7 U` maps the next. Hold Space for sustain.
F1-F5 switch between the five pages. The Sound page organizes the full
parameter set into envelope, resonance/space, and microphone sections. The
Measurement page provides folder selection, detailed progress, and a complete
scrollable/copyable analysis log. The Settings page lets you select a Windows
WASAPI output endpoint, a WinMM MIDI input, and a polyphony limit of 64, 128,
256, or 384 voices (or use the custom polyphony slider).

The Presets page lists the built-in default and saved measured instruments.
Select a tone and use **LOAD SELECTED PRESET** to activate it. Measured PCM
content is prepared on a background loader before the preset is handed to the
audio thread. For **VCSL Kawai Grand**, download the separate
`ASFI-Kawai-Grand-Sample-Content` artifact and extract its `Samples` folder
beside `SampleFreeSynth_Standalone.exe`. The required folder is
`Samples/VCSL Kawai Grand`; without it the Kawai factory preset reports a
missing-content error instead of silently playing the synthetic model. Any
saved measured preset can be deleted after confirmation; the built-in Default
Acoustic Piano is protected. Presets live in
`%LOCALAPPDATA%\\ASFI\\Presets`. Deleting a saved file does not stop an
instrument already loaded into memory. See `docs/FACTORY_PRESETS.md` for
installation details and VCSL provenance.

The Windows folder picker runs in its own STA thread so it does not block the
audio/UI thread, which is already initialized for WASAPI COM services. The
standalone is built as a Windows GUI-subsystem application and does not open
a console window.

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
quoted and unquoted sample paths containing spaces (including VCSL Kawai paths), and inherited `<control>`, `<global>`, and `<group>`
settings for sample paths, velocity layers, group IDs, and articulation. It also
uses the center of a lokey/hikey range when no explicit key center is provided.
This is a measurement-oriented SFZ subset, not a complete SFZ virtual machine:
macros, advanced modulators, controller logic, and arbitrary script features are
not evaluated.

Measurement profiles now retain independent sample Takes for every mapped note and
microphone, outside the real-time key records. Explicit SFZ `lovel`/`hivel` regions
and explicitly numbered filename velocity tags are stored as integer MIDI velocity
ranges (1–127); numbered `velNN` tags are exact velocity points. Round-robin and
group identifiers remain separate Takes. When explicit velocity coverage has gaps,
all 127 MIDI input values resolve to the nearest measured velocity layer, while a
per-velocity flag distinguishes directly covered/measured values from nearest-layer
fallbacks. Unlabelled or descriptive-only velocity layers are preserved as Takes
but are not used to invent velocity coverage.

The analysis also records onset/attack and envelope estimates, frequency-band decay,
stereo pan/width/correlation and inter-channel delay, plus candidate non-harmonic
body-resonance modes. Dedicated recordings named as key press/release, hammer,
action, damper, pedal-down/up, or mechanical events are analyzed into separate event
profiles. Those event fields remain unmeasured when the library does not contain
matching recordings.

Microphone make/type, position, orientation, azimuth/elevation direction, and
distance are captured only when provided by SFZ opcodes or recognizable
file/folder annotations. Relative latency and frequency-response curves are
estimated by comparing matching note, velocity, round-robin and group recordings
across mic positions; they are sample-derived comparisons, not calibrated physical
measurements or anechoic microphone specifications. The profile format is version 2
and continues to read version-1 profiles.

Windows/MSVC Debug and Release CI builds and Steinberg VST3 validation are configured
for every main-branch change. CI does not provide a dependable physical audio
endpoint, so WASAPI playback, device changes, MIDI hardware, and latency still
require testing on real Windows hardware.

The project now contains a host-loadable VST3 processor/controller target with MIDI note input,
controller handling, sample-offset parameter automation, mono/stereo rendering, and state save/restore.
The VST3 plugin now provides a native Windows editor with the same dark performance-oriented visual language, a 36-key virtual piano, computer-keyboard note input, octave shifting, sustain, and a dedicated Sound page. All 13 VST3 controls are host-automatable; editor note and pedal actions are passed to the audio processor through a bounded lock-free queue.
Physical DAW/host validation, standalone Windows hardware validation, realtime stress testing,
measurement fixture coverage, and perceptual validation are still required before calling the instrument production-ready.

See `docs/` for architecture, design, and the current development roadmap.

## License

See LICENSE file.
