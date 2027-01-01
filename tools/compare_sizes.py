"""Compare the current shared-memory benchmark with baselines on one runner."""
import csv
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median

from size_summary import APIS, COUNTS, KEY, METRICS, ROUNDS, SIZES


def summarize(path: Path, backend: str) -> dict:
    scenarios = [("size", size, 32) for size in SIZES] + [("count", 256, n) for n in COUNTS]
    samples = {(kind, api, size, n): {} for kind, size, n in scenarios for api in APIS}
    header = KEY + ["round", "cycles"] + METRICS + ["used_bytes"]
    with path.open(encoding="utf-8-sig", newline="") as src:
        reader = csv.reader(src, strict=True)
        if next(reader, None) != header:
            raise ValueError(f"{path} has an unexpected CSV header")
        for row in reader:
            where = f"{path} line {reader.line_num}"
            if len(row) != len(header):
                raise ValueError(f"Wrong field count in {where}")
            key = (row[0], row[1], int(row[2]), int(row[3]))
            run, cycles, used = int(row[4]), int(row[5]), int(row[-1])
            if key not in samples or not 1 <= run <= ROUNDS or cycles <= 0 or used <= 0:
                raise ValueError(f"Invalid scenario, round, cycles or usage in {where}")
            if run in samples[key]:
                raise ValueError(f"Duplicate round {run} for {key} in {where}")
            # The original store has no direct erase-by-condition operation.
            if backend == "boost" and row[-2] != "":
                raise ValueError(f"Expected an empty Boost cond_erase_ns in {where}")
            times = tuple(map(float, row[6:-2] if backend == "boost" else row[6:-1]))
            if not all(isfinite(t) and t > 0 for t in times):
                raise ValueError(f"Invalid timing in {where}")
            samples[key][run] = (cycles, times, used)

    result = {}
    for key, runs in samples.items():
        if len(runs) != ROUNDS:
            raise ValueError(f"{backend} {key} has {len(runs)} rounds, expected {ROUNDS}")
        cycles, times, used = zip(*runs.values())
        if len(set(cycles)) != 1:
            raise ValueError(f"Inconsistent cycles per round for {backend} {key}")
        values = list(map(median, zip(*times)))
        if backend == "boost":
            values.append(None)
        result[key] = (cycles[0], *values, median(used))
    return result


def markdown(reference: dict, native: dict, backend: str) -> str:
    baseline = {"boost": "기존 Boost", "previous": "최적화 전 독립형"}[backend]
    lines = [
        f"## {baseline} 대비 현재 독립형 공유메모리 성능",
        "",
        f"같은 러너에서 예열 후 {ROUNDS}회 측정한 회차별 평균의 중앙값입니다.",
        f"각 칸은 **{baseline} → 현재 독립형 (시간 변화율)** 순서이며 단위는 **µs/호출**입니다.",
        "양수는 처리 시간이 늘었음을 뜻합니다. 러너 부하에 따라 수치가 달라질 수 있습니다.",
        "",
        "키 검색·삭제는 호출당 1건, `@cond` 검색·삭제는 4건을 처리합니다.",
        "CSV의 `used_bytes`는 예열 후 첫 삽입 묶음 전후의 여유 공간 차이입니다. 유지된 버킷이나 고정 인덱스는 제외합니다.",
    ]
    if backend == "boost":
        lines.append("기존 Boost에는 조건으로 직접 삭제하는 API가 없어 독립형의 시간만 표시합니다.")
    for api, name in APIS.items():
        for sweep, title, column in [("size", "32건 고정", "CDR (B)"),
                                     ("count", "CDR 256 B 고정", "건수")]:
            lines.extend(["", f"### {name} 타입 · {title}", "",
                          f"| {column} | 삽입 | 키 검색 | `@cond` 검색 | 키 삭제 | `@cond` 삭제 |",
                          "| ---: | ---: | ---: | ---: | ---: | ---: |"])
            for key, old in reference.items():
                if key[:2] == (sweep, api):
                    new = native[key]
                    x = key[2] if sweep == "size" else key[3]
                    pairs = [f"{a / 1000:.3f} → {b / 1000:.3f} ({b / a - 1:+.1%})"
                             if a is not None else f"{b / 1000:.3f}"
                             for a, b in zip(old[1:6], new[1:6])]
                    lines.append(f"| {x:,} | {' | '.join(pairs)} |")
    return "\n".join(lines) + "\n"


def main() -> None:
    parser = ArgumentParser(description=__doc__)
    for name in ("boost", "native", "comparison", "markdown"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--previous", type=Path, help="Optional pre-optimization native samples")
    args = parser.parse_args()
    baselines = ("boost", "previous") if args.previous else ("boost",)
    try:
        reports = {name: summarize(getattr(args, name), name) for name in (*baselines, "native")}
    except (ValueError, csv.Error) as error:
        parser.error(str(error))
    for key in reports["native"]:
        if len({results[key][0] for results in reports.values()}) != 1:
            parser.error(f"Cycles differ for {key}")
    with args.comparison.open("w", encoding="utf-8", newline="") as out:
        writer = csv.writer(out, lineterminator="\n")
        writer.writerow(["backend"] + KEY + ["rounds", "cycles"] + METRICS + ["used_bytes"])
        for backend, results in reports.items():
            for key, values in results.items():
                writer.writerow([backend, *key, ROUNDS, *values])
    text = "\n".join(markdown(reports[name], reports["native"], name) for name in baselines)
    args.markdown.write_text(text, encoding="utf-8")
    for line in args.comparison.read_text(encoding="utf-8").splitlines():
        print(f"DSS_COMPARE,{line}")


if __name__ == "__main__":
    main()
