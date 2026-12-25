# SIMD Optimization Techniques (SampleFreeSynth)

## Goals in this project

Hot paths that benefit most from SIMD:

1. **Resonator bank** – dozens of complex oscillators per voice × many voices
2. **Buffer mix / clear** – stereo accumulate in `VoiceManager::processBlock`
3. **Soft clip / metering** – sum-of-squares, gain stages
4. **Filter banks** (future) – parallel biquads on residual bands

## Techniques used

### 1. Structure of Arrays (SoA)

AoS (array of structs) fights SIMD:

```text
struct Resonator { float re, im, cosW, sinW, gain; };  // scattered fields
```

SoA packs one field across resonators:

```text
float re[N], im[N], cosW[N], sinW[N], gain[N];  // contiguous → 8-wide loads
```

`ResonatorSoA` in `Simd.hpp` implements this for partial synthesis.

### 2. AVX2 8-wide float kernels

| Kernel | Operation |
|--------|-----------|
| `scaleAdd` | `dst += src * gain` (FMA when available) |
| `clear` | zero fill |
| `mul` | element-wise product |
| `sumSquares` | energy / metering |
| `softClip` | rational tanh-ish approx |
| `resonatorStep8` | parallel phasor update |

### 3. Runtime dispatch

Compile with `/arch:AVX2` but still detect at runtime:

```cpp
static const bool use = CpuFeatures::detect().avx2;
if (use) scaleAdd_avx2(...); else scaleAdd_scalar(...);
```

Scalar path remains for older CPUs and correctness testing.

### 4. Alignment

- `alignas(32)` on SoA buffers enables aligned loads (`_mm256_load_ps`)
- Unaligned paths use `loadu` / `storeu` safely
- Prefer 32-byte aligned mix buffers in audio callback when possible

### 5. FMA

`_mm256_fmadd_ps(a,b,c)` → `a*b+c` in one instruction – fewer roundings, higher throughput on modern Intel/AMD.

### 6. What *not* to vectorize blindly

- Recursive IIR **across time** is sequential (each sample depends on previous)
  - Parallelize **across channels / resonators / voices**, not along the sample axis of one recursive filter
- Tiny blocks (e.g. 16 samples) may lose to call overhead – measure
- Denormals: flush in scalar path; SIMD paths should still avoid tiny feedback values

### 7. Next steps for this codebase

1. Switch `ResonatorBank` / Voice partials to `ResonatorSoA`
2. Use `Simd::clear` / `scaleAdd` in `VoiceManager::processBlock`
3. Parallel voices with job system (thread pool) for 256–384 polyphony
4. Optional AVX-512 path for 16-wide when detected

## Build

MSVC: `/arch:AVX2` already enabled via `SFS_ENABLE_AVX2`.

## Voice path (done)

`Voice` now uses `ResonatorSoA` instead of AoS `ResonatorBank`:

- Partials stored as parallel arrays (`re`, `im`, `cosW`, `sinW`, `gain`)
- `process()` advances 8 resonators per AVX2 step, scalar tail
- Weighted sum also reduced with AVX2 + horizontal add
- Nyquist / minimum frequency guards on noteOn

`ComplexResonator` / `ResonatorBank` remain available for ModalBank and tests.

## processBlock (done)

1. `Simd::clear` on L/R
2. Collect active voice indices
3. **Serial path** (< 16 active or polyphony < 64):
   - each voice → aligned temp buffer → `Simd::scaleAdd` into master
4. **Parallel path** (≥ 16 active, polyphony ≥ 64):
   - `ThreadPool` splits active voices into worker chunks
   - each worker accumulates into private L/R buffers
   - main thread `scaleAdd`s worker buffers into master
5. Sympathetic + `Simd::softClip` safety

Thread pool leaves one core free for OS/audio callback.

## Worker buffer alignment (done)

- `AlignedFloatBuffer`: 32-byte aligned via `_aligned_malloc` / `posix_memalign`
- Worker L/R buffers in VoiceManager use `AlignedFloatBuffer`
- Enables aligned AVX loads in `Simd::scaleAdd` / `clear` when pointer is 32-byte aligned

## Lock-free SPSC (done)

- `SpscQueue<T, Capacity>` – power-of-two ring, wait-free tryPush/tryPop
- Cache-line separated head/tail (`alignas(64)`)
- `MidiSpscQueue` = `SpscQueue<RtMessage, 256>`
- Standalone drains queue on audio thread before `processBlock`

## Measurement parallelization (done)

- `ParallelAnalysis.hpp` + `runParallelAnalysis`
- Builds job list (note × mic × sample path)
- ThreadPool runs AnalysisPipeline in parallel
- Results aggregated to per-mic KeyProfile then blended

## Voice block render (done)

```
soa_.processBlock(partialBuf, n)   // outer=time, inner=8-wide AVX2 partials
for each sample:
    + modal / waveguide / residual / mech
    + filters + envelope
```

VoiceManager serial/parallel paths call `Voice::processBlock` then `Simd::scaleAdd`.
Partial SoA state stays hot in L1 for the whole block.

## SIMD × Multithread (done)

`ParallelVoiceRenderer` (`Core/ParallelRenderer.hpp`):

```
Partition active voices → worker chunks
Each worker:
  Voice::processBlock  (AVX2 partials + band filters)
  SIMD scaleAdd into private AlignedFloatBuffer
Main:
  Tree-reduce worker buffers (SIMD scaleAdd)
  OR linear scaleAdd_prefetch into master
```

- minVoicesForParallel = 12 (below → serial SIMD)
- No shared mutable voice state across threads
- `parallelFor` helper for offline measurement index space
