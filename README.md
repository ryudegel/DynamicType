# DSS Shared Memory Multi-Language Library

C++17 PIMPL 기반의 공유 라이브러리(`libdss_core.so` / `dss_core.dll`)와 Python · C# 바인딩, IDL/XML 스태틱 코드 생성기를 포함한 DSS 공유메모리 저장소 프로젝트입니다.

## 주요 특징

- **ABI 안정 `.h` / `.cpp` 분리 (PIMPL + Thin Template Wrapper):**
  - `src/*.cpp` 로직 패치 시 `dss_core` 공유 라이브러리만 재빌드하여 교체 배포 가능(응용 SW 재빌드 불필요).
  - 클라이언트 헤더(`include/*.h`)에서 Boost 및 OS 네이티브 헤더(`<windows.h>`, `<pthread.h>`, `<winsock2.h>`)를 완전히 은닉.
  - Windows `windows.h`의 `min`/`max` 매크로 충돌(`C4003`, `C2589`) 방어 코드(`NOMINMAX` + `#undef min/max`) 전 `.cpp` 기본 반영.
- **동적 & 스태틱 동일 SHM 토픽 상호운용:**
  - `CTypeRegistry` + `CDynamicInstance` 기반 동적 접근(OMG XCDR1 `CDR_LE`, `@key`, `@cond`, `@optional`, `union`, N차원 배열, `char[N]` 텍스트/바이너리 공존).
  - `tools/dss_idl_gen.py`로 생성한 C++17 스태틱 구조체와 동적 앱 · Python · C#이 동일 SHM 토픽을 양방향 공유.
- **크래시 복구 동기화 및 이벤트 버스:**
  - `CShmRobustMutex`: Linux `PTHREAD_MUTEX_ROBUST` / Windows `WAIT_ABANDONED` 자동 복구.
  - `CShmEventBus`: MPMC 링버퍼 + Lock-Free Seqlock 구독자 + OS Doorbell(Linux futex / Windows 8-phase Event).
- **고속 스키마 로딩 캐시 (`CTypeRegistry`):**
  - `CacheValidationMode` (`DISABLED`, `FINGERPRINT`, `TRUST_CACHE`), OS 독립 Unix 초 지문, 커스텀 로컬 캐시 경로(`set_cache_file_path`) 지원.

## 디렉터리 구조

```text
.
├── CMakeLists.txt
├── build_windows_dll.bat
├── include/
│   ├── DssExport.h
│   ├── CShmRobustMutex.h
│   ├── CShmEventBus.h
│   ├── CTypeRegistry.h
│   ├── CDynamicInstance.h
│   ├── DssShmDataStore.h
│   ├── DssUdpIpcAndAgent.h
│   └── dss_c_api.h
├── src/
│   ├── CShmRobustMutex.cpp
│   ├── CShmEventBus.cpp
│   ├── CTypeRegistry.cpp
│   ├── CDynamicInstance.cpp
│   ├── DssShmDataStore.cpp
│   ├── DssUdpIpcAndAgent.cpp
│   └── dss_c_api.cpp
├── tools/
│   └── dss_idl_gen.py
├── python/
│   ├── dss_client.py
│   └── verify_python_shm.py
├── csharp/
│   ├── DssClient.cs
│   └── Program.cs
├── main.cpp
├── verify_all_rules.cpp
└── bench.cpp
```

## 빌드 방법

### Linux (CMake)

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/verify_all_rules
```

### Windows (Visual Studio x64 Native Tools Command Prompt)

```bat
set BOOST_ROOT=C:\local\boost_1_84_0
build_windows_dll.bat
```

> **참고:** Boost 헤더는 `src/DssShmDataStore.cpp`(`dss_core` 빌드)에만 필요합니다. `dss_core`를 링크하는 응용 SW는 Boost 헤더 없이 `include/`만으로 빌드됩니다.

## IDL/XML → C++17 스태틱 타입 생성

```bash
python3 tools/dss_idl_gen.py ./schemas_dir -o generated_types.hpp -v
```

## ABI 무재빌드 패치 검증

릴리스 전 공개 헤더 변경 여부를 아래 명령으로 확인할 수 있습니다. 출력이 비어 있으면 `dss_core` 바이너리(`.so`/`.dll`)만 교체 배포할 수 있습니다.

```bash
git diff <이전_태그>..HEAD -- include/
```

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
