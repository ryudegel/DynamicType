"""Compare end-to-end lookups and instrumented phases in separate processes."""
import csv
import subprocess
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from compare_keys import SCENARIOS, WIDTHS
from run_comparison import EXE
from run_keys import IDL
from size_summary import APIS, ROUNDS

FIELDS = ["api", "op", "key_fields", "cdr_bytes", "rows"]
PHASES = ["encode_ns", "schema_ns", "acquire_ns", "hash_ns", "index_ns", "copy_ns",
          "create_ns", "decode_ns", "append_ns", "release_ns", "other_ns", "held_ns"]
CASES = [(api, op, k, size, count) for api in APIS for op in ("key", "cond")
         for k in WIDTHS for _, size, count in SCENARIOS]


def workload(case: tuple) -> tuple:
    _, op, _, size, count = case
    cycles = max(1, min(8192, 32 * 1024 * 1024 // size) // count)
    return cycles, cycles * count // (4 if op == "cond" else 1)


def read_trial(path: Path, backend: str, traced: bool, trial: int) -> dict:
    header = FIELDS + ["round", "cycles", "calls", "wall_ns"] + (PHASES if traced else [])
    remaining = set(CASES)
    results = {}
    with path.open(encoding="utf-8-sig", newline="") as src:
        reader = csv.reader(src, strict=True)
        if next(reader, None) != header:
            raise ValueError(f"Unexpected header in {path}")
        for row in reader:
            where = f"{path} line {reader.line_num}"
            if len(row) != len(header):
                raise ValueError(f"Unexpected field count in {where}")
            api, op = row[:2]
            case = (api, op, *map(int, row[2:5]))
            if case not in remaining or tuple(map(int, row[5:8])) != (trial, *workload(case)):
                raise ValueError(f"Unexpected or duplicate scenario, trial or workload in {where}")
            remaining.remove(case)
            present = {"schema_ns": api == "dynamic",
                       "copy_ns": backend != "boost" or (api == "static" and op == "key"),
                       "create_ns": api == "dynamic" and op == "cond",
                       "append_ns": op == "cond"}
            values = []
            for field, text in zip(header[8:], row[8:]):
                if present.get(field, True) != bool(text):
                    raise ValueError(f"Unexpected presence or absence of {field} in {where}")
                value = float(text) if text else None
                if value is not None and (not isfinite(value) or value < 0):
                    raise ValueError(f"Invalid {field} in {where}")
                values.append(value)
            wall = values[0]
            if wall <= 0:
                raise ValueError(f"Invalid wall time in {where}")
            if traced:
                # held_ns overlaps work inside the lock. Only the other phases
                # partition wall time. Allow for rounding to four decimals.
                total = sum(v for v in values[1:-1] if v is not None)
                if abs(total - wall) > 0.005 or values[-1] > wall + 0.005:
                    raise ValueError(f"Inconsistent phase or lock times in {where}")
            results[case] = values
    if remaining:
        raise ValueError(f"Missing {len(remaining)} scenarios in {path}")
    return results


def measure(roots: dict, output: Path) -> dict:
    if len(set(roots.values())) != len(roots):
        raise ValueError("Separate build trees are required")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    samples = {(backend, *case): [] for backend in roots for case in CASES}
    names = tuple(roots)
    with TemporaryDirectory(dir=output) as temp:
        for r in range(ROUNDS):
            # Reverse paired rounds, swap clean/traced groups and rotate triples.
            shift = r // 2 if len(names) > 2 else 0
            modes = (False, True) if (r // 2) % 2 == 0 else (True, False)
            order = [(name, traced) for traced in modes for name in names[shift:] + names[:shift]]
            parts = {}
            for backend, traced in order if r % 2 == 0 else reversed(order):
                name = "lookup_trace" if traced else "lookup"
                path = Path(temp) / f"{backend}-{name}-{r + 1}.csv"
                print(f"Round {r + 1}/{ROUNDS} {backend} {name}", flush=True)
                subprocess.run([roots[backend] / "bin" / (name + EXE), IDL, path, str(r + 1)],
                               check=True)
                parts[backend, traced] = read_trial(path, backend, traced, r + 1)
            for (backend, *dims), runs in samples.items():
                case = tuple(dims)
                runs.append(parts[backend, False][case] + parts[backend, True][case])
    return samples


def save(samples: dict, output: Path) -> dict:
    medians = {}
    with (output / "lookup-raw.csv").open("w", encoding="utf-8", newline="") as raw, \
            (output / "lookup.csv").open("w", encoding="utf-8", newline="") as summary:
        detail = csv.writer(raw, lineterminator="\n")
        aggregate = csv.writer(summary, lineterminator="\n")
        for writer, label in ((detail, "round"), (aggregate, "rounds")):
            writer.writerow(["backend", *FIELDS, label, "cycles", "calls", "wall_ns", "trace_ns", *PHASES])
        for key, runs in samples.items():
            cycles, calls = workload(key[1:])
            for trial, times in enumerate(runs, 1):
                detail.writerow([*key, trial, cycles, calls, *times])
            values = [median(col) if col[0] is not None else None for col in zip(*runs)]
            aggregate.writerow([*key, ROUNDS, cycles, calls, *values])
            medians[key] = dict(zip(["wall_ns", "trace_ns", *PHASES], values))
    return medians


def markdown(results: dict, with_p3: bool = False) -> str:
    lines = [
        "## P0 공유메모리 검색 구간별 비교",
        "",
        f"동적 타입의 4개 필드 복합키를 사용했습니다. 각 값은 {ROUNDS}회 측정한 호출당 평균의 중앙값입니다. 단위는 **µs/호출**입니다.",
        "키 검색은 1건, 조건 검색은 4건을 반환합니다. IPC와 동시 접근은 제외했습니다.",
        "",
        "| CDR × 건수 | 검색 | 구현 | 전체 | 계측 전체 | 인덱스 | CDR 복사 | 객체 생성 | 역직렬화 | 잠금 유지 |",
        "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for size, count in ((256, 100000), (65536, 32)):
        for op, label in (("key", "키"), ("cond", "조건")):
            for backend, name in (("boost", "Boost"), ("native", "독립형")):
                row = results[backend, "dynamic", op, 4, size, count]
                cols = ("wall_ns", "trace_ns", "index_ns", "copy_ns", "create_ns", "decode_ns", "held_ns")
                times = ["—" if row[c] is None else f"{row[c] / 1000:.3f}" for c in cols]
                lines.append(f"| {size:,} B × {count:,} | {label} | {name} | {' | '.join(times)} |")
    lines.extend([
        "",
        "성능 비교에는 별도 실행한 ‘전체’를 사용합니다. 계측 실행에는 시계 호출 비용이 들어갑니다.",
        "잠금 유지 시간은 잠금 내부 구간과 겹칩니다. 구간별 중앙값의 합은 전체 중앙값과 다를 수 있습니다.",
        "‘—’는 해당 구간이 없음을 뜻합니다. 전체 구간과 정적 타입 결과는 lookup.csv에 있습니다.",
    ])
    if with_p3:
        lines.extend([
            "",
            "### 정적 조건 검색 · CDR 256 B · 4건 반환",
            "",
            "비계측 전체 시간과 별도로 계측한 인덱스 및 복사 시간을 µs/호출로 표시합니다.",
            "",
            "| 저장 건수 | 키 필드 수 | Boost | P3 | 현재 | 인덱스 P3 / 현재 | 복사 P3 / 현재 |",
            "| ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ])
        for count in (10000, 100000):
            for k in WIDTHS:
                rows = [results[b, "static", "cond", k, 256, count] for b in ("boost", "p3", "native")]
                wall = " | ".join(f"{row['wall_ns'] / 1000:.4f}" for row in rows)
                phases = [" / ".join(f"{row[col] / 1000:.4f}" for row in rows[1:])
                          for col in ("index_ns", "copy_ns")]
                lines.append(f"| {count:,} | {k} | {wall} | {' | '.join(phases)} |")
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in ("boost", "native", "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--p3", type=Path, help="Optional P3 native build")
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    roots = {b: getattr(args, b).resolve() for b in ("boost", "p3", "native") if getattr(args, b)}
    data = measure(roots, args.output.resolve())
    report = save(data, args.output)
    (args.output / "lookup.md").write_text(markdown(report, bool(args.p3)), encoding="utf-8")
