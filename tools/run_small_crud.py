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
from run_keys import IDL, backend_order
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
            # With five builds, balance every position across the five trials.
            if len(names) == 5:
                order = tuple(names[(r + i) % len(names)] for i in (0, 1, -1, 2, -2))
            else:
                order = backend_order(names, r)
            for name in order:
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
    labels = {"boost": "Boost", "p2": "P2", "p3": "P3", "p9": "P9", "p10": "P10", "native": "현재"}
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


def compare_outputs(roots: dict, output: Path, *, focus: bool = False) -> None:
    # Compare two vector lifetimes and a callback consuming rows immediately.
    # Keep these results separate from the original per-operation counts.
    sizes = (262144, 524288) if focus else (52, 256, *(2**n for n in range(10, 21)))
    rounds = 15 if focus else ROUNDS
    option = "--outputs-focus" if focus else "--outputs"
    filename = "output-focus-raw.csv" if focus else "output-raw.csv"
    names = tuple(roots)
    refs = {"boost": "Boost"}
    refs.update((name, name.upper()) for name in ("p9", "p10") if name in roots)
    tags = {name: ("DSS_OUTPUT_FOCUS_RAW" if focus else
                   f"DSS_{name.upper()}_OUTPUT_RAW" if name in ("p9", "p10") else "DSS_OUTPUT_RAW")
            for name in names}
    labels = {"fresh": "매번 생성", "reuse": "재사용", "callback": "콜백"}
    cases = [(mode, size) for mode in labels for size in sizes]
    samples = {(name, *case): [] for name in roots for case in cases}
    fields = ["backend", "mode", "cdr_bytes", "round", "calls", "cond_find_ns"]
    with TemporaryDirectory(dir=output) as tmp, \
            (output / filename).open("w", newline="", encoding="utf-8") as raw:
        trial = Path(tmp) / "output.csv"
        writer = csv.writer(raw, lineterminator="\n")
        writer.writerow(fields)
        # Preserve the two-build log for existing paired sample consumers.
        for tag in dict.fromkeys(tags.values()):
            print(tag, *fields, sep=",")
        for r in range(1, rounds + 1):
            order = backend_order(names, r - 1)
            # After two complete six-round cycles, rotate the last three
            # trials so every build runs five times in each position.
            if focus and len(names) == 3 and r > 12:
                start = (r - 1) % 3
                order = names[start:] + names[:start]
            for name in order:
                exe = roots[name] / "bin" / ("small_crud" + EXE)
                subprocess.run([exe, IDL, trial, str(r), option], check=True, timeout=120)
                with trial.open(encoding="utf-8-sig", newline="") as stream:
                    header, *rows = csv.reader(stream, strict=True)
                trial.unlink()
                if header != fields[1:]:
                    raise ValueError("Unexpected output trial header")
                remaining = set(cases)
                for mode, width, index, calls, ns in rows:
                    case = mode, int(width)
                    if case not in remaining or int(index) != r:
                        raise ValueError(f"Invalid static output trial {case}")
                    budget = (128 if int(width) > 65536 else 16) * 1024 * 1024
                    expected = min(512, budget // (32 * int(width))) * 8
                    if int(calls) != expected or not isfinite(float(ns)) or float(ns) <= 0:
                        raise ValueError(f"Invalid workload or time for {case}")
                    remaining.remove(case)
                    samples[(name, *case)].append(float(ns))
                    row = [name, mode, width, index, calls, ns]
                    writer.writerow(row)
                    print(tags[name], *row, sep=",")
                if remaining:
                    raise ValueError(f"Missing output cases for {name}")
    with (output / "small-crud.md").open("a", encoding="utf-8") as report_file:
        if focus:
            print("\n## 정적 조건 검색 256·512 KiB 추가 검증\n", file=report_file)
            print("각 조건을 별도로 15회 측정했습니다. 호출당 평균 시간의 최솟값 / 중앙값 / 최댓값(µs)과 "
                  "같은 회차의 기준 대비 시간 변화율의 중앙값을 표시합니다. 위 집계에는 포함하지 않습니다.\n",
                  file=report_file)
        else:
            print("\n## 정적 조건 검색과 결과 처리 방식\n", file=report_file)
            print("32건, 키 4개, 호출당 4건입니다. 결과 벡터를 매번 생성하거나 재사용하는 경우와 "
                  "콜백으로 각 행의 측정값과 마지막 본문 바이트를 읽는 경우를 비교합니다. "
                  "각 경우의 5회 중앙값을 µs/호출로 표시합니다. 위 CRUD 집계에는 포함하지 않습니다.\n",
                  file=report_file)
        headers = " | ".join(refs.values())
        changes = " | ".join(f"{label} 대비 시간 변화" for label in refs.values())
        print(f"| 결과 처리 | CDR (B) | {headers} | 현재 | {changes} |", file=report_file)
        print("|---|" + "---:|" * (2 + 2 * len(refs)), file=report_file)
        for mode, size in cases:
            baseline = [samples[name, mode, size] for name in refs]
            current = samples["native", mode, size]
            if focus:
                values = " | ".join(" / ".join(f"{fn(group) / 1000:.4f}" for fn in (min, median, max))
                                    for group in [*baseline, current])
                ratios = " | ".join(f"{median(a / b - 1 for a, b in zip(current, group)):+.1%}"
                                    for group in baseline)
            else:
                values = " | ".join(f"{median(group) / 1000:.4f}" for group in [*baseline, current])
                ratios = " | ".join(f"{median(current) / median(group) - 1:+.1%}" for group in baseline)
            print(f"| {labels[mode]} | {size:,} | {values} | {ratios} |", file=report_file)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in (*BACKENDS, "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--p3", type=Path, help="Optional P3 native build")
    previous = parser.add_mutually_exclusive_group()
    for baseline in ("p9", "p10"):
        previous.add_argument(f"--{baseline}", type=Path,
                              help=f"Optional {baseline.upper()} native build for CRUD and static output")
    parser.add_argument("--outputs-focus", action="store_true",
                        help="Add 15 static output trials at 256 and 512 KiB")
    parser.add_argument("--require-boost", action="store_true",
                        help="Fail on any non-delete operation with a higher median time than Boost")
    args = parser.parse_args()
    output = args.output.resolve()
    roots = {b: getattr(args, b).resolve() for b in ("boost", "p2", "p3", "p9", "p10", "native")
             if getattr(args, b)}
    results = compare(roots, output)
    passed = report(results, output, tuple(roots))
    output_builds = {b: roots[b] for b in ("boost", "p9", "p10", "native") if b in roots}
    compare_outputs(output_builds, output)
    if args.outputs_focus:
        compare_outputs(output_builds, output, focus=True)
    if not passed:
        if args.require_boost:
            raise SystemExit("Boost timing target missed (see small-crud.md)")
        print("Boost timing target missed (see small-crud.md)")
