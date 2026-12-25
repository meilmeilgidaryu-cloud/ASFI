# SIMD 벡터화 및 데이터 정렬 최적화

## 원칙

1. **데이터 레이아웃을 벡터에 맞춘다** (SoA, pad to 8)
2. **메모리를 32바이트 정렬한다** (`alignas(32)`, `AlignedFloatBuffer`)
3. **정렬이 보장되면 aligned load/store를 쓴다** (`_mm256_load_ps`)
4. **시간축 IIR은 순차, 밴드/partial 축은 벡터화**

## 벡터화 축

| 축 | 벡터화 | 이유 |
|----|--------|------|
| Partial (resonator) | O | 독립 phasor N개 |
| Filter band | O | 독립 biquad N개 |
| Buffer mix/clear | O | 원소 독립 |
| 단일 biquad 시간축 | X | y[n] 의존 y[n-1] |

## 정렬 → 명령 선택

```text
isAligned32(p) && n%8==0
  → load_ps / store_ps / scaleAdd_aligned_avx2
else
  → loadu_ps / storeu_ps
```

`Simd::scaleAdd` / `clear`가 런타임에 분기한다.

## 핫패스 체크리스트

- [x] ResonatorSoA 필드 `alignas(32)`
- [x] noteOn 후 count를 8의 배수로 패딩
- [x] step/mix에서 `load_ps` / `store_ps`
- [x] ParallelBiquadBank 계수/상태 `alignas(32)` + aligned load
- [x] Worker/temp 버퍼 `AlignedFloatBuffer` 또는 `alignas(32)`
- [x] 믹스 시 정렬 경로 자동 선택

## 컴파일러 자동 벡터화 보조

- 루프 카운트를 컴파일 타임에 알 수 있으면 유리
- 포인터에 `__restrict` (MSVC: `__restrict`) 로 alias 없음 표시 가능
- 루프 안에 복잡한 분기 최소화

## 검증

```cpp
assert(isAligned32(soa.re));
assert(soa.count % 8 == 0); // after pad
```
