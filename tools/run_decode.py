"""Compare public CDR decode and dynamic lookup calls in three Release builds."""
import csv
import subprocess
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from compare_keys import WIDTHS
from run_comparison import EXE
from run_keys import IDL
from size_summary import ROUNDS

BACKENDS = ("boost", "p0", "native")
FIELDS = ["op", "key_fields", "cdr_bytes", "rows"]
LABELS = {"first": "첫 역직렬화", "reuse": "반복 역직렬화", "key": "키 검색", "cond": "조건 검색"}
SIZES = (52, 256, 4096, 65536, 131072, 1048576)
CASES = [(op, width, size, 32) for op in LABELS for width in WIDTHS
         for size in (SIZES if width == 4 else (256,))]
CASES += [(op, 4, 256, 100000) for op in ("key", "cond")]


def workload(case: tuple) -> tuple:
    op, _, size, rows = case
    cycles = max(1, min(2048, 8 * 1024 * 1024 // size) // rows)
    return cycles, cycles * rows // (4 if op == "cond" else 1)


def read_trial(path: Path, trial: int) -> dict:
    remaining = set(CASES)
    times = {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.reader(stream, strict=True)
        if next(reader, None) != [*FIELDS, "round", "cycles", "calls", "ns"]:
            raise ValueError(f"Unexpected header in {path}")
        for row in reader:
            where = f"{path} line {reader.line_num}"
            if len(row) != 8:
                raise ValueError(f"Wrong field count in {where}")
            case = (row[0], *map(int, row[1:4]))
            if case not in remaining or tuple(map(int, row[4:7])) != (trial, *workload(case)):
                raise ValueError(f"Unexpected or duplicate case, trial or workload in {where}")
            remaining.remove(case)
            value = float(row[7])
            if not isfinite(value) or value <= 0:
                raise ValueError(f"Invalid time in {where}")
            times[case] = value
    if remaining:
        raise ValueError(f"Missing {len(remaining)} cases in {path}")
    return times


def measure(roots: dict, output: Path) -> dict:
    if len(set(roots.values())) != len(BACKENDS):
        raise ValueError("Separate build trees are required")
    if len({(p / "Keys.hpp").read_bytes() for p in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    samples = {(backend, *case): [] for backend in BACKENDS for case in CASES}
    with TemporaryDirectory(dir=output) as temp:
        for r in range(ROUNDS):
            # Reverse paired trials and rotate the starting position each pair.
            start = (r // 2) % len(BACKENDS)
            order = BACKENDS[start:] + BACKENDS[:start]
            for backend in order if r % 2 == 0 else reversed(order):
                print(f"Round {r + 1}/{ROUNDS} {backend}", flush=True)
                path = Path(temp) / f"{backend}-{r + 1}.csv"
                subprocess.run([roots[backend] / "bin" / ("decode" + EXE), IDL, path, str(r + 1)],
                               check=True)
                for case, ns in read_trial(path, r + 1).items():
                    samples[(backend, *case)].append(ns)
    return samples


def save(samples: dict, output: Path) -> dict:
    medians = {}
    with (output / "decode-raw.csv").open("w", encoding="utf-8", newline="") as raw, \
            (output / "decode.csv").open("w", encoding="utf-8", newline="") as summary:
        detail = csv.writer(raw, lineterminator="\n")
        aggregate = csv.writer(summary, lineterminator="\n")
        for writer, label in ((detail, "round"), (aggregate, "rounds")):
            writer.writerow(["backend", *FIELDS, label, "cycles", "calls", "ns"])
        for key, times in samples.items():
            if len(times) != ROUNDS:
                raise ValueError(f"Incomplete trials for {key}")
            work = workload(key[1:])
            for trial, ns in enumerate(times, 1):
                detail.writerow([*key, trial, *work, ns])
            medians[key] = median(times)
            aggregate.writerow([*key, ROUNDS, *work, medians[key]])
    return medians


def markdown(results: dict) -> str:
    lines = [
        "## P1 동적 타입 역직렬화와 공유메모리 검색",
        "",
        f"키 필드 4개 기준입니다. 계측을 끈 버전별 회차 평균의 {ROUNDS}회 중앙값을 **µs/호출**로 표시합니다.",
        "첫 역직렬화는 새 객체, 반복 역직렬화는 서로 다른 두 건을 미리 읽은 객체를 사용합니다. "
        "두 시험에서 객체 생성·해제와 CDR 검증 시간은 제외했습니다.",
        "공유메모리 키 검색은 기존 객체에 1건을 읽습니다. 조건 검색은 4건을 목록에 담아 반환하며 결과 해제도 포함합니다.",
        "",
        "| CDR (B) | 건수 | 연산 | Boost | P0 | P1 | P0 대비 시간 변화 |",
        "| ---: | ---: | --- | ---: | ---: | ---: | ---: |",
    ]
    for op, k, size, n in CASES:
        if k == 4 and size in (256, 65536, 1048576):
            boost, p0, p1 = (results[b, op, k, size, n] / 1000 for b in BACKENDS)
            lines.append(f"| {size:,} | {n:,} | {LABELS[op]} | {boost:.3f} | {p0:.3f} | "
                         f"{p1:.3f} | {p1 / p0 - 1:+.1%} |")
    lines.extend(["", "음수는 시간 감소를 뜻합니다. 모든 키 구성과 크기의 결과는 decode.csv에 있습니다."])
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in (*BACKENDS, "output"):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    data = measure({b: getattr(args, b).resolve() for b in BACKENDS}, args.output.resolve())
    results = save(data, args.output)
    (args.output / "decode.md").write_text(markdown(results), encoding="utf-8")
