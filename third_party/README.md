# Third-party components

## dr_flac

- Upstream: https://github.com/mackron/dr_libs
- Pinned upstream commit: `dfbebc36e7a17a0f9511798c1bd77d96f0e74413`
- Vendored file: `dr_flac.h`
- Purpose: streaming FLAC decoder for the measurement engine.
- License: the upstream header offers the Public Domain or MIT No Attribution (MIT-0) alternatives. ASFI elects to use the MIT-0 alternative; the full notice is retained at the end of the vendored header.

The decoder is built in one translation unit, `src/MeasurementEngine/FlacDecoder.cpp`, and streams decoded PCM in bounded frame blocks.
