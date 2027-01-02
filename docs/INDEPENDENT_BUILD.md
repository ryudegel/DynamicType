# DynamicType 독립 빌드

고객용 C++17 소스 트리에는 타입 레지스트리, 동적 인스턴스, 정적 타입 생성기, 공유메모리 저장소와 IPC가 들어 있습니다. 기본 빌드는 Boost, dds-xtypes, dds-cdr, DDS 제품이나 별도 Git 저장소를 내려받지 않습니다. 배포 트리에서 외부 모듈 경로 옵션은 비워 둡니다. Linux 또는 Windows x64에서 CMake 3.16 이상을 사용합니다. 정적 코드 생성과 시험에는 Python 3.10 이상이 필요합니다.

## 빌드와 시험

Linux에서 다음 명령을 실행합니다.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON
cmake --build build -j 3
(cd build && ctest --output-on-failure)
```

Visual Studio 2022 환경에서는 다음 명령을 사용합니다.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON
cmake --build build --config Release --parallel 2
ctest --test-dir build -C Release --output-on-failure
```

`build_windows_dll.bat`는 x64 Native Tools 환경에서 DLL과 예제 실행 파일을 만듭니다. 기존 `verify_all_rules`는 고정된 도메인과 캐시 파일을 사용하므로 격리된 시험 장비에서 실행합니다.

## 필드 이름과 ID

`tests/Reading.idl`은 구조체의 명시적 ID와 순차 ID를 함께 사용합니다. IDL의 `@id(7)`, XML 멤버의 `id="7"`, C++의 `MemberDescriptor::member_id`가 같은 필드를 지칭할 수 있습니다. 생략한 첫 ID는 0이고 이후에는 앞 필드의 ID에 1을 더합니다. 이 구현에서 허용하는 범위는 0부터 `0x0FFFBFFF`까지입니다. 중복 ID와 이름, `@key`와 `@optional`의 동시 지정, 지원하지 않는 해시 기반 ID는 거부합니다. `@cond`는 DSS의 독립 검색 인덱스로 최대 4개까지 사용합니다. 조건 슬롯 번호는 선언 순서를 따르며 멤버 ID와 별개입니다.

```cpp
#include "DssShmDataStore.h"

bool publish_reading(int domain) {
    DSS::CTypeRegistry types;
    if (!types.load_idl_file("tests/Reading.idl")) { return false; }
    auto data = DSS::CDynamicInstance::create(types, "Reading");
    if (!data) { return false; }
    using Status = DSS::MemberStatus;
    const auto id = data->get_member_id_by_name("id");
    if (data->set_value(id, std::int32_t{13}) != Status::Ok) { return false; }
    if (data->set_value(7U, std::int32_t{-23}) != Status::Ok) { return false; }
    if (!data->set_int64("zone", 42)) { return false; }
    DSS::DssDomainShmStore db(domain, 1024U * 1024U, types, DSS::CdrProfile::Xcdr1Final);
    return !db.upsert("Temperatures", *data).empty();
}
```

레지스트리는 인스턴스와 저장소보다 오래 유지합니다. 인스턴스 생성 또는 토픽 등록 시 타입이 동결됩니다. ID 기반 API는 구조체의 직접 멤버에 사용합니다. `set_value`에는 정확한 폭과 부호의 스칼라, 문자열 또는 바이트 배열·시퀀스를 넘깁니다. 중첩 경로와 기존 숫자 변환에는 `set`과 `get_as`를 사용합니다. `get_value(id, out)`은 읽기 실패 시 출력값을 유지합니다. `NotPresent`는 선택 필드 미지정, `UnknownMember`는 없는 ID, `TypeMismatch`는 값 형식 불일치입니다. `clear_optional(id)`로 선택 필드를 비웁니다. 비어 있는 선택 조건 필드는 0으로 조회되지 않습니다.

## 저장 형식과 전환

| 항목 | 기존 DSS 형식 | 선택 필드에 XCDR1 헤더 사용 |
|---|---|---|
| C++ 프로필 | `DssLegacy` 또는 기본 생성자 | `Xcdr1Final` |
| 정적 생성기 | 기본 옵션 | `--xcdr1-optional` |
| 선택 필드 | 1바이트 존재 표시 | 4바이트 경계에 멤버 ID와 본문 길이, 필요시 확장 헤더 |
| 공유메모리 | `domain_<id>_sm_native_v2` | `domain_<id>_sm_native_v2_xcdr1` |

프로필은 송수신자가 명시적으로 합의합니다. 두 형식의 캡슐화 시작 바이트가 같아 자동 판별하지 않습니다. 기존 C API는 기본 프로필을 사용합니다. 새 프로필은 리틀엔디언 FINAL 구조체, 4바이트 캡슐화 및 끝 패딩 없는 한 샘플을 대상으로 검증했습니다. 전체 DDS-XTypes, MUTABLE, APPENDABLE, XCDR2 또는 벤더 인증을 의미하지 않습니다.

정적 프로그램에서 `python3 tools/dss_idl_gen.py --xcdr1-optional tests/Reading.idl -o build/Reading.hpp`로 코드를 생성합니다. 정적 저장소도 동적 프로그램과 같은 도메인, 크기, 프로필을 선택합니다. 예를 들어 `DSS::DssDomainShmStore db(domain, 1024U * 1024U, DSS::CdrProfile::Xcdr1Final);`로 열고 `find_by_key_static` 또는 `upsert_static`을 호출합니다. 생성 코드의 형식이 저장소 프로필과 다르면 정적 API가 요청을 거부합니다. 원시 바이트 API는 스키마와 인코딩 적합성을 호출자가 검증합니다. Windows에서는 마지막 핸들이 닫히기 전에 양측이 같은 매핑을 열어야 합니다.

기본 바이트 API는 기존 형식을 사용합니다. 새 형식에는 `to_cdr_buffer(profile)`, `calculate_cdr_size(profile)`, `from_cdr_buffer(bytes, profile)`을 사용합니다. 역직렬화는 입력 길이 전체가 한 샘플과 일치해야 성공합니다. 실패 시 이전 값이 유지됩니다. 디코딩용 임시 인스턴스가 재사용되므로 메모리 상한 계산에 수신용 공간도 포함합니다. 레지스트리의 문서 로드 중에도 검증용 사본을 둡니다.

**업데이트 시** 공개 C++ 구조체에 멤버 ID가 추가되므로 모든 참여 프로그램을 같은 헤더로 다시 빌드합니다. 기존 DSS1 캐시를 직접 읽는 경로는 실패를 반환합니다. IDL 또는 XML 원본에서 DSS2 캐시를 다시 생성하세요. 기존 레코드는 자동 변환하지 않습니다. 프로필을 바꾸려면 기존 형식으로 읽고 새 프로필로 다시 저장한 뒤 개수와 조건 인덱스를 대조합니다. 삭제 작업은 해당 프로필의 모든 참여자가 닫은 뒤 `remove_segment(domain, profile)`을 사용합니다.

## 공유메모리 내부 형식과 버전 전환

세그먼트 이름과 공개 API, CDR 형식은 유지합니다. 세그먼트 내부 헤더의 리비전으로 메모리 배치를 구분합니다. 이 리비전은 위의 CDR 프로필과 별개입니다.

| 세그먼트 생성자 | 기존 프로그램 | 새 프로그램 |
|---|---|---|
| 기존 독립형, 리비전 1 | 읽기·쓰기 | 기존 방식으로 읽기·쓰기 |
| 새 독립형, 리비전 2 | 열기 거부 | 연속된 페이지를 묶어 읽기·쓰기 |

기존 세그먼트를 열어도 제자리 변환은 하지 않습니다. 리비전 2를 사용하려면 모든 참여 프로그램을 갱신하고 새 도메인에서 세그먼트를 만드세요. 보존할 데이터는 기존 세그먼트에서 읽어 새 도메인에 등록·저장하고 검증한 뒤 전환합니다. Windows에서 마지막 핸들이 닫히면 기존 매핑이 사라지므로 데이터 이전이 끝날 때까지 소유 프로세스를 유지합니다. 구형 프로그램이 먼저 새 세그먼트를 만들면 리비전 1이 적용됩니다.

리비전 2에서는 256바이트 페이지의 관리 정보 8바이트와 데이터 248바이트를 분리합니다. 연속된 여러 페이지를 하나의 영역으로 다루며, 공간이 조각났으면 여러 영역을 연결합니다. 64페이지 미만의 빈 영역은 별도 목록에서 관리합니다. 한 건의 삭제 비용은 연결된 영역 수에 따라 달라집니다. 전체 공간 스캔은 초기화와 장애 복구에 사용합니다.

동결한 타입은 계산한 구조 해시를 재사용합니다. 타입 정의를 추가하거나 수정하면 캐시를 무효화합니다. 공유메모리에서 등록이 확정된 토픽의 스키마만 프로세스 내부에 저장하며 미등록 상태는 저장하지 않습니다.

조회 시 공유메모리 잠금 안에서 CDR을 복사하고, 잠금을 해제한 뒤 역직렬화와 사용자 콜백을 실행합니다. 저장소 객체마다 프로세스 내부의 복사 버퍼를 필요할 때 확보합니다. 조회가 끝난 뒤 단건 버퍼는 최대 1 MiB, 여러 건의 버퍼는 최대 256개·합계 4 MiB까지 유지합니다. 이는 재사용할 공간의 상한이며 조회할 데이터 크기나 건수를 제한하지 않습니다. 중첩 호출과 동시 조회에서 재사용 버퍼가 사용 중이면 호출별 임시 공간을 사용합니다. 콜백이 받은 바이트 주소는 해당 콜백 안에서만 유효합니다.

### 정적 타입 조회 최적화

라이브러리와 함께 정적 프로그램을 다시 빌드하고 `tools/dss_idl_gen.py`로 타입 헤더를 재생성하면 새 조회 경로가 적용됩니다. 이전 P2·P3 생성 헤더도 기존 방식으로 사용할 수 있습니다. 공유메모리 리비전과 해시, 인덱스, CDR 바이트 형식은 그대로입니다.

선두에 연속된 키가 있고 32비트 정수 필드 뒤에 길이 제한 없는 `sequence<octet>` 하나가 오는 타입은 키 조회에서 키와 CDR 버퍼를 재사용합니다. 4바이트 조건 검색에서는 한 영역에 들어가는 행의 조건값을 먼저 비교하고 토픽 전체가 일치해야 결과에 넣습니다. 버킷이 같아도 조건값이나 토픽이 다르면 제외합니다.

이 타입의 정적 조건 조회에서는 CDR이 1 KiB 이상이고 고정 부분이 256 B 이하인 경우 처음 256건까지 고정 부분과 가변 데이터를 별도로 복사할 수 있습니다. 잠금을 해제한 뒤 길이를 확인하고 가변 데이터의 소유권을 결과 객체에 넘깁니다. 고정 부분용 버퍼는 저장소별로 최대 256개를 추가로 재사용합니다. 나머지 행과 여러 영역에 걸친 행은 전체 CDR을 복사해 처리합니다. 결과 건수에는 제한이 없습니다.

같은 타입을 반복 조회할 때는 이전 결과 벡터를 `clear()` 없이 `find_by_cond_static`에 다시 넘기면 됩니다. P4 이후 생성한 분할 읽기 지원 타입은 기존 원소의 바이트 버퍼를 재사용할 수 있습니다. 호출이 끝나면 이번에 성공한 결과만 남고, 일치하는 행이 없으면 벡터는 비어 있습니다. 이전 결과도 필요하면 별도 벡터에 받습니다.

### 동적 타입 조회와 인덱스 탐색

고정 크기 스칼라 다음에 `sequence<octet>` 하나가 오고 헤더와 시퀀스 길이까지 256 B 이내인 타입은 동적 키 조회에서 전체 CDR이 4 KiB 이상이면 앞부분과 본문을 나누어 읽습니다. 4바이트 인덱스 조건으로 동적 객체를 조회할 때는 64 KiB 이상인 단일 영역의 행 중 결과 순번이 256 이내인 경우에 적용합니다. 그 외에는 전체 CDR을 복사합니다. 잠금을 해제한 후에 헤더와 길이를 검증하고 결과 객체에 본문 소유권을 넘깁니다.

4바이트 조건 조회 중 한 버킷에서 5건 이상을 방문하고 일치하지 않는 행이 있으면 저장소별로 최대 512 KiB의 프로세스 내부 공간을 확보해 방문한 페이지 번호를 기록합니다. 이후 같은 시작 페이지를 만나면 CPU가 관련 메모리를 미리 읽도록 요청할 수 있습니다. 다른 프로세스가 행을 변경해도 매번 잠금 안에서 현재 연결과 각 행을 다시 확인합니다. 이 공간을 확보하지 못해도 조회는 계속됩니다.

## 공유메모리 크기별 삽입·검색·삭제 시험

Release로 빌드한 뒤 소스 루트에서 실행합니다. 전체 시험은 공유메모리 60 MiB와 입력·출력 객체용 별도 프로세스 메모리를 사용합니다. CTest의 `size_smoke`는 4 MiB에서 대표 사례의 정확성만 검사합니다.

```sh
./build/dss_size_benchmark tests/Sensor.idl build/size-raw.csv
python3 tools/size_summary.py build/size-raw.csv build/size-summary.csv build/size-results.md
```

Windows에서는 첫 명령의 실행 파일을 `.\build\Release\dss_size_benchmark.exe`로 지정하고 두 번째 명령은 `python`으로 실행합니다. GitHub Actions의 Windows와 Linux Release 작업에도 같은 시험이 포함됩니다. 실행 요약의 표는 µs/호출, 각 작업이 제공하는 CSV는 ns/호출입니다.

- 크기 시험은 32건을 저장하며 4바이트 캡슐화를 포함한 CDR 전체 크기를 28 B, 32 B, 이후 두 배씩 1 MiB까지 늘립니다. `Sensor`의 가변 페이로드 크기는 전체 크기에서 28 B를 뺀 값입니다.
- 건수 시험은 CDR 256 B로 고정해 100건, 1천 건, 1만 건, 10만 건을 저장합니다.
- 미리 준비한 정적 객체와 동적 객체를 각각 같은 도메인에서 단일 스레드로 시험합니다. 빈 토픽에 서로 다른 복합 키로 순서대로 삽입하고, 섞은 순서로 모든 키와 모든 `zone`을 조회합니다. 기본키 삭제 후 다시 채우고 `zone` 조건으로 삭제합니다. 기본키는 호출당 1건, 조건은 4건입니다.
- 시간에는 API 내부의 직렬화, 인덱스 처리와 조회 결과 복원이 포함됩니다. 입력 생성, 타입 등록, 조건 삭제용 재삽입과 삭제 후 잔여 공간 검사는 제외합니다. 예열 시 모든 검색 결과를 예상 CDR과 대조합니다. 매회 성공 여부, 처리 건수, 삭제 후 빈 테이블, 대표 키와 두 조건의 검색 실패, 여유 공간 복구를 검사합니다.
- 예열 1회 후 5회 측정하고 각 회차의 호출당 평균에서 중앙값을 구합니다. 한 회차는 최소 1주기이며 작은 입력은 2,048건과 CDR 합계 4 MiB 이내에서 주기를 반복합니다. 같은 프로세스 안에서 성공한 조회를 측정하므로 프로세스 간 경합, IPC 지연, 검색 실패 시간은 포함되지 않습니다. 러너 부하에 따라 시간이 달라질 수 있습니다.
