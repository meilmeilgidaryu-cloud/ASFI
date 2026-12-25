# Development Plan

## Baseline established

- C++20 project with Core, DSP, Measurement, Synthesis, VoiceManager, audio, and standalone targets.
- Remove duplicate `clamp`/`lerp` definitions that prevented `sfs_core` from compiling.
- Guard AVX2-only alignment kernels so scalar builds do not require AVX intrinsics.
- Add the missing single-sample voice renderer and share it between scalar and block rendering.
- Keep each active voice's `KeyProfile` in stable `VoiceManager` storage; the previous local temporary left `Voice` with a dangling pointer.
- Store cache-line-padded atomic worker counters in a non-relocating array.
- Add `SFS_BUILD_TESTS`, a CTest smoke-test target, and Windows/MSVC CI test steps.
- Implement an event-driven WASAPI shared-mode render path, honor the selected endpoint ID, detect the endpoint mix sample rate, and convert common extensible float/PCM formats.
- Initialize the synthesis engine at the actual WASAPI mix rate before starting its render thread.
- Implement WinMM MIDI input open/close and decode Note On, Note Off, Control Change, and Pitch Bend messages.
- Route hardware MIDI, GUI keyboard input, and audio-to-UI note visuals through separate SPSC queues; publish audio meters through atomics.
- Apply GUI engine parameters on the audio callback at block boundaries.
- Move the fixed-capacity voice arrays to the heap and prepare all voice slots during setup so polyphony changes do not prepare new voices on the audio thread.
- Add a native Windows VST3 editor with Play/Sound pages, a 36-key virtual piano, computer-keyboard notes, octave selection, sustain, and all 13 host-automatable controls.
- Route editor note and sustain events through VST3 controller/processor messaging into a bounded SPSC queue consumed on the audio thread.

## Measurement profile v2 progress

- Retain each analyzed source take independently at each MIDI key and velocity.
- Preserve SFZ `lovel`/`hivel` bounds as exact mappings; merge matching filename velocity and microphone hints only when the SFZ region leaves those values unspecified.
- Store take index, Round Robin index, group, microphone slot, source file, and take-local synthesis parameters.
- Keep note-release, hammer/action, damper, sustain-pedal, soft-pedal, staccato, harmonic, and mechanical-noise events as separate profile records.
- Separate note onset delay from attack rise time, estimate eight frequency-band decay slopes, and detect non-harmonic modal peaks with local Q and decay estimates.
- Serialize take, event, per-microphone, noise, and soundboard data in profile format v2 while retaining v1 profile loading.

The take/event model is now committed on `feature/velocity-take-event-profiles`. The legacy per-key profile remains the playback compatibility layer. WAV and AIFF now accumulate front-left/front-right energy statistics for per-key stereo position and width measurements without duplicate PCM buffers; stereo extraction from FLAC and Media Foundation fallback remains pending. Resonance estimates are not impulse-response calibrated. Unmapped velocity centers remain zero (unmeasured), with a 1–127 fallback analysis interval. Event sample tags do not replace raw MIDI controller capture.

## Next development milestones

1. **Physical Windows hardware validation:** test the WASAPI stream on real endpoints, including device removal/recovery, sample formats, underruns, shutdown, latency, and selected-device switching.
2. **MIDI behavior:** verify pitch-bend range, multiple channels and controllers on real hardware, handle input-device disconnects, and add hardware-independent raw-message decoder tests.
3. **Measurement correctness:** broaden WAV/AIFF/AIFC/FLAC fixture coverage, SFZ/Kontakt mapping edge cases, deterministic profile round-trips, and numerical reference tests.
4. **Realtime safety:** audit allocations, locks, and unbounded operations in the audio callback. Current voice selection, mic blending, sympathetic-resonance updates, and parallel rendering still need a measured RT-safety pass.
5. **Instrument UI and plugin host:** validate the completed standalone and native VST3 editors in real DAWs, confirm keyboard focus and resizing behavior, and check host automation/preset restoration.
6. **Perceptual validation:** compare measured profiles and synthesized output across register, velocity, pedal, release, and microphone blends.

The supported CI matrix is Windows/MSVC Debug and Release on GitHub-hosted Windows runners. CI validates compilation, unit tests, and VST3 packaging; it does not replace physical audio/MIDI device testing.

## Local validation

Windows 10/11 x64 with Visual Studio 2022 (MSVC):

```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
ctest --preset windows-msvc-release --build-config Release
```

All supported builds target Windows 10/11 x64. Physical WASAPI endpoint behavior, Win32 UI interaction,
MSVC SIMD code generation, and runtime behavior in a real plugin host still require validation on Windows.
