# Factory and user presets

ASFI stores the measured acoustic model and portable source-Take paths in
numeric `.sfsp` profiles. Original source recordings are packaged separately
from the small Windows application release. At preset load, the standalone
preloads PCM into immutable memory assets on a background thread before
publishing the profile to the real-time audio engine. The audio callback never
opens files or decodes audio.

## VCSL Kawai Grand

The Windows Release workflow checks out the pinned VCSL `sfz` source revision
and measures only:

- `Chordophones/Zithers/Grand Piano, Kawai.sfz`
- `Chordophones/Zithers/Grand Piano, Kawai/`

The build runs the same ASFI measurement engine used by Measurement Studio.
Every mapped sustain Take is then decoded and validated as PCM, and the
profile's source paths are converted to relative paths beneath the Kawai sample
folder. The saved `FactoryPresets/VCSL Kawai Grand.sfsp` is loaded again,
all source PCM references are reattached, and an audio preview is rendered
from the original recordings. Release packaging produces two artifacts:

- `SampleFreeSynth-Windows-Release`: standalone, VST3, numeric preset, and preview.
- `ASFI-Kawai-Grand-Sample-Content`: the original WAV files under
  `Samples/VCSL Kawai Grand`, plus the VCSL provenance notice.

Download both artifacts and extract the sample-content artifact's `Samples`
directory beside `SampleFreeSynth_Standalone.exe`. The resulting folder must
be `Samples/VCSL Kawai Grand`. The factory preset deliberately refuses to
activate if its required PCM references are incomplete; it does not silently
substitute an unrelated electronic-sounding model.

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
The measurement worker retains the PCM decoded from the source folder in the
active profile, and stores portable relative paths for later reload. A new
VCSL Kawai measurement replaces the prior VCSL Kawai Grand preset; other
measured libraries receive unique preset names to avoid overwriting existing
saved tones.
