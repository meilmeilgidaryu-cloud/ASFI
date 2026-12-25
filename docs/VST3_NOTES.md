# VST3 Integration

## Build target

The repository now builds a real VST3 instrument bundle through the official
Steinberg VST3 SDK 3.8.1. The SDK is pinned to commit
`3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96` and fetched recursively by CMake.
A local recursive checkout can be supplied with `SFS_VST3_SDK_ROOT`.

Configure and build on Windows 10/11 x64 with Visual Studio 2022 (MSVC):

```powershell
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --config Release
ctest --preset windows-msvc-release --build-config Release
```

The VST3 bundle contains a native `IAudioProcessor` and `IEditController`.
It registers stereo instrument output and a 16-channel MIDI event input. Note
On, Note Off, sustain pedal, all-notes-off, and pitch bend events are forwarded
to the shared synthesis engine. Host parameter changes are processed at their
sample offsets for thirteen controls: master volume, brightness, reverb,
sympathetic resonance, attack/decay/release time, inharmonicity, tuning offset, resonator mix, hammer and mechanical noise, and stereo width. The processor
accepts 32-bit floating-point audio, handles arbitrary host block sizes by
splitting them into the engine's bounded block size, and saves/restores all
thirteen parameters.

The editor currently returns no custom view; hosts can display their generic
parameter editor. A dedicated editor is a separate remaining task.

## Licensing and validation

Steinberg states that VST SDK 3.8.x is under the MIT License and that its terms
must be followed when redistributing SDK code. The build fetches the upstream SDK
rather than copying it into this repository. See the [official VST3 SDK repository](https://github.com/steinbergmedia/vst3sdk)
for the current license and usage requirements.

Compile CI is necessary but not sufficient. Before release, run the SDK's VST3
validator and load the generated bundle in supported Windows VST3 hosts/DAWs.
Validate MIDI, parameter automation, state restore, mono/stereo output, and
block sizes under real Windows playback.
