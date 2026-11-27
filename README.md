<<<<<<< HEAD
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
=======
# DynamicType
>>>>>>> 1ea450672061f22dbd4adb7b69152138a946deac
