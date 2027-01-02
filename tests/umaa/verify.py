"""Offline, pinned UMAA 6.0 acceptance test. Keep all generated files out of the repository."""
import argparse
import concurrent.futures
import csv
import hashlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
sys.path.insert(0, str(PROJECT / "tools"))
sys.dont_write_bytecode = True
import dss_idl_gen as idl

SHA = "15e71e24df4663e8b4891c461f0e37823bce5087f0b5d5a52667f3c25cb56d08"
ROW_TYPES = ("STRUCT", "UNION")


def load(root, files, count):
    registry = idl.SchemaRegistry([root])
    if registry.load_inputs([root]) != files or len(registry.types) != count:
        raise ValueError("Incomplete UMAA registry")
    return registry


def extract(archive, directory):
    root = directory / "input"
    data = archive.read_bytes()
    if hashlib.sha256(data).hexdigest() != SHA:
        raise ValueError("Expected the UMAA 6.0 experimental-inclusive fixture")
    with zipfile.ZipFile(io.BytesIO(data)) as bundle:
        bundle.extractall(root)
    return root


def prepare(args, directory):
    root = extract(args.archive, directory)
    standalone = directory / "type_only"
    subprocess.run([args.cxx, "-std=c++17", "-O2", "-DNDEBUG", "-DDSS_STATIC_LIB", "-pthread",
                    "-I" + str(PROJECT / "include"), str(HERE / "type_only.cpp"),
                    str(PROJECT / "src/CTypeRegistry.cpp"), str(PROJECT / "src/CDynamicInstance.cpp"),
                    "-o", str(standalone)], check=True)
    subprocess.run([str(standalone), str(root)], check=True)
    original = load(root, 594, 858)
    topics = {c.raw_value.strip('"') for c in original.constants.values()
              if c.kind == "STRING" and c.short_name.endswith("Topic")}
    keyed = {t.fq_name for t in original.types.values() if any(m.is_key for m in t.members)}
    if len(topics) != 397 or topics != keyed:
        raise ValueError("Topic constants and keyed declarations disagree")
    members = [m for t in original.types.values() for m in t.members]
    if (len(members), sum(m.is_key for m in members), sum(m.is_optional for m in members),
            sum(m.is_cond for m in members)) != (2935, 739, 453, 0):
        raise ValueError("Unexpected member annotations")
    wrappers = {}
    extra = ["module DssUmaProbe {"]
    for name, t in sorted(original.types.items()):
        if t.category not in ROW_TYPES:
            # An enum or an alias is a field, not an independently registered topic.
            short = f"Field{len(wrappers)}"
            wrappers[name] = f"DssUmaProbe::{short}"
            extra.append(f"struct {short} {{ ::{name} item; long revision; }};")
    extra.append("};")
    (root / "Probe.idl").write_text("\n".join(extra), encoding="utf-8")
    return root, original, load(root, 595, 1094), wrappers


def population(t):
    """Use legal discriminators, optional presence transitions and nonempty sequences."""
    if t.category == "TYPEDEF":
        return ""
    code = [f"template<> struct Populate<::{t.fq_name}> {{",
            f"    static void set(::{t.fq_name}& x, unsigned key, unsigned value) {{",
            "        static_cast<void>(key);"]
    if t.category == "ENUM":
        values = ", ".join(str(e.value) for e in t.enumerators)
        code += [f"        constexpr int literals[] = {{{values}}};",
                 f"        x = static_cast<::{t.fq_name}>(literals[(value-1U) % {len(t.enumerators)}U]);"]
    elif t.category == "UNION":
        code.append(f"        switch ((value-1U) % {len(t.members)}U) {{")
        for i, m in enumerate(t.members):
            name = idl.safe_ident(m.name)
            code.append(f"        case {i}U: x.set_{name}({{}}); fill(x.{name}, value); break;")
        code.append("        default: throw std::logic_error(\"invalid arm\");\n        }")
    else:
        for m in t.members:
            code.append(f"        fill(x.{idl.safe_ident(m.name)}, {'key' if m.is_key else 'value'});")
    return "\n".join(code + ["    }", "};", ""])


def probe(t, row):
    labels = 0
    if t.category == "ENUM":
        labels = len(t.enumerators)
    elif t.category == "UNION":
        labels = len(t.members)
    flags = " ".join(("k" if m.is_key else "o" if m.is_optional else "-") + m.name
                     for m in t.members)
    return (f'    run<::{row}>(suite, "{t.fq_name}", Category::{t.category}, '
            f'"{t.category}", "{flags}", {labels}U);')


def execute(args, directory):
    root, original, schema, wrappers = prepare(args, directory)
    names = sorted(original.types)
    population_code = "\n".join(population(t) for t in schema.types.values())
    cases = [probe(original.types[n], wrappers.get(n, n)) for n in names]
    include = ["-I" + str(PROJECT / "include"), "-I" + str(HERE)]
    flags = [args.cxx, "-std=c++17", "-O0", "-g0", "-pthread", *include]
    lib = args.lib_dir.resolve()
    if not (lib / "libdss_core.so").is_file():
        raise FileNotFoundError(lib / "libdss_core.so")
    link = [f"-L{lib}", "-ldss_core", "-lrt", f"-Wl,-rpath,{lib}"]
    builds = []
    for profile in ("DssLegacy", "Xcdr1Final"):
        folder = directory / profile
        folder.mkdir()
        gen = idl.CppCodeGenerator(schema, xcdr1_optional=(profile == "Xcdr1Final"))
        header = gen.generate_header() + f"\nconstexpr auto profile = DSS::CdrProfile::{profile};\n"
        (folder / "types.hpp").write_text(header, encoding="utf-8")
        (folder / "populate.hpp").write_text(population_code, encoding="utf-8")
        for start in range(0, len(names), args.batch):
            stem = folder / f"case_{start:04d}"
            source = ('#include "DssShmDataStore.h"\n#include "types.hpp"\n'
                      '#include "probe.hpp"\n#include "populate.hpp"\n'
                      'void cases(Suite& suite) {\n' +
                      "\n".join(cases[start:start + args.batch]) + "\n}\n")
            stem.with_suffix(".cpp").write_text(source, encoding="utf-8")
            builds.append(stem)

    def compile_one(stem):
        subprocess.run([*flags, str(stem.with_suffix(".cpp")), *link, "-o", str(stem)], check=True)
        print("built", stem.parent.name, stem.name, flush=True)

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        list(pool.map(compile_one, builds))
    failed = 0
    for profile in ("DssLegacy", "Xcdr1Final"):
        rows = []
        for stem in builds:
            if stem.parent.name == profile:
                result = subprocess.run([str(stem), str(root)], check=True, text=True,
                                        env=dict(os.environ, LD_LIBRARY_PATH=str(lib)), stdout=subprocess.PIPE)
                rows.extend(csv.reader(result.stdout.splitlines()))
        if [row[0] for row in rows] != names:
            raise RuntimeError("Missing or duplicate type results")
        errors = sum(row[-1] != "PASS" for row in rows)
        failed += errors
        print(profile, "rows", len(rows), "failed", errors, flush=True)
        with (args.output / (profile + ".csv")).open("w", newline="", encoding="utf-8") as report:
            writer = csv.writer(report)
            writer.writerow(["type", "category", "mode", "keys", "labels", "first_bytes", "update_bytes", "result"])
            writer.writerows(rows)
    return int(failed != 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--lib-dir", type=Path, required=True, help="directory containing libdss_core.so")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--batch", type=int, default=110)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    if args.batch < 1 or args.jobs < 1:
        parser.error("batch size and jobs must be positive")
    args.output = args.output.resolve()
    args.output.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        return execute(args, Path(directory))


if __name__ == "__main__":
    sys.exit(main())
