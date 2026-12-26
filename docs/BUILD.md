# Build Instructions

## Requirements
- Windows 10/11 x64
- Visual Studio 2022 (MSVC)
- CMake 3.25+

## Configure & Build
```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
```

## Output
- `build/windows-msvc-release/bin/SampleFreeSynth_Standalone.exe`
- `SampleFreeSynth.vst3` in the generated VST3 bundle output directory

## Notes on Dependencies
- The Windows CI distribution stages the matching MSVC 14.x runtime DLLs
  beside the standalone executable and inside the VST3 architecture directory.
  Keep these app-local runtime files with the binaries when copying or
  installing the instrument.
- Core engines are self-contained (no external DSP libraries).
- The standalone includes a native Win32 window, WinMM MIDI input, and an
  event-driven WASAPI shared-mode output backend. Physical device behavior must
  still be tested on the target Windows system.
- The measurement engine decodes Kontakt NCW (mono/stereo PCM and 32-bit float), PCM/float WAV, WAVE_FORMAT_EXTENSIBLE, AIFF/AIF,
  common AIFC PCM/float encodings, and FLAC. FLAC decoding uses the pinned
  `dr_flac.h` implementation; see `third_party/README.md` for provenance and licensing.
- SFZ/Kontakt mappings resolve relative sample paths against the selected library.
- The host-loadable VST3 processor/controller is built with the Steinberg VST3 SDK 3.8.1.
  The SDK is fetched recursively at a pinned upstream commit (or can be supplied locally
  with `-DSFS_VST3_SDK_ROOT=/path/to/vst3sdk`). The SDK is MIT-licensed; retain its license
  and copyright notices when redistributing SDK code.
