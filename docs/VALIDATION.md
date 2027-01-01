# 검증 결과와 재현 절차

## Windows 및 Linux Actions

[브랜치별 실행 기록](https://github.com/ryudegel/DynamicType/actions/workflows/native-shm-ipc.yml)에서 대상 커밋의 결과를 확인할 수 있습니다. [첫 Windows 성공 실행](https://github.com/ryudegel/DynamicType/actions/runs/53116662683)은 MSVC 19.44 x64 Release의 CTest 6개와 `verify_all_rules`를 통과했습니다. Linux Release 및 Linux Debug의 ASan, UBSan 및 누수 검사도 통과했습니다.

[후속 실행](https://github.com/ryudegel/DynamicType/actions/runs/53117315074)에서는 독립 시험 7개, Windows 배치 빌드 및 Linux 정적 검사까지 통과했습니다. 현재 구성은 코어 9개 구현 파일 모두에 엄격한 경고 검사를 적용합니다. 새 `codec_cache_test`가 다차원 배열의 CDR 왕복, 배열 차원의 곱과 CDR 길이 초과, 문자열 종단 오류, 캐시의 모든 잘림 위치와 동결 타입 보호를 검사합니다. Windows에서는 CMake와 독립 배치 빌드를, Linux Release에서는 선택한 clang-tidy 진단도 확인합니다. 선택 외부 모듈의 소스는 Actions에서 가져오지 않습니다.

로컬 Linux 후속 검증에서 독립 구성은 7/7, ShmIPC와 XTypes 및 CDR을 함께 연결한 구성은 9/9 통과했습니다. 잘린 캐시 208개에서 원래 타입 및 출력 개수를 보존했습니다. 기존 Boost 인덱스 구현과 5만 건씩 다섯 차례 비교해 각 회의 바이트가 일치했습니다.

## 최초 후보의 로컬 측정

Linux x86-64 환경에서 GCC 14.2.0, CMake 4.5.2, Python 3.12.16, clang-tidy 23.1.8을 사용했습니다. 아래 수치는 Native v2 최초 후보의 로컬 실행 결과입니다. 후속 커밋의 결과는 해당 커밋의 Actions 기록을 기준으로 확인합니다.

| 대상 | 결과 | 범위 |
|---|---|---|
| 독립 Release | 6/6 | 저장소, C API, 생성기 제한, 프로세스 간 이벤트와 UDP, 모델 대조, 중단 복구 |
| Release + ShmIPC | 7/7 | 링 발행, 동일 키 연속 갱신, 2,048/2,049 경계, 최신 값 키 통지와 삭제, 과부하와 누락 감지 |
| ShmIPC + XTypes + CDR | 8/8 | 위 시험 및 실제 XTypes Traditional preview와 정적 타입 간 양방향 검사. 통합 빌드는 기본 최적화 설정 |
| ASan + UBSan + ShmIPC | 7/7 | Linux Debug. 이 구성은 XTypes 제외. LeakSanitizer 비활성화 |
| verify_all_rules | 종료 코드 0 | 기존 회귀 시험. assert 활성화. 음성 시험의 오류 메시지 포함 |
| 정적 점검 | 선정 진단 0건 | 6개 구현 파일과 지정 헤더. MISRA 판정 범위는 MISRA_REVIEW.md 참고 |
| 기존 구현 대조 | 5/5 동일 | 50,000건 고정 시퀀스 재실행, 회당 비교 출력 54,750,657바이트 |
| 심볼 점검 | 기존 280개 유지, 5개 추가 | GCC 공유 라이브러리에 대해 nm -DC의 DSS:: 및 dss_ 접두사만 대조. 바이너리 호환 보증은 제외 |

저장소 시험에는 두 개의 별도 쓰기 프로세스가 96개 키를 두 차례 기록한 결과와 130,007바이트의 정적·동적 페이로드 갱신이 포함됩니다. 모델 대조는 크기가 다른 세 영역에서 각 25,000단계를 독립적인 순차 탐색 모델과 비교했습니다. 7회의 자식 프로세스 강제 종료는 행 작성 도중, 커밋 전후, 다중 삭제 도중, 복구 도중 등을 포함합니다. 고장 주입 지점 밖의 모든 상황을 증명하지는 않습니다.

## 기준 소스

| 저장소 | 커밋 |
|---|---|
| [DynamicType](https://github.com/ryudegel/DynamicType) | `8cb26cde218ff5fbc67a12ca5886a5c6e9c62d91` |
| ShmIPC | 로컬 V4 헤더, ABI 버전 5 |
| [dds-xtypes](https://github.com/ryudegel/dds-xtypes) | `f9b38d8a16fefdb5d51a94e31e21e0cb83a9860b` |
| [dds-cdr](https://github.com/ryudegel/dds-cdr) | `46272253924a71acda372e1d33aca3181d590b73` |

각 저장소에서 해당 빌드에 필요한 소스를 사용했습니다. 모든 저장소의 전체 테스트를 실행한 것은 아닙니다. 외부 의존 소스는 포함하지 않습니다. 별도 네트워크 다운로드 없이 사용자가 이미 보유한 경로를 지정합니다.

## 빌드

기본 시험은 README의 독립 빌드 절차를 사용합니다. ShmIPC와 XTypes 연결을 함께 검사할 때는 아래와 같이 로컬 디렉터리를 지정합니다. ShmIPC만 사용할 때는 마지막 두 옵션을 생략합니다.

```sh
cmake -S . -B build/all -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON \
  -DDSS_SHMIPC_SOURCE="$PWD/../ShmIPC" \
  -DDSS_XTYPES_SOURCE="$PWD/../dds-xtypes" \
  -DDSS_CDR_SOURCE="$PWD/../dds-cdr"
cmake --build build/all -j 3
(cd build/all && ctest --output-on-failure)
```

기본 코어를 링크할 때 XTypes와 CDR은 필요하지 않습니다. 링은 `dss_shmipc_v4` 인터페이스 타깃을 사용하는 소비자에게만 활성화됩니다. ShmIPC의 표준 V4 헤더와 ABI 버전 5, 인라인 용량 2,048바이트를 확인합니다.

```sh
cmake -S . -B build/sanitize -DCMAKE_BUILD_TYPE=Debug \
  -DDSS_BUILD_TESTS=ON -DDSS_STRICT=ON -DDSS_SANITIZE=ON \
  -DDSS_SHMIPC_SOURCE="$PWD/../ShmIPC"
cmake --build build/sanitize -j 2
(cd build/sanitize && ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1 ctest --output-on-failure)
sh tools/analyze_native.sh build/native
```

기존 verify_all_rules는 고정된 도메인을 사용·삭제할 수 있으므로 분리된 시험용 IPC 환경에서만 실행합니다. 기존 도메인을 사용 중인 장비에서 실행하지 마세요. XTypes 또는 벤더 인증용 시험이 아닙니다.

## Boost.MultiIndex 기준 대조

이 대조에만 **별도 기존 구현**과 Boost 1.87 헤더가 사용됩니다. 새 코어의 빌드 및 실행에 Boost 경로를 추가하지 않습니다. 기준 소스 디렉터리를 수정하지 말고 별도 출력 경로에 빌드합니다.

```sh
cmake -S ../DynamicType-original -B build/boost-ref -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-isystem /path/to/boost-1.87/include"
cmake --build build/boost-ref --target dss_core -j 3
sh tools/compare_indexes.sh ../DynamicType-original build/boost-ref build/native
```

두 실행 파일은 각자 자신의 헤더와 공유 라이브러리로 빌드됩니다. 두 토픽, 각 512개 가능한 복합 키, 네 조건마다 17개의 값, 본문 길이 16~266바이트를 사용합니다. 한 회에 쓰기 24,831건, 기본키 삭제 5,066건, 기본키 조회 5,009건, 조건 조회 15,094건입니다. 각 조회의 반환 내용을 정렬하고 개수, 길이, 바이트와 최종 상태를 비교합니다. 키·조건 바이트를 직접 주입하는 원시 API 시험입니다. 새 일괄 삭제 기능은 별도 모델 및 통합 시험에서 검증했습니다.

### 실행 시간 참고값

각 회의 호출별 평균을 5회 구한 후 그 중앙값을 표시했습니다. 단위는 나노초입니다. 로그에서 ref는 기존 코드, new는 새 코드입니다.

| 연산 | 기존 Boost | Native v2 |
|---|---:|---:|
| 쓰기·갱신 | 2,227 | 655 |
| 기본키 삭제 | 1,525 | 403 |
| 기본키 조회 | 315 | 256 |
| 조건 0 조회 | 4,169 | 1,738 |
| 조건 1 조회 | 3,979 | 1,679 |
| 조건 2 조회 | 3,902 | 1,675 |
| 조건 3 조회 | 3,845 | 1,654 |

각 측정은 동일한 시드 4179로 같은 입력을 반복합니다. 실행 순서는 매회 바꿉니다. 계측 비용과 반환 컨테이너 준비 비용을 포함합니다. 단일 프로세스의 작은 합성 데이터이며 특히 기본키 조회 시간은 회차마다 변동합니다. IPC 지연, 대량 프로세스 경합, 실제 UMAA 부하, 메모리 사용량, 지연 상한과 제품 성능 판단에는 별도 측정이 필요합니다.

## 검증하지 않은 범위

Windows의 외부 모듈 통합, ARM64, 실제 RTI DDS 통신, 전체 XTypes 문법과 표현 방식, Python/C# 런타임, 제품 워크로드와 MISRA 전체 규칙은 검증하지 않았습니다. 본 구현은 별도 도메인에서 평가하는 후보입니다.
