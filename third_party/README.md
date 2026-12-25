# Third-party components

## dr_flac

- Upstream: https://github.com/mackron/dr_libs
- Pinned upstream commit: `dfbebc36e7a17a0f9511798c1bd77d96f0e74413`
- Vendored file: `dr_flac.h`
- Purpose: streaming FLAC decoder for the measurement engine.
- License: the upstream header offers the Public Domain or MIT No Attribution (MIT-0) alternatives. ASFI elects to use the MIT-0 alternative; the full notice is retained at the end of the vendored header.

The decoder is built in one translation unit, `src/MeasurementEngine/FlacDecoder.cpp`, and streams decoded PCM in bounded frame blocks.

## Steinberg VST3 SDK

- Upstream: https://github.com/steinbergmedia/vst3sdk
- Pinned upstream commit: `3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96`
- Purpose: VST3 API and build/validator support.
- License: MIT; full notice is preserved in `STEINBERG-VST3-SDK-LICENSE.txt`.

The SDK is fetched by CMake at configure time. The license copy is included for
binary-package redistribution alongside the VST3 bundle.
