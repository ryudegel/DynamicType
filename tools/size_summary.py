"""Validate the complete shared-memory benchmark and report median round means."""
import csv
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median

KEY = ["sweep", "api", "cdr_bytes", "rows"]
METRICS = ["insert_ns", "key_find_ns", "cond_find_ns", "key_erase_ns", "cond_erase_ns"]
ROUNDS = 5
SIZES = [28] + [2**n for n in range(5, 21)]
COUNTS = [100, 1000, 10000, 100000]
APIS = {"static": "정적", "dynamic": "동적"}


def summarize(path: Path) -> list:
    scenarios = [("size", size, 32) for size in SIZES] + [("count", 256, n) for n in COUNTS]
    samples = {(sweep, api, size, n): {} for sweep, size, n in scenarios for api in APIS}
    header = KEY + ["round", "cycles"] + METRICS
    with path.open(encoding="utf-8-sig", newline="") as src:
        reader = csv.reader(src, strict=True)
        if next(reader, None) != header:
            raise ValueError("Unexpected benchmark CSV header")
        for row in reader:
            if len(row) != len(header):
                raise ValueError(f"Wrong field count on line {reader.line_num}")
            key = (row[0], row[1], int(row[2]), int(row[3]))
            run, cycles = int(row[4]), int(row[5])
            values = tuple(map(float, row[6:]))
            if key not in samples or not 1 <= run <= ROUNDS or cycles <= 0:
                raise ValueError(f"Unexpected scenario, round or cycles on line {reader.line_num}")
            if run in samples[key]:
                raise ValueError(f"Duplicate round {run} for {key}")
            if not all(isfinite(v) and v > 0 for v in values):
                raise ValueError(f"Invalid timing on line {reader.line_num}")
            samples[key][run] = (cycles, values)

    result = []
    for key, runs in samples.items():
        if len(runs) != ROUNDS:
            raise ValueError(f"Expected {ROUNDS} rounds for {key}, found {len(runs)}")
        cycles, values = zip(*runs.values())
        if len(set(cycles)) != 1:
            raise ValueError(f"Inconsistent cycles per round for {key}")
        result.append((*key, ROUNDS, cycles[0], *map(median, zip(*values))))
    return result


def markdown(result: list) -> str:
    lines = [
        "## 공유메모리 삽입·검색·삭제 성능",
        "",
        f"예열을 제외한 {ROUNDS}회 측정에서 회차별 평균의 중앙값을 표시합니다. 단위는 **µs/호출**입니다.",
        "키 검색·삭제는 호출당 1건, `@cond` 검색·삭제는 호출당 4건을 처리합니다.",
        "GitHub Actions 러너에서 합성 데이터로 측정한 값으로, 실행 환경에 따라 달라질 수 있습니다.",
    ]
    for sweep, title, column in [("size", "CDR 크기별 성능 (32건)", "CDR (B)"),
                                 ("count", "저장 건수별 성능 (CDR 256 B)", "건수")]:
        lines.extend(["", f"### {title}", "",
                      f"| {column} | API | 삽입 | 키 검색 | `@cond` 검색 | 키 삭제 | `@cond` 삭제 |",
                      "| ---: | --- | ---: | ---: | ---: | ---: | ---: |"])
        for kind, api, size, count, _, _, *ns in result:
            if kind == sweep:
                x = size if kind == "size" else count
                values = " | ".join(f"{v / 1000:.3f}" for v in ns)
                lines.append(f"| {x:,} | {APIS[api]} | {values} |")
    return "\n".join(lines) + "\n"


def main() -> None:
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path)
    parser.add_argument("summary", type=Path)
    parser.add_argument("markdown", type=Path)
    args = parser.parse_args()
    try:
        result = summarize(args.raw)
    except (ValueError, csv.Error) as error:
        parser.error(str(error))
    with args.summary.open("w", encoding="utf-8", newline="") as out:
        writer = csv.writer(out, lineterminator="\n")
        writer.writerow(KEY + ["rounds", "cycles"] + METRICS)
        writer.writerows(result)
    args.markdown.write_text(markdown(result), encoding="utf-8")
    for line in args.summary.read_text(encoding="utf-8").splitlines():
        print(f"DSS_MEDIAN,{line}")


if __name__ == "__main__":
    main()
