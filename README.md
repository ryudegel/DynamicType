# DSS 공유메모리와 IPC · Native v2

이 빌드는 DynamicType의 Boost.Interprocess와 Boost.MultiIndex를 대체하는 검증용 구현입니다. 저장소와 기본 IPC에는 외부 라이브러리 설치가 필요 없습니다. C++17, 64비트 환경, Linux 또는 Windows의 시스템 API를 사용합니다.

## 독립형 동적 타입

`CTypeRegistry`와 `CDynamicInstance`를 고객용 코어에 유지합니다. 상용 XTypes 및 dds-cdr 소스 없이 고객용 트리를 만드는 명령은 `python3 tools/export_customer_source.py customer`입니다. [빌드와 마이그레이션 안내](docs/INDEPENDENT_BUILD.md)에 멤버 ID 조회, 선택 필드, 공유 형식과 캐시 전환 방법을 정리했습니다. 세 가지 Actions 구성은 이 트리에서 빌드합니다.

**업데이트** 새 세그먼트는 리비전 2로 생성합니다. 새 라이브러리는 기존 리비전 1을 그대로 읽고 쓰며, 구버전 프로그램은 리비전 2를 열 수 없습니다. [버전 전환 방법](docs/INDEPENDENT_BUILD.md)과 [세 버전 비교 시험](docs/VALIDATION.md)을 참고하세요.

**주의** 기존 Boost 세그먼트와 새 세그먼트는 별개입니다. 이 코드를 적용해도 기존 데이터가 자동으로 이전되지 않습니다. 기존 응용 프로그램은 기존 버전으로 운용하고, 시험 환경에서 모든 참여 프로그램을 함께 빌드해 검증하세요.

- [설계 및 사용 예제](docs/NATIVE_STORE.md)에서 인덱스, 장애 복구, ShmIPC, XTypes, 이전 절차를 확인할 수 있습니다.
- [검증 결과와 재현 절차](docs/VALIDATION.md)에 기존 Boost 구현과의 대조 시험 및 빌드 설정이 있습니다.
- [MISRA C++ 검토 기록](docs/MISRA_REVIEW.md)에 검사한 범위와 남은 편차 후보를 적었습니다.

Actions 구성은 Windows x64와 Linux의 기본 CTest 및 별도 회귀 시험을 실행합니다. 선택적 외부 모듈은 로컬 경로로만 연결합니다.

## 기존 프로젝트 개요

C++17 PIMPL 기반의 공유 라이브러리(`libdss_core.so` / `dss_core.dll`)와 Python · C# 바인딩, IDL/XML 스태틱 코드 생성기를 포함한 DSS 공유메모리 저장소 프로젝트입니다.

## 주요 특징

- **`.h` / `.cpp` 분리 (PIMPL + Thin Template Wrapper):**
  - C++ 템플릿과 세그먼트 형식이 변경되었으므로 이 버전은 참여 프로그램 재빌드가 필요합니다.
  - 클라이언트 헤더(`include/*.h`)에서 OS 네이티브 헤더(`<windows.h>`, `<pthread.h>`, `<winsock2.h>`)를 완전히 은닉.
  - Windows `windows.h`의 `min`/`max` 매크로 충돌(`C4003`, `C2589`) 방어 코드(`NOMINMAX` + `#undef min/max`) 전 `.cpp` 기본 반영.
- **동적 & 스태틱 동일 SHM 토픽 상호운용:**
  - `CTypeRegistry` + `CDynamicInstance` 기반 동적 접근(OMG XCDR1 `CDR_LE`, `@key`, `@cond`, `@optional`, `union`, N차원 배열, `char[N]` 텍스트/바이너리 공존).
  - `tools/dss_idl_gen.py`로 생성한 C++17 스태틱 구조체와 동적 앱 · Python · C#이 동일 SHM 토픽을 양방향 공유.
- **크래시 복구 동기화 및 이벤트 버스:**
  - `CShmRobustMutex`: Linux `PTHREAD_MUTEX_ROBUST` / Windows `WAIT_ABANDONED` 자동 복구.
  - `CShmEventBus`: MPMC 링버퍼 + Lock-Free Seqlock 구독자 + OS Doorbell(Linux futex / Windows 8-phase Event).
- **고속 스키마 로딩 캐시 (`CTypeRegistry`):**
  - `CacheValidationMode` (`DISABLED`, `FINGERPRINT`, `TRUST_CACHE`), OS 독립 Unix 초 지문, 커스텀 로컬 캐시 경로(`set_cache_file_path`) 지원.

## 기본 빌드와 시험

Linux에서 CMake 3.16 이상을 사용합니다. 시험 및 정적 타입 생성에는 Python 3.10 이상이 필요합니다. 테스트를 빼려면 `DSS_BUILD_TESTS=OFF`로 구성하세요.

```sh
cmake -S . -B build/native -DCMAKE_BUILD_TYPE=Release -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON
cmake --build build/native -j 3
(cd build/native && ctest --output-on-failure)
```

Windows에서는 Visual Studio x64 Native Tools Command Prompt에서 `build_windows_dll.bat`를 실행하거나 CMake로 빌드할 수 있습니다. Windows Server 2022 x64와 Visual Studio 2022의 CMake Release 구성은 [GitHub Actions](https://github.com/ryudegel/DynamicType/actions/workflows/native-shm-ipc.yml)에서 시험합니다.

```powershell
cmake -S . -B build/win -G "Visual Studio 17 2022" -A x64 -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON
cmake --build build/win --config Release --parallel 2
ctest --test-dir build/win -C Release --output-on-failure
```

## IDL/XML 파일로 C++ 구조체 생성

```sh
python3 tools/dss_idl_gen.py tests/Sensor.idl -o build/native/Sensor.hpp -v
```

한 타입의 조건 필드는 최대 4개입니다. 초과하면 코드 생성과 새 저장소의 타입 등록을 거부합니다. 원시 데이터로 기록하는 경우 해시와 키 정보는 호출자가 검증해야 합니다.

## 런타임 타입 생성 · 등록 전 수정 · SHM 동결 (`v7`)

XML/IDL 파일 없이 코드로 타입을 직접 생성하거나 로드된 타입을 수정할 수 있습니다.

SHM 토픽에 등록(`register_topic_type`)하거나 인스턴스화(`CDynamicInstance::create`)하는 순간 해당 타입과 모든 중첩 의존 타입이 영구 동결됩니다.

또한 SHM에 64비트 스키마 해시를 기록하여 프로세스 간 타입 스키마 불일치를 검증합니다.

### 사용 예제

```cpp
DSS::CTypeRegistry reg;

// 1. 코드로 동적 구조체 생성 (등록 전 수정 가능)
reg.define_struct("Runtime::SensorReport")
   .add_field("sensor_id", DSS::FieldKind::INT32, /*is_key=*/true)
   .add_field("zone", DSS::FieldKind::STRING, false, /*is_cond=*/true, false, 32)
   .add_array("msg", DSS::FieldKind::CHAR8, {64});

// 2. SHM 등록 전 필드 추가/수정/삭제 가능
reg.add_member("Runtime::SensorReport", "value", DSS::FieldKind::FLOAT64);

// 3. SHM 토픽 등록
//    타입 재귀 동결 및 SHM에 64비트 스키마 해시 기록
DSS::DssDomainShmStore store(0, 16 * 1024 * 1024, reg);
bool ok = store.register_topic_type("SensorTopic", "Runtime::SensorReport");

// 4. 등록 이후 필드 수정 시도는 실패
assert(!reg.add_member(
    "Runtime::SensorReport",
    "late_field",
    DSS::FieldKind::INT32
));
```

### 주요 동작

- **런타임 타입 생성:** XML/IDL 정의 없이 코드에서 구조체 타입 생성
- **등록 전 타입 수정:** SHM 등록 전 필드 추가, 수정, 삭제 지원
- **재귀 동결:** 타입 등록 또는 인스턴스화 시 중첩 의존 타입까지 동결
- **변경 방지:** 동결된 타입에 대한 구조 변경 요청 차단
- **스키마 검증:** SHM에 기록된 64비트 스키마 해시를 이용해 프로세스 간 타입 불일치 검증
