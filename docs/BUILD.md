# Build Instructions

## Requirements
- Windows 10/11 x64
- Visual Studio 2022 (MSVC)
- CMake 3.24+

## Configure & Build
```bash
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release
```

## Output
- `build/windows-msvc-release/bin/SampleFreeSynth_Standalone.exe`

## Notes on Dependencies
- Core engines are self-contained (no external DSP libraries).
- The standalone includes a native Win32 window, WinMM MIDI input, and an
  event-driven WASAPI shared-mode output backend. Physical device behavior must
  still be tested on the target Windows system.
- The VST3 processor/controller and plugin packaging are not complete. A
  host-loadable VST3 target will require a real plugin wrapper and the VST3 SDK
  (or a framework such as JUCE).
