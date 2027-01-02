"""Compare 52–2048 B typed inserts, replacements, lookups and deletes in isolation."""
import csv
import subprocess
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from compare_keys import SIZES, WIDTHS
from run_comparison import EXE
from run_keys import IDL
from size_summary import APIS, ROUNDS

BACKENDS = ("boost", "p2", "native")
FIELDS = ["api", "key_fields", "cdr_bytes", "rows"]
TIMES = {"insert_ns": "삽입", "update_ns": "본문 갱신", "reindex_ns": "조건 갱신",
         "key_find_ns": "키 검색", "cond_find_ns": "조건 검색", "key_erase_ns": "키 삭제"}
CYCLES = 64
CASES = [(api, k, n, 32) for api in APIS for k in WIDTHS for n in SIZES if n <= 2048]
HEADER = [*FIELDS, "round", "cycles", *TIMES]


def read_trial(path: Path, trial: int) -> dict:
    remaining = set(CASES)
    data = {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.reader(stream, strict=True)
        if next(reader, None) != HEADER:
            raise ValueError(f"Wrong small CRUD header in {path}")
        for row in reader:
            where = f"{path} line {reader.line_num}"
            if len(row) != len(HEADER):
                raise ValueError(f"Wrong column count in {where}")
            case = (row[0], *map(int, row[1:4]))
            if case not in remaining or tuple(map(int, row[4:6])) != (trial, CYCLES):
                raise ValueError(f"Unexpected workload or duplicate in {where}")
            remaining.remove(case)
            values = tuple(map(float, row[6:]))
            if not all(isfinite(v) and v > 0 for v in values):
                raise ValueError(f"Invalid time in {where}")
            data[case] = values
    if remaining:
        raise ValueError(f"Missing {len(remaining)} cases in {path}")
    return data


def compare(roots: dict, output: Path) -> dict:
    names = tuple(roots)
    if len(set(roots.values())) != len(names):
        raise ValueError("Use separate build trees")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    samples = {(name, *case): [] for name in names for case in CASES}
    output.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output) as tmp, \
            (output / "small-crud-raw.csv").open("w", newline="", encoding="utf-8") as raw:
        writer = csv.writer(raw, lineterminator="\n")
        writer.writerow(["backend", *HEADER])
        for r in range(ROUNDS):
            start = (r // 2) % len(names)
            order = names[start:] + names[:start]
            for name in order if r % 2 == 0 else reversed(order):
                print(f"Small CRUD {r + 1}/{ROUNDS} {name}", flush=True)
                target = Path(tmp) / f"{name}-{r + 1}.csv"
                exe = roots[name] / "bin" / ("small_crud" + EXE)
                subprocess.run([exe, IDL, target, str(r + 1)], check=True, timeout=120)
                for case, values in read_trial(target, r + 1).items():
                    samples[(name, *case)].append(values)
                    writer.writerow([name, *case, r + 1, CYCLES, *values])
    medians = {}
    with (output / "small-crud.csv").open("w", newline="", encoding="utf-8") as summary:
        writer = csv.writer(summary, lineterminator="\n")
        writer.writerow(["backend", *FIELDS, "rounds", "cycles", *TIMES])
        for key, trials in samples.items():
            if len(trials) != ROUNDS:
                raise ValueError(f"Incomplete measurements for {key}")
            medians[key] = tuple(map(median, zip(*trials)))
            writer.writerow([*key, ROUNDS, CYCLES, *medians[key]])
    return medians


def report(results: dict, output: Path, backends: tuple = BACKENDS) -> bool:
    refs = backends[:-1]
    labels = {"boost": "Boost", "p2": "P2", "p3": "P3", "native": "현재"}
    columns = " | ".join(f"{labels[b]} 이하" for b in refs)
    order = " / ".join(labels[b] for b in backends)
    lines = [
        "## 2 KiB 이하 · 정적 및 동적 API",
        "",
        "같은 러너에서 순서를 바꿔 5회 측정했습니다. 회차별 호출당 평균의 중앙값을 비교합니다.",
        "32건씩 삽입한 뒤 키를 유지하고 본문만, 이어서 두 조건값만 갱신합니다. 각 주기를 64번 반복합니다.",
        "조회와 삭제는 갱신 후 수행합니다. 조건 검색 한 번에 4건을 반환합니다.",
        "7가지 크기와 5가지 키 구성에서 기준 이하인 시간의 개수를 표시합니다. 삭제는 합격 기준에서 제외합니다.",
        "",
        f"| 타입 | 연산 | {columns} | 2 KiB · 키 4개 · {order} (µs) |",
        "| --- | --- |" + " ---: |" * len(backends),
    ]
    passed = True
    for api, label in APIS.items():
        cases = [case for case in CASES if case[0] == api]
        for i, (field, op) in enumerate(TIMES.items()):
            counts = [sum(results[("native", *case)][i] <= results[(ref, *case)][i] for case in cases)
                      for ref in refs]
            if field != "key_erase_ns" and counts[0] != len(cases):
                passed = False
            ratios = " | ".join(f"{n}/{len(cases)}" for n in counts)
            values = " / ".join(f"{results[b, api, 4, 2048, 32][i] / 1000:.3f}" for b in backends)
            lines.append(f"| {label} | {op} | {ratios} | {values} |")
    lines.extend(["", "**Boost 성능 목표 " + ("충족" if passed else "미충족") + "**"])
    (output / "small-crud.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return passed


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in (*BACKENDS, "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--p3", type=Path, help="Optional P3 native build")
    parser.add_argument("--require-boost", action="store_true",
                        help="Fail on any non-delete operation with a higher median time than Boost")
    args = parser.parse_args()
    output = args.output.resolve()
    backends = ("boost", "p2", "p3", "native") if args.p3 else BACKENDS
    results = compare({b: getattr(args, b).resolve() for b in backends}, output)
    if not report(results, output, backends):
        if args.require_boost:
            raise SystemExit("Boost timing target missed (see small-crud.md)")
        print("Boost timing target missed (see small-crud.md)")
