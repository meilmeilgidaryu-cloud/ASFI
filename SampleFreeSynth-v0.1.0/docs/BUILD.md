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
- Full WASAPI streaming, JUCE GUI, and VST3 plugin packaging will pull
  JUCE / VST3 SDK via FetchContent or submodule in a later commit.
- Current ZIP already contains the complete processing logic that those
  wrappers will call.
