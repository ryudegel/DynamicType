#!/usr/bin/env python3
"""
dss_idl_gen.py - OMG IDL / DDS XML to C++17 Static Type Code Generator for DSS SHM Store

Generates C++17 static structs, unions, enums, typedefs, and constants.
Use --xcdr1-optional to select the little-endian XCDR1 profile for FINAL
structs and unions, including headers for optional struct members.
The default keeps the legacy DSS one-byte presence marker.

Features:
  - Parses both OMG IDL (.idl) and RTI/UMAA DDS XML (.xml) files or entire directories
  - Supports modules (nested C++ namespaces), constants, enums, typedef chains,
    struct single inheritance, unions (discriminator + case/default),
    @key (composite keys), @cond (up to 4 indexed slots), @optional (std::optional),
    bounded/unbounded strings, sequences, 1D/N-D primitive & struct arrays, char[N]
  - Topological dependency sorting across namespaces for clean single-header emission
  - Zero third-party Python dependencies (Python 3.8+ standard library only)
  - Generated C++17 headers are self-contained (zero CTypeRegistry / XML / IDL runtime dependency)

Usage:
  python3 dss_idl_gen.py schema.idl -o generated_types.hpp
  python3 dss_idl_gen.py ./schemas_dir -o generated_types.hpp -I ./common_idl
  python3 dss_idl_gen.py a.idl b.xml -o all_types.hpp --guard MY_TYPES_HPP
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import sys
import xml.etree.ElementTree as ET
from collections import defaultdict, deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple


# =============================================================================
# 1. Schema IR (matches CTypeRegistry.hpp data model)
# =============================================================================

PRIMITIVE_MAP: Dict[str, str] = {
    "boolean": "BOOLEAN",
    "bool": "BOOLEAN",
    "byte": "BYTE",
    "octet": "BYTE",
    "uint8": "BYTE",
    "short": "INT16",
    "int16": "INT16",
    "unsignedShort": "UINT16",
    "uint16": "UINT16",
    "long": "INT32",
    "int32": "INT32",
    "unsignedLong": "UINT32",
    "uint32": "UINT32",
    "longLong": "INT64",
    "int64": "INT64",
    "unsignedLongLong": "UINT64",
    "uint64": "UINT64",
    "float": "FLOAT32",
    "float32": "FLOAT32",
    "double": "FLOAT64",
    "float64": "FLOAT64",
    "char": "CHAR8",
    "char8": "CHAR8",
    "wchar": "CHAR8",
    "string": "STRING",
    "wstring": "STRING",
}

KIND_TO_CPP: Dict[str, str] = {
    "BOOLEAN": "bool",
    "BYTE": "uint8_t",
    "CHAR8": "char",
    "INT16": "int16_t",
    "UINT16": "uint16_t",
    "INT32": "int32_t",
    "UINT32": "uint32_t",
    "INT64": "int64_t",
    "UINT64": "uint64_t",
    "FLOAT32": "float",
    "FLOAT64": "double",
    "STRING": "std::string",
}

KIND_BYTE_SIZE: Dict[str, int] = {
    "BOOLEAN": 1,
    "BYTE": 1,
    "CHAR8": 1,
    "INT16": 2,
    "UINT16": 2,
    "INT32": 4,
    "UINT32": 4,
    "FLOAT32": 4,
    "ENUM": 4,
    "INT64": 8,
    "UINT64": 8,
    "FLOAT64": 8,
}

CPP_KEYWORDS: Set[str] = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
    "bool", "break", "case", "catch", "char", "char8_t", "char16_t", "char32_t",
    "class", "compl", "concept", "const", "consteval", "constexpr", "constinit",
    "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype",
    "default", "delete", "do", "double", "dynamic_cast", "else", "enum",
    "explicit", "export", "extern", "false", "float", "for", "friend", "goto",
    "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept",
    "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private",
    "protected", "public", "register", "reinterpret_cast", "requires", "return",
    "short", "signed", "sizeof", "static", "static_assert", "static_cast",
    "struct", "switch", "template", "this", "thread_local", "throw", "true",
    "try", "typedef", "typeid", "typename", "union", "unsigned", "using",
    "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
}


def strip_parens_and_quotes(s: str) -> str:
    s = s.strip()
    while len(s) >= 2 and (
        (s[0] == "(" and s[-1] == ")")
        or (s[0] == '"' and s[-1] == '"')
        or (s[0] == "'" and s[-1] == "'")
    ):
        s = s[1:-1].strip()
    return s


def normalize_fqn(name: str) -> str:
    name = strip_parens_and_quotes(name)
    if name.startswith("::"):
        return name[2:]
    return name


def join_scope(scope: str, name: str) -> str:
    if not name:
        return scope
    return f"{scope}::{name}" if scope else name


def safe_ident(name: str) -> str:
    if name in CPP_KEYWORDS:
        return name + "_"
    return name


@dataclass
class MemberDesc:
    name: str = ""
    kind: str = "UNKNOWN"
    non_basic_type_name: str = ""
    is_key: bool = False
    is_cond: bool = False
    is_optional: bool = False
    member_id: Optional[int] = None
    string_max_length: int = 0
    sequence_max_length: int = 0  # 0 = not a sequence, -1 = unbounded, >0 = bounded
    array_dimensions: List[int] = field(default_factory=list)
    case_discriminators: List[int] = field(default_factory=list)
    raw_case_discriminators: List[str] = field(default_factory=list)
    is_default_case: bool = False
    raw_string_max_length: str = ""
    raw_sequence_max_length: str = ""
    raw_array_dimensions: str = ""
    source_scope: str = ""

    def is_sequence(self) -> bool:
        return self.sequence_max_length != 0

    def is_array(self) -> bool:
        return len(self.array_dimensions) > 0

    def total_array_elements(self) -> int:
        if not self.array_dimensions:
            return 0
        total = 1
        for d in self.array_dimensions:
            total *= d
        return total

    def clone(self) -> "MemberDesc":
        return MemberDesc(
            name=self.name,
            kind=self.kind,
            non_basic_type_name=self.non_basic_type_name,
            is_key=self.is_key,
            is_cond=self.is_cond,
            is_optional=self.is_optional,
            member_id=self.member_id,
            string_max_length=self.string_max_length,
            sequence_max_length=self.sequence_max_length,
            array_dimensions=list(self.array_dimensions),
            case_discriminators=list(self.case_discriminators),
            raw_case_discriminators=list(self.raw_case_discriminators),
            is_default_case=self.is_default_case,
            raw_string_max_length=self.raw_string_max_length,
            raw_sequence_max_length=self.raw_sequence_max_length,
            raw_array_dimensions=self.raw_array_dimensions,
            source_scope=self.source_scope,
        )


@dataclass
class EnumItem:
    name: str
    value: int

    def __post_init__(self) -> None:
        if not -(1 << 31) <= self.value < (1 << 31):
            raise ValueError(f"{self.name}: enumerator outside int32 range")


@dataclass
class ConstDesc:
    fq_name: str
    short_name: str
    scope: str
    kind: str
    non_basic_type_name: str
    raw_value: str


@dataclass
class TypeDesc:
    category: str  # "STRUCT", "UNION", "ENUM", "TYPEDEF"
    fq_name: str
    short_name: str
    scope: str
    base_type: str = ""
    members: List[MemberDesc] = field(default_factory=list)
    own_members: List[MemberDesc] = field(default_factory=list)
    typedef_target: Optional[MemberDesc] = None
    enumerators: List[EnumItem] = field(default_factory=list)
    union_discriminator: Optional[MemberDesc] = None
    order_id: int = 0


# =============================================================================
# 2. IDL / XML Parser & Schema Resolver (mirrors CTypeRegistry.hpp)
# =============================================================================

MAX_MEMBER_ID = 0x0FFFBFFF  # higher 28-bit values are reserved


def parse_member_id(literal: str, current: Optional[int]) -> int:
    if current is not None:
        raise ValueError("duplicate @id on one member")
    literal = literal.strip()
    if not re.fullmatch(r"(?:[0-9]+|0[xX][0-9a-fA-F]+)", literal):
        raise ValueError("member ID requires an unsigned decimal or hexadecimal literal")
    value = int(literal, 16 if literal.lower().startswith("0x") else 10)
    if value > MAX_MEMBER_ID:
        raise ValueError("member ID outside the supported range")
    return value


def assign_member_ids(td: TypeDesc) -> None:
    # The previous declared ID also seeds the next inherited/sequential ID.
    used: Set[int] = set()
    names: Set[str] = set()
    candidate = 0
    for m in td.members:
        if not m.name or m.name in names:
            raise ValueError(f"{td.fq_name}: empty or duplicate member name {m.name}")
        names.add(m.name)
        if m.is_key and m.is_optional:
            raise ValueError(f"{td.fq_name}.{m.name}: @key and @optional conflict")
        if m.member_id is None:
            m.member_id = candidate
        if m.member_id > MAX_MEMBER_ID or m.member_id in used:
            raise ValueError(f"{td.fq_name}.{m.name}: duplicate or reserved member ID {m.member_id}")
        used.add(m.member_id)
        candidate = m.member_id + 1


class SchemaRegistry:
    def __init__(self, include_dirs: Optional[Sequence[Path]] = None) -> None:
        self.include_dirs: List[Path] = [Path(d).resolve() for d in (include_dirs or [])]
        self.file_index: Dict[str, Path] = {}
        self.loaded_files: Set[str] = set()
        self.types: Dict[str, TypeDesc] = {}
        self.short_to_fqn: Dict[str, str] = {}
        self.constants: Dict[str, ConstDesc] = {}
        self.const_values: Dict[str, str] = {}
        self.short_const_values: Dict[str, str] = {}
        self.enum_value_map: Dict[str, int] = {}
        self._order_counter: int = 0
        self._resolved_inheritance: Set[str] = set()
        self._is_bulk: bool = False

    def index_directory(self, directory: Path) -> None:
        if not directory.is_dir():
            return
        for root, _, files in os.walk(directory):
            for fn in files:
                ext = os.path.splitext(fn)[1].lower()
                if ext in (".idl", ".xml"):
                    p = Path(root) / fn
                    self.file_index.setdefault(fn, p.resolve())

    def load_inputs(self, inputs: Sequence[Path]) -> int:
        for inc in self.include_dirs:
            self.index_directory(inc)
        for inp in inputs:
            p = inp.resolve()
            if p.is_dir():
                self.index_directory(p)
            elif p.is_file():
                self.index_directory(p.parent)

        count = 0
        for inp in inputs:
            p = inp.resolve()
            if p.is_dir():
                schema_files: List[Path] = []
                for root, _, files in os.walk(p):
                    for fn in files:
                        ext = os.path.splitext(fn)[1].lower()
                        if ext in (".idl", ".xml"):
                            schema_files.append((Path(root) / fn).resolve())
                schema_files.sort()
                self._is_bulk = True
                for sf in schema_files:
                    if self.load_file(sf):
                        count += 1
                self._is_bulk = False
            elif p.is_file():
                if self.load_file(p):
                    count += 1
            else:
                raise FileNotFoundError(f"Input path does not exist: {inp}")

        self.finalize()
        return count

    def load_file(self, file_path: Path, caller_dir: Optional[Path] = None) -> bool:
        resolved = self._resolve_file_path(file_path, caller_dir)
        if resolved is None:
            return False
        key = str(resolved)
        if key in self.loaded_files:
            return True
        self.loaded_files.add(key)

        content = resolved.read_text(encoding="utf-8", errors="replace")
        ext = resolved.suffix.lower()
        if ext == ".idl":
            self.parse_idl_string(content, resolved.parent)
        elif ext == ".xml":
            self.parse_xml_string(content, resolved.parent)
        else:
            return False
        return True

    def _resolve_file_path(self, p: Path, caller_dir: Optional[Path]) -> Optional[Path]:
        if p.is_file():
            return p.resolve()
        if caller_dir is not None and (caller_dir / p).is_file():
            return (caller_dir / p).resolve()
        for inc in self.include_dirs:
            if (inc / p).is_file():
                return (inc / p).resolve()
        if p.name in self.file_index:
            return self.file_index[p.name]
        flat = str(p).replace("/", "_").replace("\\", "_")
        if flat in self.file_index:
            return self.file_index[flat]
        return None

    # -------------------------------------------------------------------------
    # IDL Preprocessor + Lexer + Recursive-Descent Parser
    # -------------------------------------------------------------------------
    @staticmethod
    def _extract_comment_annotations(body: str) -> str:
        s = body.strip()
        if not s.startswith("@"):
            return ""
        out: List[str] = []
        p = 0
        n = len(s)
        while p < n:
            while p < n and (s[p].isspace() or s[p] == "/"):
                p += 1
            if p >= n or s[p] != "@":
                break
            start = p
            p += 1
            while p < n and (s[p].isalnum() or s[p] in "_:"):
                p += 1
            if p == start + 1:
                break
            while p < n and s[p].isspace():
                p += 1
            if p < n and s[p] == "(":
                depth = 1
                p += 1
                while p < n and depth > 0:
                    if s[p] == "(":
                        depth += 1
                    elif s[p] == ")":
                        depth -= 1
                    p += 1
            out.append(s[start:p])
        return " ".join(out)

    @staticmethod
    def _attach_comment_annotation(buf: List[str], extracted: str) -> None:
        idx = len(buf) - 1
        while idx >= 0 and buf[idx] in (" ", "\t", "\r"):
            idx -= 1
        if idx >= 0 and buf[idx] == ";":
            buf.insert(idx, f" {extracted} ")
        else:
            buf.append(f" {extracted} ")

    def parse_idl_string(self, src: str, caller_dir: Optional[Path] = None) -> None:
        clean_chars: List[str] = []
        i = 0
        n = len(src)
        while i < n:
            ch = src[i]
            if ch == '"':
                start = i
                i += 1
                while i < n and src[i] != '"':
                    if src[i] == "\\" and i + 1 < n:
                        i += 2
                    else:
                        i += 1
                if i < n:
                    i += 1
                clean_chars.append(src[start:i])
                continue
            if i + 1 < n and ch == "/" and src[i + 1] == "/":
                line_end = src.find("\n", i + 2)
                body = src[i + 2:] if line_end < 0 else src[i + 2:line_end]
                extracted = self._extract_comment_annotations(body)
                if extracted:
                    self._attach_comment_annotation(clean_chars, extracted)
                if line_end >= 0:
                    clean_chars.append("\n")
                    i = line_end + 1
                else:
                    i = n
                continue
            if i + 1 < n and ch == "/" and src[i + 1] == "*":
                end_c = src.find("*/", i + 2)
                body = src[i + 2:] if end_c < 0 else src[i + 2:end_c]
                if "\n" not in body:
                    extracted = self._extract_comment_annotations(body)
                    if extracted:
                        self._attach_comment_annotation(clean_chars, extracted)
                i = n if end_c < 0 else end_c + 2
                continue
            if ch == "#":
                line_end = src.find("\n", i + 1)
                line = (src[i + 1:] if line_end < 0 else src[i + 1:line_end]).strip()
                if not self._is_bulk and line.startswith("include"):
                    m = re.search(r'["<]([^">]+)[">]', line)
                    if m:
                        self.load_file(Path(m.group(1)), caller_dir)
                i = n if line_end < 0 else line_end + 1
                continue
            clean_chars.append(ch)
            i += 1

        tokens = self._tokenize_idl("".join(clean_chars))
        self._parse_idl_scope(tokens, [0], "")

    @staticmethod
    def _tokenize_idl(s: str) -> List[str]:
        tokens: List[str] = []
        i = 0
        n = len(s)
        punct = set("{};,:<>()[]=@")
        while i < n:
            if s[i].isspace():
                i += 1
                continue
            if s[i] == '"':
                start = i
                i += 1
                while i < n and s[i] != '"':
                    if s[i] == "\\" and i + 1 < n:
                        i += 2
                    else:
                        i += 1
                if i < n:
                    i += 1
                tokens.append(s[start:i])
                continue
            if s[i] == "'":
                start = i
                i += 1
                while i < n and s[i] != "'":
                    if s[i] == "\\" and i + 1 < n:
                        i += 2
                    else:
                        i += 1
                if i < n:
                    i += 1
                tokens.append(s[start:i])
                continue
            if i + 1 < n and s[i] == ":" and s[i + 1] == ":":
                tokens.append("::")
                i += 2
                continue
            if s[i] in punct:
                tokens.append(s[i])
                i += 1
                continue
            start = i
            while i < n and (not s[i].isspace()) and (s[i] not in punct) and s[i] not in ('"', "'"):
                i += 1
            tokens.append(s[start:i])

        def is_ident(t: str) -> bool:
            return bool(t) and (t[0].isalnum() or t[0] == "_")

        # A leading :: may introduce the type after a complete annotation
        # (@key ::M::T) or keyword. Keep qualified names like @DSS::cond.
        annotations = {"key", "idl::key", "builtin::key", "optional", "idl::optional",
                       "builtin::optional", "cond", "dss::cond"}
        merged: List[str] = []
        k = 0
        while k < len(tokens):
            if tokens[k] == "::":
                complete = (merged and merged[-1] in ("typedef", "const", "case", "optional")) or (
                    len(merged) >= 2 and merged[-2] == "@" and merged[-1].lower() in annotations)
                if (merged and not complete and k + 1 < len(tokens) and is_ident(merged[-1])
                        and is_ident(tokens[k + 1])):
                    merged[-1] = merged[-1] + "::" + tokens[k + 1]
                    k += 2
                    continue
                elif k + 1 < len(tokens) and is_ident(tokens[k + 1]):
                    merged.append(tokens[k + 1])
                    k += 2
                    continue
            merged.append(tokens[k])
            k += 1
        return merged

    def _skip_annotation(self, tok: List[str], p: List[int]) -> str:
        p[0] += 1
        aname = ""
        if p[0] < len(tok):
            aname = normalize_fqn(tok[p[0]]).lower()
            p[0] += 1
        if p[0] < len(tok) and tok[p[0]] == "(":
            depth = 1
            p[0] += 1
            while p[0] < len(tok) and depth > 0:
                if tok[p[0]] == "(":
                    depth += 1
                elif tok[p[0]] == ")":
                    depth -= 1
                p[0] += 1
        return aname

    def _member_annotation(self, tok: List[str], p: List[int],
                           member_id: Optional[int]) -> Tuple[str, Optional[int]]:
        start = p[0]
        name = self._skip_annotation(tok, p)
        if name in ("hashid", "idl::hashid", "builtin::hashid"):
            raise ValueError("@hashid is not supported by sequential member IDs")
        args = tok[start + 2:p[0]]
        if args[1:3] == ["value", "="]:
            args = args[:1] + args[3:]
        if name in ("autoid", "idl::autoid", "builtin::autoid"):
            if [part.lower() for part in args] != ["(", "sequential", ")"]:
                raise ValueError("only @autoid(SEQUENTIAL) is supported, not HASH")
        if name in ("id", "idl::id", "builtin::id"):
            if len(args) != 3 or args[0] != "(" or args[2] != ")":
                raise ValueError("expected @id(n) on a member")
            member_id = parse_member_id(args[1], member_id)
        if len(args) == 3 and args[1].lower() in ("false", "0"):
            name = ""
        return name, member_id

    def _register_type(self, td: TypeDesc) -> None:
        if td.fq_name in self.types and self.types[td.fq_name].members:
            return
        self._order_counter += 1
        td.order_id = self._order_counter
        self.types[td.fq_name] = td
        self.short_to_fqn[td.short_name] = td.fq_name

    def _register_const(self, scope: str, short_name: str, kind: str, non_basic: str, raw_val: str) -> None:
        fq = join_scope(scope, short_name)
        val = strip_parens_and_quotes(raw_val) if kind != "STRING" else raw_val.strip()
        if fq not in self.constants:
            self.constants[fq] = ConstDesc(
                fq_name=fq,
                short_name=short_name,
                scope=scope,
                kind=kind,
                non_basic_type_name=non_basic,
                raw_value=val,
            )
        self.const_values[fq] = strip_parens_and_quotes(raw_val)
        self.short_const_values[short_name] = strip_parens_and_quotes(raw_val)

    def _parse_idl_scope(self, tok: List[str], p: List[int], scope: str) -> None:
        n = len(tok)
        while p[0] < n:
            t = tok[p[0]]
            if t == "}":
                p[0] += 1
                return
            if t == ";":
                p[0] += 1
                continue
            if t == "@":
                p[0] += 1
                if p[0] < n and tok[p[0]].lower().split("::")[-1] in ("autoid", "hashid", "id"):
                    p[0] -= 1
                    _, member_id = self._member_annotation(tok, p, None)
                    if member_id is not None:
                        raise ValueError("@id requires a struct member")
                    continue
                if p[0] < n and tok[p[0]] == "annotation":
                    while p[0] < n and tok[p[0]] != "}":
                        p[0] += 1
                    if p[0] < n:
                        p[0] += 1
                    continue
                if p[0] < n:
                    p[0] += 1
                if p[0] < n and tok[p[0]] == "(":
                    depth = 1
                    p[0] += 1
                    while p[0] < n and depth > 0:
                        if tok[p[0]] == "(":
                            depth += 1
                        elif tok[p[0]] == ")":
                            depth -= 1
                        p[0] += 1
                continue

            if t == "module":
                p[0] += 1
                if p[0] >= n:
                    break
                mod_name = tok[p[0]]
                p[0] += 1
                if p[0] < n and tok[p[0]] == "{":
                    p[0] += 1
                    self._parse_idl_scope(tok, p, join_scope(scope, mod_name))

            elif t == "const":
                p[0] += 1
                ctype = self._parse_idl_type_only(tok, p, scope)
                cname = ""
                while p[0] < n and tok[p[0]] not in ("=", ";"):
                    cname = tok[p[0]]
                    p[0] += 1
                cval_parts: List[str] = []
                if p[0] < n and tok[p[0]] == "=":
                    p[0] += 1
                    while p[0] < n and tok[p[0]] != ";":
                        cval_parts.append(tok[p[0]])
                        p[0] += 1
                if cname:
                    self._register_const(scope, cname, ctype.kind, ctype.non_basic_type_name, " ".join(cval_parts))

            elif t == "enum":
                p[0] += 1
                if p[0] >= n:
                    break
                ename = tok[p[0]]
                p[0] += 1
                if p[0] < n and tok[p[0]] == ";":
                    p[0] += 1
                    continue
                td = TypeDesc(category="ENUM", fq_name=join_scope(scope, ename), short_name=ename, scope=scope)
                if p[0] < n and tok[p[0]] == "{":
                    p[0] += 1
                    auto_v = 0
                    while p[0] < n and tok[p[0]] != "}":
                        if tok[p[0]] == ",":
                            p[0] += 1
                            continue
                        if tok[p[0]] == "@":
                            self._skip_annotation(tok, p)
                            continue
                        item_name = tok[p[0]]
                        p[0] += 1
                        val = auto_v
                        if p[0] < n and tok[p[0]] == "=":
                            p[0] += 1
                            expr_parts: List[str] = []
                            while p[0] < n and tok[p[0]] not in (",", "}"):
                                expr_parts.append(tok[p[0]])
                                p[0] += 1
                            expression = "".join(
                                token if i == 0 or expr_parts[i - 1] in ("+", "-") else " " + token
                                for i, token in enumerate(expr_parts))
                            val = self.parse_length(expression, scope, enumerator=True)
                        auto_v = val + 1
                        td.enumerators.append(EnumItem(name=item_name, value=val))
                        self.enum_value_map[item_name] = val
                        self.enum_value_map[join_scope(scope, item_name)] = val
                        self.enum_value_map[f"{td.fq_name}::{item_name}"] = val
                    if p[0] < n and tok[p[0]] == "}":
                        p[0] += 1
                self._register_type(td)

            elif t == "typedef":
                p[0] += 1
                target = self._parse_idl_type_and_name(tok, p, scope)
                if target.name:
                    td = TypeDesc(
                        category="TYPEDEF",
                        fq_name=join_scope(scope, target.name),
                        short_name=target.name,
                        scope=scope,
                        typedef_target=target,
                    )
                    self._register_type(td)

            elif t == "union":
                p[0] += 1
                if p[0] >= n:
                    break
                uname = tok[p[0]]
                p[0] += 1
                if p[0] < n and tok[p[0]] == ";":
                    p[0] += 1
                    continue
                disc = MemberDesc(name="_d", kind="INT32", source_scope=scope)
                if p[0] < n and tok[p[0]] == "switch":
                    p[0] += 1
                    if p[0] < n and tok[p[0]] == "(":
                        p[0] += 1
                        disc = self._parse_idl_type_only(tok, p, scope)
                        disc.name = "_d"
                        if p[0] < n and tok[p[0]] == ")":
                            p[0] += 1
                td = TypeDesc(
                    category="UNION",
                    fq_name=join_scope(scope, uname),
                    short_name=uname,
                    scope=scope,
                    union_discriminator=disc,
                )
                if p[0] < n and tok[p[0]] == "{":
                    p[0] += 1
                    cur_cases: List[str] = []
                    is_def = False
                    while p[0] < n and tok[p[0]] != "}":
                        if tok[p[0]] == ";":
                            p[0] += 1
                            continue
                        if tok[p[0]] == "case":
                            p[0] += 1
                            cparts: List[str] = []
                            while p[0] < n and tok[p[0]] != ":":
                                cparts.append(tok[p[0]])
                                p[0] += 1
                            if p[0] < n and tok[p[0]] == ":":
                                p[0] += 1
                            cur_cases.append(strip_parens_and_quotes("".join(cparts)))
                        elif tok[p[0]] == "default":
                            p[0] += 1
                            if p[0] < n and tok[p[0]] == ":":
                                p[0] += 1
                            is_def = True
                        elif tok[p[0]] == "@":
                            self._skip_annotation(tok, p)
                        else:
                            mem = self._parse_idl_type_and_name(tok, p, scope)
                            mem.raw_case_discriminators = list(cur_cases)
                            mem.is_default_case = is_def
                            cur_cases.clear()
                            is_def = False
                            while p[0] < n and tok[p[0]] == "@":
                                self._skip_annotation(tok, p)
                            if p[0] < n and tok[p[0]] == ";":
                                p[0] += 1
                            if mem.name:
                                td.members.append(mem)
                    if p[0] < n and tok[p[0]] == "}":
                        p[0] += 1
                    self._register_type(td)

            elif t in ("struct", "valuetype"):
                p[0] += 1
                if p[0] >= n:
                    break
                sname = tok[p[0]]
                p[0] += 1
                if p[0] < n and tok[p[0]] == ";":
                    p[0] += 1
                    continue
                base_t = ""
                if p[0] < n and tok[p[0]] == ":":
                    p[0] += 1
                    if p[0] < n:
                        base_t = normalize_fqn(tok[p[0]])
                        p[0] += 1
                if p[0] < n and tok[p[0]] == "{":
                    p[0] += 1
                    td = TypeDesc(
                        category="STRUCT",
                        fq_name=join_scope(scope, sname),
                        short_name=sname,
                        scope=scope,
                        base_type=base_t,
                    )
                    next_id: Optional[int] = None
                    next_key = False
                    next_cond = False
                    next_opt = False
                    while p[0] < n and tok[p[0]] != "}":
                        if tok[p[0]] == ";":
                            p[0] += 1
                            continue
                        if tok[p[0]] == "optional":
                            next_opt = True
                            p[0] += 1
                            continue
                        if tok[p[0]] == "@":
                            aname, next_id = self._member_annotation(tok, p, next_id)
                            if aname in ("key", "idl::key", "builtin::key"):
                                next_key = True
                            elif aname in ("cond", "dss::cond"):
                                next_cond = True
                            elif aname in ("optional", "idl::optional", "builtin::optional"):
                                next_opt = True
                            continue

                        mem_list = self._parse_idl_member_decl_list(tok, p, scope)
                        trail_key = False
                        trail_cond = False
                        trail_opt = False
                        while p[0] < n and tok[p[0]] == "@":
                            aname, next_id = self._member_annotation(tok, p, next_id)
                            if aname in ("key", "idl::key", "builtin::key"):
                                trail_key = True
                            elif aname in ("cond", "dss::cond"):
                                trail_cond = True
                            elif aname in ("optional", "idl::optional", "builtin::optional"):
                                trail_opt = True
                        if p[0] < n and tok[p[0]] == ";":
                            p[0] += 1
                        if next_id is not None and len(mem_list) != 1:
                            raise ValueError("@id cannot apply to multiple declarators")
                        for mem in mem_list:
                            mem.member_id = next_id
                            mem.is_key = mem.is_key or next_key or trail_key
                            mem.is_cond = mem.is_cond or next_cond or trail_cond
                            mem.is_optional = mem.is_optional or next_opt or trail_opt
                            if mem.name:
                                td.members.append(mem)
                        next_key = next_cond = next_opt = False
                        next_id = None

                    if p[0] < n and tok[p[0]] == "}":
                        p[0] += 1
                    self._register_type(td)
            else:
                p[0] += 1

    def _parse_idl_member_decl_list(self, tok: List[str], p: List[int], scope: str) -> List[MemberDesc]:
        first = self._parse_idl_type_and_name(tok, p, scope)
        result = [first]
        while p[0] < len(tok) and tok[p[0]] == ",":
            p[0] += 1
            extra = MemberDesc(
                kind=first.kind,
                non_basic_type_name=first.non_basic_type_name,
                string_max_length=first.string_max_length,
                raw_string_max_length=first.raw_string_max_length,
                sequence_max_length=first.sequence_max_length,
                raw_sequence_max_length=first.raw_sequence_max_length,
                source_scope=scope,
            )
            if p[0] < len(tok) and tok[p[0]] not in (";", "}", "[", "@", ","):
                extra.name = tok[p[0]]
                p[0] += 1
            self._parse_idl_array_dims(tok, p, scope, extra)
            result.append(extra)
        return result

    def _parse_idl_array_dims(self, tok: List[str], p: List[int], scope: str, m: MemberDesc) -> None:
        raw_dims: List[str] = []
        while p[0] < len(tok) and tok[p[0]] == "[":
            p[0] += 1
            dparts: List[str] = []
            while p[0] < len(tok) and tok[p[0]] != "]":
                dparts.append(tok[p[0]])
                p[0] += 1
            if p[0] < len(tok) and tok[p[0]] == "]":
                p[0] += 1
            expr = "".join(dparts)
            raw_dims.append(expr)
            d = self.parse_length(expr, scope)
            if d > 0:
                m.array_dimensions.append(d)
        if raw_dims:
            m.raw_array_dimensions = ",".join(raw_dims)

    def _parse_idl_type_and_name(self, tok: List[str], p: List[int], scope: str) -> MemberDesc:
        m = MemberDesc(source_scope=scope)
        if p[0] >= len(tok):
            return m
        if tok[p[0]] == "sequence":
            p[0] += 1
            if p[0] < len(tok) and tok[p[0]] == "<":
                p[0] += 1
                elem = self._parse_idl_type_only(tok, p, scope)
                m.kind = elem.kind
                m.non_basic_type_name = elem.non_basic_type_name
                m.string_max_length = elem.string_max_length
                m.raw_string_max_length = elem.raw_string_max_length
                m.sequence_max_length = -1
                if p[0] < len(tok) and tok[p[0]] == ",":
                    p[0] += 1
                    bparts: List[str] = []
                    while p[0] < len(tok) and tok[p[0]] != ">":
                        bparts.append(tok[p[0]])
                        p[0] += 1
                    bexpr = "".join(bparts)
                    m.raw_sequence_max_length = bexpr
                    m.sequence_max_length = self.parse_length(bexpr, scope)
                if p[0] < len(tok) and tok[p[0]] == ">":
                    p[0] += 1
        else:
            base = self._parse_idl_type_only(tok, p, scope)
            m.kind = base.kind
            m.non_basic_type_name = base.non_basic_type_name
            m.string_max_length = base.string_max_length
            m.raw_string_max_length = base.raw_string_max_length

        if p[0] < len(tok) and tok[p[0]] not in (";", "}", "[", "@", ","):
            m.name = tok[p[0]]
            p[0] += 1
        self._parse_idl_array_dims(tok, p, scope, m)
        return m

    def _parse_idl_type_only(self, tok: List[str], p: List[int], scope: str) -> MemberDesc:
        m = MemberDesc(source_scope=scope)
        if p[0] >= len(tok):
            return m
        t = tok[p[0]]
        p[0] += 1
        if t == "unsigned":
            if p[0] < len(tok):
                if tok[p[0]] == "short":
                    p[0] += 1
                    t = "uint16"
                elif tok[p[0]] == "long":
                    p[0] += 1
                    if p[0] < len(tok) and tok[p[0]] == "long":
                        p[0] += 1
                        t = "uint64"
                    else:
                        t = "uint32"
        elif t == "long":
            if p[0] < len(tok) and tok[p[0]] == "long":
                p[0] += 1
                t = "int64"
            elif p[0] < len(tok) and tok[p[0]] == "double":
                p[0] += 1
                t = "float64"
        elif t in ("string", "wstring"):
            if p[0] < len(tok) and tok[p[0]] == "<":
                p[0] += 1
                bparts: List[str] = []
                while p[0] < len(tok) and tok[p[0]] != ">":
                    bparts.append(tok[p[0]])
                    p[0] += 1
                if p[0] < len(tok) and tok[p[0]] == ">":
                    p[0] += 1
                bexpr = "".join(bparts)
                m.raw_string_max_length = bexpr
                m.string_max_length = self.parse_length(bexpr, scope)

        m.kind = PRIMITIVE_MAP.get(t, "UNKNOWN")
        if m.kind == "UNKNOWN":
            m.non_basic_type_name = normalize_fqn(t)
        return m

    # -------------------------------------------------------------------------
    # RTI / UMAA XML Parser
    # -------------------------------------------------------------------------
    @staticmethod
    def _strip_ns(tag: str) -> str:
        if "}" in tag:
            tag = tag.split("}", 1)[1]
        if ":" in tag:
            tag = tag.split(":", 1)[1]
        return tag

    def parse_xml_string(self, src: str, caller_dir: Optional[Path] = None) -> None:
        root = ET.fromstring(src)
        for node in root.iter():
            attributes = list(node.attrib.items())
            if self._strip_ns(node.tag) in ("annotate", "annotation"):
                attributes.append((node.attrib.get("name", ""), node.attrib.get("value", "")))
            for key, value in attributes:
                if key.lower() in ("autoid", "idl::autoid") and value.strip().lower() != "sequential":
                    raise ValueError("XML autoid requires SEQUENTIAL, not HASH")
                if key.lower() in ("hashid", "idl::hashid", "builtin::hashid"):
                    raise ValueError("XML hashid is not supported")
        rtag = self._strip_ns(root.tag)
        if rtag in ("types", "dds"):
            self._parse_xml_scope(root, "", caller_dir)
        else:
            for ch in root:
                if self._strip_ns(ch.tag) in ("types", "dds"):
                    self._parse_xml_scope(ch, "", caller_dir)

    def _parse_xml_scope(self, elem: ET.Element, scope: str, caller_dir: Optional[Path]) -> None:
        for ch in elem:
            tag = self._strip_ns(ch.tag)
            if tag == "types":
                self._parse_xml_scope(ch, scope, caller_dir)
            elif tag == "include":
                if not self._is_bulk:
                    f = ch.attrib.get("file", "")
                    if f:
                        self.load_file(Path(f), caller_dir)
            elif tag == "module":
                self._parse_xml_scope(ch, join_scope(scope, ch.attrib.get("name", "")), caller_dir)
            elif tag == "const":
                cname = ch.attrib.get("name", "")
                cval = ch.attrib.get("value", "")
                ckind = PRIMITIVE_MAP.get(ch.attrib.get("type", ""), "INT32")
                cnb = normalize_fqn(ch.attrib.get("nonBasicTypeName", ""))
                if cname:
                    self._register_const(scope, cname, ckind, cnb, cval)
            elif tag in ("struct", "valuetype"):
                sname = ch.attrib.get("name", "")
                if not sname:
                    continue
                td = TypeDesc(
                    category="STRUCT",
                    fq_name=join_scope(scope, sname),
                    short_name=sname,
                    scope=scope,
                    base_type=normalize_fqn(ch.attrib.get("baseType", "")),
                )
                for mch in ch:
                    if self._strip_ns(mch.tag) == "member":
                        td.members.append(self._parse_xml_member(mch, scope))
                self._register_type(td)
            elif tag == "union":
                uname = ch.attrib.get("name", "")
                if not uname:
                    continue
                disc = MemberDesc(name="_d", kind="INT32", source_scope=scope)
                td = TypeDesc(
                    category="UNION",
                    fq_name=join_scope(scope, uname),
                    short_name=uname,
                    scope=scope,
                    union_discriminator=disc,
                )
                for uch in ch:
                    utag = self._strip_ns(uch.tag)
                    if utag == "discriminator":
                        td.union_discriminator = self._parse_xml_member(uch, scope)
                        td.union_discriminator.name = "_d"
                    elif utag == "case":
                        raw_discs: List[str] = []
                        is_def = False
                        for cch in uch:
                            ctag = self._strip_ns(cch.tag)
                            if ctag == "caseDiscriminator":
                                v = strip_parens_and_quotes(cch.attrib.get("value", ""))
                                if v.lower() == "default":
                                    is_def = True
                                else:
                                    raw_discs.append(v)
                            elif ctag == "member":
                                mem = self._parse_xml_member(cch, scope)
                                mem.raw_case_discriminators = list(raw_discs)
                                mem.is_default_case = is_def
                                td.members.append(mem)
                self._register_type(td)
            elif tag == "typedef":
                tname = ch.attrib.get("name", "")
                if not tname:
                    continue
                target = self._parse_xml_member(ch, scope)
                td = TypeDesc(
                    category="TYPEDEF",
                    fq_name=join_scope(scope, tname),
                    short_name=tname,
                    scope=scope,
                    typedef_target=target,
                )
                self._register_type(td)
            elif tag == "enum":
                ename = ch.attrib.get("name", "")
                if not ename:
                    continue
                td = TypeDesc(category="ENUM", fq_name=join_scope(scope, ename), short_name=ename, scope=scope)
                auto_v = 0
                for ech in ch:
                    if self._strip_ns(ech.tag) == "enumerator":
                        iname = ech.attrib.get("name", "")
                        vstr = ech.attrib.get("value", "")
                        val = self.parse_length(vstr, scope, enumerator=True) if "value" in ech.attrib else auto_v
                        auto_v = val + 1
                        td.enumerators.append(EnumItem(name=iname, value=val))
                        self.enum_value_map[iname] = val
                        self.enum_value_map[join_scope(scope, iname)] = val
                        self.enum_value_map[f"{td.fq_name}::{iname}"] = val
                self._register_type(td)

    def _parse_xml_member(self, node: ET.Element, scope: str) -> MemberDesc:
        m = MemberDesc(
            name=node.attrib.get("name", ""),
            kind=PRIMITIVE_MAP.get(node.attrib.get("type", ""), "UNKNOWN"),
            non_basic_type_name=normalize_fqn(node.attrib.get("nonBasicTypeName", "")),
            is_key=node.attrib.get("key", "").lower() in ("true", "1"),
            is_optional=node.attrib.get("optional", "").lower() in ("true", "1"),
            source_scope=scope,
        )
        if "id" in node.attrib:
            m.member_id = parse_member_id(node.attrib["id"], None)
        smax = node.attrib.get("stringMaxLength", "")
        if smax:
            m.raw_string_max_length = smax
            m.string_max_length = self.parse_length(smax, scope)
        seqmax = node.attrib.get("sequenceMaxLength", "")
        if seqmax:
            m.raw_sequence_max_length = seqmax
            m.sequence_max_length = self.parse_length(seqmax, scope)
        adim = node.attrib.get("arrayDimensions", "")
        if adim:
            m.raw_array_dimensions = adim
            m.array_dimensions = self.parse_array_dims(adim, scope)
        for ch in node:
            if self._strip_ns(ch.tag) in ("annotate", "annotation"):
                an = normalize_fqn(ch.attrib.get("name", "")).lower()
                if an in ("id", "idl::id", "builtin::id"):
                    m.member_id = parse_member_id(ch.attrib.get("value", ""), m.member_id)
                elif an in ("cond", "dss::cond"):
                    m.is_cond = True
                elif an in ("key", "idl::key", "builtin::key"):
                    m.is_key = True
                elif an in ("optional", "idl::optional"):
                    m.is_optional = True
        return m

    # -------------------------------------------------------------------------
    # Resolution (Constants, Bounds, Type FQNs, Typedefs, Inheritance)
    # -------------------------------------------------------------------------
    def parse_length(self, raw_val: str, scope: str, depth: int = 0, *,
                     enumerator: bool = False) -> int:
        if depth > 8:
            if enumerator:
                raise ValueError("cyclic or unresolved enumerator")
            return -1
        val = strip_parens_and_quotes(raw_val)
        if not val or val == "UNBOUNDED":
            if enumerator:
                raise ValueError("invalid enumerator")
            return -1
        if not (val[0].isdigit() or val[0] == "-"):
            norm = normalize_fqn(val)
            if norm in self.const_values:
                return self.parse_length(self.const_values[norm], scope, depth + 1, enumerator=enumerator)
            cur = scope
            while cur:
                cand = f"{cur}::{norm}"
                if cand in self.const_values:
                    return self.parse_length(self.const_values[cand], cur, depth + 1, enumerator=enumerator)
                idx = cur.rfind("::")
                cur = cur[:idx] if idx >= 0 else ""
            short_c = norm.split("::")[-1]
            if short_c in self.short_const_values:
                return self.parse_length(self.short_const_values[short_c], scope, depth + 1, enumerator=enumerator)
        if enumerator:
            # Match the runtime IDL and XML readers. Preserve -1 as a valid
            # enumerator and reject partial conversions before code generation.
            if not re.fullmatch(r"[+-]?(?:0[xX][0-9A-Fa-f]+|0[0-7]*|[1-9][0-9]*)", val):
                raise ValueError(f"invalid enumerator {val}")
            digits = val.lstrip("+-")
            base = 16 if digits.lower().startswith("0x") else (8 if digits.startswith("0") else 10)
            return int(val, base)
        try:
            return int(val, 0)
        except ValueError:
            return -1

    def parse_array_dims(self, dims_str: str, scope: str) -> List[int]:
        out: List[int] = []
        for tok in dims_str.split(","):
            d = self.parse_length(tok, scope)
            if d > 0:
                out.append(d)
        return out

    def resolve_enum_or_int(self, raw_expr: str, scope: str) -> int:
        clean = strip_parens_and_quotes(raw_expr)
        if not clean:
            return 0
        if clean.lower() == "true":
            return 1
        if clean.lower() == "false":
            return 0
        if clean[0].isdigit() or clean[0] == "-":
            try:
                return int(clean, 0)
            except ValueError:
                return 0
        norm = normalize_fqn(clean)
        # Resolve case labels in their lexical module before considering
        # short-name aliases recorded while parsing unrelated modules.
        cur = scope
        while cur:
            cand = f"{cur}::{norm}"
            if cand in self.enum_value_map:
                return self.enum_value_map[cand]
            idx = cur.rfind("::")
            cur = cur[:idx] if idx >= 0 else ""
        if norm in self.enum_value_map:
            return self.enum_value_map[norm]
        short_e = norm.split("::")[-1]
        if short_e in self.enum_value_map:
            return self.enum_value_map[short_e]
        return self.parse_length(clean, scope)

    def resolve_type_fqn(self, raw_name: str, scope: str) -> str:
        norm = normalize_fqn(raw_name)
        if not norm:
            return norm
        if norm in self.types:
            return norm
        cur = scope
        while cur:
            cand = f"{cur}::{norm}"
            if cand in self.types:
                return cand
            idx = cur.rfind("::")
            cur = cur[:idx] if idx >= 0 else ""
        short_t = norm.split("::")[-1]
        if short_t in self.short_to_fqn:
            return self.short_to_fqn[short_t]
        return norm

    def get_type(self, fq_name: str) -> Optional[TypeDesc]:
        if not fq_name:
            return None
        norm = normalize_fqn(fq_name)
        if norm in self.types:
            return self.types[norm]
        short_t = norm.split("::")[-1]
        if short_t in self.short_to_fqn:
            return self.types.get(self.short_to_fqn[short_t])
        return None

    def resolve_typedef(self, member: MemberDesc) -> MemberDesc:
        res = member.clone()
        depth = 0
        while (res.kind == "UNKNOWN" or res.non_basic_type_name) and depth < 32:
            depth += 1
            td = self.get_type(res.non_basic_type_name)
            if td is None:
                break
            if td.category in ("STRUCT", "UNION", "ENUM"):
                res.kind = td.category
                res.non_basic_type_name = td.fq_name
                break
            if td.category == "TYPEDEF" and td.typedef_target is not None:
                tgt = td.typedef_target
                res.kind = tgt.kind
                res.non_basic_type_name = tgt.non_basic_type_name
                if res.string_max_length == 0:
                    res.string_max_length = tgt.string_max_length
                if res.sequence_max_length == 0:
                    res.sequence_max_length = tgt.sequence_max_length
                if tgt.array_dimensions:
                    res.array_dimensions.extend(tgt.array_dimensions)
                if res.kind != "UNKNOWN" and not res.non_basic_type_name:
                    break
        if res.kind == "UNKNOWN" and "NumericGUID" in res.non_basic_type_name:
            res.kind = "BYTE"
            if not res.array_dimensions:
                res.array_dimensions = [16]
            res.non_basic_type_name = ""
        return res

    def _re_eval_member(self, m: MemberDesc, scope: str) -> None:
        if m.raw_string_max_length and m.string_max_length <= 0:
            m.string_max_length = self.parse_length(m.raw_string_max_length, scope)
        if m.raw_sequence_max_length and m.sequence_max_length <= 0 and m.raw_sequence_max_length != "-1":
            m.sequence_max_length = self.parse_length(m.raw_sequence_max_length, scope)
        if m.raw_array_dimensions and not m.array_dimensions:
            m.array_dimensions = self.parse_array_dims(m.raw_array_dimensions, scope)
        if m.raw_case_discriminators and not m.case_discriminators:
            m.case_discriminators = [self.resolve_enum_or_int(rc, scope) for rc in m.raw_case_discriminators]
        if m.non_basic_type_name:
            m.non_basic_type_name = self.resolve_type_fqn(m.non_basic_type_name, scope)

    def _resolve_inheritance_for(self, fq_name: str, depth: int = 0) -> None:
        if fq_name in self._resolved_inheritance:
            return
        if depth > 32:
            raise ValueError("inheritance cycle or nesting beyond depth 32")
        td = self.types.get(fq_name)
        if td is None:
            return
        scope = td.scope
        for m in td.members:
            self._re_eval_member(m, scope)
        if td.category == "UNION" and td.union_discriminator is not None:
            self._re_eval_member(td.union_discriminator, scope)
        if td.category == "TYPEDEF" and td.typedef_target is not None:
            self._re_eval_member(td.typedef_target, scope)

        td.own_members = [m.clone() for m in td.members]

        if td.category == "STRUCT" and td.base_type:
            td.base_type = self.resolve_type_fqn(td.base_type, scope)
            self._resolve_inheritance_for(td.base_type, depth + 1)
            parent = self.get_type(td.base_type)
            if parent is None or parent.category != "STRUCT":
                raise ValueError(f"{td.fq_name}: missing struct base {td.base_type}")
            td.members = [pm.clone() for pm in parent.members] + [m.clone() for m in td.own_members]

        if td.category == "STRUCT":
            assign_member_ids(td)
        self._resolved_inheritance.add(fq_name)

    def finalize(self) -> None:
        self._resolved_inheritance.clear()
        for fq in list(self.types.keys()):
            self._resolve_inheritance_for(fq)


# =============================================================================
# 3. Standalone C++17 generator with explicit optional framing selection
# =============================================================================

RUNTIME_HEADER = r"""#ifndef DSS_STATIC_CDR_RUNTIME_DEFINED
#define DSS_STATIC_CDR_RUNTIME_DEFINED

namespace DSS {
namespace StaticCdr {

static constexpr size_t ENCAPSULATION_HEADER_SIZE = 4;
static constexpr size_t MAX_COND_FIELDS = 4;

inline void write_header(std::vector<uint8_t>& buf) {
    buf.push_back(0x00);
    buf.push_back(0x01); // OMG XCDR1 CDR_LE
    buf.push_back(0x00);
    buf.push_back(0x00);
}

inline bool verify_and_skip_header(const uint8_t* data, size_t size, size_t& offset) noexcept {
    if ((data == nullptr) || (size < ENCAPSULATION_HEADER_SIZE)) { return false; }
    if (data[0] != 0x00 || data[1] != 0x01) { return false; }
    offset = ENCAPSULATION_HEADER_SIZE;
    return true;
}

// Preserve the noexcept size API. An unrepresentable size remains at the
// maximum, so reserve() rejects it and a read cannot resume at byte zero.
inline void add_size(size_t& offset, size_t count) noexcept {
    constexpr size_t limit{(std::numeric_limits<size_t>::max)()};
    offset = (count > (limit - offset)) ? limit : offset + count;
}

inline void align_size(size_t& offset, size_t alignment, size_t base_offset) noexcept {
    if (offset < base_offset) {
        offset = (std::numeric_limits<size_t>::max)();
        return;
    }
    if (alignment > 1U) {
        const size_t rem{(offset - base_offset) % alignment};
        if (rem != 0U) { add_size(offset, alignment - rem); }
    }
}

inline void align_write(std::vector<uint8_t>& buf, size_t alignment, size_t base_offset) {
    if (buf.size() < base_offset) { throw std::length_error{"invalid CDR origin"}; }
    if (alignment > 1U) {
        const size_t rem{(buf.size() - base_offset) % alignment};
        if (rem != 0U) { buf.insert(buf.end(), alignment - rem, 0x00); }
    }
}

inline void align_read(size_t& offset, size_t alignment, size_t base_offset) noexcept {
    align_size(offset, alignment, base_offset);
}

// Copy the object representation of non-overlapping primitive samples.
inline void append_bytes(std::vector<uint8_t>& buf, const void* source, size_t count) {
    if (count > 0U) {
        if ((source == nullptr) || (count > (buf.max_size() - buf.size()))) {
            throw std::length_error{"invalid CDR write size"};
        }
        const size_t offset{buf.size()};
        buf.resize(offset + count);
        static_cast<void>(std::memcpy(&buf.at(offset), source, count));
    }
}

inline uint32_t checked_length(size_t count) {
    if (count > (std::numeric_limits<uint32_t>::max)()) {
        throw std::length_error{"CDR length exceeds uint32"};
    }
    return static_cast<uint32_t>(count);
}

// --- Primitive Scalar Codecs ---
inline void size_bool(size_t& off, size_t) noexcept { add_size(off, 1U); }
inline void write_bool(std::vector<uint8_t>& buf, bool v, size_t) { buf.push_back(v ? 1 : 0); }
inline bool read_bool(const uint8_t* data, size_t size, size_t& off, bool& out, size_t) noexcept {
    if ((data == nullptr) || (off >= size) || (data[off] > 1U)) { return false; }
    out = (data[off++] != 0);
    return true;
}

template <typename T>
inline void size_prim(size_t& off, size_t base) noexcept {
    align_size(off, sizeof(T), base);
    add_size(off, sizeof(T));
}

template <typename T>
inline void write_prim(std::vector<uint8_t>& buf, T v, size_t base) {
    align_write(buf, sizeof(T), base);
    static_assert(std::is_trivially_copyable_v<T>);
    append_bytes(buf, &v, sizeof(T));
}

template <typename T>
inline bool read_prim(const uint8_t* data, size_t size, size_t& off, T& out, size_t base) noexcept {
    align_read(off, sizeof(T), base);
    if ((data == nullptr) || (off > size) || (sizeof(T) > (size - off))) { return false; }
    static_assert(std::is_trivially_copyable_v<T>);
    static_cast<void>(std::memcpy(&out, &data[off], sizeof(T)));
    off += sizeof(T);
    return true;
}

template <typename EnumT>
inline void size_enum(size_t& off, size_t base) noexcept { size_prim<int32_t>(off, base); }

template <typename EnumT>
inline void write_enum(std::vector<uint8_t>& buf, EnumT v, size_t base) {
    write_prim<int32_t>(buf, static_cast<int32_t>(v), base);
}

template <typename EnumT>
inline bool read_enum(const uint8_t* data, size_t size, size_t& off, EnumT& out, size_t base) noexcept {
    int32_t raw = 0;
    if (!read_prim<int32_t>(data, size, off, raw, base)) { return false; }
    out = static_cast<EnumT>(raw);
    return true;
}

// --- String Codecs ---
inline void size_string(const std::string& s, size_t& off, size_t base) noexcept {
    align_size(off, sizeof(uint32_t), base);
    add_size(off, sizeof(uint32_t) + 1U);
    add_size(off, s.size());
}

inline void write_string(std::vector<uint8_t>& buf, const std::string& s, size_t base) {
    if (s.find('\0') != std::string::npos) { throw std::invalid_argument{"embedded NUL in string"}; }
    align_write(buf, sizeof(uint32_t), base);
    const uint32_t cdr_len{checked_length(s.size() + 1U)};
    append_bytes(buf, &cdr_len, sizeof(cdr_len));
    append_bytes(buf, s.data(), s.size());
    buf.push_back('\0');
}

inline bool read_string(const uint8_t* data, size_t size, size_t& off, std::string& out, size_t max_len, size_t base) {
    align_read(off, sizeof(uint32_t), base);
    if ((data == nullptr) || (off > size) || (sizeof(uint32_t) > (size - off))) { return false; }
    uint32_t cdr_len = 0;
    static_cast<void>(std::memcpy(&cdr_len, &data[off], sizeof(uint32_t)));
    off += sizeof(uint32_t);
    if ((cdr_len == 0U) || (static_cast<size_t>(cdr_len) > size - off)) { return false; }
    const size_t str_len = static_cast<size_t>(cdr_len) - 1U;
    if (max_len > 0 && str_len > max_len) { return false; }
    if ((data[off + str_len] != 0U) || (std::memchr(&data[off], 0, str_len) != nullptr)) {
        return false;
    }
    out.resize(str_len);
    if (str_len > 0U) {
        static_cast<void>(std::memcpy(out.data(), &data[off], str_len));
    }
    off += cdr_len;
    return true;
}

// FINAL XCDR1 optional fields. The four-byte header aligns with the outer
// stream. The body starts a fresh alignment origin and carries no tail padding.
inline constexpr size_t optional_header_size(uint32_t id, size_t length) noexcept {
    return ((id <= 0x3F00U) && (length <= 0xFFFFU)) ? 4U : 12U;
}

inline void write_optional_header(std::vector<uint8_t>& buf, size_t base, uint32_t id,
                                  size_t length, bool present) {
    if ((id > 0x0FFFBFFFU) || (present != (length != 0U))) {
        throw std::length_error{"invalid XCDR1 optional ID or length"};
    }
    const uint32_t count{checked_length(length)};
    if (optional_header_size(id, length) == 4U) {
        write_prim<uint32_t>(buf, id | (count << 16U), base);
    } else {
        write_prim<uint32_t>(buf, 0x00087F01U, base);
        write_prim<uint32_t>(buf, id, base);
        write_prim<uint32_t>(buf, count, base);
    }
}

inline bool read_optional_header(const uint8_t* data, size_t size, size_t& offset, size_t base,
                                 uint32_t expected, size_t& end) noexcept {
    uint32_t header{0U};
    if (!read_prim(data, size, offset, header, base)) { return false; }
    if ((header & 0x8000U) != 0U) { return false; }
    uint32_t id{header & 0x3FFFU};
    uint32_t length{header >> 16U};
    if (id == 0x3F01U) {
        if (length != 8U) { return false; }
        if (!read_prim(data, size, offset, id, base)) { return false; }
        if (!read_prim(data, size, offset, length, base)) { return false; }
        id &= 0xBFFFFFFFU; // accept the must-understand bit on known members
    } else if (id > 0x3F00U) {
        return false;
    }
    if ((id != expected) || (id > 0x0FFFBFFFU) || (length > (size - offset))) { return false; }
    end = offset + length;
    return true;
}

// --- Fixed char[N] Text/Binary Convenience Helpers ---
template <size_t N>
inline bool set_char_array(std::array<char, N>& dst, std::string_view text) noexcept {
    if (text.size() > N) { return false; }
    dst.fill('\0');
    if (!text.empty()) { static_cast<void>(std::memcpy(dst.data(), text.data(), text.size())); }
    return true;
}

template <size_t N>
inline std::string get_char_array_str(const std::array<char, N>& src) {
    std::string result{};
    for (const char value : src) {
        if (value == '\0') {
            break;
        }
        result.push_back(value);
    }
    return result;
}

} // namespace StaticCdr
} // namespace DSS

#endif // DSS_STATIC_CDR_RUNTIME_DEFINED
"""


class CppCodeGenerator:
    def __init__(self, reg: SchemaRegistry, namespace_prefix: str = "",
                 xcdr1_optional: bool = False) -> None:
        self.xcdr1_optional = xcdr1_optional
        self.reg = reg
        self._input_size = "size"
        self.ns_prefix = normalize_fqn(namespace_prefix) if namespace_prefix else ""

    def _prefixed_fqn(self, fqn: str) -> str:
        norm = normalize_fqn(fqn)
        return f"{self.ns_prefix}::{norm}" if self.ns_prefix else norm

    def _cpp_type_ref(self, fqn: str) -> str:
        return "::" + self._prefixed_fqn(fqn)

    def _collect_direct_type_deps(self, td: TypeDesc) -> Set[str]:
        deps: Set[str] = set()

        def add_member_dep(m: MemberDesc) -> None:
            if m.non_basic_type_name and m.non_basic_type_name in self.reg.types:
                deps.add(m.non_basic_type_name)

        if td.category == "STRUCT":
            if td.base_type and td.base_type in self.reg.types:
                deps.add(td.base_type)
            for m in td.own_members:
                add_member_dep(m)
        elif td.category == "UNION":
            if td.union_discriminator is not None:
                add_member_dep(td.union_discriminator)
            for m in td.members:
                add_member_dep(m)
        elif td.category == "TYPEDEF" and td.typedef_target is not None:
            add_member_dep(td.typedef_target)
        return deps

    def _toposort_types(self) -> List[TypeDesc]:
        all_tds = sorted(self.reg.types.values(), key=lambda x: x.order_id)
        in_deg: Dict[str, int] = {td.fq_name: 0 for td in all_tds}
        dependents: Dict[str, List[str]] = defaultdict(list)

        for td in all_tds:
            for dep in self._collect_direct_type_deps(td):
                if dep != td.fq_name and dep in in_deg:
                    dependents[dep].append(td.fq_name)
                    in_deg[td.fq_name] += 1

        cat_prio = {"ENUM": 0, "TYPEDEF": 1, "STRUCT": 2, "UNION": 2}
        ready = sorted(
            [td for td in all_tds if in_deg[td.fq_name] == 0],
            key=lambda x: (cat_prio.get(x.category, 3), x.order_id),
        )
        queue = deque(ready)
        ordered: List[TypeDesc] = []
        visited: Set[str] = set()

        while queue:
            cur = queue.popleft()
            if cur.fq_name in visited:
                continue
            visited.add(cur.fq_name)
            ordered.append(cur)
            newly_ready: List[TypeDesc] = []
            for nxt_name in dependents[cur.fq_name]:
                in_deg[nxt_name] -= 1
                if in_deg[nxt_name] == 0:
                    newly_ready.append(self.reg.types[nxt_name])
            newly_ready.sort(key=lambda x: (cat_prio.get(x.category, 3), x.order_id))
            for item in newly_ready:
                queue.append(item)

        for td in all_tds:
            if td.fq_name not in visited:
                ordered.append(td)
        return ordered

    def _member_base_cpp_type(self, m: MemberDesc) -> str:
        if m.non_basic_type_name and m.non_basic_type_name in self.reg.types:
            return self._cpp_type_ref(m.non_basic_type_name)
        if m.kind == "UNKNOWN" and "NumericGUID" in m.non_basic_type_name:
            return "std::array<uint8_t, 16>"
        return KIND_TO_CPP.get(m.kind, "int32_t")

    @staticmethod
    def _wrap_array_dims(elem_cpp: str, dims: List[int]) -> str:
        t = elem_cpp
        for d in reversed(dims):
            t = f"std::array<{t}, {d}>"
        return t

    def _member_cpp_type(self, m: MemberDesc, include_optional: bool = True) -> str:
        base = self._member_base_cpp_type(m)
        if m.is_sequence():
            elem = self._wrap_array_dims(base, m.array_dimensions) if m.is_array() else base
            t = f"std::vector<{elem}>"
        elif m.is_array():
            t = self._wrap_array_dims(base, m.array_dimensions)
        else:
            t = base
        if include_optional and m.is_optional:
            return f"std::optional<{t}>"
        return t

    def _member_default_init(self, m: MemberDesc) -> str:
        if m.is_optional or m.is_sequence() or m.is_array():
            return "{}"
        res = self.reg.resolve_typedef(m)
        if res.is_sequence() or res.is_array():
            return "{}"
        if res.kind == "ENUM":
            enum_td = self.reg.get_type(res.non_basic_type_name)
            if enum_td and enum_td.enumerators:
                return f"{self._cpp_type_ref(enum_td.fq_name)}::{safe_ident(enum_td.enumerators[0].name)}"
            return f"static_cast<{self._member_cpp_type(m, False)}>(0)"
        if res.kind in ("STRUCT", "UNION", "STRING"):
            return "{}"
        if res.kind == "BOOLEAN":
            return "false"
        if res.kind == "FLOAT32":
            return "0.0f"
        if res.kind == "FLOAT64":
            return "0.0"
        return "0"

    # -------------------------------------------------------------------------
    # Recursive Code Generation for CDR Size / Serialize / Deserialize
    # Keep the selected optional framing consistent for nested struct values.
    # -------------------------------------------------------------------------
    def _emit_elem_cdr(
        self,
        res: MemberDesc,
        expr: str,
        op: str,
        indent: str,
        depth: int = 0,
    ) -> List[str]:
        lines: List[str] = []
        if res.kind == "BOOLEAN":
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::size_bool(offset, base_offset);")
            elif op == "write":
                lines.append(f"{indent}::DSS::StaticCdr::write_bool(buf, {expr}, base_offset);")
            else:
                lines.append(f"{indent}if (!::DSS::StaticCdr::read_bool(data, {self._input_size}, offset, {expr}, base_offset)) {{ return false; }}")
        elif res.kind == "STRING":
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::size_string({expr}, offset, base_offset);")
            elif op == "write":
                if res.string_max_length > 0:
                    lines.append(f'{indent}if (({expr}).size() > {res.string_max_length}u) {{ throw std::length_error{{"string bound"}}; }}')
                lines.append(f"{indent}::DSS::StaticCdr::write_string(buf, {expr}, base_offset);")
            else:
                max_len = res.string_max_length if res.string_max_length > 0 else 0
                lines.append(
                    f"{indent}if (!::DSS::StaticCdr::read_string(data, {self._input_size}, offset, {expr}, {max_len}u, base_offset)) {{ return false; }}"
                )
        elif res.kind == "ENUM":
            enum_cpp = self._cpp_type_ref(res.non_basic_type_name)
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::size_enum<{enum_cpp}>(offset, base_offset);")
            elif op == "write":
                lines.append(f"{indent}::DSS::StaticCdr::write_enum(buf, {expr}, base_offset);")
            else:
                lines.append(f"{indent}if (!::DSS::StaticCdr::read_enum(data, {self._input_size}, offset, {expr}, base_offset)) {{ return false; }}")
        elif res.kind in ("STRUCT", "UNION"):
            if op == "size":
                lines.append(f"{indent}({expr}).calculate_cdr_body_size(offset, base_offset);")
            elif op == "write":
                lines.append(f"{indent}({expr}).serialize_cdr_body(buf, base_offset);")
            else:
                lines.append(f"{indent}if (!({expr}).deserialize_cdr_body(data, {self._input_size}, offset, base_offset)) {{ return false; }}")
        else:
            prim_cpp = KIND_TO_CPP.get(res.kind, "int32_t")
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::size_prim<{prim_cpp}>(offset, base_offset);")
            elif op == "write":
                lines.append(f"{indent}::DSS::StaticCdr::write_prim<{prim_cpp}>(buf, {expr}, base_offset);")
            else:
                lines.append(f"{indent}if (!::DSS::StaticCdr::read_prim<{prim_cpp}>(data, {self._input_size}, offset, {expr}, base_offset)) {{ return false; }}")
        return lines

    def _emit_nd_array_loop(
        self,
        res: MemberDesc,
        dims: List[int],
        expr: str,
        op: str,
        indent: str,
        depth: int,
        pre_aligned_prim: bool,
    ) -> List[str]:
        if not dims:
            if res.kind == "BOOLEAN" and op == "read":
                tmp = f"_b{depth}"
                return [
                    f"{indent}bool {tmp} = false;",
                    f"{indent}if (!::DSS::StaticCdr::read_bool(data, {self._input_size}, offset, {tmp}, base_offset)) {{ return false; }}",
                    f"{indent}{expr} = {tmp};",
                ]
            return self._emit_elem_cdr(res, expr, op, indent, depth)

        lines: List[str] = []
        if not pre_aligned_prim and res.kind not in ("STRUCT", "UNION", "STRING"):
            elem_align = KIND_BYTE_SIZE.get(res.kind, 1)
            if elem_align > 1:
                if op == "size":
                    lines.append(f"{indent}::DSS::StaticCdr::align_size(offset, {elem_align}u, base_offset);")
                elif op == "write":
                    lines.append(f"{indent}::DSS::StaticCdr::align_write(buf, {elem_align}u, base_offset);")
                else:
                    lines.append(f"{indent}::DSS::StaticCdr::align_read(offset, {elem_align}u, base_offset);")
                    lines.append(f"{indent}if (offset > {self._input_size}) {{ return false; }}")
            pre_aligned_prim = True

        # Fast-path bulk memcpy/offset for 1D contiguous non-bool, non-enum primitive arrays
        if len(dims) == 1 and res.kind not in ("STRUCT", "UNION", "STRING", "BOOLEAN", "ENUM"):
            d0 = dims[0]
            prim_sz = KIND_BYTE_SIZE.get(res.kind, 1)
            total_bytes = d0 * prim_sz
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::add_size(offset, {total_bytes}u);")
                return lines
            elif op == "write":
                lines.append(f"{indent}::DSS::StaticCdr::append_bytes(buf, ({expr}).data(), {total_bytes}u);")
                return lines
            else:
                lines.append(f"{indent}if ((data == nullptr) || (offset > {self._input_size}) || ({total_bytes}u > {self._input_size} - offset)) {{ return false; }}")
                lines.append(f"{indent}static_cast<void>(std::memcpy(({expr}).data(), &data[offset], {total_bytes}u)); offset += {total_bytes}u;")
                return lines

        idx_var = f"_i{depth}"
        d0 = dims[0]
        lines.append(f"{indent}for (size_t {idx_var} = 0; {idx_var} < {d0}u; ++{idx_var}) {{")
        lines.extend(
            self._emit_nd_array_loop(
                res,
                dims[1:],
                f"({expr})[{idx_var}]",
                op,
                indent + "    ",
                depth + 1,
                pre_aligned_prim,
            )
        )
        lines.append(f"{indent}}}")
        return lines

    def _emit_optional_helpers(self, m: MemberDesc) -> List[str]:
        # Separate member-local scopes reuse the normal code for scalars, arrays,
        # sequences, strings, and nested structs, with a bounded decode end.
        name = safe_ident(m.name)
        typ = self._member_cpp_type(m, include_optional=False)
        lines = [
            f"    static size_t dss_size_{name}(const {typ}& val) noexcept {{",
            "        size_t offset{0U};",
            "        constexpr size_t base_offset{0U};",
            "        static_cast<void>(val); static_cast<void>(base_offset);",
        ]
        lines.extend(self._emit_field_cdr(m, "val", "size", "        ", False))
        lines.extend([
            "        return offset;",
            "    }",
            f"    static void dss_write_{name}(std::vector<uint8_t>& buf, const {typ}& val) {{",
            "        const size_t base_offset{buf.size()};",
            "        static_cast<void>(base_offset);",
        ])
        lines.extend(self._emit_field_cdr(m, "val", "write", "        ", False))
        lines.extend([
            "    }",
            f"    static bool dss_read_{name}(const uint8_t* data, size_t {self._input_size}, size_t& offset, {typ}& val) {{",
            "        const size_t base_offset{offset};",
            "        static_cast<void>(base_offset);",
        ])
        lines.extend(self._emit_field_cdr(m, "val", "read", "        ", False))
        lines.extend([
            f"        return offset == {self._input_size};",
            "    }",
        ])
        return lines

    def _emit_optional_cdr(self, m: MemberDesc, expr: str, op: str, indent: str) -> List[str]:
        name = safe_ident(m.name)
        ident = f"MEMBER_ID_{name}"
        lines = [f"{indent}{{"]
        if op == "read":
            lines.extend([
                f"{indent}    size_t dss_end{{0U}};",
                f"{indent}    if (!::DSS::StaticCdr::read_optional_header(data, {self._input_size}, offset, base_offset, {ident}, dss_end)) {{ return false; }}",
                f"{indent}    if (offset < dss_end) {{",
                f"{indent}        if (!dss_read_{name}(data, dss_end, offset, ({expr}).emplace())) {{ return false; }}",
                f"{indent}    }} else {{",
                f"{indent}        ({expr}).reset();",
                f"{indent}    }}",
            ])
        else:
            lines.append(f"{indent}    const size_t dss_length{{({expr}) ? dss_size_{name}(*({expr})) : 0U}};")
            if op == "size":
                lines.extend([
                    f"{indent}    ::DSS::StaticCdr::align_size(offset, 4U, base_offset);",
                    f"{indent}    ::DSS::StaticCdr::add_size(offset, ::DSS::StaticCdr::optional_header_size({ident}, dss_length));",
                    f"{indent}    ::DSS::StaticCdr::add_size(offset, dss_length);",
                ])
            else:
                lines.extend([
                    f"{indent}    ::DSS::StaticCdr::write_optional_header(buf, base_offset, {ident}, dss_length, ({expr}).has_value());",
                    f"{indent}    if (({expr}).has_value()) {{",
                    f"{indent}        const size_t dss_start{{buf.size()}};",
                    f"{indent}        dss_write_{name}(buf, *({expr}));",
                    f'{indent}        if ((buf.size() - dss_start) != dss_length) {{ throw std::length_error{{"optional member size mismatch"}}; }}',
                    f"{indent}    }}",
                ])
        lines.append(f"{indent}}}")
        return lines

    def _emit_field_cdr(
        self,
        m: MemberDesc,
        expr: str,
        op: str,
        indent: str,
        handle_optional: bool = True,
    ) -> List[str]:
        res = self.reg.resolve_typedef(m)
        lines: List[str] = []

        if handle_optional and m.is_optional:
            if self.xcdr1_optional:
                return self._emit_optional_cdr(m, expr, op, indent)
            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::add_size(offset, 1U);")
                lines.append(f"{indent}if (({expr}).has_value()) {{")
                lines.extend(self._emit_field_cdr(m, f"*({expr})", op, indent + "    ", False))
                lines.append(f"{indent}}}")
                return lines
            elif op == "write":
                lines.append(f"{indent}buf.push_back(({expr}).has_value() ? 0x01u : 0x00u);")
                lines.append(f"{indent}if (({expr}).has_value()) {{")
                lines.extend(self._emit_field_cdr(m, f"*({expr})", op, indent + "    ", False))
                lines.append(f"{indent}}}")
                return lines
            else:
                lines.append(f"{indent}if ((data == nullptr) || (offset >= {self._input_size}) || (data[offset] > 1U)) {{ return false; }}")
                lines.append(f"{indent}if (data[offset++] != 0u) {{")
                lines.append(f"{indent}    ({expr}).emplace();")
                lines.extend(self._emit_field_cdr(m, f"*({expr})", op, indent + "    ", False))
                lines.append(f"{indent}}} else {{")
                lines.append(f"{indent}    ({expr}).reset();")
                lines.append(f"{indent}}}")
                return lines

        if res.is_sequence():
            is_prim_like = res.kind not in ("STRUCT", "UNION", "STRING")
            elem_align = KIND_BYTE_SIZE.get(res.kind, 1) if is_prim_like else 1
            max_seq = res.sequence_max_length if res.sequence_max_length > 0 else 0

            if op == "size":
                lines.append(f"{indent}::DSS::StaticCdr::size_prim<uint32_t>(offset, base_offset);")
                lines.append(f"{indent}if (!({expr}).empty()) {{")
                if is_prim_like:
                    if elem_align > 1:
                        lines.append(f"{indent}    ::DSS::StaticCdr::align_size(offset, {elem_align}u, base_offset);")
                    per_elem_bytes = (res.total_array_elements() if res.is_array() else 1) * elem_align
                    lines.append(f"{indent}    ::DSS::StaticCdr::add_size(offset, ({expr}).size() * {per_elem_bytes}u);")
                else:
                    lines.append(f"{indent}    for (const auto& _el : ({expr})) {{")
                    if res.is_array():
                        lines.extend(self._emit_nd_array_loop(res, res.array_dimensions, "_el", "size", indent + "        ", 0, False))
                    else:
                        lines.extend(self._emit_elem_cdr(res, "_el", "size", indent + "        ", 0))
                    lines.append(f"{indent}    }}")
                lines.append(f"{indent}}}")
                return lines

            elif op == "write":
                if max_seq > 0:
                    lines.append(f'{indent}if (({expr}).size() > {max_seq}u) {{ throw std::length_error{{"sequence bound"}}; }}')
                lines.append(f"{indent}::DSS::StaticCdr::write_prim<uint32_t>(buf, ::DSS::StaticCdr::checked_length(({expr}).size()), base_offset);")
                lines.append(f"{indent}if (!({expr}).empty()) {{")
                if is_prim_like and elem_align > 1:
                    lines.append(f"{indent}    ::DSS::StaticCdr::align_write(buf, {elem_align}u, base_offset);")
                if is_prim_like and (not res.is_array()) and res.kind not in ("BOOLEAN", "ENUM"):
                    lines.append(f"{indent}    const size_t _nbytes = ({expr}).size() * {elem_align}u;")
                    lines.append(f"{indent}    ::DSS::StaticCdr::append_bytes(buf, ({expr}).data(), _nbytes);")
                else:
                    lines.append(f"{indent}    for (const auto& _el : ({expr})) {{")
                    if res.is_array():
                        lines.extend(self._emit_nd_array_loop(res, res.array_dimensions, "_el", "write", indent + "        ", 0, is_prim_like))
                    else:
                        lines.extend(self._emit_elem_cdr(res, "_el", "write", indent + "        ", 0))
                    lines.append(f"{indent}    }}")
                lines.append(f"{indent}}}")
                return lines

            else:  # read
                lines.append(f"{indent}{{")
                lines.append(f"{indent}    uint32_t _seq_cnt = 0;")
                lines.append(f"{indent}    if (!::DSS::StaticCdr::read_prim<uint32_t>(data, {self._input_size}, offset, _seq_cnt, base_offset)) {{ return false; }}")
                if max_seq > 0:
                    lines.append(f"{indent}    if (_seq_cnt > {max_seq}u) {{ return false; }}")
                lines.append(f"{indent}    if (_seq_cnt > 0u) {{")
                if is_prim_like:
                    if elem_align > 1:
                        lines.append(f"{indent}        ::DSS::StaticCdr::align_read(offset, {elem_align}u, base_offset);")
                        lines.append(f"{indent}        if (offset > {self._input_size}) {{ return false; }}")
                    per_elem_bytes = (res.total_array_elements() if res.is_array() else 1) * elem_align
                    lines.append(f"{indent}        if (static_cast<size_t>(_seq_cnt) > ({self._input_size} - offset) / {per_elem_bytes}u) {{ return false; }}")
                elif res.kind == "STRING":
                    lines.append(f"{indent}        if (static_cast<size_t>(_seq_cnt) > ({self._input_size} - offset) / 4u) {{ return false; }}")
                else:
                    elem_td = self.reg.get_type(res.non_basic_type_name)
                    if elem_td is None or elem_td.category == "UNION" or len(elem_td.members) > 0:
                        lines.append(f"{indent}        if (static_cast<size_t>(_seq_cnt) > {self._input_size} - offset) {{ return false; }}")
                lines.append(f"{indent}        ({expr}).resize(_seq_cnt);")
                if is_prim_like and (not res.is_array()) and res.kind not in ("BOOLEAN", "ENUM"):
                    lines.append(f"{indent}        const size_t _nbytes = static_cast<size_t>(_seq_cnt) * {elem_align}u;")
                    lines.append(f"{indent}        static_cast<void>(std::memcpy(({expr}).data(), &data[offset], _nbytes));")
                    lines.append(f"{indent}        offset += _nbytes;")
                else:
                    lines.append(f"{indent}        for (uint32_t _si = 0; _si < _seq_cnt; ++_si) {{")
                    if res.is_array():
                        lines.extend(self._emit_nd_array_loop(res, res.array_dimensions, f"({expr})[_si]", "read", indent + "            ", 0, is_prim_like))
                    elif res.kind == "BOOLEAN":
                        lines.append(f"{indent}            bool _bv = false;")
                        lines.append(f"{indent}            if (!::DSS::StaticCdr::read_bool(data, {self._input_size}, offset, _bv, base_offset)) {{ return false; }}")
                        lines.append(f"{indent}            ({expr})[_si] = _bv;")
                    else:
                        lines.extend(self._emit_elem_cdr(res, f"({expr})[_si]", "read", indent + "            ", 0))
                    lines.append(f"{indent}        }}")
                lines.append(f"{indent}    }} else {{")
                lines.append(f"{indent}        ({expr}).clear();")
                lines.append(f"{indent}    }}")
                lines.append(f"{indent}}}")
                return lines

        if res.is_array():
            return self._emit_nd_array_loop(res, res.array_dimensions, expr, op, indent, 0, False)

        return self._emit_elem_cdr(res, expr, op, indent, 0)

    # -------------------------------------------------------------------------
    # Namespace Open/Close Helpers
    # -------------------------------------------------------------------------
    def _ns_list(self, scope: str) -> List[str]:
        parts: List[str] = []
        if self.ns_prefix:
            parts.extend([p for p in self.ns_prefix.split("::") if p])
        if scope:
            parts.extend([p for p in scope.split("::") if p])
        return parts

    @staticmethod
    def _switch_namespace(cur_ns: List[str], target_ns: List[str], out: List[str]) -> List[str]:
        common = 0
        while common < len(cur_ns) and common < len(target_ns) and cur_ns[common] == target_ns[common]:
            common += 1
        for i in range(len(cur_ns) - 1, common - 1, -1):
            out.append(f"}} // namespace {cur_ns[i]}")
        if len(cur_ns) > common and len(target_ns) > common:
            out.append("")
        for i in range(common, len(target_ns)):
            out.append(f"namespace {target_ns[i]} {{")
        return list(target_ns)

    # -------------------------------------------------------------------------
    # Emit Declarations
    # -------------------------------------------------------------------------
    def _emit_const(self, c: ConstDesc) -> List[str]:
        name = safe_ident(c.short_name)
        if c.kind == "STRING":
            raw = c.raw_value
            if not (raw.startswith('"') and raw.endswith('"')):
                raw = '"' + raw.replace("\\", "\\\\").replace('"', '\\"') + '"'
            return [f"inline constexpr const char* {name} = {raw};"]
        cpp_t = KIND_TO_CPP.get(c.kind, "int32_t")
        val = c.raw_value
        if c.kind == "BOOLEAN":
            val = "true" if val.lower() in ("true", "1") else "false"
        elif c.kind == "CHAR8" and len(val) == 1 and not val.isdigit():
            val = f"'{val}'"
        elif c.kind in ("INT16", "UINT16", "INT32", "UINT32", "INT64", "UINT64"):
            parsed = self.reg.parse_length(val, c.scope)
            if parsed != -1 or val == "-1":
                val = str(parsed)
                if c.kind == "UINT32":
                    val += "u"
                elif c.kind == "INT64":
                    val += "LL"
                elif c.kind == "UINT64":
                    val += "ULL"
        return [f"inline constexpr {cpp_t} {name} = {val};"]

    def _emit_enum(self, td: TypeDesc) -> List[str]:
        lines = [f"enum class {safe_ident(td.short_name)} : int32_t {{"]
        for i, item in enumerate(td.enumerators):
            comma = "," if i + 1 < len(td.enumerators) else ""
            lines.append(f"    {safe_ident(item.name)} = {item.value}{comma}")
        lines.append("};")
        return lines

    def _emit_typedef(self, td: TypeDesc) -> List[str]:
        assert td.typedef_target is not None
        cpp_t = self._member_cpp_type(td.typedef_target, include_optional=False)
        return [f"using {safe_ident(td.short_name)} = {cpp_t};"]

    def _indexed_frame(self, td: TypeDesc, prefix: int) -> List[str]:
        # Emit only when the entire non-optional scalar prefix has known
        # offsets. The tail must be a simple unbounded octet sequence.
        if (td.base_type or prefix != len(td.members) - 1
                or any(m.kind not in ("INT32", "UINT32") for m in td.members[:-1])):
            return []
        last = td.members[-1]
        if (last.kind != "BYTE" or last.sequence_max_length != -1
                or last.is_array() or last.is_optional):
            return []
        payload = "this->" + safe_ident(last.name)
        size = 4 * (prefix + 2)
        # One allocation for the CDR including index bytes. The fixed
        # offsets are wire positions, never offsets into the C++ object.
        lines = [
            f"    static constexpr size_t dss_prefix_size = {size}U;",
            f"    std::vector<uint8_t>& dss_octets() noexcept {{ return {payload}; }}",
            "    void dss_key_into(std::vector<uint8_t>& bytes) const {",
            "        bytes.resize(KEY_COUNT * 4U);",
        ]
        for i, m in enumerate(td.members[:-1]):
            if m.is_key:
                lines.append(f"        static_cast<void>(std::memcpy(&bytes[{4*i}U], &this->{safe_ident(m.name)}, 4U));")
        lines.extend([
            "    }",
            "    std::vector<uint8_t> dss_indexed_frame() const {",
            f"        const auto count = ::DSS::StaticCdr::checked_length({payload}.size());",
            "        std::vector<uint8_t> frame;",
            f"        frame.reserve({size}U + {payload}.size());",
            "        ::DSS::StaticCdr::write_header(frame);",
            f"        frame.resize({size}U);",
        ])
        for i, m in enumerate(td.members[:-1]):
            lines.append(f"        static_cast<void>(std::memcpy(&frame[{4*i+4}U], &this->{safe_ident(m.name)}, 4U));")
        lines.extend([
            f"        static_cast<void>(std::memcpy(&frame[{size-4}U], &count, 4U));",
            f"        frame.insert(frame.end(), {payload}.begin(), {payload}.end());",
            "        return frame;",
            "    }",
        ])
        # Keep the contiguous decoder available to older store headers. The
        # split form validates the same fixed fields before taking ownership.
        for split in (False, True):
            if split:
                lines.extend([
                    "    bool dss_take_indexed(const std::vector<uint8_t>& header, std::vector<uint8_t>& tail) {",
                    "        const auto* const data = header.data();",
                    f"        const auto {self._input_size} = header.size();",
                ])
            else:
                lines.append(f"    bool dss_read_indexed(const uint8_t* data, size_t {self._input_size}) {{")
            check = "!=" if split else "<"
            # Match from_cdr_buffer: XCDR1 must consume the entire frame.
            length_check = "!=" if self.xcdr1_optional else ">"
            available = "tail.size()" if split else f"({self._input_size} - {size}U)"
            lines.extend([
                "        size_t offset{0U};",
                f"        if (!::DSS::StaticCdr::verify_and_skip_header(data, {self._input_size}, offset)) {{ return false; }}",
                f"        if ({self._input_size} {check} {size}U) {{ return false; }}",
                "        uint32_t count{0U};",
                f"        static_cast<void>(std::memcpy(&count, &data[{size-4}U], 4U));",
                f"        if (count {length_check} {available}) {{ return false; }}",
            ])
            for i, m in enumerate(td.members[:-1]):
                lines.append(f"        static_cast<void>(std::memcpy(&this->{safe_ident(m.name)}, &data[{4*i+4}U], 4U));")
            if split:
                lines.append("        tail.resize(count);")
                lines.append(f"        {payload}.swap(tail);")
            else:
                lines.append(f"        {payload}.assign(&data[{size}U], &data[{size}U + static_cast<size_t>(count)]);")
            lines.extend(["        return true;", "    }"])
        return lines

    def _emit_frame_reader(self, type_name: str) -> List[str]:
        # Only the outer frame has an encapsulation and an exact length.
        # Nested unions and structs share their parent's decoding cursor.
        lines: List[str] = []
        lines.append(f"    bool from_cdr_buffer(const uint8_t* data, size_t {self._input_size}) {{")
        lines.append("        size_t offset = 0;")
        lines.append(f"        if (!::DSS::StaticCdr::verify_and_skip_header(data, {self._input_size}, offset)) {{ return false; }}")
        if self.xcdr1_optional:
            lines.append(f"        {type_name} candidate{{}};")
            lines.append(f"        if (!candidate.deserialize_cdr_body(data, {self._input_size}, offset, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE)) {{ return false; }}")
            lines.append(f"        if (offset != {self._input_size}) {{ return false; }}")
            lines.append("        *this = std::move(candidate);")
            lines.append("        return true;")
        else:
            lines.append(f"        return deserialize_cdr_body(data, {self._input_size}, offset, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("    }")
        lines.append("    bool from_cdr_buffer(const std::vector<uint8_t>& buf) {")
        lines.append("        return from_cdr_buffer(buf.data(), buf.size());")
        lines.append("    }")
        return lines

    def _emit_struct(self, td: TypeDesc) -> List[str]:
        sname = safe_ident(td.short_name)
        inherit = f" : public {self._cpp_type_ref(td.base_type)}" if (td.base_type and td.base_type in self.reg.types) else ""
        lines: List[str] = [f"struct {sname}{inherit} {{"]

        for m in td.own_members:
            m_type = self._member_cpp_type(m, include_optional=True)
            m_init = self._member_default_init(m)
            tags: List[str] = []
            if m.is_key:
                tags.append("@key")
            if m.is_cond:
                tags.append("@cond")
            if m.is_optional:
                tags.append("@optional")
            comment = f" // {' '.join(tags)}" if tags else ""
            lines.append(f"    {m_type} {safe_ident(m.name)}{{{'' if m_init == '{}' else m_init}}};{comment}")

        if td.own_members:
            lines.append("")

        key_members = [m for m in td.members if m.is_key]
        cond_members = [m for m in td.members if m.is_cond]
        if len(cond_members) > 4:
            raise ValueError("DSS shared memory supports at most four @cond fields per type")

        lines.append(f'    static constexpr const char* dss_type_name() noexcept {{ return "{td.fq_name}"; }}')
        lines.append(f"    static constexpr bool XCDR1_OPTIONAL = {str(self.xcdr1_optional).lower()};")
        for member in td.members:
            lines.append(f"    static constexpr uint32_t MEMBER_ID_{safe_ident(member.name)} = {member.member_id}u;")
        lines.append(f"    static constexpr size_t KEY_COUNT = {len(key_members)}u;")
        lines.append(f"    static constexpr size_t COND_COUNT = {len(cond_members)}u;")

        # Only contiguous leading key words and aligned condition words can
        # use the frame itself as the source of index bytes. Never infer C++
        # member offsets. The owner token prevents inherited false matches.
        prefix = 0
        for m in td.members:
            resolved = self.reg.resolve_typedef(m)
            if (m.is_optional or resolved.is_array() or resolved.is_sequence()
                    or resolved.kind not in ("INT32", "UINT32", "ENUM")):
                break
            prefix += 1
        keys = [i for i, m in enumerate(td.members) if m.is_key]
        conds = [i for i, m in enumerate(td.members) if m.is_cond]
        extensions = {"DssIndexOwner", "dss_condition_words", "dss_indexed_frame", "dss_read_indexed",
                      "dss_prefix_size", "dss_key_into", "dss_take_indexed", "dss_octets"}
        occupied = {sname, *(safe_ident(m.name) for m in td.members)}
        if (not extensions.intersection(occupied)
                and keys and keys == list(range(len(keys))) and len(keys) <= prefix
                and all(i < prefix for i in conds)):
            positions = ", ".join(f"{i}U" for i in conds)
            lines.append(f"    using DssIndexOwner = {sname};")
            lines.append("    static constexpr std::array<size_t, 4> dss_condition_words() noexcept {")
            lines.append(f"        return {{{positions}}};")
            lines.append("    }")
            lines.extend(self._indexed_frame(td, prefix))

        for slot, cm in enumerate(cond_members):
            lines.append(f"    static constexpr size_t COND_SLOT_{safe_ident(cm.name)} = {slot}u;")

        lines.append("    static constexpr int cond_slot_of(std::string_view field_name) noexcept {")
        for slot, cm in enumerate(cond_members):
            lines.append(f'        if (field_name == "{cm.name}") {{ return {slot}; }}')
        lines.append("        static_cast<void>(field_name);")
        lines.append("        return -1;")
        lines.append("    }")

        for cm in cond_members:
            cm_type = self._member_cpp_type(cm, include_optional=False)
            lines.append(f"    static std::vector<uint8_t> make_cond_key_{safe_ident(cm.name)}(const {cm_type}& val) {{")
            # A standalone 32-bit index starts at offset zero; write_prim
            # would append exactly these same four bytes without alignment.
            if cm.kind in ("INT32", "UINT32") and cm_type in ("int32_t", "uint32_t"):
                lines.append("        std::vector<uint8_t> buf(sizeof(val));")
                lines.append("        static_cast<void>(std::memcpy(buf.data(), &val, sizeof(val)));")
            else:
                lines.append("        std::vector<uint8_t> buf;")
                lines.append("        buf.reserve(32);")
                lines.append("        const size_t base_offset = 0; static_cast<void>(base_offset);")
                lines.extend(self._emit_field_cdr(cm, "val", "write", "        ", handle_optional=False))
            lines.append("        return buf;")
            lines.append("    }")

        lines.append("")
        if self.xcdr1_optional:
            for m in td.members:
                if m.is_optional:
                    lines.extend(self._emit_optional_helpers(m))
        lines.append("    void calculate_cdr_body_size(size_t& offset, size_t base_offset) const noexcept {")
        lines.append("        static_cast<void>(offset); static_cast<void>(base_offset);")
        for m in td.members:
            lines.extend(self._emit_field_cdr(m, f"this->{safe_ident(m.name)}", "size", "        "))
        lines.append("    }")

        lines.append("    void serialize_cdr_body(std::vector<uint8_t>& buf, size_t base_offset) const {")
        lines.append("        static_cast<void>(buf); static_cast<void>(base_offset);")
        for m in td.members:
            lines.extend(self._emit_field_cdr(m, f"this->{safe_ident(m.name)}", "write", "        "))
        lines.append("    }")

        lines.append(f"    bool deserialize_cdr_body(const uint8_t* data, size_t {self._input_size}, size_t& offset, size_t base_offset) {{")
        lines.append(f"        static_cast<void>(data); static_cast<void>({self._input_size}); static_cast<void>(offset); static_cast<void>(base_offset);")
        for m in td.members:
            lines.extend(self._emit_field_cdr(m, f"this->{safe_ident(m.name)}", "read", "        "))
        lines.append("        return true;")
        lines.append("    }")

        lines.append("")
        lines.append("    size_t calculate_cdr_size() const noexcept {")
        lines.append("        size_t offset = ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE;")
        lines.append("        calculate_cdr_body_size(offset, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("        return offset;")
        lines.append("    }")
        lines.append("    std::vector<uint8_t> to_cdr_buffer() const {")
        lines.append("        std::vector<uint8_t> buf;")
        lines.append("        buf.reserve(calculate_cdr_size());")
        lines.append("        ::DSS::StaticCdr::write_header(buf);")
        lines.append("        serialize_cdr_body(buf, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("        return buf;")
        lines.append("    }")
        lines.append("    size_t to_cdr_buffer(std::vector<uint8_t>& out_buf) const {")
        lines.append("        out_buf.clear();")
        lines.append("        out_buf.reserve(calculate_cdr_size());")
        lines.append("        ::DSS::StaticCdr::write_header(out_buf);")
        lines.append("        serialize_cdr_body(out_buf, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("        return out_buf.size();")
        lines.append("    }")
        lines.extend(self._emit_frame_reader(sname))

        lines.append("    std::vector<uint8_t> extract_composite_key_bytes() const {")
        lines.append("        std::vector<uint8_t> buf;")
        if key_members:
            lines.append("        buf.reserve(64);")
            lines.append("        const size_t base_offset = 0; static_cast<void>(base_offset);")
            for km in key_members:
                lines.extend(self._emit_field_cdr(km, f"this->{safe_ident(km.name)}", "write", "        ", handle_optional=False))
        lines.append("        return buf;")
        lines.append("    }")

        lines.append("    std::vector<uint8_t> extract_cond_slot_bytes(size_t cond_slot) const {")
        lines.append("        std::vector<uint8_t> buf;")
        if cond_members:
            lines.append("        buf.reserve(32);")
            lines.append("        const size_t base_offset = 0; static_cast<void>(base_offset);")
            lines.append("        switch (cond_slot) {")
            for slot, cm in enumerate(cond_members):
                lines.append(f"            case {slot}u: {{")
                field = f"this->{safe_ident(cm.name)}"
                if cm.is_optional:
                    lines.append(f"                if (!{field}.has_value()) {{ break; }}")
                    field = f"*({field})"
                lines.extend(self._emit_field_cdr(cm, field, "write", "                ", handle_optional=False))
                lines.append("                break;")
                lines.append("            }")
            lines.append("            default: break;")
            lines.append("        }")
        else:
            lines.append("        static_cast<void>(cond_slot);")
        lines.append("        return buf;")
        lines.append("    }")

        lines.append("};")
        return lines

    def _emit_union(self, td: TypeDesc) -> List[str]:
        uname = safe_ident(td.short_name)
        disc_m = td.union_discriminator or MemberDesc(name="_d", kind="INT32")
        disc_res = self.reg.resolve_typedef(disc_m)
        is_enum_disc = disc_res.kind == "ENUM" and disc_res.non_basic_type_name in self.reg.types
        disc_cpp = self._cpp_type_ref(disc_res.non_basic_type_name) if is_enum_disc else "int32_t"

        default_disc_int = 0
        if td.members and td.members[0].case_discriminators:
            default_disc_int = td.members[0].case_discriminators[0]
        disc_init = f"static_cast<{disc_cpp}>({default_disc_int})" if is_enum_disc else str(default_disc_int)

        lines: List[str] = [f"struct {uname} {{"]
        lines.append(f"    {disc_cpp} _d{{{disc_init}}};")
        for m in td.members:
            m_type = self._member_cpp_type(m, include_optional=False)
            m_init = self._member_default_init(m)
            lines.append(f"    {m_type} {safe_ident(m.name)}{{{'' if m_init == '{}' else m_init}}};")

        lines.append("")
        lines.append(f'    static constexpr const char* dss_type_name() noexcept {{ return "{td.fq_name}"; }}')
        lines.append(f"    static constexpr bool XCDR1_OPTIONAL = {str(self.xcdr1_optional).lower()};")
        lines.append("    static constexpr size_t KEY_COUNT = 0u;")
        lines.append("    static constexpr size_t COND_COUNT = 0u;")

        for m in td.members:
            m_type = self._member_cpp_type(m, include_optional=False)
            if m.case_discriminators:
                cval = m.case_discriminators[0]
                d_expr = f"static_cast<{disc_cpp}>({cval})" if is_enum_disc else str(cval)
                lines.append(f"    void set_{safe_ident(m.name)}(const {m_type}& v) {{ _d = {d_expr}; this->{safe_ident(m.name)} = v; }}")

        fallback_mem: Optional[MemberDesc] = None
        for m in td.members:
            if m.is_default_case:
                fallback_mem = m
        if fallback_mem is None and td.members:
            fallback_mem = td.members[0]

        for fn_sig, op, disc_stmt in [
            (
                "void calculate_cdr_body_size(size_t& offset, size_t base_offset) const noexcept",
                "size",
                "::DSS::StaticCdr::size_prim<int32_t>(offset, base_offset);",
            ),
            (
                "void serialize_cdr_body(std::vector<uint8_t>& buf, size_t base_offset) const",
                "write",
                "::DSS::StaticCdr::write_prim<int32_t>(buf, static_cast<int32_t>(_d), base_offset);",
            ),
            (
                f"bool deserialize_cdr_body(const uint8_t* data, size_t {self._input_size}, size_t& offset, size_t base_offset)",
                "read",
                f"int32_t _raw_d = 0; if (!::DSS::StaticCdr::read_prim<int32_t>(data, {self._input_size}, offset, _raw_d, base_offset)) {{ return false; }} _d = static_cast<{disc_cpp}>(_raw_d);",
            ),
        ]:
            lines.append("")
            lines.append(f"    {fn_sig} {{")
            if op == "size":
                lines.append("        static_cast<void>(offset); static_cast<void>(base_offset);")
            elif op == "write":
                lines.append("        static_cast<void>(buf); static_cast<void>(base_offset);")
            else:
                lines.append(f"        static_cast<void>(data); static_cast<void>({self._input_size}); static_cast<void>(offset); static_cast<void>(base_offset);")
            lines.append(f"        {disc_stmt}")
            if td.members:
                lines.append("        switch (static_cast<int32_t>(_d)) {")
                emitted_cases: Set[int] = set()
                for m in td.members:
                    labels = [c for c in m.case_discriminators if c not in emitted_cases]
                    if not labels:
                        continue
                    for c in labels:
                        emitted_cases.add(c)
                        lines.append(f"            case {c}:")
                    lines.append("            {")
                    lines.extend(self._emit_field_cdr(m, f"this->{safe_ident(m.name)}", op, "                ", handle_optional=False))
                    lines.append("                break;")
                    lines.append("            }")
                if fallback_mem is not None:
                    lines.append("            default: {")
                    lines.extend(self._emit_field_cdr(fallback_mem, f"this->{safe_ident(fallback_mem.name)}", op, "                ", handle_optional=False))
                    lines.append("                break;")
                    lines.append("            }")
                lines.append("        }")
            if op == "read":
                lines.append("        return true;")
            lines.append("    }")

        lines.append("")
        lines.append("    size_t calculate_cdr_size() const noexcept {")
        lines.append("        size_t offset = ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE;")
        lines.append("        calculate_cdr_body_size(offset, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("        return offset;")
        lines.append("    }")
        lines.append("    std::vector<uint8_t> to_cdr_buffer() const {")
        lines.append("        std::vector<uint8_t> buf;")
        lines.append("        buf.reserve(calculate_cdr_size());")
        lines.append("        ::DSS::StaticCdr::write_header(buf);")
        lines.append("        serialize_cdr_body(buf, ::DSS::StaticCdr::ENCAPSULATION_HEADER_SIZE);")
        lines.append("        return buf;")
        lines.append("    }")
        lines.extend(self._emit_frame_reader(uname))
        lines.append("    std::vector<uint8_t> extract_composite_key_bytes() const { return {}; }")
        lines.append("    std::vector<uint8_t> extract_cond_slot_bytes(size_t) const { return {}; }")
        lines.append("};")
        return lines

    def generate_header(self, guard_name: str = "") -> str:
        out: List[str] = []
        if guard_name and not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", guard_name):
            raise ValueError("invalid header guard")

        out.extend([
            "",
            "// Auto-generated by dss_idl_gen.py",
            "// Generated C++17 types for the DSS little-endian shared-memory profile",
            "// DO NOT EDIT MANUALLY",
            "",
            "#include <array>",
            "#include <cstddef>",
            "#include <cstdint>",
            "#include <cstring>",
            "#include <limits>",
            "#include <stdexcept>",
            "#include <type_traits>",
            "#include <optional>",
            "#include <string>",
            "#include <string_view>",
            "#include <vector>",
            "#include <utility>",
            "",
            RUNTIME_HEADER.strip(),
            "",
        ])

        cur_ns: List[str] = []

        if self.reg.constants:
            out.append("// =============================================================================")
            out.append("// Constants")
            out.append("// =============================================================================")
            for c in self.reg.constants.values():
                cur_ns = self._switch_namespace(cur_ns, self._ns_list(c.scope), out)
                out.extend(self._emit_const(c))
            cur_ns = self._switch_namespace(cur_ns, [], out)
            out.append("")

        ordered = self._toposort_types()
        if ordered:
            out.append("// =============================================================================")
            out.append("// Types (Topologically Ordered)")
            out.append("// =============================================================================")
            for td in ordered:
                cur_ns = self._switch_namespace(cur_ns, self._ns_list(td.scope), out)
                # Preserve field names such as LargeListMetadata::size.
                # Only rename the generated reader parameter on collision.
                occupied = {safe_ident(m.name) for m in td.members}
                self._input_size = "size"
                if self._input_size in occupied:
                    self._input_size = "dss_input_size"
                    while self._input_size in occupied:
                        self._input_size += "_"
                if td.category == "ENUM":
                    out.extend(self._emit_enum(td))
                elif td.category == "TYPEDEF":
                    out.extend(self._emit_typedef(td))
                elif td.category == "STRUCT":
                    out.extend(self._emit_struct(td))
                elif td.category == "UNION":
                    out.extend(self._emit_union(td))
                out.append("")
            cur_ns = self._switch_namespace(cur_ns, [], out)

        body = "\n".join(out).rstrip()
        if not guard_name:
            # Stable across checkout paths and equivalent IDL/XML inputs.
            tag = hashlib.sha256(body.encode("utf-8")).hexdigest()[:24].upper()
            guard_name = f"DSS_GENERATED_{tag}_HPP"
        return f"#ifndef {guard_name}\n#define {guard_name}\n{body}\n\n#endif // {guard_name}\n"


# =============================================================================
# 4. CLI Entry Point
# =============================================================================

def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate standalone C++17 static types from IDL/XML for DSS SHM."
    )
    parser.add_argument(
        "inputs",
        nargs="+",
        type=Path,
        help="Input .idl/.xml files or directories containing schema files.",
    )
    parser.add_argument(
        "-o", "--output",
        type=Path,
        required=True,
        help="Output C++17 header file path (e.g., generated_types.hpp).",
    )
    parser.add_argument(
        "-I", "--include-dir",
        action="append",
        default=[],
        type=Path,
        help="Additional include search directory (may be specified multiple times).",
    )
    parser.add_argument(
        "--namespace-prefix",
        default="",
        help="Optional outer C++ namespace prefix (e.g., MyApp::StaticTypes).",
    )
    parser.add_argument(
        "--guard",
        default="",
        help="Override the content-based C++ header guard identifier.",
    )
    parser.add_argument(
        "--xcdr1-optional",
        action="store_true",
        help="Use the XCDR1 LE profile for FINAL structs and unions, with optional struct member headers. Default: DSS legacy presence byte.",
    )
    parser.add_argument(
        "--verbose", "-v",
        action="store_true",
        help="Print summary of parsed types and generated output.",
    )

    args = parser.parse_args(argv)
    reg = SchemaRegistry(include_dirs=args.include_dir)
    try:
        file_cnt = reg.load_inputs(args.inputs)
        gen = CppCodeGenerator(reg, namespace_prefix=args.namespace_prefix, xcdr1_optional=args.xcdr1_optional)
        header_code = gen.generate_header(guard_name=args.guard)
    except ValueError as exc:
        parser.error(str(exc))

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(header_code, encoding="utf-8", newline="\n")

    if args.verbose:
        cats = defaultdict(int)
        for td in reg.types.values():
            cats[td.category] += 1
        print(
            f"[dss_idl_gen] Parsed {file_cnt} file(s): "
            f"{cats['STRUCT']} struct(s), {cats['UNION']} union(s), "
            f"{cats['ENUM']} enum(s), {cats['TYPEDEF']} typedef(s), "
            f"{len(reg.constants)} const(s) -> {args.output}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
