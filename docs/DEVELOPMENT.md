# Development Plan

## Baseline established

- C++20 project with Core, DSP, Measurement, Synthesis, VoiceManager, audio, and standalone targets.
- Remove duplicate `clamp`/`lerp` definitions that prevented `sfs_core` from compiling.
- Guard AVX2-only alignment kernels so scalar builds do not require AVX intrinsics.
- Add the missing single-sample voice renderer and share it between scalar and block rendering.
- Keep each active voice's `KeyProfile` in stable `VoiceManager` storage; the previous local temporary left `Voice` with a dangling pointer.
- Store cache-line-padded atomic worker counters in a non-relocating array.
- Add `SFS_BUILD_TESTS`, a CTest smoke-test target, and Linux/Windows CI test steps.

## Next development milestones

1. **Windows audio runtime:** implement and verify the WASAPI shared/exclusive streaming lifecycle, device changes, underrun handling, and shutdown safety.
2. **MIDI input:** connect native Windows MIDI events to the existing event injection path, including sustain and controller handling.
3. **Measurement correctness:** add WAV/AIFF test fixtures, parser/measurement edge cases, deterministic profile round-trips, and numerical reference tests.
4. **Realtime safety:** audit allocations, locks, and unbounded operations in the audio callback; measure worst-case block time at supported polyphony.
5. **Instrument UI and plugin host:** complete the standalone interaction layer and add a real VST3 processor/controller wrapper with host validation.
6. **Perceptual validation:** compare measured profiles and synthesized output across register, velocity, pedal, release, and microphone blends.

## Local validation

Portable smoke build:

```bash
cmake -S . -B build -DSFS_BUILD_STANDALONE=ON -DSFS_ENABLE_AVX2=OFF -DSFS_ENABLE_AVX512=OFF -DSFS_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows/MSVC release build:

```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
ctest --preset windows-msvc-release --build-config Release
```

The Linux build validates portable code paths only. It does not validate WASAPI, Win32 UI,
MSVC-specific SIMD code generation, or plugin-host integration.
