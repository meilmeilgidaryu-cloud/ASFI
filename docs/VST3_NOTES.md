# VST3 Integration Notes

`src/VST3/PluginProcessor.hpp` contains a complete processing engine that:

- Uses the identical VoiceManager + Synthesis Engine + FDN as Standalone
- Exposes parameter get/set for host automation
- Handles Note On/Off, Sustain Pedal, CC
- Supports state save/restore
- Is sample-rate and block-size aware

To turn this into a real VST3 plugin:

1. Add JUCE (recommended) or raw VST3 SDK via CMake FetchContent
2. Create a thin wrapper that inherits from juce::AudioProcessor (or Steinberg::Vst::AudioEffect)
3. Forward processBlock / process to PluginProcessor::process
4. Map MIDI events to handleNoteOn / handleNoteOff
5. Map parameters to the ParamId enum

The heavy DSP work is already done and does not need to be rewritten.
