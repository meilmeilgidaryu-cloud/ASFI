# Advanced Sample-Free Instrument Modeling & Synthesis Platform

**Windows x64 | Standalone + VST3**  
**C++20 | Advanced DSP | Measurement Engine | Synthesis Engine**

## Project Goal

A professional virtual instrument that:

- Measures existing sample libraries (WAV, AIFF/AIF, selected AIFC PCM/float, FLAC, Kontakt NCW + SFZ/Kontakt filename mapping).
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
scrollable/copyable analysis log. The Settings page lets you select a Windows audio output endpoint,
WASAPI Shared or WASAPI Exclusive mode, sample rates (44.1, 48, 88.2, or
96 kHz), and buffer sizes (64 through 6912 frames), as well as a WinMM MIDI
input and a polyphony limit of 64, 128, 256, or 384 voices (or use the custom
polyphony slider). Shared mode negotiates the closest endpoint-supported
IAudioClient3 period where available; exclusive mode requests the selected
sample rate and buffer duration. The active rate and frame count are shown
separately from the requested settings. Unsupported changes restore the
previous working configuration. An ASIO backend is not included in this build.

The Presets page lists the built-in default and saved measured instruments.
Select a tone and use **LOAD SELECTED PRESET** to activate it. Any saved
measured preset, including the **VCSL Kawai Grand** factory tone, can be
deleted from the list or with the Delete key after confirmation; the built-in
Default Acoustic Piano is protected. Presets live in
`%LOCALAPPDATA%\\ASFI\\Presets`. Deleting a saved file does not stop an
instrument that is already loaded into memory; load another preset to change
the active tone. See `docs/FACTORY_PRESETS.md` for factory import and VCSL
provenance details.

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

The standalone now has an event-driven WASAPI renderer supporting shared mode and
exclusive mode. It validates the requested endpoint format, negotiates shared-mode periods
through IAudioClient3 when available, and requests an exclusive-mode duration based on the
selected buffer size. If an endpoint rejects a requested configuration, the standalone restores
the previous working configuration. Output conversion supports the endpoint's float/PCM mix
representation. It also opens native Windows WinMM MIDI inputs and decodes Note On, Note Off,
Control Change, and Pitch Bend messages. MIDI and GUI events are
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

## Acoustic Analysis Precision and Performance

The measurement path now performs a weighted log-domain fit of multi-stage
amplitude decay, estimates tuning and stiff-string inharmonicity jointly from
the measured lower partials, and measures the decay rate of each partial from
its own time-frequency ridge. CQT peaks are further refined against the
original transient measurement buffer with a bounded continuous-frequency
search. HPSS median filtering reuses scratch storage instead of allocating a
temporary vector for each spectrogram cell.

The synthesis path consumes the measured per-partial damping and combines
per-key body modes with non-duplicate instrument-wide modes. The modal merge
uses fixed-capacity storage and does not allocate a temporary container on the
Note On path. Measurement audio is used transiently; the instrument remains
algorithmic and does not retain or replay PCM samples.

These improvements increase numerical consistency and reduce avoidable memory
overhead, but they do not establish universal 100% physical reconstruction.
Complete characterization still depends on accessible source material covering
every required key, MIDI velocity, take/round-robin, articulation, microphone,
pedal state, and release/mechanical event. Unsupported or unavailable source
data must remain explicitly unmeasured rather than being fabricated.

SFZ region pitch offsets are also retained during measurement: `tune` (cents)
and `transpose` (semitones) are converted into the measured key/Take pitch and
body-mode frequencies. The source waveform's raw measured pitch remains the
basis for the analysis; the SFZ playback offset is applied only after analysis,
so a mapping correction is not mistaken for a physical measurement.

### Anti-whistle synthesis safeguards

The partial tracker now rejects isolated peaks outside the expected
stiff-string harmonic envelope before they can become independent oscillators.
Body resonances are retained only when the measured tail is demonstrably
decaying; invalid, rising, near-undamped, or high-frequency candidates are
discarded. The runtime modal bank has fixed capacity, bounded frequency/Q/
decay/gain ranges, and a normalized total modal gain. Modal excitation is
kept as a subtle body contribution instead of a bank of loud independent
sinusoidal tones.

A synthetic preset-render regression checks finite output, bounded peak level,
and rejection of injected ultrasonic and non-decaying modes. This prevents
known classes of electronic whistles; it does not replace listening tests with
real instruments and all supported sample-rate / velocity / pedal conditions.
