"""Validate and compare the CDR size and composite-key sweeps on one runner."""
import csv
from argparse import ArgumentParser
from pathlib import Path

from compare_sizes import summarize_cases, write_comparison
from size_summary import APIS, COUNTS, ROUNDS

FIELDS = ["sweep", "api", "key_fields", "cdr_bytes", "rows"]
WIDTHS = (1, 2, 3, 4, 8)
SIZES = [52] + [2**n for n in range(6, 21)]
SCENARIOS = [("size", size, 32) for size in SIZES] + [("count", 256, n) for n in COUNTS]
CASES = [(kind, api, width, size, n) for kind, size, n in SCENARIOS
         for api in APIS for width in WIDTHS]


def markdown(boost: dict, native: dict) -> str:
    lines = [
        "## 데이터 크기와 복합키 필드 수에 따른 성능",
        "",
        "같은 크기의 CDR에서 32비트 정수 필드 8개 중 1·2·3·4·8개를 `@key`로 지정했습니다.",
        f"예열 후 {ROUNDS}회 측정한 회차별 평균의 중앙값입니다. 단위는 **µs/호출**입니다.",
        "각 칸은 **기존 Boost → 현재 독립형** 순서입니다. 조건 삭제는 독립형만 지원합니다.",
        "키 검색·삭제는 한 번에 1건, 조건 검색·삭제는 4건을 처리합니다.",
        "",
        "### CDR 256 B · 10만 건",
    ]

    def table(cases: list) -> None:
        lines.extend(["", "| 타입 | CDR (B) | 건수 | 키 필드 수 | 삽입 | 키 검색 | 조건 검색 | 키 삭제 | 조건 삭제 |",
                      "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
        for case in cases:
            _, api, width, size, n = case
            pairs = [f"{a / 1000:.3f} → {b / 1000:.3f}" if a is not None else f"{b / 1000:.3f}"
                     for a, b in zip(boost[case][1:6], native[case][1:6])]
            lines.append(f"| {APIS[api]} | {size:,} | {n:,} | {width} | {' | '.join(pairs)} |")

    table([case for case in CASES if case[-1] == 100000])
    for kind, title in (("size", "크기별 전체 결과 · 32건"), ("count", "건수별 전체 결과 · CDR 256 B")):
        lines.extend(["", f"<details><summary>{title}</summary>"])
        table([case for case in CASES if case[0] == kind])
        lines.extend(["", "</details>"])
    return "\n".join(lines) + "\n"


def main() -> None:
    parser = ArgumentParser(description=__doc__)
    for name in ("boost", "native", "comparison", "markdown"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        reports = {name: summarize_cases(getattr(args, name), name, FIELDS, CASES)
                   for name in ("boost", "native")}
        write_comparison(args.comparison, FIELDS, reports)
    except (ValueError, csv.Error) as error:
        parser.error(str(error))
    args.markdown.write_text(markdown(**reports), encoding="utf-8")
    for line in args.comparison.read_text(encoding="utf-8").splitlines():
        print(f"DSS_KEYS,{line}")


if __name__ == "__main__":
    main()
