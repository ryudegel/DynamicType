"""Compare dynamic key reads and simultaneous updates on the same runner."""
import csv
import subprocess
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from compare_keys import BASELINES, WIDTHS
from run_comparison import EXE
from run_keys import IDL, backend_order
from run_lookup import PHASES
from size_summary import ROUNDS

BACKENDS = ("boost", "p1", "native")
FIELDS = ["op", "key_fields", "cdr_bytes", "rows"]
HOT = {"read_solo": "단독 읽기", "write_solo": "단독 쓰기",
       "read_pair": "동시 읽기", "write_pair": "동시 쓰기"}
MIB = 1024 * 1024
SIZES = (52, 256, 4095, 4096, 4097, 8192, 16384, 32767, 32768, 32769, 65536, 131072, MIB)
CASES = [("key", k, n, 32) for k in WIDTHS for n in (SIZES if k == 4 else (65536,))]
KEYS = CASES.copy()
CASES += [(op, 4, n, 1) for n in (65536, MIB) for op in HOT]


def workload(case: tuple) -> tuple:
    op, _, size, rows = case
    if op == "key":
        cycles = min(16384, 64 * MIB // size) // rows
        return cycles, cycles * rows
    return 8, 8 * (16 * MIB // size)


def phase_values(row: list, backend: str, where: str) -> tuple:
    missing = {"create_ns", "append_ns"}
    if backend == "boost":
        missing.add("copy_ns")
    values = []
    for field, text in zip(["wall_ns", *PHASES], row):
        if (field in missing) != (text == ""):
            raise ValueError(f"Unexpected presence or absence of {field} in {where}")
        value = float(text) if text else None
        if value is not None and (not isfinite(value) or value < 0):
            raise ValueError(f"Invalid {field} in {where}")
        values.append(value)
    # Lock hold time overlaps the inner phases. The other durations must
    # partition the instrumented total, allowing four-decimal rounding.
    wall, held = values[0], values[-1]
    total = sum(v for v in values[1:-1] if v is not None)
    if wall <= 0 or held <= 0 or held > wall + 0.005 or abs(total - wall) > 0.005:
        raise ValueError(f"Inconsistent phase or lock times in {where}")
    return tuple(values)


def header(trace: bool, label: str) -> list:
    dimensions = [*FIELDS, label, "cycles", "calls"]
    return ["api", *dimensions, "wall_ns", *PHASES] if trace else [*dimensions, "ns"]


def read_trial(path: Path, trial: int, trace_backend: str = "") -> dict:
    trace = bool(trace_backend)
    columns = header(trace, "round")
    remaining = set(KEYS if trace else CASES)
    results = {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.reader(stream, strict=True)
        if next(reader, None) != columns:
            raise ValueError(f"Unexpected header in {path}")
        for row in reader:
            where = f"{path} line {reader.line_num}"
            if len(row) != len(columns):
                raise ValueError(f"Wrong field count in {where}")
            if trace and row.pop(0) != "dynamic":
                raise ValueError(f"Unexpected API in {where}")
            case = (row[0], *map(int, row[1:4]))
            if case not in remaining or tuple(map(int, row[4:7])) != (trial, *workload(case)):
                raise ValueError(f"Unexpected or duplicate case, trial or workload in {where}")
            remaining.remove(case)
            if trace:
                results[case] = phase_values(row[7:], trace_backend, where)
            else:
                ns = float(row[-1])
                if not isfinite(ns) or ns <= 0:
                    raise ValueError(f"Invalid time in {where}")
                results[case] = ns
    if remaining:
        raise ValueError(f"Missing {len(remaining)} cases in {path}")
    return results


def measure(roots: dict, output: Path, trace: bool = False) -> dict:
    names = tuple(roots)
    if len(set(roots.values())) != len(BACKENDS):
        raise ValueError("Separate build trees are required")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    client = "key_read_trace" if trace else "key_read"
    samples = {(name, *case): [] for name in names for case in (KEYS if trace else CASES)}
    with TemporaryDirectory(dir=output) as tmp:
        for r in range(ROUNDS):
            for name in backend_order(names, r):
                print(f"Round {r + 1}/{ROUNDS}  {name} {client}", flush=True)
                part = Path(tmp) / f"{name}-{r + 1}.csv"
                exe = roots[name] / "bin" / (client + EXE)
                subprocess.run([exe, IDL, part, str(r + 1)], check=True, timeout=90)
                for case, ns in read_trial(part, r + 1, name if trace else "").items():
                    samples[(name, *case)].append(ns)
    return samples


def save(samples: dict, output: Path, trace: bool = False, stem: str = "key-read") -> dict:
    medians = {}
    if trace:
        stem = "key-phases"
    with (output / f"{stem}-raw.csv").open("w", encoding="utf-8", newline="") as raw, \
            (output / f"{stem}.csv").open("w", encoding="utf-8", newline="") as summary:
        detail = csv.writer(raw, lineterminator="\n")
        aggregate = csv.writer(summary, lineterminator="\n")
        for writer, label in ((detail, "round"), (aggregate, "rounds")):
            writer.writerow(["backend", *header(trace, label)])
        for key, times in samples.items():
            if len(times) != ROUNDS:
                raise ValueError(f"Incomplete trials for {key}")
            work = workload(key[1:])
            prefix = [key[0], "dynamic", *key[1:]] if trace else list(key)
            rows = times if trace else [(ns,) for ns in times]
            for trial, values in enumerate(rows, 1):
                detail.writerow([*prefix, trial, *work, *values])
            med = [median(col) if col[0] is not None else None for col in zip(*rows)]
            aggregate.writerow([*prefix, ROUNDS, *work, *med])
            medians[key] = dict(zip(["wall_ns", *PHASES], med)) if trace else med[0]
    return medians


def lock_markdown(results: dict) -> str:
    lines = [
        "", "### 잠금 유지 시간", "",
        "별도 계측한 32건·4필드 키 검색에서 잠금 획득 직후부터 해제 직전까지 측정했습니다. "
        "단위는 µs/호출입니다. 잠금 내부 단계와 겹치므로 구간 합계에서 제외합니다.",
        "",
        "| CDR | Boost | P1 | 현재 | P1 대비 시간 변화 |",
        "| --- | ---: | ---: | ---: | ---: |",
    ]
    for size, name in [(65536, "64 KiB"), (MIB, "1 MiB")]:
        boost, p1, p2 = (results[b, "key", 4, size, 32]["held_ns"] / 1000 for b in BACKENDS)
        lines.append(f"| {name} | {boost:.3f} | {p1:.3f} | {p2:.3f} | {p2 / p1 - 1:+.1%} |")
    return "\n".join(lines) + "\n"


def markdown(results: dict, baseline: str = "p1") -> str:
    label = baseline.upper()
    version = "P2" if baseline == "p1" else f"{label} 대비"
    lines = [
        f"## {version} 동적 키 검색과 동시 갱신",
        "",
        f"회차별 호출당 평균의 {ROUNDS}회 중앙값입니다. 단위는 µs/호출입니다. 음수는 시간 감소를 뜻합니다.",
        "32건은 순서를 섞어 기존 동적 객체에 읽었습니다. 1건은 한 키를 반복해서 읽거나 미리 직렬화한 "
        "두 값을 upsert_raw로 번갈아 썼습니다.",
        "동시 시험은 한 프로세스에서 별도 저장소 핸들 두 개를 열고 각 묶음 시작 시 읽기와 쓰기 스레드를 "
        "동기화했습니다. 각 열의 시간에는 스레드 스케줄링이 포함되며 실제 작업이 겹치는 비율은 달라질 수 있습니다.",
        "",
        f"| CDR (B) | 건수 | 키 필드 | 연산 | Boost | {label} | 현재 | {label} 대비 시간 변화 |",
        "| ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: |",
    ]
    for op, width, size, rows in CASES:
        boost, previous, current = (results[b, op, width, size, rows] / 1000
                                    for b in ("boost", baseline, "native"))
        lines.append(f"| {size:,} | {rows} | {width} | {HOT.get(op, '키 검색')} | {boost:.3f} | "
                     f"{previous:.3f} | {current:.3f} | {current / previous - 1:+.1%} |")
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in ("boost", "baseline", "native", "output"):
        parser.add_argument(arg, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--trace", action="store_true", help="Also run key_read_trace on each backend")
    for name in BASELINES:
        mode.add_argument(f"--{name}-baseline", dest="revision", action="store_const", const=name,
                          help=f"Use {name.upper()} instead of P1 for the second build and write separate results")
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    baseline = args.revision or "p1"
    roots = {"boost": args.boost.resolve(), baseline: args.baseline.resolve(), "native": args.native.resolve()}
    output = args.output.resolve()
    stem = f"{baseline}-key-read" if args.revision else "key-read"
    report = markdown(save(measure(roots, output), output, stem=stem), baseline)
    if args.trace:
        report += lock_markdown(save(measure(roots, output, True), output, True))
    (output / f"{stem}.md").write_text(report, encoding="utf-8")
