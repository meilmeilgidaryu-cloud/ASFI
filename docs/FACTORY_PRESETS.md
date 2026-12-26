# Factory and user presets

ASFI stores measured instruments as numeric `.sfsp` profiles. The live engine
loads these profiles into its synthesis model; the original WAV files are not
used for playback and are not shipped with the preset package.

## VCSL Kawai Grand

The Windows Release workflow checks out the pinned VCSL `sfz` source revision
and measures only:

- `Chordophones/Zithers/Grand Piano, Kawai.sfz`
- `Chordophones/Zithers/Grand Piano, Kawai/`

The build runs the same ASFI measurement engine used by Measurement Studio,
then saves and reloads `FactoryPresets/VCSL Kawai Grand.sfsp` to verify the
profile serialization before packaging. The original VCSL WAV samples are temporary build inputs and are not
included in the distributable. The Release verification renders selected notes
through the algorithmic synthesizer only to calculate finite-value, RMS, and
velocity-dynamic checks in transient buffers. It does not write, retain, cache,
or package a synthesized WAV preview or any other audio asset.

VCSL is released under CC0 1.0 Universal. See
`third_party/VCSL-KAWAI-NOTICE.txt` for the source revision and provenance.

## Preset location and lifecycle

On first launch, the standalone copies the packaged factory `.sfsp` profiles
into the current user's:

`%LOCALAPPDATA%\ASFI\Presets`

The built-in **Default Acoustic Piano** is always available and cannot be
deleted. All saved measured presets, including **VCSL Kawai Grand**, can be
selected and loaded from the **PRESETS** page (F5). Select an entry and use
**DELETE PRESET** or the Delete key; ASFI asks for confirmation before
removing the saved profile file.

Deleting a preset removes its saved file from the user's preset folder. It does
not interrupt the sound of a profile that is already loaded in memory. Switch
to another preset to change the active sound. The one-time factory import
marker is intentionally retained after deletion, so a deleted factory preset
is not silently reinstalled on the next application launch. A fresh user
preset folder or explicit reinstall restores the packaged factory copy.

Measured instruments are saved automatically after a successful measurement.
A new VCSL Kawai measurement replaces the prior VCSL Kawai Grand preset;
other measured libraries receive unique preset names to avoid overwriting
existing saved tones.
