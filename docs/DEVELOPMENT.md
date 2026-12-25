# Development Plan

## Baseline established

- C++20 project with Core, DSP, Measurement, Synthesis, VoiceManager, audio, and standalone targets.
- Remove duplicate `clamp`/`lerp` definitions that prevented `sfs_core` from compiling.
- Guard AVX2-only alignment kernels so scalar builds do not require AVX intrinsics.
- Add the missing single-sample voice renderer and share it between scalar and block rendering.
- Keep each active voice's `KeyProfile` in stable `VoiceManager` storage; the previous local temporary left `Voice` with a dangling pointer.
- Store cache-line-padded atomic worker counters in a non-relocating array.
- Add `SFS_BUILD_TESTS`, a CTest smoke-test target, and Linux/Windows CI test steps.
- Implement an event-driven WASAPI shared-mode render path, honor the selected endpoint ID, detect the endpoint mix sample rate, and convert common extensible float/PCM formats.
- Initialize the synthesis engine at the actual WASAPI mix rate before starting its render thread.
- Implement WinMM MIDI input open/close and decode Note On, Note Off, Control Change, and Pitch Bend messages.
- Route hardware MIDI, GUI keyboard input, and audio-to-UI note visuals through separate SPSC queues; publish audio meters through atomics.
- Apply GUI engine parameters on the audio callback at block boundaries.
- Move the fixed-capacity voice arrays to the heap and prepare all voice slots during setup so polyphony changes do not prepare new voices on the audio thread.

## Next development milestones

1. **Physical Windows hardware validation:** test the WASAPI stream on real endpoints, including device removal/recovery, sample formats, underruns, shutdown, latency, and selected-device switching.
2. **MIDI behavior:** verify pitch-bend range, multiple channels and controllers on real hardware, handle input-device disconnects, and add hardware-independent raw-message decoder tests.
3. **Measurement correctness:** broaden WAV/AIFF/AIFC/FLAC fixture coverage, SFZ/Kontakt mapping edge cases, deterministic profile round-trips, and numerical reference tests.
4. **Realtime safety:** audit allocations, locks, and unbounded operations in the audio callback. Current voice selection, mic blending, sympathetic-resonance updates, and parallel rendering still need a measured RT-safety pass.
5. **Instrument UI and plugin host:** complete the standalone interaction layer, add a custom VST3 editor, and validate the processor/controller in Steinberg's VST3 validator and real DAWs.
6. **Perceptual validation:** compare measured profiles and synthesized output across register, velocity, pedal, release, and microphone blends.

Recent GitHub Actions runs have passed on Linux/GCC and Windows/MSVC Debug and Release configurations. Those CI jobs validate compilation and smoke tests; they do not replace physical audio/MIDI device testing.

## Local validation

Portable smoke build:

```bash
cmake -S . -B build -DSFS_BUILD_STANDALONE=ON -DSFS_BUILD_VST3=ON -DSFS_ENABLE_AVX2=OFF -DSFS_ENABLE_AVX512=OFF -DSFS_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows/MSVC release build:

```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
ctest --preset windows-msvc-release --build-config Release
```

The Linux build validates the VST3 module and portable code paths. It does not validate WASAPI, Win32 UI,
MSVC-specific SIMD code generation, or runtime behavior in a real plugin host.
