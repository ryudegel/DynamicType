"""Separate first-size effects from empty octet sequences in the KEYS benchmark."""
import csv
import subprocess
from argparse import ArgumentParser
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from compare_keys import FIELDS as KEY_FIELDS, WIDTHS
from compare_sizes import summarize_cases, write_comparison
from run_comparison import EXE
from run_keys import IDL
from size_summary import APIS, METRICS, ROUNDS

BACKENDS = ("boost", "p3", "native")
SEQUENCES = ("52-64-52", "64-52", "53-52", "52-53")
FIELDS = ["sequence", "api", "position", "key_fields", "cdr_bytes", "rows"]
TRIAL = ["round", "cycles", *METRICS, "used_bytes"]
CASES = [(seq, api, pos, width, int(size), 32) for seq in SEQUENCES
         for pos, size in enumerate(seq.split("-"), 1) for api in APIS for width in WIDTHS]


def run_trial(exe: Path, part: Path, trial: int, width: int, sequence: str) -> list:
    sizes = sequence.split("-")
    subprocess.run([exe, IDL, part, str(trial), str(width), *sizes], check=True,
                   stdout=subprocess.DEVNULL, timeout=60)
    with part.open(encoding="utf-8-sig", newline="") as stream:
        header, *rows = csv.reader(stream, strict=True)
    part.unlink()
    if header != KEY_FIELDS + TRIAL or len(rows) != len(sizes) * len(APIS):
        raise ValueError(f"Unexpected KEYS output for {exe} {sequence}")
    result = []
    for i, row in enumerate(rows):
        index, api_index = divmod(i, len(APIS))
        api = tuple(APIS)[api_index]
        if row[:7] != ["order", api, str(width), sizes[index], "32", str(trial), "64"]:
            raise ValueError(f"Unexpected workload for {exe} {sequence} at row {i + 1}")
        result.append([sequence, api, index + 1, *row[2:]])
    return result


def compare(roots: dict, output: Path) -> dict:
    if len(set(roots.values())) != len(BACKENDS):
        raise ValueError("Use separate build trees")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    output.mkdir(parents=True, exist_ok=True)
    samples = {name: [] for name in BACKENDS}
    with TemporaryDirectory(dir=output) as tmp, \
            (output / "key-order-raw.csv").open("w", newline="", encoding="utf-8") as raw:
        writer = csv.writer(raw, lineterminator="\n")
        writer.writerow(["backend", *FIELDS, *TRIAL])
        part = Path(tmp) / "part.csv"
        for r in range(ROUNDS):
            for width in WIDTHS[r:] + WIDTHS[:r]:
                print(f"Key order {r + 1}/{ROUNDS} keys={width}", flush=True)
                offset = (r + WIDTHS.index(width)) % len(SEQUENCES)
                for seq in SEQUENCES[offset:] + SEQUENCES[:offset]:
                    # Rotate and reverse the three builds for each matched workload.
                    start = (r // 2 + WIDTHS.index(width) + SEQUENCES.index(seq)) % len(BACKENDS)
                    order = BACKENDS[start:] + BACKENDS[:start]
                    for name in order if r % 2 == 0 else reversed(order):
                        exe = roots[name] / "bin" / ("keys" + EXE)
                        rows = run_trial(exe, part, r + 1, width, seq)
                        samples[name].extend(rows)
                        writer.writerows([name, *row] for row in rows)
        reports = {}
        for name, rows in samples.items():
            with part.open("w", newline="", encoding="utf-8") as stream:
                csv.writer(stream).writerows([[*FIELDS, *TRIAL], *rows])
            reports[name] = summarize_cases(part, name, FIELDS, CASES)
    write_comparison(output / "key-order.csv", FIELDS, reports)
    return reports


def report(results: dict, output: Path) -> None:
    lines = [
        "## 삽입 직후 정적 키 검색 · CDR 크기와 측정 순서",
        "",
        "각 순서와 키 구성은 별도 프로세스에서 실행합니다. 크기마다 정적, 동적 순으로 각 32건을 검증 후 64주기 측정합니다.",
        "52 B는 빈 배열, 53 B는 1바이트 배열입니다. 단위는 µs/호출입니다.",
        f"키 필드 수별 {ROUNDS}회 평균 시간의 중앙값을 구한 뒤 1·2·3·4·8개 키 구성의 중앙값을 표시합니다.",
        "",
        "| 크기 순서 (B) | 순번 | CDR (B) | Boost | P3 | 현재 |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    key_find = 1 + METRICS.index("key_find_ns")  # cycles precedes times
    for seq in SEQUENCES:
        for pos, size in enumerate(seq.split("-"), 1):
            cases = [(seq, "static", pos, k, int(size), 32) for k in WIDTHS]
            times = [median(results[name][case][key_find] for case in cases) for name in BACKENDS]
            values = " | ".join(f"{value / 1000:.4f}" for value in times)
            lines.append(f"| {seq} | {pos} | {size} | {values} |")
    (output / "key-order.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in (*BACKENDS, "output"):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    report(compare({b: getattr(args, b).resolve() for b in BACKENDS}, output), output)
