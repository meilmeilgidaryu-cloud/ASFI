# SIMD 메모리 정렬

## 정렬이란

주소가 `N`의 배수가 되도록 배치하는 것.

| ISA | 레지스터 | 권장 정렬 |
|-----|----------|-----------|
| SSE | 128-bit | 16 byte |
| AVX/AVX2 | 256-bit | **32 byte** |
| AVX-512 | 512-bit | 64 byte |
| 캐시 라인 | — | 64 byte (false sharing 방지) |

이 프로젝트 기본: **32바이트 (`kSimdAlignment`)**.

## 왜 중요한가

1. **Aligned load/store** (`_mm256_load_ps`) — 일부 구형 CPU에서 필수, 신형도 미세 이득
2. **Atomic/캐시 라인** — 스레드 간 공유 카운터는 64바이트로 분리 (SPSC head/tail)
3. **NT store** (`_mm256_stream_ps`) — **반드시 32바이트 정렬**
4. **컴파일러 벡터화** — 정렬을 알면 더 공격적으로 벡터화 가능

미정렬 접근:
- AVX: `loadu`/`storeu`로 안전 (페널티는 플랫폼·세대에 따라 다름)
- 일부 임베디드/구형 경로는 fault

## 코드에서 하는 방법

### 스택 / 멤버
```cpp
alignas(32) float buf[512];
SFS_SIMD_ALIGN float buf[512];
AlignedArray<float, 512> buf;
```

### 힙
```cpp
float* p = alignedAllocT<float>(n);  // 32-byte
alignedFree(p);
// or AlignedFloatBuffer
```

### 동적 객체
```cpp
auto* v = OverAligned<HeavyDSP>::create();
OverAligned<HeavyDSP>::destroy(v);
```

### 로드 선택
```cpp
__m256 v = load_ps_auto(p);  // aligned면 load, 아니면 loadu
```

## 이 프로젝트 적용

| 위치 | 정렬 |
|------|------|
| `ResonatorSoA` re/im/cos/sin/gain | `alignas(32)` |
| `ParallelBiquadBank` 계수/상태 | `alignas(32)` |
| `AlignedFloatBuffer` | `posix_memalign` / `_aligned_malloc` 32 |
| SPSC head/tail | `alignas(64)` (캐시 라인) |
| Voice `partialBuf_` | `alignas(32)` |
| Worker 로컬 L/R | `alignas(32)` |

## 주의

- `new float[n]` / `std::vector<float>` **기본 정렬은 보장되지 않음** (구현 따라 16 정도)
- `std::vector`에 정렬 할당자 없으면 SoA 핫패스에 쓰지 말 것 → `AlignedFloatBuffer` 사용
- 구조체 앞부분만 alignas 해도, 중간에 `bool`/`int` 때문에 뒤 배열이 어긋날 수 있음 → **배열 자체에 alignas**
- 패딩: `alignFloatCount(n)` 로 원소 수를 8의 배수로

## 검사

```cpp
assert(isAligned32(soa.re));
assert(buf.aligned());
```
