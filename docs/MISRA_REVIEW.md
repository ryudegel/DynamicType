# MISRA C++:2023 검토 기록

C++17 프로젝트에 맞춰 MISRA C++:2023을 목표로 정했습니다. 이 문서는 초기 점검과 편차 검토 목록입니다. 정식 규칙별 준수 판정과 승인된 편차 기록은 아직 없습니다. 안전 관련 제품에 이 결과만으로 적용을 승인할 수 없습니다.

## 적용한 조치

| 영역 | 구현과 검증 |
|---|---|
| 공유 데이터 표현 | 정폭 정수와 페이지 번호 사용. 매핑 길이, 서명, 행 크기와 인덱스 범위 확인. 정렬되지 않은 메타데이터는 직접 역참조하지 않고 복사 |
| 자원과 동시성 | 매핑과 잠금 수명에 RAII 적용. 복사 금지. 프로세스 종료 감지, 미완료 변경 복구, 알림 슬롯의 원자적 접근 |
| 오류 경로 | 필드 수, 길이 합산, UDP 최대 크기, 슬롯 범위와 공간 부족 확인. 콜백 예외가 리스너 스레드 경계를 넘지 않게 처리. C 핸들 생성 실패 시 소유권 정리 |
| 재현성 | Linux와 Windows에서 코어 9개 구현 파일의 엄격한 경고를 오류로 처리. clang-tidy를 선택 검사로 실행. ASan, UBSan 및 장애 주입 시험을 별도로 수행 |
| 코드 격리 | 저장소에서 Boost 헤더 및 링크 요구 제거. 선택적 외부 링과 XTypes 코드는 코어 밖에 배치. 복구 시험용 강제 종료 훅은 전용 테스트에만 컴파일 |

엄격한 경고 적용 대상은 NativeMapping, NativeTable, DssShmDataStore, CShmRobustMutex, CShmEventBus, DssUdpIpcAndAgent, dss_c_api, CDynamicInstance, CTypeRegistry의 cpp 파일입니다. MSVC에는 `/W4 /WX`를 적용합니다. GCC에서는 `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wcast-qual -Wold-style-cast -Werror`를 사용했습니다. `tools/analyze_native.sh`에 clang-tidy 검사명과 헤더 필터가 들어 있습니다. Linux에서 활성화된 코드에 대한 선정 검사에서 보고된 진단은 0건입니다. 이 검사기는 MISRA 전체 규칙을 판정하지 않습니다.

P5의 `NativeTable.cpp`는 프로세스 내부에 기록한 페이지 번호의 범위를 확인한 뒤 CPU에 미리 읽기를 요청합니다. MSVC x64의 `_mm_prefetch`가 요구하는 `const char*` 변환은 `prefetchRead`에 한정하고 `const void*`를 거칩니다. GCC와 Clang은 `__builtin_prefetch`를 사용합니다. 지원하지 않는 컴파일러에서는 요청을 생략합니다. 컴파일러 확장과 포인터 변환은 정식 편차 검토 대상입니다.

[P5 Linux Release 검사](https://github.com/ryudegel/DynamicType/actions/runs/53234120659)의 두 진단에 대해 P6에서 `Table::Split::length`에 기본값을 지정하고, 동적 조건 조회의 원본 포인터는 `std::exchange`로 소유권 이전과 동시에 비웁니다. 검사 항목과 오류 처리 설정은 유지했습니다. 새 대형 갱신은 두 연속 영역의 경계와 겹침을 검사하고 게시 전에 새 본문을 완성합니다. 동적 결과 해제 시에는 약한 참조로 프로세스 내부 버퍼의 유효성을 확인합니다. 빌드에 사용한 GCC의 엄격한 경고 검사와 별도로 Linux Release의 clang-tidy 결과를 확인해야 합니다.

P7은 여러 영역에 걸친 조건 조회에서도 고정 부분을 최대 256바이트로 제한합니다. 고정 부분과 본문은 같은 잠금 안에서 읽으며, 전체 CDR로 되돌아갈 때는 이전 고정 부분을 비웁니다. 충돌하는 페이지 번호 기록은 미리 읽기에만 사용합니다. 현재 연결과 조건은 매번 검사합니다. 등록된 스키마의 주소는 도메인 잠금이 유지되는 쓰기 호출 안에서만 사용합니다. 로컬 GCC 경고 검사와 ASan·UBSan을 실행했습니다. P7의 Windows 경고 검사 및 clang-tidy는 CI에서 확인해야 합니다.

## 규칙을 기준으로 수정한 부분

번호 링크는 공개된 규칙 설명입니다. 표는 확인한 소스와 조치의 범위를 나타냅니다. 같은 규칙이 프로젝트 전체에서 해결됐다는 판정은 보류합니다.

| MISRA C++:2023 | 확인한 문제와 조치 |
|---|---|
| [0.1.2](https://www.mathworks.com/help/bugfinder/ref/misracpp2023rule0.1.2.html) | 캐시 입출력과 동기화 관련 반환값을 점검했습니다. 복사 대상과 같은 주소를 돌려주는 `memcpy` 등은 반환값을 의도적으로 버리는 지점을 명시했습니다. |
| [8.2.5](https://www.mathworks.com/help/bugfinder/ref/misracpp2023rule8.2.5.html) | 코어, 공개 헤더, 정적 타입 생성 결과에서 `reinterpret_cast`를 제거했습니다. 다차원 배열은 행별로 순회하고 원시값은 길이를 확인한 후 복사합니다. |
| [8.2.6](https://www.mathworks.com/help/bugfinder/ref/misracpp2023rule8.2.6.html) | 테이블 입출력과 WinSock 패킷에서 불필요한 포인터 변환을 제거했습니다. OS 매핑과 C 핸들 경계의 변환은 별도 검토 대상입니다. |
| [8.14.1](https://www.mathworks.com/help/bugfinder/ref/misracpp2023rule8.14.1.html) | 테이블에서 커서나 출력 상태를 바꾸는 연산을 논리 연산자 우변에서 분리했습니다. |
| [9.3.1](https://www.mathworks.com/help/bugfinder/ref/misracpp2023rule9.3.1.html) | 저장소, IPC, 동적 데이터, 레지스트리 및 생성 코드의 제어문 본문에 중괄호를 추가했습니다. |

`tools/analyze_native.sh`는 위 목록의 앞 7개 구현과 관련 헤더에 소유권, 오류 경로, 변환, 제어문 등을 검사합니다. `CDynamicInstance`와 `CTypeRegistry`의 구현과 헤더 두 쌍에는 형 변환 및 제어문 검사만 추가로 수행합니다. Linux Release에서 실행하며, 시스템 헤더와 필터 밖 진단은 판정 범위에서 제외합니다. `CLANG_TIDY` 환경 변수로 실행 파일을 지정할 수 있습니다. Windows 전용 분기에는 MSVC 경고 검사와 실행 시험을 적용합니다.

`codec_cache_test`는 잘린 캐시를 읽을 때 레지스트리와 파일 개수가 유지되는지, 동결된 타입을 덮어쓰지 않는지 확인합니다. 배열 차원의 곱이 32비트를 넘는 경우와 typedef를 해석한 뒤에 한도를 넘는 경우도 검사합니다. `c_api_test`는 상위 핸들을 먼저 해제해도 하위 핸들이 유효한지 확인합니다. 이 시험들은 규칙 검토 과정에서 발견한 수명 및 경계 오류의 재발을 방지합니다.

## 미결 항목

아래는 검토해야 할 대표 항목입니다. 이 목록의 존재가 편차를 승인한다는 뜻은 아닙니다.

| 항목 | 남은 위험 | 제품 적용 전 필요한 판단 또는 변경 |
|---|---|---|
| 동적 메모리, [21.6.1](https://www.mathworks.com/help/bugfinder/ref/misrac2023rule21.6.1.html) | 공유 레코드는 지정 영역에서 페이지를 할당하지만 공개 API 및 스냅샷, 문자열, PIMPL, 콜백과 스레드는 힙을 사용합니다. 읽기 중에도 할당 실패 가능성이 있습니다. | 허용 시점 및 메모리 상한을 정하고 편차 검토. 힙 금지 프로파일에서는 호출자 버퍼와 고정 용량 컨테이너를 사용하는 API로 변경 |
| 초기화와 객체 수명 | POSIX 및 Windows 매핑, void 포인터에서 타입이 있는 포인터로 변환, placement new, 바이트 주소 계산에 OS와 ABI 전제가 존재합니다. | 포인터 변환과 객체 수명에 대한 규칙별 검사 및 정렬 근거 검토. 표준 C++만으로는 프로세스 간 공유가 보장되지 않습니다. |
| 오류 처리 | 초기화와 구조 손상 시 예외, C API의 0/빈 값 반환, 소멸자 정리 시 일부 시스템 반환값 무시가 남습니다. | 오류 분류, 실패 안전 상태, 예외 허용 정책, 콜백 종료 감시와 정리 실패 보고 수단 결정 |
| 동시성 | 프로세스 공유 atomic, futex syscall, robust mutex와 Windows API에 의존합니다. 잠금 대기와 장애 복구의 최악 실행 시간은 보장하지 않습니다. | 대상 컴파일러, CPU, OS 및 빌드 옵션을 고정해 메모리 순서, 우선순위 역전, 블로킹과 시간 제한 검증 |
| 코드 지침 | 기존 코드의 매크로, 타입 변환, 표준 라이브러리 및 플랫폼 분기 등이 남아 있습니다. | 전체 번역 단위와 생성 코드에 대한 규칙 분석 및 수동 검토. 실제 위반은 수정하고 필요한 편차는 번호와 사유, 보완 조치 및 승인자를 기록 |
| 적용 범위 | C++ 템플릿의 모든 인스턴스, 선택 어댑터, 외부 헤더, 테스트·예제는 코어 9개 파일과 동일한 엄격 검사 범위가 아닙니다. | 공급 코드와 개발 코드를 구분하고 Windows와 Linux 설정별 추가 분석. C API 및 생성 코드도 별도 범위로 관리 |

최종 검토에는 프로젝트 규칙 적용 계획, 도구와 설정의 검증, 미자동화 규칙의 수동 검토, 잔여 위반 및 편차 승인 기록과 준수 요약이 필요합니다. [MISRA Compliance:2020](https://www.misra.org.uk/app/uploads/2021/06/MISRA-Compliance-2020.pdf)과 해당 프로젝트의 정식 MISRA C++:2023 규칙집을 기준으로 확정하세요.
