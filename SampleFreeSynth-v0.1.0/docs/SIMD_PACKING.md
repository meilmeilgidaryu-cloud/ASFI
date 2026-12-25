# SIMD 데이터 패킹 기법

## 왜 패킹이 필요한가

AVX2는 **연속된 8 float**를 한 번에 로드한다.  
데이터가 흩어져 있으면 gather(느림) 또는 스칼라 로드가 된다.

```text
좋은 패킹:  [r0 r1 r2 r3 r4 r5 r6 r7]  →  _mm256_loadu_ps
나쁜 배치:  [r0 i0][r1 i1]…             →  필드 스트라이드, 벡터화 힘듦
```

## 1. AoS vs SoA

| 배치 | 구조 | 벡터 로드 |
|------|------|-----------|
| **AoS** | `{re,im,g}[N]` | 한 구조체만 잘 옴 |
| **SoA** | `re[N], im[N], g[N]` | `re[0..7]` 한 번에 |

이 프로젝트의 `ResonatorSoA`, `ParallelBiquadBank`가 SoA.

## 2. 인터리브 ↔ 플래너

- **Interleaved stereo**: `L R L R L R…` (WASAPI/많은 호스트)
- **Planar**: `L[]`, `R[]` (DSP 내부)

DSP는 planar가 편하고, I/O 경계에서만 interleave/deinterleave.

`SimdPack.hpp`: `interleaveStereo_avx`, `deinterleaveStereo_avx`

## 3. 패딩 (SIMD width 맞춤)

```text
count=5 partial → pad to 8
extra slots: gain=0, cosW=1, sinW=0  → 결과에 영향 없음
루프 tail 제거 → 분기↓
```

`padResonatorSoA()`, `padToSimdWidth()`

## 4. 브로드캐스트 vs setr vs load

| API | 용도 |
|-----|------|
| `set1_ps(x)` | 스칼라 → 8 lane 복제 (게인, 입력 샘플) |
| `setr_ps(a..h)` | 서로 다른 8값을 레지스터에 직접 |
| `loadu_ps(p)` | 메모리 8개 연속 로드 (가장 흔함) |

## 5. 스트라이드 팩 (비권장 RT)

`pack8_strided` — 매 lane마다 stride 점프.  
캐시 비효율 → 가능하면 미리 SoA로 재배치.

## 6. 마스크 패킹

활성 보이스 32개를 `uint32_t` 비트마스크로 압축.  
스케줄링/스킵 판정에 사용 (연산 자체보다 제어용).

## 7. 정렬

- 32바이트 정렬 → `load_ps` / `store_ps` 가능
- `AlignedFloatBuffer`, `alignas(32)` on SoA arrays
- 미정렬이면 `loadu`/`storeu` (현대 CPU에서 차이 작음)

## 8. 이 코드베이스 매핑

| 데이터 | 패킹 |
|--------|------|
| Partials | SoA `ResonatorSoA` |
| Filter bands | SoA `ParallelBiquadBank` |
| Worker mix | planar L/R + aligned |
| MIDI RT | `RtMessage` SPSC (제어, SIMD 아님) |
