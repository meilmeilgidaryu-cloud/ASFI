# DSP Design

## Synthesis Path (Realtime)

1. **Excitation** – Velocity-dependent impulse + mechanical noise burst
2. **Harmonic / Inharmonic Partials** – Complex Resonator Bank (stable recursive oscillators)
3. **Digital Waveguide** – Additional string / body interaction (Karplus-Strong style)
4. **Modal Bank** – Soundboard / body resonances
5. **Sympathetic Resonance** – Lightly damped resonators driven by held notes + pedal
6. **Residual Noise** – Procedural pink-ish noise shaped by measured statistics
7. **Mechanical Noise** – Key-on / Key-off / Pedal clicks (procedural)
8. **Envelope** – Attack + multi-stage decay from profile + release

All modules are pure DSP. No PCM, no wavetable lookup, no grain, no IR convolution of recorded audio.

## Measurement Path (Offline)

1. Amplitude envelope extraction → Attack time + Multi-stage Decay fit
2. Peak picking / simplified spectral analysis → candidate partials
3. Inharmonicity coefficient B estimation (least-squares / median robust)
4. Residual energy estimation
5. Confidence scoring

Full high-resolution CQT/VQT + HPSS + advanced partial tracking are the next expansion targets. Current pipeline already produces usable KeyProfiles that the synthesis engine can play.

## Measurement Pipeline (Current Depth)

1. Amplitude envelope → Attack time + Multi-stage exponential decay fit
2. Constant-Q Transform (36 bins/octave)
3. HPSS (median-filter Harmonic / Percussive separation)
4. Peak picking + Partial tracking on harmonic spectrogram
5. Inharmonicity coefficient B estimation (robust median)
6. Residual statistics from percussive component + band energies
7. Confidence score combining partial count, B reliability, and HPSS separation quality

This already produces usable KeyProfiles that drive the pure-DSP synthesis engine.
Full production-grade CQT/VQT kernels and advanced tracking remain future optimizations.

## Kontakt-style Library Support

Measurement Studio understands common Kontakt / commercial sample-library naming:

- Note: `C4`, `F#3`, `Bb2`, MIDI numbers `60`, `048`
- Velocity: `v1`–`v8`, `vel087`, `soft`/`mp`/`mf`/`hard`/`ff`
- Round-robin: `rr1`, `RR02`, `take3`
- Folder-based note names
- Recursive directory scan (WAV / AIFF)

Multiple velocity + RR layers for the same note are analyzed and merged into a single KeyProfile (richest partial set + averaged inharmonicity). Proprietary NCW / NKI binary formats are not parsed.

### Kontakt Compatibility (Strengthened)

Supported patterns:

| Category | Examples |
|----------|----------|
| Notes | `C4`, `F#3`, `Bb2`, `060`, `key_60` |
| Velocity | `v1`–`v16`, `vel087`, `ppp`/`pp`/`p`/`mp`/`mf`/`f`/`ff`/`fff`, `soft`/`hard`/`layer_03` |
| Round-robin | `rr1`, `RR02`, `take3`, `alt2`, `cycle01` |
| Articulation | sustain, release, keyoff, staccato, pedal, una_corda, harmonic |
| Mic position | close, spot, player, medium, room, hall, ambient |
| Layout | recursive folders; parent folder as note name |

Analysis policy:
- Prefer **Close / Player** mic when multiple positions exist
- Analyze **Sustain** (and Unknown) for main tonal profile
- Sample a few **Release** files to estimate key-off noise gain
- Merge multi-velocity / RR layers into one KeyProfile per note

Not supported: NCW decompression, NKI/NKX binary parsing.
