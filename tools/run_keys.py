"""Pair the original Boost and current native build for every key width."""
import csv
from argparse import ArgumentParser
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess

from compare_keys import WIDTHS
from run_comparison import EXE
from size_summary import ROUNDS

IDL = Path(__file__).resolve().parents[1] / "tests" / "compare" / "Keys.idl"


def paired(roots: dict, output: Path) -> None:
    if len(set(roots.values())) != 2:
        raise ValueError("Separate build trees are required")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    output.mkdir(exist_ok=True, parents=True)
    headers = {}
    with TemporaryDirectory(dir=output) as temp:
        part = Path(temp) / "samples.csv"
        names = list(roots)
        for r in range(ROUNDS):
            # Each width occupies each position once. Alternate the backend
            # that runs first for a particular width across rounds.
            for width in WIDTHS[r:] + WIDTHS[:r]:
                for name in names if (r + WIDTHS.index(width)) % 2 == 0 else reversed(names):
                    print(f"Round {r + 1}/{ROUNDS}  keys={width}  {name}", flush=True)
                    subprocess.run([roots[name] / "bin" / ("keys" + EXE), IDL, part,
                                    str(r + 1), str(width)], check=True, stdout=subprocess.DEVNULL)
                    with part.open(encoding="utf-8", newline="") as stream:
                        header, *rows = csv.reader(stream, strict=True)
                    part.unlink()
                    if not rows or any(len(row) < 6 or row[2] != str(width) or
                                       row[5] != str(r + 1) for row in rows):
                        raise ValueError("Unexpected width or round")
                    if name in headers and headers[name] != header:
                        raise ValueError("Inconsistent key benchmark headers")
                    with (output / f"{name}-keys-raw.csv").open(
                            "a" if name in headers else "w", encoding="utf-8", newline="") as dest:
                        writer = csv.writer(dest, lineterminator="\n")
                        if name not in headers:
                            writer.writerow(header)
                            headers[name] = header
                        writer.writerows(rows)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    for arg in ("boost", "native", "output"):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    paired({"boost": args.boost.resolve(), "native": args.native.resolve()}, args.output.resolve())
