# NCW decoder attribution

The NCW reader in src/MeasurementEngine/NcwDecoder.cpp is a C++ implementation
based on the published format research and decoding behavior in:

- Project: https://github.com/monomadic/ncw
- Crate: ncw
- License selected for this derived implementation: MIT
- Copyright: 2023-2026 monomadic and ncw contributors

The implementation is independently expressed in C++ and is used only to
decode NCW source audio transiently for measurement analysis. ASFI does not
write decoded audio files, retain a PCM cache, or play back source recordings.

The upstream MIT license text is included in NCW-MIT-LICENSE.txt.
