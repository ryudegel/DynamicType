"""Run both release builds on one host and compare deterministic replay results."""
import csv
import filecmp
import os
import subprocess
from argparse import ArgumentParser
from pathlib import Path
from tempfile import TemporaryDirectory

from size_summary import ROUNDS

EXE = ".exe" if os.name == "nt" else ""
IDL = Path(__file__).resolve().parents[1] / "tests" / "Sensor.idl"


def compare_replay(dirs: dict, output: Path) -> None:
    with TemporaryDirectory(dir=output) as temp:
        traces = []
        for name, root in dirs.items():
            trace = Path(temp) / name
            with trace.open("wb") as stream:
                proc = subprocess.run([root / "bin" / ("replay" + EXE)], check=True,
                                      stdout=stream, stderr=subprocess.PIPE, text=False)
            log = proc.stderr.decode("utf-8", errors="replace")
            print(name, log)
            if not trace.stat().st_size or "PASS 50000 operations" not in log:
                raise ValueError(f"Incomplete replay for {name}")
            traces.append(trace)
        if not filecmp.cmp(*traces, shallow=False):
            raise ValueError("Different canonical replay results")
        summary = f"Identical replay: 50000 operations, {traces[0].stat().st_size} bytes"
        print(summary)
        (output / "replay.txt").write_text(summary + "\n", encoding="utf-8")


def paired(dirs: dict, output: Path) -> None:
    if (dirs["boost"] / "Sensor.hpp").read_bytes() != (dirs["native"] / "Sensor.hpp").read_bytes():
        raise ValueError("Different generated Sensor headers")
    compare_replay(dirs, output)
    with TemporaryDirectory(dir=output) as temp:
        part = Path(temp) / "round.csv"
        for trial in range(1, ROUNDS + 1):
            # Each invocation starts with a fresh domain, registration and warmup.
            for name in dirs if trial % 2 else reversed(dirs):
                print(f"Round {trial}/{ROUNDS} {name}", flush=True)
                subprocess.run([dirs[name] / "bin" / ("typed" + EXE), IDL, part, str(trial)], check=True)
                with part.open(encoding="utf-8", newline="") as stream:
                    header, *rows = csv.reader(stream, strict=True)
                part.unlink()
                if not rows or any(row[4] != str(trial) for row in rows):
                    raise ValueError("Unexpected trial number")
                with (output / f"{name}-raw.csv").open("w" if trial == 1 else "a",
                                                       encoding="utf-8", newline="") as dest:
                    writer = csv.writer(dest, lineterminator="\n")
                    if trial == 1:
                        writer.writerow(header)
                    writer.writerows(rows)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("boost", type=Path)
    parser.add_argument("native", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.boost.resolve() == args.native.resolve():
        parser.error("Separate Boost and native build trees are required")
    args.output.mkdir(exist_ok=True, parents=True)
    paired({"boost": args.boost.resolve(), "native": args.native.resolve()}, args.output.resolve())
