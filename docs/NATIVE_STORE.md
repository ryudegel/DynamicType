# DSS Native v2 설계와 사용법

## 저장소와 알림의 관계

프로세스마다 IDL 또는 XML을 파싱하고 타입과 객체를 소유합니다. 같은 도메인에서는 토픽, 복합 키, 필드별 조건값, CDR 본문과 스키마 메타데이터를 공유합니다. C++ 객체의 주소나 STL 컨테이너 내부 주소는 공유 영역에 넣지 않습니다. DDS 네트워크와 RTI 런타임은 이 저장소의 의존성에서 제외했습니다.

| 역할 | 구현 | 범위 |
|---|---|---|
| 기존 동적 타입 | CTypeRegistry, CDynamicInstance | 기존 IDL/XML, 메모리에서 타입 생성, 직렬화 |
| 정적 타입 | tools/dss_idl_gen.py | 생성된 구조체와 CDR, 복합 키, 조건값 추출 |
| dds-xtypes | tests/xtypes_native_test.cpp | 선택 시험에서 IDL을 읽고 DynamicData를 생성해 원시 저장소에 연결 |
| 저장소 API | DssDomainShmStore, dss_c_api.h | 등록, 쓰기, 조회, 콜백, 삭제 |
| 공유 인덱스 | src/NativeTable.cpp | 한 레코드와 복수의 해시 인덱스, 복구 |
| 매핑과 잠금 | NativeMapping, CShmRobustMutex | Linux POSIX SHM과 robust mutex, Windows 파일 매핑과 명명된 뮤텍스 |
| 로컬 알림 | CShmEventBus, DssUdpNode | 공유 링과 깨우기, 별도 루프백 UDP 프레임 |
| 선택 ShmIPC 어댑터 | adapters/shmipc/DssRingV4.hpp | 기존 ShmRingV4Bus 인스턴스에 직접 발행 |

## 다중 인덱스

원래 DynamicType의 `DynamicTopicTrait`에서 사용한 [Boost.MultiIndex 해시 인덱스](https://www.boost.org/doc/libs/release/libs/multi_index/doc/reference/hash_indices.html)의 고유성 규칙을 유지합니다. 기본키와 조건별로 레코드 본문을 복제하지 않습니다.

| 인덱스 | 비교하는 값 | 동작 |
|---|---|---|
| 기본키 | 토픽과 모든 @key 필드를 직렬화한 바이트 | 토픽 내 유일. 같은 키를 쓰면 한 행 갱신 |
| 조건 0~3 | 토픽과 해당 @cond 필드의 바이트 | 필드마다 독립적이며 같은 값을 여러 행에 허용 |
| 토픽 | 토픽명 | 전체 열거 및 개수 |
| 스키마 | 토픽명 | 등록한 타입명, 해시, 키 개수, 조건 개수 확인 |

해시 버킷에서 후보를 좁힌 후 길이와 전체 바이트를 비교합니다. 결과 순서는 보장되지 않습니다. 여러 필드의 조건을 동시에 적용하는 복합 질의는 제공하지 않습니다. `erase_by_cond`는 일치하는 행 전체를 지우고 그 행의 다른 인덱스도 제거합니다. 키 없는 토픽은 빈 키 하나로 동작합니다. 조건명으로 찾는 API는 기존 레지스트리의 값 변환 규칙을 사용합니다.

저장소는 DSS가 필요한 해시 기반 동작을 구현했습니다. Boost의 일반 컨테이너 API, 반복자, 정렬 인덱스, 임의의 사용자 할당자와 호환되는 구현은 아닙니다. 버킷 수는 생성 시 고정됩니다. 충돌과 같은 조건값의 개수가 늘면 탐색 비용도 증가합니다.

## 예제

`tests/Sensor.idl`은 `@annotation cond {};`로 사용자 정의 어노테이션을 선언합니다. `@cond`는 DSS 검색을 위한 메타데이터입니다. DDS 표준 타입의 키나 CDR 페이로드에 별도 필드를 추가하지 않습니다.

```cpp
#include "DssShmDataStore.h"
#include "Sensor.hpp"
#include <cstdint>
#include <stdexcept>

void sample(int domain) {
    DSS::CTypeRegistry registry;
    if (!registry.load_idl_file("tests/Sensor.idl")) {
        throw std::runtime_error{"IDL"};
    }
    DSS::DssDomainShmStore db{domain, 4U * 1024U * 1024U, registry};
    if (!db.register_topic_type("Telemetry", "Sensor")) {
        throw std::runtime_error{"schema"};
    }
    Sensor row{1, 17, 20, 1, 99, {0x01U, 0x02U}};
    const auto cdr = db.upsert_static("Telemetry", row);
    if (cdr.empty()) {
        throw std::runtime_error{"upsert"};
    }
    const auto rows = db.find_by_cond("Telemetry", "Sensor", "zone", 20);
    if (rows.size() == 1U) {
        const auto removed = db.erase_by_cond("Telemetry", "Sensor", "state", 1);
        static_cast<void>(removed);
    }
}
```

예제는 비어 있는 시험용 도메인에서 사용하세요. 삭제는 조건에 맞는 모든 행에 적용됩니다. 실제 프로세스 간 공유 시험은 `tests/store_test.cpp`에 있습니다. 레지스트리는 저장소 및 인스턴스보다 오래 살아야 합니다. 등록 후 원본 스키마를 변경하지 마세요.

- 키 없는 타입은 토픽마다 빈 키 한 개를 공유합니다. 처음 쓰면 한 행을 만들고 다시 쓰면 그 행의 값을 바꿉니다. 같은 타입이라도 토픽이 다르면 서로 독립적입니다. 이전 버전이나 등록 전에 잘못된 원시 키로 만든 행은 자동 정리되지 않습니다. 모든 작성 프로세스가 새 검사를 사용하도록 함께 갱신하세요.
- `@cond`가 없는 타입은 쓰기 시 조건값을 추출하거나 조건 인덱스를 추가·제거하지 않습니다. 생성 타입의 조건 슬롯 조회는 빈 결과를 반환합니다. 미등록 원시 토픽에 별도로 지정한 슬롯은 원시 API로 조회하세요. 기존 공유메모리와의 호환을 위해 고정 헤더의 슬롯과 공통 길이 검사는 유지합니다.
- 원시 인터페이스의 `upsert_raw`는 키, 조건별 바이트 배열, 사용한 슬롯 수와 직렬화한 CDR을 전달받습니다. 등록된 메타데이터와 슬롯 수를 대조합니다. 키가 필요한 토픽은 빈 키를 거부하고 키 없는 토픽은 빈 키만 허용합니다. 본문을 역직렬화해 키와 조건값이 일치하는지까지 검사하지 않습니다. 외부 데이터는 호출자가 먼저 검증해야 합니다.
- 등록하지 않은 토픽도 원시·정적 접근이 가능합니다. 서로 다른 타입이 같은 토픽에 들어가는 것을 막으려면 모든 프로세스가 먼저 동일한 스키마를 등록하고 검증해야 합니다. `register_topic_schema_raw`에 키와 조건 개수를 정확히 전달하세요. 이미 저장한 미등록 행은 사후 검증되지 않습니다.
- 쓰기가 실패하면 원시 API는 false, 정적 또는 동적 API는 빈 벡터를 반환할 수 있습니다. OS 오류, 오염된 구조, 프로세스 내부 할당 실패는 C++ 예외가 될 수 있습니다. 자동 스키마 등록과 첫 데이터 쓰기는 개별 연산입니다. 첫 쓰기가 용량 부족으로 실패해도 등록된 스키마가 남을 수 있습니다.
- 콜백은 일치하는 본문들을 복사하고 잠금을 푼 뒤 호출합니다. 콜백 안에서 다시 저장소에 접근할 수 있습니다. 전달된 주소나 재사용 객체는 콜백 밖에 보관하지 마세요. 결과가 많으면 프로세스 힙 사용량도 증가합니다.
- C API에 `dss_store_erase_by_key`, `dss_store_erase_by_cond_int`, `dss_store_erase_by_cond_str`를 추가했습니다. 삭제 수가 0이면 미일치 또는 오류입니다. 기존 언어 래퍼에서 새 함수를 사용하려면 바인딩을 추가해야 합니다.

### XTypes

선택 시험의 `Binding`이 IDL에서 `is_key`와 사용자 정의 `cond`를 읽고 멤버 ID를 저장합니다. 동적 샘플에서 키와 조건값을 꺼낸 후 기존 생성기와 같은 바이트 순서로 인코딩하고, dds-cdr로 본문을 직렬화합니다. 역방향도 같은 바이트 규약을 사용합니다. 저장소 코드에는 XTypes의 포인터나 파서가 필요하지 않습니다.

검증된 연결은 Traditional preview API, FINAL Sensor 타입, 두 int32 키와 두 int32 조건, sequence<octet>, XCDR1 LE 4바이트 헤더 및 끝 패딩 없는 형식입니다. 다른 타입의 키 인코딩, 선택 필드, 상속, XML, XCDR2와 공급사 간 호환성은 이 XTypes 시험 범위 밖입니다. 전체 DynamicType 파서를 XTypes로 교체하는 작업은 포함하지 않았습니다.

## IPC 선택

저장소 CRUD는 자동으로 알림을 보내지 않습니다. 커밋 뒤 원하는 경로로 발행합니다. 동일한 이벤트를 여러 경로로 보낼 때 중복 처리는 응용 프로그램의 책임입니다.

- 기본 CShmEventBus는 발행자 잠금과 원자적 슬롯을 사용합니다. Linux futex와 Windows 이벤트로 구독자를 깨웁니다. 슬롯의 허용 크기는 토픽, 키, 본문의 합입니다. 지연된 구독자는 누락 수를 확인해 다시 조회해야 합니다. 구독자 객체 한 개에는 한 읽기 루프만 사용하세요.
- DssUdpNode는 IPv4 루프백에서 기존 길이 필드 형식으로 보냅니다. 프레임 전체가 65,507바이트 이하여야 합니다. 키만 보낼 때는 수신 시점의 최신 상태를 조회합니다. DssAgentBroker는 로컬 수신과 디코딩을 보여 주는 예제입니다. 실제 외부 DDS 송신기는 연결되어 있지 않습니다.
- ShmIPC를 사용하려면 `dss_shmipc_v4` 타깃을 링크합니다. 시험은 V4 링의 ABI 버전 5를 사용하며 호스트 생성, 피어 연결, 필터 수신, 커서 발행과 과부하를 `tests/shmipc_v4_test.cpp`에서 보여 줍니다. 이 경로는 직접 링을 폴링합니다. ShmIPC 전체 관리자와 병합 UDP 깨우기를 자동 실행하지 않습니다.

| ShmIPC 호출 또는 결과 | 처리 |
|---|---|
| upsert_and_publish | 원시 저장 후 같은 CDR 바이트를 링에 복사. 저장 잠금은 발행 전에 해제 |
| StoredPublished | 링에 게시됨. 개별 수신 완료를 보장하지 않음 |
| StoredTooLarge | 2,048바이트를 초과한 데이터는 SHM에 저장하고 인라인 발행 생략 |
| StoredRingRejected | 저장 성공. ring_result로 발행 거부 사유 확인. 동일한 이벤트를 재시도하려면 원래 바이트로 publish_stored 호출 |
| InvalidInput 또는 StoreRejected | 발행하지 않음 |
| notify_key | 명시적인 최신 상태 알림. 1~2,048바이트 복합 키를 PK_REF 또는 DELETE 플래그와 함께 전송 |
| OVERRUN_LAPPED | 구독자가 놓친 범위를 확인하고 상태를 재동기화 |

키 알림은 수신 시점에 저장소를 다시 조회하는 용도입니다. 중간 갱신을 모두 보존해야 하는 사용처에서는 키로 이전 버전을 복원할 수 없습니다. 발행자가 지정한 data_version과 pk_generation은 메타데이터이며 저장소가 자동 검증하지 않습니다. 키 알림과 인라인 데이터는 수신 측에서 플래그로 구별합니다. 저장과 발행 사이에 프로세스가 종료되면 알림이 누락될 수 있습니다. 수신자는 재연결 시 전체 상태를 동기화해야 합니다.

## 공간, 장애 복구 및 이전

하나의 도메인에 하나의 프로세스 공유 잠금을 사용합니다. 읽기와 쓰기가 직렬화됩니다. 공유 영역은 4,096~4,294,967,295바이트이며 같은 도메인은 같은 크기로 열어야 합니다. 각 256바이트 페이지에서 8바이트는 관리용이고, 첫 페이지는 행 메타데이터에 136바이트를 추가 사용합니다. `free_shm_bytes()`는 남은 페이지의 데이터 영역 합으로 단일 CDR의 최대 허용 길이와 차이가 있습니다. 갱신에는 새 행 전체를 위한 여유 페이지가 필요합니다.

공유 영역에는 페이지 번호만 연결합니다. 새 행을 먼저 만들고 기존 행의 제거 표식을 남긴 뒤 커밋 상태를 게시합니다. 중단된 변경이 감지되면 다음 접근에서 살아 있는 행을 기준으로 모든 인덱스와 빈 페이지 목록을 재구성합니다. 복구 비용은 전체 페이지 수에 비례합니다. 이 방식은 검증한 x86-64의 공유 메모리와 1바이트 상태 기록, 메모리 펜스 및 OS 잠금 동작에 의존합니다. 전원 장애, 재부팅, 임의 메모리 훼손, 초기 매핑 생성 중의 모든 실패를 복구하는 저장장치가 아닙니다. 생성 중단으로 잘못된 서명이 남으면 열기를 거부할 수 있습니다.

1. 기존 Boost 형식은 `domain_<id>_sm`, 새 형식은 `domain_<id>_sm_native_v2`입니다. 이벤트 버스도 `dss_evbus_v2_` 이름을 사용합니다. 구버전과 데이터나 이벤트를 서로 공유하지 않습니다.
2. 새 환경에서 모든 참여자의 프로파일, 스키마와 크기를 맞춥니다. 기존 데이터가 필요하면 구버전에서 쓰기를 정지하고 토픽별로 내보낸 뒤 새 버전에서 역직렬화하고 키·조건값을 다시 추출해 적재합니다. 자동 변환기는 제공하지 않습니다.
3. 토픽별 건수, 키·조건별 조회와 CDR을 검증하고 참여자를 함께 전환합니다. 복귀를 위해 구버전 원본을 보존합니다. Linux에서 제거는 모든 사용자가 닫은 후에만 합니다. Windows에서는 마지막 매핑과 핸들이 닫히면 사라집니다.
