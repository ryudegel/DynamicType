"""Compare Boost, optional P6 and current native builds for every key width."""
import csv
from argparse import ArgumentParser
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess

from compare_keys import WIDTHS
from run_comparison import EXE
from size_summary import ROUNDS

IDL = Path(__file__).resolve().parents[1] / "tests" / "compare" / "Keys.idl"


def backend_order(names: tuple, round_index: int, width_index: int = 0) -> tuple:
    # Reverse each matched pair of trials. For three builds, rotate the
    # middle position too, keeping the original two-build schedule intact.
    start = (round_index // 2 + width_index) % len(names) if len(names) > 2 else 0
    order = names[start:] + names[:start]
    return order if (round_index + width_index) % 2 == 0 else order[::-1]


def paired(roots: dict, output: Path) -> None:
    if len(set(roots.values())) != len(roots):
        raise ValueError("Separate build trees are required")
    if len({(root / "Keys.hpp").read_bytes() for root in roots.values()}) != 1:
        raise ValueError("Different generated Keys headers")
    output.mkdir(exist_ok=True, parents=True)
    headers = {}
    with TemporaryDirectory(dir=output) as temp:
        part = Path(temp) / "samples.csv"
        names = tuple(roots)
        for r in range(ROUNDS):
            # Each width occupies each position once.
            for width in WIDTHS[r:] + WIDTHS[:r]:
                for name in backend_order(names, r, WIDTHS.index(width)):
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
    parser.add_argument("--p6", type=Path, help="Optional P6 native build")
    args = parser.parse_args()
    names = ("boost", "p6", "native") if args.p6 else ("boost", "native")
    paired({name: getattr(args, name).resolve() for name in names}, args.output.resolve())
