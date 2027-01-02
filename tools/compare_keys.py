"""Validate and compare the CDR size and composite-key sweeps on one runner."""
import csv
from argparse import ArgumentParser
from pathlib import Path

from compare_sizes import summarize_cases, write_comparison
from size_summary import APIS, COUNTS, ROUNDS

FIELDS = ["sweep", "api", "key_fields", "cdr_bytes", "rows"]
WIDTHS = (1, 2, 3, 4, 8)
BASELINES = ("p6", "p7", "p8", "p9")
SIZES = [52] + [2**n for n in range(6, 21)]
SCENARIOS = [("size", size, 32) for size in SIZES] + [("count", 256, n) for n in COUNTS]
CASES = [(kind, api, width, size, n) for kind, size, n in SCENARIOS
         for api in APIS for width in WIDTHS]


def add_baseline_options(parser: ArgumentParser, kind: str) -> None:
    group = parser.add_mutually_exclusive_group()
    for name in BASELINES:
        group.add_argument(f"--{name}", type=Path, help=f"Optional {name.upper()} {kind}")


def backend_names(args) -> tuple:
    return ("boost", *(name for name in BASELINES if getattr(args, name)), "native")


def markdown(boost: dict, native: dict, p6: dict | None = None, p7: dict | None = None,
             p8: dict | None = None, p9: dict | None = None) -> str:
    reports = tuple(report for report in (boost, p6, p7, p8, p9, native) if report is not None)
    labels = ["기존 Boost"]
    if p6 is not None:
        labels.append("P6")
    if p7 is not None:
        labels.append("P7")
    if p8 is not None:
        labels.append("P8")
    if p9 is not None:
        labels.append("P9")
    order = " → ".join([*labels, "현재 독립형"])
    lines = [
        "## 데이터 크기와 복합키 필드 수에 따른 성능",
        "",
        "같은 크기의 CDR에서 32비트 정수 필드 8개 중 1·2·3·4·8개를 `@key`로 지정했습니다.",
        f"예열 후 {ROUNDS}회 측정한 회차별 평균의 중앙값입니다. 단위는 **µs/호출**입니다.",
        f"각 칸은 **{order}** 순서입니다. 조건 삭제는 독립형만 지원합니다.",
        "키 검색·삭제는 한 번에 1건, 조건 검색·삭제는 4건을 처리합니다.",
        "",
        "### CDR 256 B · 10만 건",
    ]

    def table(cases: list) -> None:
        lines.extend(["", "| 타입 | CDR (B) | 건수 | 키 필드 수 | 삽입 | 키 검색 | 조건 검색 | 키 삭제 | 조건 삭제 |",
                      "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
        for case in cases:
            _, api, width, size, n = case
            cells = [" → ".join(f"{value / 1000:.3f}" for value in times if value is not None)
                     for times in zip(*(report[case][1:6] for report in reports))]
            lines.append(f"| {APIS[api]} | {size:,} | {n:,} | {width} | {' | '.join(cells)} |")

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
    add_baseline_options(parser, "raw key samples")
    args = parser.parse_args()
    names = backend_names(args)
    try:
        reports = {name: summarize_cases(getattr(args, name), name, FIELDS, CASES)
                   for name in names}
        write_comparison(args.comparison, FIELDS, reports)
    except (ValueError, csv.Error) as error:
        parser.error(str(error))
    args.markdown.write_text(markdown(**reports), encoding="utf-8")
    for line in args.comparison.read_text(encoding="utf-8").splitlines():
        print(f"DSS_KEYS,{line}")


if __name__ == "__main__":
    main()
