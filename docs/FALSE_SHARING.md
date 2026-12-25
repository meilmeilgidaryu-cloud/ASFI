# 캐시 라인 False Sharing

## 무엇?

CPU는 메모리를 **캐시 라인 단위**(보통 **64바이트**)로 가져온다.

스레드 A가 변수 X를 쓰고, 스레드 B가 변수 Y를 쓰는데, X와 Y가 **같은 캐시 라인**에 있으면:

```text
A write X → 해당 라인 Exclusive
B write Y → 라인 Invalid → 다시 가져옴 → 왕복 반복
```

논리적으로는 독립 변수인데 하드웨어 일관성 프로토콜 때문에 성능이 깨진다. 이것이 **false sharing**.

True sharing은 같은 변수를 진짜로 공유하는 경우이고, false sharing은 “우연히 같은 라인”인 경우다.

## 典型 패턴

```cpp
// 나쁨: 인접 카운터
struct {
  std::atomic<int> worker0_done;
  std::atomic<int> worker1_done;  // 같은 64B 안에 들어갈 수 있음
};

// 좋음: 라인마다 하나
struct alignas(64) Padded {
  std::atomic<int> done;
};
Padded slots[numWorkers];
```

SPSC 큐:

```cpp
alignas(64) atomic head;  // producer만 쓰기
alignas(64) atomic tail;  // consumer만 쓰기
```

## 이 프로젝트

| 위치 | 완화 |
|------|------|
| `SpscQueue` head/tail | `alignas(64)` 분리 |
| `CacheLinePadded<T>` | 범용 래퍼 |
| `WorkerSlot<T>` | 워커 전용 슬롯 |
| `ParallelVoiceRenderer` workerStats | 워커별 패딩 아토믹 |
| 워커 오디오 버퍼 | 버퍼 자체가 수 KB → 라인 공유 문제 적음 |

## 언제 신경 쓸까

- 고주파로 **서로 다른 스레드가 인접 필드를 갱신**할 때 (카운터, 플래그, 작은 상태)
- 오디오 콜백 + 워커 풀의 공유 통계

큰 버퍼(`float[512]`)를 워커마다 따로 쓰면 false sharing보다 **대역폭/캐시 용량**이 병목인 경우가 많다.

## 측정

- 의심되면 카운터를 의도적으로 한 라인에 묶은 버전과 `alignas(64)` 버전을 비교
- `perf stat` / VTune의 false sharing / contingency 관련 이벤트

## 코드

```cpp
#include "Core/CacheLine.hpp"

CacheLinePadded<std::atomic<size_t>> done;
WorkerSlot<MyState> slots[8];
```
