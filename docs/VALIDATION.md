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

## Boost 기준 버전과 독립형의 크기별 비교

GitHub Actions의 `Boost vs native` 작업에서 Windows와 Linux가 각각 기존 Boost 커밋 `8cb26cde218ff5fbc67a12ca5886a5c6e9c62d91`, 최적화 전 독립형 `d78b8336bb6c8c93f9eb0da1985be984802d1b6e`과 현재 커밋을 별도 디렉터리에 빌드합니다. Boost 1.87.0 헤더는 기준 라이브러리에만 지정합니다. 비교 프로젝트와 이전 버전의 소스는 고객용 소스에 포함되지 않습니다.

동일한 정적 코드를 생성해 일치 여부를 확인하고, 같은 C++17 시험 클라이언트를 각 라이브러리에 연결합니다. 먼저 두 토픽과 네 개의 조건 인덱스를 사용해 고정 시드의 50,000개 원시 연산을 재생합니다. 키 갱신, 값·조건 변경, 성공 및 실패 조회, 키 삭제, 전체 조회가 포함됩니다. 순서가 보장되지 않는 결과는 정렬한 뒤 반환 건수와 데이터가 들어 있는 세 기록 파일을 바이트 단위로 대조합니다. 두 독립형 버전을 별도 프로세스로 실행해 리비전 1의 데이터를 새 프로그램이 읽고 수정·삭제하는지, 리비전 2의 매핑을 구형 프로그램이 변경 없이 거부하는지도 검증합니다.

성능 비교는 같은 러너에서 세 프로그램을 순차 실행합니다. 다섯 회차에 걸쳐 실행 순서를 교대하며 각 프로세스는 새 128 MiB 세그먼트를 엽니다. 기존 60 MiB 기본 시험과 달리 세 버전 모두 10만 건과 인덱스를 담을 여유를 둡니다. 크기와 건수는 [독립형 시험](INDEPENDENT_BUILD.md)과 같습니다. 사용한 컴파일러와 저장소 내부 동작, 직렬화와 결과 복원 비용이 반영된 **버전별 공개 API** 시간입니다. 저장 엔진만의 차이로 단정할 수 없습니다.

- 공통 지표는 빈 토픽에 삽입, 복합 키 조회, `zone` 조건으로 4건 조회, 복합 키 삭제입니다. 기존 API에 직접 조건 삭제가 없어 해당 칸은 비워 둡니다. 독립형의 조건 삭제는 별도 재삽입 후 측정합니다.
- 예열 때 모든 키와 조건의 실제 조회 결과를 기대하는 CDR 바이트와 비교합니다. 매 주기마다 삽입·삭제 결과 건수, 삭제 후 조회 실패, 여유 공간 복구를 확인합니다. Boost의 해시 버킷은 삭제 후 유지되므로 예열 직후의 빈 상태를 회수 기준으로 둡니다.
- `used_bytes`는 각 회차 예열 후 첫 삽입 묶음이 소비한 추가 공유메모리입니다. 이미 할당된 버킷과 초기 인덱스, 프로세스의 힙 공간은 빠져 있으므로 전체 메모리 사용량과 다릅니다.
- 각 표의 시간 변화율은 (현재 시간 ÷ 해당 기준 버전 시간 − 1) × 100입니다. 양수는 시간 증가를 나타냅니다. 성능 수치에는 합격 기준을 두지 않습니다. 원시 연산 결과가 다르거나 유효한 측정치가 누락되면 작업이 실패합니다.

두 기준 커밋의 소스와 Boost 헤더가 로컬에 있으면 다음과 같이 재현할 수 있습니다. Windows에서는 세 구성 명령에 `-G "Visual Studio 17 2022" -A x64`를 추가하고 Python 실행 파일 이름을 환경에 맞춥니다.

```sh
cmake -S tests/compare -B build/boost -DCMAKE_BUILD_TYPE=Release \
  -DDSS_REFERENCE_SOURCE=../DynamicType-original -DDSS_REFERENCE_HEADERS=../boost_1_87_0
cmake -S tests/compare -B build/previous -DCMAKE_BUILD_TYPE=Release -DDSS_PREVIOUS_SOURCE=../DynamicType-previous
cmake -S tests/compare -B build/native -DCMAKE_BUILD_TYPE=Release
cmake --build build/boost --config Release --parallel 2
cmake --build build/previous --config Release --parallel 2
cmake --build build/native --config Release --parallel 2
python3 tools/run_comparison.py build/boost build/native results --previous build/previous
python3 tools/compare_sizes.py results/boost-raw.csv results/native-raw.csv results/comparison.csv results/comparison.md --previous results/previous-raw.csv
```

## 데이터 크기와 복합키 필드 수의 교차 시험

위 비교용 Release 빌드 중 기존 Boost와 현재 독립형을 사용합니다. 같은 OS 러너에서 5회에 걸쳐 매번 키 필드 수의 실행 순서를 한 칸씩 옮기고, 각 필드 수에서 먼저 측정하는 버전을 번갈아 바꿉니다. 매 실행은 새 128 MiB 세그먼트를 사용합니다. 고객용 라이브러리와 공유메모리 형식에는 변경이 없습니다.

- `tests/compare/Keys.idl`은 32비트 정수 8개 중 앞의 1·2·3·4·8개에 `@key`를 붙입니다. 두 조건 필드와 측정값, 바이트 시퀀스는 동일합니다. 키는 각각 4·8·12·16·32 B이며 전체 CDR 크기에는 캡슐화와 키가 포함됩니다. 기존 Sensor 시험과 최소 크기가 다릅니다.
- 32건을 고정하고 52 B와 64 B부터 1 MiB까지 2배 간격으로 총 16개 크기를 측정합니다. 별도로 256 B를 고정하고 100·1,000·10,000·100,000건을 측정합니다. 각 경우에 다섯 키 구성과 정적·동적 API를 모두 사용합니다.
- 키는 중복되지 않도록 17비트 정수의 비트를 필드별로 분산합니다. 측정 전 한 필드만 다른 키의 조회 실패와 삭제 실패, 이웃 키 보존, 비키 필드 갱신, 같은 토픽에서 정적·동적 타입 간 접근을 검사합니다. 예열과 측정은 기존 Sensor 시험과 같은 코드를 씁니다.
- 숫자는 회차별 호출당 평균 시간의 중앙값입니다. 키 검색은 존재하는 전체 키로 한 건을 복원합니다. 조건 검색과 조건 삭제는 한 번에 4건입니다. 부분 키 조회, 문자열 키, 다중 프로세스 경합 성능은 이 시험에 포함되지 않습니다.
- 원시 CSV는 버전별로 1,000행이고 집계 CSV는 OS별 400행입니다. `key_fields`가 키 필드 수이며 시간 단위는 ns입니다. Boost의 조건 삭제 값은 공란입니다.

```sh
python3 tools/run_keys.py build/boost build/native results
python3 tools/compare_keys.py results/boost-keys-raw.csv results/native-keys-raw.csv results/keys.csv results/keys.md
```
