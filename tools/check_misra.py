"""Fail on selected MISRA C++:2023 source patterns, including inactive OS branches.

This is a project regression test. It does not expand macros, resolve names,
classify deviations or substitute for semantic analysis and manual review.
"""
import argparse
from bisect import bisect_right
import csv
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
# Rule identifiers refer to MISRA C++:2023. Some project policies are
# deliberately stricter, e.g. rejecting every explicit const_cast token.
TOKENS = {
    "8.2.3": "const_cast",
    "8.2.5": "reinterpret_cast",
    "9.6.1": "goto",
    "10.4.1": "asm __asm __asm__",
    "12.3.1": "union",
    "19.6.1": "_Pragma",
    "21.2.1": "atoi atol atoll atof",
    "21.2.3": "system",
    "21.10.1": "va_list va_arg va_start va_end va_copy",
    "21.10.2": "setjmp longjmp jmp_buf",
    "24.5.1": ("isalnum isalpha isblank iscntrl isdigit isgraph islower isprint ispunct "
               "isspace isupper isxdigit tolower toupper"),
    "25.5.1": "setlocale",
}
WORDS = {word: rule for rule, names in TOKENS.items() for word in names.split()}
PATTERNS = {
    "19.0.2": r"^[ \t]*#[ \t]*define[ \t]+\w+\(",
    "19.0.4": r"^[ \t]*#[ \t]*undef\b",
    "19.6.1": r"^[ \t]*#[ \t]*pragma\b",
    "21.10.1": r"^[ \t]*#[ \t]*include\s*<(?:cstdarg|stdarg\.h)>",
    "21.10.2": r"^[ \t]*#[ \t]*include\s*<(?:csetjmp|setjmp\.h)>",
    "21.10.3": r"^[ \t]*#[ \t]*include\s*<(?:csignal|signal\.h)>",
    "24.5.1": r"^[ \t]*#[ \t]*include\s*<(?:cctype|cwctype|ctype\.h|wctype\.h)>",
    "25.5.1": r"\blocale\s*::\s*global\b",
}
# Retain line boundaries while masking comments, raw strings and literals.
MASK = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"([^\s()\\]{0,16})\(.*?\)\1"'
    r'''|"(?:\\.|[^"\\\n])*"|(?<!\w)'(?:\\.|[^'\\\n])*' ''',
    re.DOTALL | re.VERBOSE,
)
GUARD = re.compile(r"\s*#ifndef\s+(\w+)\s+#define\s+\1\b.*#endif\s*\Z", re.DOTALL)
REVIEW = {"__pragma": "19.6.1", "offsetof": "21.2.4", "new": "21.6.3",
          "memcpy": "24.5.2", "memmove": "24.5.2", "memcmp": "24.5.2"}
REVIEW_CALL = re.compile(r"\b(?:" + "|".join(REVIEW) + r")\b(?=\s*\()")


def mask(text):
    return MASK.sub(lambda match: re.sub(r"[^\n]", " ", match[0]), text.replace("\\\n", ""))


def line_numbers(text, source):
    # Source positions are logical after joining backslash-newline pairs.
    # Map both diagnostics and review records back to physical file lines.
    splices = [m.start() - 2 * i for i, m in enumerate(re.finditer(r"\\\n", text))]
    ends = [m.start() for m in re.finditer("\n", source)]
    return lambda pos: 1 + bisect_right(ends, pos) + bisect_right(splices, pos)


def issues(source):
    for word in re.finditer(r"\b\w+\b", source):
        if word[0] in WORDS:
            yield WORDS[word[0]], word.start()
    for rule, pattern in PATTERNS.items():
        for result in re.finditer(pattern, source, re.MULTILINE):
            yield rule, result.start()


def self_test():
    safe = ('// goto\n/* union */ auto s = R"tag( "asm" /* goto */ )tag";\n'
            'auto p = "a\\"union"; auto q = \'"\'; auto value = 1\'000;\n'
            '#define LENGTH (20U)\nunion_name = 0;\n')
    if list(issues(mask(safe))):
        raise RuntimeError("unexpected diagnostic for comments, literals or identifiers")
    bad = {"19.0.2": "# define BAD(x) x", "19.0.4": "#undef X", "19.6.1": "# pragma once",
           "21.10.1": "#include <cstdarg>", "21.10.2": "#include <csetjmp>",
           "21.10.3": "# include <signal.h>", "24.5.1": "#include <cctype>",
           "25.5.1": "std::locale::global(loc)"}
    for rule, value in [*bad.items(), *((r, w) for w, r in WORDS.items()),
                        ("8.2.5", "reinter\\\npret_cast<int*>(p)")]:
        if rule not in {r for r, _ in issues(mask("#if 0\n" + value + "\n#endif"))}:
            raise RuntimeError(f"missing diagnostic for {rule}")
    if GUARD.fullmatch(mask("#ifndef A\n#define B\n#endif")):
        raise RuntimeError("mismatched header guard accepted")
    example = '// memcpy\n#define X \\\n  std::memcpy(dst, src, n)\n'
    cleaned = mask(example)
    if line_numbers(example, cleaned)(cleaned.index("memcpy")) != 3:
        raise RuntimeError("incorrect source line after line continuation")
    example = '#include <new>\n::new (ptr) T{}; /* offsetof */ std::memcpy(dst, src, n);'
    if REVIEW_CALL.findall(mask(example)) != ["new", "memcpy"]:
        raise RuntimeError("incorrect manual review sites")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("headers", nargs="+", type=Path, help="generated C++ headers")
    parser.add_argument("--review-csv", type=Path, help="write a separate list of manual review sites")
    args = parser.parse_args()
    self_test()
    core = sorted(p for folder in ("include", "src") for p in (ROOT / folder).rglob("*")
                  if p.suffix in (".h", ".hpp", ".cpp", ".cc", ".hxx", ".cxx", ".inl"))
    if not core or not any(p.suffix == ".cpp" for p in core):
        raise RuntimeError("missing source tree")
    guards = {}
    review = []
    failed = False
    for path in [*core, *args.headers]:
        text = path.read_text(encoding="utf-8-sig")
        source = mask(text)
        line_number = line_numbers(text, source)
        if not source.strip():
            raise ValueError(f"empty input {path}")
        if path.suffix in (".h", ".hpp", ".hxx"):
            result = GUARD.fullmatch(source)
            if not result or result[1] in guards:
                print(f"{path}: 19.2.1 missing, mismatched or duplicate header guard", file=sys.stderr)
                failed = True
            else:
                guards[result[1]] = path
        for rule, start in issues(source):
            line = line_number(start)
            print(f"{path}:{line}: MISRA C++:2023 {rule} source pattern", file=sys.stderr)
            failed = True
        if args.review_csv:
            name = path.relative_to(ROOT).as_posix() if path in core else "generated/" + path.name
            for word in REVIEW_CALL.finditer(source):
                review.append((name, line_number(word.start()), REVIEW[word[0]], word[0], "pending"))
    if args.review_csv:
        if args.review_csv.resolve() in {p.resolve() for p in [*core, *args.headers]}:
            raise ValueError("review report cannot replace an input")
        with args.review_csv.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.writer(stream)
            writer.writerow(["file", "line", "rule", "token", "review_status"])
            writer.writerows(review)
        print(f"{len(review)} sites require manual review. No deviations approved by this check.")
    if failed:
        return 1
    print(f"PASS selected MISRA C++:2023 patterns ({len(core)} core files, "
          f"{len(args.headers)} generated headers, positive and negative fixtures)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
