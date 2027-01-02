"""Compare two local Release builds, alternating their order in a single measurement run."""
import argparse
import collections
import csv
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

from verify import HERE, PROJECT, extract


def build(cxx, folder, root, source, lib):
    if not (lib / "libdss_core.so").is_file():
        raise FileNotFoundError(lib / "libdss_core.so")
    folder.mkdir()
    header = folder / "Rows.hpp"
    subprocess.run([sys.executable, "-B", str(source / "tools/dss_idl_gen.py"), "-I", str(root),
                    str(root / "UMAA/EO/FuelTankStatus/FuelTankReportType.idl"),
                    str(root / "UMAA/Common/Measurement/GeoPosition2D.idl"), "-o", str(header)], check=True)
    exe = folder / "bench"
    subprocess.run([cxx, "-std=c++17", "-O3", "-DNDEBUG", "-pthread", "-I" + str(folder),
                    "-I" + str(source / "include"), "-I" + str(source / "tests"),
                    str(HERE / "benchmark.cpp"), "-L" + str(lib), "-Wl,-rpath," + str(lib),
                    "-ldss_core", "-lrt", "-o", str(exe)], check=True)

    def run(repeats):
        text = subprocess.check_output([str(exe), str(root), str(repeats)], text=True,
                                       env=dict(os.environ, LD_LIBRARY_PATH=str(lib)))
        rows = list(csv.reader(text.splitlines()))
        if len(rows) != 4 or any(len(row) != 9 for row in rows):
            raise ValueError("Missing benchmark results")
        return rows
    return run


def compare(args, directory):
    root = extract(args.archive, directory)
    runs = {
        "baseline": build(args.cxx, directory / "base", root, args.baseline.resolve(),
                          args.baseline_lib.resolve()),
        "current": build(args.cxx, directory / "new", root, PROJECT, args.lib_dir.resolve())
    }
    for warmup in runs.values():
        warmup(17)
    fields = ["type", "api", "rows", "cdr_bytes", "ops"]
    metrics = ["upsert", "find", "serialize", "deserialize"]
    data = collections.defaultdict(lambda: collections.defaultdict(list))
    with (args.output / "raw.csv").open("w", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        writer.writerow(["round", "order", "build", *fields, *[m + "_ns" for m in metrics]])
        for pair in range(args.pairs):
            order = list(runs) if pair % 2 == 0 else list(reversed(runs))
            for index, name in enumerate(order):
                for row in runs[name](args.batches):
                    writer.writerow([pair + 1, index + 1, name, *row])
                    for metric, value in zip(metrics, row[5:]):
                        data[(*row[:5], metric)][name].append(float(value))
            print(f"pair {pair + 1}/{args.pairs}", flush=True)
    if len(data) != 16:
        raise ValueError("Different workload dimensions")
    with (args.output / "summary.csv").open("w", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        writer.writerow([*fields, "operation", "baseline_ns", "current_ns", "delta_pct",
                         "paired_median_pct", "current_faster_pairs"])
        for key, groups in data.items():
            a, b = groups["baseline"], groups["current"]
            if len(a) != args.pairs or len(b) != args.pairs:
                raise ValueError("Missing paired measurement")
            x, y = statistics.median(a), statistics.median(b)
            changes = [100 * (j / i - 1) for i, j in zip(a, b)]
            writer.writerow([*key, f"{x:.3f}", f"{y:.3f}", f"{100 * (y / x - 1):+.2f}",
                             f"{statistics.median(changes):+.2f}", sum(v < 0 for v in changes)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--baseline-lib", type=Path, required=True)
    parser.add_argument("--lib-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pairs", type=int, default=30)
    parser.add_argument("--batches", type=int, default=513)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    if min(args.pairs, args.batches) <= 0:
        parser.error("pairs and batches must be positive")
    args.output = args.output.resolve()
    args.output.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        compare(args, Path(directory))


if __name__ == "__main__":
    main()
