# AVX2 심화 최적화

## 1. ILP (Instruction-Level Parallelism) — Dual Accumulators

단일 FMA 누산기는 의존 사슬이 길다:

```text
acc = fmadd(v0, v0, acc)  → 다음 명령이 acc를 기다림
```

이중 누산:

```text
acc0 = fmadd(v0, v0, acc0)
acc1 = fmadd(v1, v1, acc1)   // 병렬 이슈 가능
acc  = acc0 + acc1
```

`ResonatorSoA::mix_()`, `sumSquares_dualAcc`에 적용.

## 2. 16-wide step (8+8 dual issue)

16 partial을 두 개의 독립 `__m256` 체인으로 갱신 → 실행 포트 활용도 상승.

## 3. Fast horizontal sum

`hadd` 두 번보다 tree + `movehdup` / `movehl` 이 지연이 짧은 경우가 많음.

## 4. Software prefetch

`_mm_prefetch(..., _MM_HINT_T0)` 로 64 float 앞을 L1에 올림.  
긴 `scaleAdd` 믹스에 유효. 너무 공격적이면 캐시 오염.

## 5. Non-temporal store

`_mm256_stream_ps` — 캐시를 우회해 대용량 clear에 유리.  
곧 다시 읽을 오디오 콜백 버퍼에는 부적합할 수 있음 → 선택적 사용.

## 6. Branchless clamp / soft-clip

`min/max` 또는 `x/(1+|x|)` 로 분기 제거.

## 7. 하지 말 것

| 기법 | 이유 |
|------|------|
| Gather for partials | 지연 큼, SoA가 이미 연속 |
| 시간축 IIR 벡터화 | 의존성 |
| 과도한 prefetch | 캐시 오염 |
| stream store 직후 같은 라인 load | 페널티 |

## 8. 측정

항상 실제 블록 크기·폴리포니에서 프로파일. 마이크로벤치만으로 RT 이득을 단정하지 말 것.

## 필터 밴드 축 병렬 (done)

시간축 IIR은 순차이지만, **서로 독립인 N개 밴드**는 같은 입력에 대해 병렬이다.

```text
SoA: b0[8], b1[8], … z1[8], z2[8]
in 브로드캐스트 → 8밴드 TDF-II 동시 갱신 → 가중합
```

`ParallelBiquadBank` (`DSP/ParallelFilterBank.hpp`):
- `processSum` — AVX2 8밴드
- `processBands` — 밴드별 출력
- `setupResidualBands` / `applyBandEnergy` — 피아노 residual 8밴드
- Voice residual 경로: `0.7*dry + 0.3*bandSum`
