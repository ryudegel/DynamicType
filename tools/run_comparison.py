"""Run release builds on one host and compare deterministic replay results."""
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


def check_compatibility(dirs: dict) -> None:
    old, new = (dirs[name] / "bin" / ("compat" + EXE) for name in ("previous", "native"))
    for creator, mode, peer, action in ((old, "hold-v1", new, "update"),
                                        (new, "hold-v2", old, "reject")):
        with subprocess.Popen([creator, mode], text=True, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as owner:
            domain = owner.stdout.readline().strip()
            if not domain.isdecimal():
                raise ValueError(f"{mode} did not publish a domain")
            subprocess.run([peer, action, domain], check=True, timeout=60)
            owner.stdin.write("verify\n")
            owner.stdin.flush()
            if owner.wait(timeout=60) != 0:
                raise ValueError(f"{mode} verification failed")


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
        if not all(filecmp.cmp(traces[0], trace, shallow=False) for trace in traces[1:]):
            raise ValueError("Different canonical replay results")
        summary = f"Identical replay: 50000 operations, {traces[0].stat().st_size} bytes ({', '.join(dirs)})"
        if "previous" in dirs:
            check_compatibility(dirs)
            summary += "\n\nPASS native compatibility: v2 updates v1, v1 rejects v2 without changes"
        print(summary)
        (output / "replay.txt").write_text(summary + "\n", encoding="utf-8")


def paired(dirs: dict, output: Path) -> None:
    if len({(root / "Sensor.hpp").read_bytes() for root in dirs.values()}) != 1:
        raise ValueError("Different generated Sensor headers")
    compare_replay(dirs, output)
    with TemporaryDirectory(dir=output) as temp:
        part = Path(temp) / "round.csv"
        names = list(dirs)
        for trial in range(1, ROUNDS + 1):
            # Reverse each pair of trials. Rotate between pairs for 3+ builds.
            offset = ((trial - 1) // 2) % len(names) if len(names) > 2 else 0
            order = names[offset:] + names[:offset]
            # Each invocation starts with a fresh domain, registration and warmup.
            for name in order if trial % 2 else reversed(order):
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
    parser.add_argument("--previous", type=Path, help="Optional pre-optimization native build")
    parser.add_argument("--p3", type=Path, help="Optional P3 native build")
    args = parser.parse_args()
    roots = {"boost": args.boost.resolve(), "native": args.native.resolve()}
    if args.previous:
        roots["previous"] = args.previous.resolve()
    if args.p3:
        roots["p3"] = args.p3.resolve()
    if len(set(roots.values())) != len(roots):
        parser.error("Separate build trees are required")
    args.output.mkdir(exist_ok=True, parents=True)
    paired(roots, args.output.resolve())
