# UMAA 6.0 오프라인 검증

[원본 기록](../standalone_serialization/UMAA_FIXTURE.md)의 실험 서비스 포함 ZIP을 사용합니다. 이 파일은 기본판의 IDL 352개와 추가 IDL 242개를 포함합니다. 검증 도구는 SHA-256을 대조한 뒤 임시 디렉터리에 라이선스와 함께 압축을 풉니다. 원본 파일과 생성 헤더를 저장소에 넣거나 CI에 업로드하지 마세요.

Linux에서 Python 3, C++17 컴파일러와 빌드된 공유 라이브러리를 사용합니다. 아래 명령은 저장소 최상위에서 실행합니다. `--lib-dir`은 `libdss_core.so`가 있는 디렉터리입니다.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDSS_STRICT=ON
cmake --build build --target dss_core --parallel 2
archive=/local/umaa-6.0-idl-with-exp-services.zip
python3 -B tests/umaa/verify.py --archive "$archive" --lib-dir build --output /tmp/umaa-results --jobs 2
```

- 처음에는 저장소나 IPC를 링크하지 않고 레지스트리와 동적 인스턴스 소스만 빌드합니다. 원본 IDL 594개를 일괄 로드하고 각 파일을 다시 개별 로드해 참조 타입까지 해시를 대조합니다. 기본값, 직접 설정한 값, 공용체의 모든 분기를 두 프로필에서 왕복합니다.
- 정적 생성기에서 토픽 상수 397개와 키가 있는 구조체 이름이 일치하는지 검사합니다. 구조체 605개와 공용체 17개는 직접 생성합니다. 열거형 97개와 별칭 139개는 별도 시험용 구조체의 필드로 넣습니다. 이 구조체는 원본을 변경하지 않고 별도 IDL 하나에 정의합니다. 열거형 리터럴 541개와 공용체 분기 64개를 모두 사용합니다.
- 정적 C++ 필드와 동적 setter를 각각 채웁니다. 같은 값의 직렬화 길이와 바이트, 키, 역직렬화 후 재직렬화 결과가 일치해야 합니다. 선택 필드의 부재와 존재, 빈 시퀀스와 원소 하나가 있는 시퀀스, 배열, 중첩 타입을 다룹니다.
- 정적 삽입 후 동적 갱신, 동적 삽입 후 정적 갱신을 검사합니다. 키 조회, 전체 조회, 삭제 후 조회 실패, 다른 키의 독립성, 키 없는 타입의 한 행 유지, 존재하지 않는 조건 슬롯을 확인합니다. 각 형식에서 모든 타입의 결과를 CSV에 기록합니다. 결과의 `direct`는 타입 자체를, `field`는 시험용 구조체로 감싼 경우를 뜻합니다.
- 생성된 검사 코드는 컴파일 자원을 줄이기 위해 여러 파일로 나눠 최적화 없이 빌드합니다. 메모리가 부족하면 `--jobs 1 --batch 40`을 사용하세요. 성능을 재는 도구는 별도로 최적화해 빌드합니다.

`DssLegacy.csv`와 `Xcdr1Final.csv`에 각각 858행이 있어야 합니다. 한 건이라도 실패하면 오류 단계와 타입을 표준 오류로 출력하고 종료 코드가 0이 되지 않습니다. 입력값의 모든 조합, 외부 DDS 제품과의 상호 운용, 다른 CDR 표현과 표준 적합성 인증은 범위에 포함하지 않습니다.

## 두 버전의 성능 비교

동일한 컴파일러와 Release 옵션으로 빌드한 기준 소스와 라이브러리를 지정합니다. 다음 예는 기존 버전과 현재 버전의 실행 순서를 번갈아 바꿔 40회씩 측정합니다.

```sh
python3 -B tests/umaa/compare.py --archive "$archive" \
  --baseline /local/previous-source --baseline-lib /local/previous-build \
  --lib-dir build --output /tmp/umaa-timing --pairs 40 --batches 769
```

각 소스의 생성기와 헤더로 같은 프로그램을 `-O3 -DNDEBUG`로 빌드합니다. 키가 있는 FuelTankReportType 256행과 키 없는 GeoPosition2D 한 행에 대해 기본 프로필에서 값 갱신, 키 조회, 직렬화, 역직렬화를 비교합니다. 한 배치에 256번 호출하고, 직렬화 버퍼와 조회 대상 객체를 재사용합니다. 저장한 행 수와 최종 바이트도 검사합니다. `raw.csv`는 각 회차의 호출당 평균 시간(ns), `summary.csv`는 각 버전 중앙값과 동일 회차끼리 비교한 변화율의 중앙값을 제공합니다.
