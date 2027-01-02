# 검증 결과와 재현 절차

## P8 복사량과 인덱스 기록량 감소

### 구조상 줄일 수 있는 작업

[P7 실행](https://github.com/ryudegel/DynamicType/actions/runs/53243999446)에서 Boost보다 삽입 시간이 길었던 네 조합은 모두 Ubuntu의 1 MiB 시험입니다. 이 크기에서 비용의 대부분을 차지할 수 있는 본문과 행 관리 비용을 나누어 검토했습니다.

- 정적·동적 삽입은 호출자에게 독립적인 CDR을 돌려주고 공유메모리에도 독립적인 내용을 저장합니다. 입력을 빌려 두지 않고 임의의 새 본문 B바이트를 두 곳에 완성하려면 두 결과에 각각 B바이트가 필요합니다. 현재 방식에서 행 관리 비용을 줄여도 이 비용은 남습니다.
- 일반 삽입에서는 새 행의 136바이트 헤더를 연결이 확정되면 한 번만 기록합니다. 기존의 추가 56바이트 기록을 없앴습니다. 비어 있지 않은 버킷마다 이웃 행의 연결 56바이트 중 4바이트만 바꿉니다. 해당 버킷이 h개일 때 새 행과 이웃 행에 복사를 요청하는 양이 56 + 52 × h바이트 줄어듭니다. GCC에서 최적화를 끈 경우와 `-O3 -DNDEBUG`를 적용한 경우에 각각 조건 필드 0·2·4개, 본문 52 B·64 KiB·1 MiB에서 서로 다른 키를 두 번씩 삽입했습니다. 두 빌드에서 18건 모두 공유메모리를 대상으로 한 `memcpy` 길이의 감소량이 식과 일치했습니다. 실제 메모리 버스 전송량은 별개입니다.
- 분할 가능한 정적 키 조회에서는 CDR 4 KiB 이상, 고정 부분 256 B 이하일 때 가변 본문을 한 번만 복사합니다. 잠금을 해제한 뒤 고정 부분과 길이를 검증하고 결과 객체로 본문 버퍼를 넘깁니다. 작은 행에서는 키 버퍼의 길이를 유지합니다.
- 원시 갱신에서는 저장할 구간의 기존 내용이 임의의 값일 수 있습니다. 변경 여부를 별도로 보장하지 않는 한 생략할 부분은 비교해야 합니다. 비교 단위를 늘린 실험은 일관된 단축을 보이지 않아 채택하지 않았습니다.
- 4바이트 조건 검색에서는 컴파일러별 미리 읽기 명령을 제거했습니다. 잠금 안에서 후보 페이지의 현재 연결을 묶어 읽고 실제로 방문한 행을 모두 검증합니다. 공유메모리 형식과 해시를 유지하므로 충돌한 행의 검사 횟수는 줄지 않습니다.

### 로컬 측정

[P7](https://github.com/ryudegel/DynamicType/commit/1b53dbc7e4e1abed2ff7af87957305803d0ded63)과 P8을 Linux x64에서 GCC 14, C++17, `-O3 -DNDEBUG`로 따로 빌드했습니다. Keys와 Sensor 생성 헤더가 일치합니다. 버전 순서를 바꿔 가며 측정한 호출당 경과 시간의 중앙값입니다. 음수는 시간이 줄어든 경우입니다. 처음 네 행 외에는 키 필드 4개입니다. 삽입과 키 조회는 32건, 원시 갱신은 미리 직렬화한 두 본문을 번갈아 쓰는 한 키 시험입니다.

| 작업 | P7 (µs) | P8 (µs) | 시간 변화 | P8이 짧은 횟수 |
|---|---:|---:|---:|---:|
| 1 MiB 정적 삽입, 키 필드 1개 | 121.061 | 127.932 | +5.7% | 2/5 |
| 1 MiB 정적 삽입, 키 필드 2개 | 162.656 | 138.312 | −15.0% | 3/5 |
| 1 MiB 정적 삽입, 키 필드 3개 | 120.814 | 153.369 | +26.9% | 2/5 |
| 1 MiB 동적 삽입, 키 필드 3개 | 150.248 | 134.098 | −10.7% | 2/5 |
| 4 KiB 정적 키 조회 | 0.192 | 0.196 | +2.0% | 9/15 |
| 64 KiB 정적 키 조회 | 4.053 | 2.409 | −40.6% | 13/15 |
| 1 MiB 정적 키 조회 | 125.527 | 84.277 | −32.9% | 15/15 |
| 256 B 10만 건, 정적 조건 조회 | 0.788 | 0.917 | +16.4% | 3/15 |
| 256 B 10만 건, 동적 조건 조회 | 1.779 | 1.916 | +7.7% | 5/15 |
| 64 KiB 원시 갱신, 단독 | 1.414 | 1.443 | +2.1% | 5/15 |
| 64 KiB 원시 갱신, 읽기와 동시 | 5.687 | 5.940 | +4.5% | 5/15 |

`small_crud`에서 52 B~2 KiB 7개 크기와 키 1·2·3·4·8개를 조합해 각각 15회 측정했습니다. 조합별 시간 변화율 35개의 중앙값은 정적 삽입 −6.1%, 동적 삽입 −5.1%, 정적 키 조회 −0.4%, 정적 조건 조회 +1.1%입니다.

`keys`의 삽입 직후 조건 조회는 한 번에 4건을 반환합니다. 256 B 10만 건을 예열해 조회만 반복한 별도 7회 시험에서는 정적 조건 조회 +23.4%, 동적 조건 조회 +4.1%였습니다. 크기마다 새 세그먼트에서 정적 키 조회만 반복한 11회 시험의 프로세스 CPU 시간은 64 KiB −40.2%, 1 MiB −34.1%입니다. 서로 다른 환경에서 같은 비율로 빨라진다는 보장은 없습니다.

### 정합성과 호환성

Release와 ASan·UBSan에서 각각 13개 묶음이 통과했습니다. LeakSanitizer는 제외했습니다. 새 헤더를 기록하기 전 종료를 포함해 강제 종료 23건을 검사했습니다. 별도 시험에서 P2 부모가 새 자식의 쓰기를 복구하는 24건과 P2·P3·현재 생성기 및 헤더 조합 5종을 검증했습니다. P7과 같은 5만 건을 재생한 출력 54,750,657바이트가 일치했습니다. `verify_all_rules`와 P0 계측 400개 조합도 확인했습니다.

공개 API와 공유메모리 리비전 1·2 형식은 유지했습니다. Linux에서 확인한 DSS 및 C API 관련 기존 심볼 331개가 남아 있고 비공개 멤버 함수 `read_split_key`가 추가되었습니다. P7 실행 파일의 저장소 및 분할 조회 시험을 P8 라이브러리에서 통과했습니다. 새 헤더의 분할 키 조회를 사용하는 클라이언트는 P8 라이브러리가 필요합니다.

로컬에 CMake와 Boost 헤더, Windows 및 clang-tidy가 없어 이 비교는 P7 대비 결과입니다. 두 OS의 기존 기록으로 집계 스크립트를 모의 검증했습니다. Boost 상대 성능은 같은 러너에서 Boost·P7·P8을 실행한 결과로 따로 확인합니다.

## P7 분할 저장된 행의 조건 조회와 갱신

기준은 [P6](https://github.com/ryudegel/DynamicType/commit/ec346ce65ce02011c6c6c7075aa9f27ad63a18c1)입니다. 이전 [P6 Actions](https://github.com/ryudegel/DynamicType/actions/runs/53238464033)에서 확인한 대용량 삽입, 정적 조건 검색, 직렬화된 본문 갱신을 다시 측정했습니다. 아래는 로컬 Linux x64, GCC 14, C++17, `-O3 -DNDEBUG`에서 P6와 P7을 번갈아 실행한 15회 중앙값입니다. 각 행은 키 필드 4개를 사용합니다. 두 빌드의 Keys 및 Sensor 생성 헤더가 일치합니다.

| 작업 | P6 (µs) | P7 (µs) | 시간 변화 | P7이 짧은 횟수 |
|---|---:|---:|---:|---:|
| 256 B 10만 건, 정적 조건 검색 | 0.852 | 0.779 | −8.6% | 12/15 |
| 32 KiB 32건, 정적 조건 검색 | 10.526 | 4.295 | −59.2% | 14/15 |
| 256 KiB 32건, 정적 조건 검색 | 369.644 | 68.063 | −81.6% | 15/15 |
| 256 KiB 32건, 동적 조건 검색 | 360.634 | 65.787 | −81.8% | 15/15 |
| 1 MiB 32건, 정적 조건 검색 | 1,025.871 | 353.980 | −65.5% | 15/15 |
| 1 MiB 32건, 동적 조건 검색 | 1,170.045 | 338.074 | −71.1% | 15/15 |
| 512 KiB 32건, 정적 삽입 | 46.583 | 49.396 | +6.0% | 5/15 |
| 512 KiB 32건, 동적 삽입 | 44.591 | 44.543 | −0.1% | 7/15 |
| 1 MiB 32건, 정적 삽입 | 115.878 | 121.597 | +4.9% | 7/15 |
| 1 MiB 32건, 동적 삽입 | 119.714 | 125.753 | +5.0% | 6/15 |
| 64 KiB 단일 키, 원시 CDR 교대 갱신 | 1.604 | 1.496 | −6.7% | 12/15 |
| 같은 갱신과 동시에 읽기 스레드 실행, 쓰기 시간 | 5.608 | 5.579 | −0.5% | 9/15 |

`keys`는 한 세그먼트에서 크기를 바꾸며 삽입·키 조회·조건 조회·삭제를 수행합니다. 여러 영역에 걸친 행의 조건 검색도 고정 부분과 가변 데이터를 같은 커서로 읽고 가변 데이터를 결과에 넘길 수 있어 중복 복사가 줄었습니다. 한 번의 조건 검색은 4건을 반환합니다. 위 표의 마지막 두 행은 `key_read`에서 미리 직렬화한 두 본문을 번갈아 쓰는 시간입니다. 이 시험에서 1 MiB 단독 갱신은 2.5% 늘었습니다.

대용량 삽입과 일부 키 조회는 추가 확인이 필요합니다. `keys`에서 64 KiB 정적 삽입은 22.8%, 256 KiB 동적 키 조회는 21.7% 늘었습니다. 크기마다 새 세그먼트를 열고 예열 후 각 API에서 128 MiB를 처리한 별도 15회 시험에서 1 MiB 삽입의 프로세스 CPU 시간은 정적 −1.5%, 동적 +1.4%였습니다. 이때 1 MiB 조건 조회도 정적 +0.7%, 동적 −1.4%였습니다. 크기를 바꾸며 공간을 재사용한 결과를 연속된 영역의 단일 크기 작업에 일반화할 수 없습니다.

`small_crud`의 52 B~2 KiB, 키 1·2·3·4·8개 조합에서 각 조합의 15회 중앙값을 비교했습니다. 35개 변화율의 중앙값은 정적 삽입 −2.5%, 동적 삽입 −3.7%, 정적 조건 조회 −1.4%, 동적 조건 조회 +0.5%입니다.

로컬 Release 및 ASan·UBSan에서 각각 13개 묶음이 통과했습니다. LeakSanitizer는 제외했습니다. P6와 P7이 같은 5만 건을 재생한 출력 54,750,657바이트가 일치했습니다. P0 계측 조합 400개, `verify_all_rules`, P2 부모가 P7 자식의 쓰기를 복구하는 강제 종료 23건, P2·P3·현재 생성기와 헤더 조합 5종을 확인했습니다. 공개 헤더와 공유메모리 레이아웃은 그대로입니다. Linux 공유 라이브러리의 DSS 이름과 C API 심볼은 일치했으며 일부 표준 라이브러리 템플릿 심볼이 달라졌습니다.

비교 스크립트는 기존 Windows·Ubuntu 시료와 모의 실행 파일로 집계와 오류 처리를 검증했습니다. 이 환경에는 CMake, Boost 헤더, Windows 및 clang-tidy가 없어 실제 세 버전 비교와 해당 빌드 검사는 다음 Actions 결과로 확인해야 합니다.

## P6 갱신과 조회 검증

[P5](https://github.com/ryudegel/DynamicType/commit/d3db18bb90c8edc600279b4dbe37c7462ee71fac)와 P6의 저장소를 Linux x64에서 GCC 14, C++17, `-O3 -DNDEBUG`로 따로 빌드했습니다. 비교용 클라이언트에는 양쪽 모두 P6 생성기를 적용해 `Keys.hpp`가 바이트 단위로 일치하는지 확인했습니다. 같은 호스트에서 순서를 바꿔 가며 측정한 각 버전의 호출당 시간 중앙값입니다. Boost 상대 성능은 Windows와 Ubuntu의 각 Actions 작업에서 같은 실행 안의 두 구현을 비교해야 합니다.

| 작업 | 횟수 | P5 (µs) | P6 (µs) | 시간 변화 |
|---|---:|---:|---:|---:|
| 64 KiB 직렬화된 두 본문 교대 갱신, 단독 | 15 | 1.849 | 1.484 | −19.7% |
| 같은 갱신, 읽기 스레드 동시 실행 | 15 | 5.993 | 4.881 | −18.6% |
| 256 B 10만 건, 삽입 직후 정적 조건 조회 | 15 | 1.065 | 0.965 | −9.4% |
| 256 B 10만 건, 삽입 직후 동적 조건 조회 | 15 | 2.091 | 2.022 | −3.3% |
| 64 KiB 32건, 삽입 직후 정적 조건 조회 | 15 | 34.836 | 29.835 | −14.4% |
| 64 KiB 32건, 삽입 직후 동적 조건 조회 | 15 | 39.089 | 14.211 | −63.6% |
| 512 KiB 32건, 삽입 직후 동적 조건 조회 | 15 | 584.240 | 378.223 | −35.3% |
| 16 KiB 32건, 동적 키 조회 | 15 | 0.547 | 0.507 | −7.4% |
| 1 MiB 32건, 동적 키 조회 | 15 | 89.660 | 98.131 | +9.4% |

위 표에서 갱신과 동적 키 조회는 `key_read`, 삽입 직후 조회는 `keys`의 4필드 키 시험입니다. 조건당 4건을 반환합니다. 52 B~2 KiB 소형 CRUD에서 5가지 키 폭과 7가지 크기를 조합한 35개 항목의 정적 조건 조회 시간 변화율 중앙값은 −2.6%였습니다. 같은 35개 항목에서 정적 삽입은 +0.8%, 본문 갱신은 −0.2%였습니다. 메모리 할당과 CPU 부하에 따라 변동이 큽니다. 별도의 10만 건 시험 9회에서는 정적 조건 조회가 삽입 직후 +9.0%, 반복 시 −11.8%여서 두 경우를 구분해야 합니다.

다른 성능 시험과 겹치지 않게 21회씩 추가 측정했습니다. 64 KiB 단독 갱신은 −18.6%, 읽기와 동시에 갱신할 때는 −15.4%였습니다. `--outputs`에서 매번 새 벡터에 받는 64 KiB 정적 조건 조회는 57.41 µs에서 10.33 µs로 줄었지만, 2 KiB는 0.429 µs에서 0.444 µs로 늘었습니다. 1 MiB 동적 키 조회는 경과 시간 중앙값이 +7.7%였고, 별도 프로세스 CPU 시간 비교 15회에서도 +2.4%였습니다. 결과 벡터의 재사용 여부와 행 수가 다른 시험에 이 수치를 적용할 수 없습니다.

로컬 Release와 ASan·UBSan에서 각각 13개 시험 묶음을 통과했습니다. LeakSanitizer는 제외했습니다. `verify_all_rules`와 P0 계측 400개 조합을 확인했고 P5와 같은 50,000건을 재생한 출력 54,750,657바이트가 일치했습니다. `table_recovery_test`는 강제 종료 22건을 검사합니다. 이 중 5건은 연속 공간에 쓰는 도중, 첫 인덱스 변경 후, 게시 직전과 직후, 이전 영역 반환 중에 종료합니다. 로컬에서 P2 부모가 P6 자식의 쓰기를 복구하는 시험도 부분 쓰기 재시도 포함 23건을 통과했습니다. 분할 쓰기 시험과 대형 연속 쓰기 시험은 서로 다른 영역을 사용합니다.

## P5 조회 검증

개발 기준은 [P4](https://github.com/ryudegel/DynamicType/commit/2b94c5414a9a50f27484274713434ececfecc620)입니다. 로컬 Linux에서 P4와 현재 구현에 같은 5만 건을 재생해 출력 54,750,657바이트가 일치했습니다. Release와 ASan·UBSan에서 각각 13개 시험을 통과했습니다. P2 복구 프로그램으로 새 구현의 강제 종료 지점 18개를 검사했습니다. 이 결과는 Windows 및 Ubuntu Actions의 동일 러너 Boost 비교와 구분합니다.

- `P3 small CRUD`의 기존 조건 조회는 호출마다 빈 결과 벡터를 사용합니다. 별도 `--outputs` 시험에서 Boost와 현재 구현에 같은 두 가지 입력을 제공합니다. 매번 새 벡터를 생성하거나 직전 결과를 그대로 넘깁니다. 키 필드 4개, 32건, 조건당 4건, 52 B부터 64 KiB까지 9개 크기에서 측정 전후 전체 CDR을 확인합니다. 로그의 `DSS_OUTPUT_RAW` 행과 `small-crud.md`의 5회 중앙값 표를 사용합니다. 기존 CRUD 집계와 목표 판정은 그대로 유지합니다.
- `keys.csv`로 32 KiB 삽입 직후의 정적·동적 조건 조회와 256 B 10만 건 조회를 각각 확인합니다. 32 KiB에서는 벡터 재사용 시험과 삽입 직후 시험 결과가 다를 수 있습니다. 로컬에서 일관된 개선을 확인하지 못했습니다.
- `P2 key read`는 4 KiB 경계 전후와 8 KiB를 포함합니다. `direct_read_test`와 `table_model_test`는 잘린 데이터와 재시도, 분할·비분할 행 혼합, 충돌 버킷에서 다른 핸들의 교체·삭제 이후 결과와 손상 검출을 확인합니다.

## P3 이후 조회 성능 비교

Windows와 Ubuntu 각각에서 같은 작업 안의 수치를 비교합니다. Boost 기준은 `8cb26cde`, P3 기준은 `a8e02d90`입니다. 각 구현을 별도 디렉터리에 빌드하고 동일한 IDL로 생성한 헤더와 동일한 시험 코드를 사용합니다. 실행 순서를 바꿔 5회 측정한 뒤 회차별 평균의 중앙값을 비교합니다. Actions 성공 여부와 Boost 성능 목표 달성 여부는 별도로 확인합니다.

| Actions 작업 | 확인할 자료 | 해석 |
|---|---|---|
| P3 small CRUD | `key-order.csv`, `key-order-raw.csv` | 키 필드 수별로 52→64→52, 64→52, 53→52, 52→53 B를 각각 새 프로세스에서 실행합니다. 52 B는 빈 시퀀스, 53 B는 1바이트입니다. 같은 크기를 다른 순번에서 비교하고 첫 순번에서 크기별 차이를 확인합니다. 검증 예열 후 첫 측정도 포함합니다. |
| P3 small CRUD | `small-crud.csv` | 32건의 삽입, 본문 갱신, 조건값 변경, 갱신 후 조회와 삭제를 정적·동적 타입별로 비교합니다. |
| P0 lookup | `lookup.csv` | 256 B를 1만·10만 건 저장하고 조건당 4건을 반환합니다. 전체 시간은 비계측 `wall_ns`로 비교합니다. 별도 실행의 `index_ns`와 `copy_ns`로 병목을 확인합니다. 잠금 유지 시간은 두 구간과 겹칩니다. |
| Boost vs native | `comparison.csv`, `keys.csv` | 삽입 직후 Sensor 2 KiB 조건 검색은 `comparison.csv`의 size, static, 2048, 32 행을 사용합니다. `keys.csv`는 기존 Boost와 현재 버전의 전체 크기 시험입니다. |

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

P8부터 `Boost vs native` 작업에서 Boost와 [P7](https://github.com/ryudegel/DynamicType/commit/1b53dbc7e4e1abed2ff7af87957305803d0ded63), 현재 독립형을 같은 OS 러너에서 비교합니다. 세 빌드는 동일한 생성 헤더를 사용해야 합니다. 총 5회 측정하며 매번 키 필드 수의 실행 순서를 한 칸씩 옮깁니다. 각 필드 수에서 두 회차씩 버전 순서를 뒤집고 다음 두 회차에서는 가운데 버전도 바꿉니다. 매 실행은 새 128 MiB 세그먼트를 사용합니다. 비교용 계측을 고객용 라이브러리에 넣지 않습니다.

- `tests/compare/Keys.idl`은 32비트 정수 8개 중 앞의 1·2·3·4·8개에 `@key`를 붙입니다. 두 조건 필드와 측정값, 바이트 시퀀스는 동일합니다. 키는 각각 4·8·12·16·32 B이며 전체 CDR 크기에는 캡슐화와 키가 포함됩니다. 기존 Sensor 시험과 최소 크기가 다릅니다.
- 32건을 고정하고 52 B와 64 B부터 1 MiB까지 2배 간격으로 총 16개 크기를 측정합니다. 별도로 256 B를 고정하고 100·1,000·10,000·100,000건을 측정합니다. 각 경우에 다섯 키 구성과 정적·동적 API를 모두 사용합니다.
- 키는 중복되지 않도록 17비트 정수의 비트를 필드별로 분산합니다. 측정 전 한 필드만 다른 키의 조회 실패와 삭제 실패, 이웃 키 보존, 비키 필드 갱신, 같은 토픽에서 정적·동적 타입 간 접근을 검사합니다. 예열과 측정은 기존 Sensor 시험과 같은 코드를 씁니다.
- 숫자는 회차별 호출당 평균 시간의 중앙값입니다. 키 검색은 존재하는 전체 키로 한 건을 복원합니다. 조건 검색과 조건 삭제는 한 번에 4건입니다. 부분 키 조회, 문자열 키, 다중 프로세스 경합 성능은 이 시험에 포함되지 않습니다.
- 원시 CSV는 버전별로 1,000행이고 집계 CSV는 세 버전 합계 OS별 600행입니다. `key_fields`가 키 필드 수이며 시간 단위는 ns입니다. Boost의 조건 삭제 값은 공란입니다.

```sh
cmake -S tests/compare -B build/p7 -DCMAKE_BUILD_TYPE=Release -DDSS_P7_SOURCE=../DynamicType-p7
cmake --build build/p7 --config Release --target keys key_read --parallel 2
python3 tools/run_keys.py build/boost build/native results --p7 build/p7
python3 tools/compare_keys.py results/boost-keys-raw.csv results/native-keys-raw.csv results/keys.csv results/keys.md --p7 results/p7-keys-raw.csv
python3 tools/run_key_read.py build/boost build/p7 build/native results --p7-baseline
```

P7 소스를 `../DynamicType-p7`에 준비하고 위의 Boost와 현재 독립형 빌드를 먼저 완료합니다. 두 스크립트에서 `--p7`와 인자를 모두 생략하면 기존 두 버전 비교도 가능합니다. `keys.csv`의 `insert_ns`와 `cond_find_ns`에서 삽입과 같은 주기의 조건 검색을 각각 확인합니다.

마지막 명령은 같은 세 버전에서 계측을 끄고 동적 키 조회와 직렬화된 두 값의 교대 갱신을 측정합니다. 결과는 `p7-key-read-raw.csv` 375행과 `p7-key-read.csv` 75행입니다. 로그에는 `DSS_P7_READ_RAW`와 `DSS_P7_READ`로 남깁니다. 64 KiB와 1 MiB의 `write_solo`와 `write_pair`는 각각 단독 갱신과 읽기 스레드가 있는 갱신입니다. 별도 `P2 key read` 작업의 P1 비교 및 구간 계측과 구분합니다.

## P0 검색 구간별 성능시험

기준은 Boost 저장소 `8cb26cde218ff5fbc67a12ca5886a5c6e9c62d91`과 현재 독립형입니다. GitHub Actions의 각 OS별 P0 작업은 두 구현을 같은 러너에서 순차 실행합니다. 시험을 켜면 원본 라이브러리에 연결한 `lookup`과 시험용 별도 DLL 또는 SO에 연결한 `lookup_trace`를 빌드합니다. `tests/compare/p0/instrument.py`가 확인한 소스 위치에만 계측을 삽입하고 빌드 디렉터리에 씁니다. 위치 수가 달라지면 빌드가 실패합니다. 원본 저장소와 고객용 라이브러리에는 계측 코드를 적용하지 않습니다.

- 위 복합키 시험과 같은 정적·동적 데이터, 크기 16종과 건수 4종, 키 필드 수 5종을 사용합니다. 구성마다 새 128 MiB 도메인에서 삽입을 마친 뒤 모든 조회 결과의 CDR을 예열 중 대조합니다. 검색에는 생성, 등록, 삽입과 예열 비용을 넣지 않습니다.
- 키 검색은 성공 1건을 기존 출력 객체에 복원합니다. 조건 검색은 `zone`이 일치하는 4건을 매번 새 결과 목록에 담고 해제합니다. 인덱스 접근 순서는 고정 시드로 섞습니다. 한 배치의 반복 횟수는 `max(1, min(8192, 32 MiB / CDR 크기) / 건수)`의 정수 몫입니다. 단일 프로세스의 직렬 호출이므로 다른 프로세스와의 잠금 경합과 IPC 발행·수신은 포함하지 않습니다.
- 네 실행 파일의 순서와 키 필드 수의 순서를 바꾸어 5회 측정합니다. `lookup-raw.csv`의 4,000개 행에는 같은 회차의 일반 실행과 계측 실행이 나란히 있습니다. `lookup.csv`의 800개 행에는 지표별 중앙값이 있습니다. 각 시간은 **호출당 ns**이며 조건 검색 한 번은 4건입니다. 합성 데이터와 해당 러너에서의 결과입니다.

| CSV 열 | 측정 범위 |
|---|---|
| wall_ns | 계측하지 않은 공개 API 호출 배치의 총 경과 시간 ÷ 호출 수. 구현 간 성능 비교용 |
| trace_ns | 같은 배치를 별도 계측 빌드로 실행한 시간 ÷ 호출 수 |
| encode_ns | 복합키 추출 또는 조건 키 생성. 동적 조건은 필드 이름과 슬롯 확인을 포함 |
| schema_ns | 동적 타입의 스키마 확인 |
| acquire_ns / release_ns | 기존 잠금 가드 생성 및 해제. 획득 시간에는 뮤텍스 자체 비용 포함 |
| hash_ns | Boost 바이트 해시 또는 독립형의 토픽·키 질의와 버킷 계산 |
| index_ns | Boost 토픽 컨테이너 조회와 인덱스 순회, 또는 독립형 복구 확인과 버킷 탐색·일치 판정. 중첩 측정 시간 제외 |
| copy_ns | 공유메모리에서 별도 로컬 CDR로 꺼내는 작업. 독립형 본문 위치 계산과 버퍼 처리 또는 Boost 정적 키 조회의 벡터 복사 포함 |
| create_ns / decode_ns / append_ns | 동적 조건 결과 객체 생성, CDR 역직렬화, 조건 결과 목록에 추가 |
| other_ns | 계측 전체에서 위 구간을 뺀 나머지. 반복문, 임시 객체 해제, 계측 부대 비용 등 포함 |
| held_ns | 획득 직후부터 해제 직전까지의 잠금 유지 시간. 위 구간과 겹치므로 합산 제외 |

Boost의 동적 검색과 정적 조건 검색은 잠근 상태에서 저장된 CDR을 직접 역직렬화합니다. 별도 CDR 복사가 없는 경우에도 역직렬화 내부에는 필드 복사 비용이 있을 수 있습니다. 독립형은 잠금 안에서 CDR을 복사한 뒤 잠금을 풀고 역직렬화합니다. 해당 작업이 없는 열은 공란입니다. 각 구간의 실행 횟수와 중첩 구간 차감 후 회차별 합계를 검사합니다. 구간별 중앙값은 서로 다른 회차에서 나올 수 있습니다. 계측 시간은 시계 호출 등 관측 비용을 포함하며 특히 수십 ns의 차이는 주의해서 해석합니다.

```sh
cmake -S tests/compare -B build/boost -DCMAKE_BUILD_TYPE=Release -DDSS_LOOKUP_PROFILE=ON \
  -DDSS_REFERENCE_SOURCE=../DynamicType-original -DDSS_REFERENCE_HEADERS=../boost_1_87_0
cmake -S tests/compare -B build/native -DCMAKE_BUILD_TYPE=Release -DDSS_LOOKUP_PROFILE=ON
cmake --build build/boost --config Release --target lookup lookup_trace --parallel 2
cmake --build build/native --config Release --target lookup lookup_trace --parallel 2
python3 tools/run_lookup.py build/boost build/native results
```

## P1 첫 역직렬화와 동적 검색

`CDynamicInstance`는 고정된 타입 정의의 필드 위치와 typedef 해석 결과를 공유합니다. 객체마다 이름과 포인터 목록을 구성하는 비용을 없애고, 값을 선언 순서대로 저장합니다. union의 판별값은 별도의 마지막 칸을 사용합니다. 분기 이름이 중복되거나 판별자 이름 `_d`와 충돌하는 union은 등록 시 거부합니다. 한 분기에 여러 case를 붙이거나 일반 구조체에 `_d`를 쓰는 경우는 허용합니다. 첫 역직렬화 시 임시 저장소를 만들고, 중첩 객체를 분리한 뒤 전체 검증이 성공한 경우에만 교체합니다. 공개 헤더, 공유메모리 형식과 잠금 범위는 유지합니다.

Actions의 `P1 decode` 작업은 운영체제마다 같은 러너에서 Boost 1.87 기반 원본 `8cb26cde218ff5fbc67a12ca5886a5c6e9c62d91`, P0 `c8417dfcdc38b6c26dcb319e06b40d1fc3dddd49`, 현재 브랜치를 별도 Release 디렉터리에 빌드합니다. 공통 IDL에서 생성한 헤더가 일치하는지 확인합니다. 비교용 계측 코드를 넣지 않고 순서를 바꾸어 5회 실행합니다. 각 회차의 호출당 평균과 5개 평균의 중앙값을 ns 단위로 기록합니다.

| 연산 | 한 번의 호출과 측정 범위 |
|---|---|
| first | 새 객체에 처음으로 from_cdr_buffer 호출. 객체 생성과 해제, 결과 재직렬화 검사는 제외 |
| reuse | 서로 다른 CDR 두 건을 미리 읽은 객체에 세 번째 값을 읽음. 첫 호출과 같은 방식으로 검증 |
| key | 재사용하는 동적 결과 객체에 키 검색 1건. 공유메모리 접근과 역직렬화 포함 |
| cond | 조건 1개로 4건을 검색. 동적 결과 객체 생성, 역직렬화, 목록 구성과 해제 포함 |

4필드 키는 52 B, 256 B, 4 KiB, 64 KiB, 128 KiB, 1 MiB CDR을 사용합니다. 256 B는 1·2·3·4·8필드 키로 비교합니다. 기본 32건 외에 4필드 키와 256 B 조합은 10만 건으로 키·조건 검색을 추가합니다. 각 시나리오에서 준비 실행 후 측정합니다. 1 MiB의 회차당 호출은 첫 역직렬화·반복·키 각각 32회, 조건 8회로 적습니다. 작은 차이나 회차별 편차가 큰 결과는 반복 검증이 필요합니다. 단일 프로세스 기준이며 UDP와 외부 DDS 전송은 포함하지 않습니다.

```sh
cmake -S tests/compare -B build/p1-boost -DCMAKE_BUILD_TYPE=Release \
  -DDSS_REFERENCE_SOURCE=../DynamicType-original -DDSS_REFERENCE_HEADERS=../boost_1_87_0
cmake -S tests/compare -B build/p1-p0 -DCMAKE_BUILD_TYPE=Release -DDSS_P0_SOURCE=../DynamicType-p0
cmake -S tests/compare -B build/p1-native -DCMAKE_BUILD_TYPE=Release
for backend in boost p0 native; do
    cmake --build "build/p1-$backend" --config Release --target decode --parallel 2
done
python3 tools/run_decode.py build/p1-boost build/p1-p0 build/p1-native results
```

`decode-raw.csv`에는 630개 회차별 값, `decode.csv`에는 중앙값 126개, `decode.md`에는 대표 조건을 기록합니다. 각 연산의 CDR과 검색 결과를 검증합니다. `decode_reuse_test`는 잘린 입력, 여분 바이트, 실패 후 재시도, 입력과 대상 버퍼가 겹치는 경우, 상속과 명시적 멤버 ID, optional·union, 이전 검색 결과의 수명과 정적·동적 교차 접근을 검사합니다.

## P2 동적 키 조회의 바이트 시퀀스 복사 절감

기존 독립형 P1은 잠금 안에서 CDR 전체를 로컬 버퍼로 복사하고 잠금을 해제한 뒤 바이트 시퀀스를 결과 객체에 다시 복사합니다. P2는 아래 조건을 만족할 때 로컬 버퍼를 두 부분으로 나눕니다.

- 동적 `find_by_key`가 읽는 레코드의 전체 CDR 길이가 P2에서는 32,768 B 이상, P5에서는 4,096 B 이상입니다. 결과 객체를 재사용하는 호출과 새로 만드는 호출이 같은 경로를 씁니다.
- 마지막 필드가 배열이 아닌 `sequence<octet>`이고 그 앞은 모두 고정 크기 스칼라입니다. 타입 별칭은 해석한 결과를 사용합니다. 선택 필드, 중첩 타입, 문자열이나 다른 컬렉션을 포함하면 전체 CDR을 읽는 경로를 유지합니다.
- 캡슐화 헤더, 스칼라와 정렬 패딩, 마지막 시퀀스의 길이 필드까지가 256 B 이내입니다. 이 위치는 고정된 스키마로만 계산합니다.

잠금을 유지하는 동안 한 레코드의 앞부분과 나머지 바이트를 같은 커서로 읽습니다. 분할된 페이지와 이전 버전 세그먼트도 같은 처리 순서를 따릅니다. 공유메모리 주소는 밖으로 넘기지 않습니다. 잠금을 푼 다음 헤더와 앞부분을 기존 디코더로 검증하고 시퀀스 길이의 선언 상한과 실제 바이트 수가 맞으면 벡터 소유권을 임시 객체로 넘깁니다. 검증을 마친 후에만 기존 결과를 교체합니다. 공유메모리에서 로컬 버퍼로의 한 번의 복사는 유지됩니다. 조건 검색, 정적 타입, 원시 CDR API, 공유메모리 형식과 공개 API는 그대로입니다.

`direct_read_test`는 두 CDR 프로필에서 손상된 입력과 재시도, 입력·출력 객체가 같은 경우, 정렬과 길이 상한, 다른 레이아웃, 조각난 레코드, 교체와 삭제 후 데이터 수명 및 동시 읽기·쓰기를 검사합니다. `table_model_test`는 4,095·4,096·4,097 B 및 32,767·32,768·32,769 B 경계와 256 B 상한, 구형 페이지를 검사합니다.

### 재현 절차

Actions의 `P2 key read` 작업은 Boost 1.87 기반 원본 `8cb26cde218ff5fbc67a12ca5886a5c6e9c62d91`, 독립형 P1 `9a9a3c6947fe09bdc0afead5dae24d9d98292f86`, 현재 구현을 동일 러너에서 독립된 Release 디렉터리로 빌드합니다. P1은 해당 커밋에 있던 구간별 계측 스크립트를 사용합니다.

```sh
cmake -S tests/compare -B build/boost -DCMAKE_BUILD_TYPE=Release -DDSS_LOOKUP_PROFILE=ON \
  -DDSS_REFERENCE_SOURCE=../DynamicType-original -DDSS_REFERENCE_HEADERS=../boost_1_87_0
cmake -S tests/compare -B build/p1 -DCMAKE_BUILD_TYPE=Release -DDSS_LOOKUP_PROFILE=ON \
  -DDSS_P1_SOURCE=../DynamicType-p1
cmake -S tests/compare -B build/native -DCMAKE_BUILD_TYPE=Release -DDSS_LOOKUP_PROFILE=ON
for backend in boost p1 native; do
    cmake --build "build/$backend" --config Release --target key_read key_read_trace --parallel 2
done
python3 tools/run_key_read.py build/boost build/p1 build/native results --trace
```

| 파일 | 측정 범위 |
|---|---|
| key-read.csv | 전체 API 시간과 단독·동시 실행의 회차별 평균 5개의 중앙값. 운영체제별 75행 |
| key-phases.csv | 구간을 계측한 단일 스레드 키 조회. 운영체제별 51행. 잠금 유지 시간은 안쪽 구간과 겹치므로 합산 제외 |
| key-read-raw.csv, key-phases-raw.csv | 회차별 평균 ns/호출. 운영체제별 각각 375행, 255행 |

32건을 저장하고 순서를 섞어 기존 동적 객체로 읽습니다. 4필드 키로 52 B부터 1 MiB까지 13개 크기를 검사하며 64 KiB에서는 1·2·3·4·8필드 키를 비교합니다. 별도 동시 시험은 64 KiB와 1 MiB에서 동일 키 한 건에 대해 같은 프로세스의 두 핸들로 읽기와 미리 직렬화한 두 데이터의 갱신을 수행합니다. 각 묶음의 시작을 동기화해도 실행 중 겹치는 비율은 OS 스케줄링에 따라 달라집니다. 두 스레드의 소요 시간과 단일 스레드의 잠금 유지 시간은 구분해 해석합니다. 조건 조회, 다중 프로세스의 실시간 지연 상한, UDP 및 외부 DDS 성능은 이 시험에 포함하지 않습니다.

## P3 소형 레코드의 삽입·갱신·검색·삭제

Actions의 `P3 small CRUD`에서 Boost 1.87 기반 원본 `8cb26cde`, P2 `37dca4c6`, 현재 구현을 분리해 빌드합니다. 동일 러너에서 실행 순서를 바꾸며 다섯 회차를 측정합니다. 정적·동적 API, 전체 CDR 52·64·128·256·512·1,024·2,048 B, 32비트 키 필드 1·2·3·4·8개를 조합합니다. 키는 개별 필드가 모두 일치해야 합니다.

한 주기에 32건을 삽입하고 키를 유지한 채 측정값과 바이트 본문만 바꿉니다. 다음에 두 조건 필드만 바꾼 뒤 해당 키 검색, 조건 검색, 키 삭제를 실행합니다. 52 B에서는 빈 바이트 시퀀스를 유지하며 측정값이 바뀝니다. 입력 객체 생성은 측정에서 제외하고 직렬화, 키·조건 추출, 함수의 반환값 처리는 포함합니다. 조회는 갱신 직후 수행합니다. 예열과 사후 검증에서 각 단계의 전체 CDR, 이전·새 조건값, 삭제 후 건수와 공간 회수를 대조합니다. 조건 조회 한 번에 4건을 반환합니다.

각 회차는 64주기입니다. small-crud-raw.csv에는 회차별 평균 시간(ns/호출), small-crud.csv에는 5회 중앙값이 있습니다. 요약에서 현재 구현의 시간이 기준 이하인 조합을 셉니다. 하나라도 삽입, 본문 갱신, 조건 갱신, 키 검색, 조건 검색이 Boost보다 느리면 보고서에 미충족으로 표시합니다. 삭제 시간은 별도로 표시합니다. CI는 누락과 기능 오류를 실패 처리합니다. 아래 명령의 `--require-boost`는 성능 미달도 실패 처리합니다. 단일 프로세스 순차 호출이며 동시 쓰기나 개별 지연 상한을 보장하지 않습니다.

앞 절의 build/boost, build/native 설정과 별도 P2 체크아웃을 사용합니다.

```sh
cmake -S tests/compare -B build/p2 -DCMAKE_BUILD_TYPE=Release -DDSS_P2_SOURCE=../DynamicType-p2
for backend in boost p2 native; do
  cmake --build build/$backend --config Release --target small_crud --parallel 2
done
python3 tools/run_small_crud.py build/boost build/p2 build/native results --require-boost
```

전체 CDR이 2,048 B 이하이고 인덱스와 본문 길이가 같을 때 기존 조건값 전체를 비교합니다. 한 구간에 들어가는 4,096 B 이하 레코드에 충분한 연속 여유 공간이 있으면 이전 레코드를 복구용으로 복사하고 인덱스를 유지한 채 본문만 교체합니다. 준비 중에는 원본, Published 상태에서는 백업, 두 번째 Staging부터는 교체가 끝난 원본을 복구합니다. 이 경로에서 Published는 백업이 유효하다는 뜻입니다. 중간 종료와 복구 중 재종료를 별도로 시험합니다.

P6에서 16 KiB 이상인 같은 길이의 본문을 갱신할 때 토픽과 키 및 모든 조건값이 일치하고 기존 행과 새 행이 각각 한 구간에 들어가면 기존 인덱스 위치를 유지합니다. 재할당한 영역에 행 헤더와 인덱스 값을 복사합니다. 128 KiB 이하의 본문은 4 KiB 단위로 대조해 동일한 블록의 쓰기를 생략합니다. 연속된 두 블록이 다르면 남은 부분을 한 번에 씁니다. 128 KiB를 넘으면 본문 전체를 복사합니다. 새 행이 완성되면 이웃과 버킷의 연결을 돌리고 게시한 후 이전 영역을 반환합니다. 기존 행은 게시 전까지 복구에 사용할 수 있습니다.

나머지 갱신은 기존 레코드와 별개로 새 본문을 준비합니다. 같은 인덱스 버킷에서는 기존 연결을 새 레코드로 돌리고, 다른 버킷이면 기존 연결을 끊고 새 버킷에 등록합니다. 동일 해시라도 키와 조건 바이트를 대조합니다. 조회 순서는 보장하지 않습니다. 기존 공유메모리 레이아웃과 복구 프로토콜을 유지합니다.

연속된 레코드는 길이를 검증하고 로컬 버퍼에 복사합니다. 분할된 경우 기존 페이지 순회를 유지합니다. 고정 32비트 스칼라로 구성되고 마지막에 바이트 시퀀스가 있을 수 있는 구조체는 타입을 만들 때 빠른 처리 가능 여부를 결정합니다. 길이와 상한을 확인한 뒤 결과를 교체합니다. 다른 스키마는 일반 코덱을 사용합니다. Linux에서 잠금 소유자 진단용 PID를 재사용하며 POSIX fork 시 자식 프로세스에서 초기화합니다. pthread_atfork 등록 실패 시 매번 getpid를 호출합니다. 커널의 소유자 종료 감지와 복구 과정은 유지됩니다.


생성한 정적 타입과 동적 타입 모두 연속된 선두 키와 조건이 고정 32비트 필드이면 CDR 내부에서 인덱스 바이트를 읽어 추가 벡터 생성을 줄입니다. 정적 생성기는 직접 선언한 32비트 정수들과 마지막 무제한 octet 시퀀스로 구성된 대상에 전용 읽기·쓰기 함수도 제공합니다. 코드 생성 전후의 일반 CDR 표현과 같아야 하며, 시험에서 반환값과 실제 저장된 바이트를 일반 직렬화 결과에 대조합니다. 기존 헤더를 사용하는 정적 타입은 일반 API를 계속 사용합니다. 정적 최적화를 적용하려면 새 생성기로 헤더를 다시 만들고 새 라이브러리와 함께 빌드합니다. Boost와 P2도 같은 생성 헤더로 컴파일하되 각각의 원래 저장 API로 실행합니다.
