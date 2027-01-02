"""Check that generated index metadata never silently drops @cond fields."""
from pathlib import Path
import subprocess
import sys
import tempfile

tool = Path(__file__).resolve().parents[1] / "tools" / "dss_idl_gen.py"
with tempfile.TemporaryDirectory(dir=sys.argv[1]) as folder:
    schema = Path(folder) / "Conditions.idl"
    for count in [4, 5]:
        header = Path(folder) / f"conditions{count}.hpp"
        fields = "".join(f" @cond long x{i};" for i in range(count))
        schema.write_text("struct Conditions { @key long id;" + fields + " };", encoding="utf-8")
        result = subprocess.run([sys.executable, str(tool), str(schema), "-o", str(header)],
                                capture_output=True, text=True, check=False)
        if count == 4:
            if result.returncode or "COND_COUNT = 4u" not in header.read_text(encoding="utf-8"):
                raise RuntimeError(f"four conditions rejected: {result.stderr}")
            if any(cast in header.read_text(encoding="utf-8") for cast in ("reinterpret_cast", "const_cast")):
                raise RuntimeError("unsafe cast in generated header")
        elif (not result.returncode or header.exists() or
              "at most four @cond" not in result.stderr):
            raise RuntimeError("fifth condition must fail before writing the header")
print("PASS code generation accepts 4 conditions and refuses 5")

# Verify both source forms and modes. Compile/run coverage for the generated
# optional fields is provided by the C++ integration tests.
with tempfile.TemporaryDirectory(dir=sys.argv[1]) as folder:
    def generate(text, suffix=".idl", strict=True, error=None):
        source = Path(folder) / ("MemberIds" + suffix)
        header = Path(folder) / "MemberIds.hpp"
        header.unlink(missing_ok=True)
        source.write_text(text, encoding="utf-8")
        args = [sys.executable, str(tool), str(source), "-o", str(header)]
        if strict:
            args.append("--xcdr1-optional")
        result = subprocess.run(args, capture_output=True, text=True, check=False, timeout=10)
        if error is not None:
            if result.returncode == 0 or header.exists() or error not in result.stderr:
                raise RuntimeError(f"expected rejection for {text}: {result.stderr}")
            return ""
        if result.returncode:
            raise RuntimeError(result.stderr)
        return header.read_text(encoding="utf-8")

    generate("enum Limits { Last = 2147483647, Reset = -2147483648, Next, End = 0x7fffffff };")
    for text in ("A = 2147483647, B", "A = 2147483648", "A = -2147483649"):
        generate("enum Bad {" + text + "};", error="int32 range")
    prefix = '<types><enum name="Limits"><enumerator name="Last" value="2147483647"/>'
    generate(prefix + '</enum></types>', ".xml")
    generate(prefix + '<enumerator name="Next"/></enum></types>', ".xml", error="int32 range")
    generate("const long C = 17; enum Mode { A=(-1), B=010, D=+9, E=C };")
    for invalid in ("", "2x", "NotAValue", "1+1", "09", "1 2"):
        generate("enum Bad { A = " + invalid + " };", error="enumerator")
        generate(prefix + f'<enumerator name="B" value="{invalid}"/></enum></types>',
                 ".xml", error="enumerator")
    direct = generate("struct Direct { @key long id; long value; @cond unsigned long zone; };")
    if "using DssIndexOwner = Direct;" not in direct or "return {2U};" not in direct:
        raise RuntimeError("expected condition offset after a required 32-bit prefix")
    for fields in ("long value; @key long id;", "@key long a; long v; @key long b;",
                   "@key long a; string v; @cond long b;", "@key long a; @cond short b;",
                   "@key long a; @optional long v; @cond long b;", "@key long a[2];",
                   "@key long a; long dss_indexed_frame;", "@key long a; long dss_key_into;",
                   "@key long a; long dss_prefix_size;", "@key long a; sequence<octet> dss_take_indexed;",
                   "@key long a; sequence<octet> dss_octets;"):
        if "using DssIndexOwner" in generate("struct Fallback {" + fields + "};"):
            raise RuntimeError("unsafe fixed index in " + fields)

    sample = "struct Item { @id(0x03) @key long id; @optional @id(value=7) long count; long seq; };"
    xml = ('<types><struct name="Item"><member name="id" type="long" key="true" id="3"/>'
           '<member name="count" type="long" optional="true"><annotate name="id" value="7"/></member>'
           '<member name="seq" type="long"/></struct></types>')
    idl_header = generate(sample)
    if generate(xml, ".xml") != idl_header:
        raise RuntimeError("XML/IDL member metadata differs")
    for line in ["MEMBER_ID_id = 3u", "MEMBER_ID_count = 7u", "MEMBER_ID_seq = 8u",
                 "XCDR1_OPTIONAL = true", "write_optional_header(buf, base_offset, MEMBER_ID_count"]:
        if line not in idl_header:
            raise RuntimeError(f"missing optional metadata or framing: {line}")
    legacy = generate(sample, strict=False)
    if "XCDR1_OPTIONAL = false" not in legacy or "write_optional_header(buf, base_offset, MEMBER_ID_count" in legacy:
        raise RuntimeError("default generator lost legacy presence-byte format")
    derived = generate("struct Parent { @id(40) long a; }; struct Derived : Parent { long b; };")
    if "MEMBER_ID_b = 41u" not in derived:
        raise RuntimeError("inherited IDs must precede implicit local IDs")
    for fields, error in [
        ("@key @optional long a;", "conflict"),
        ("long a; long a;", "duplicate"),
        ("@id(2) @id(3) long a;", "duplicate"),
        ("@id(0) long a; @id(0) long b;", "duplicate"),
        ("@id(4) long a; long b; @id(5) long c;", "duplicate"),
        ("@id(0x0fffc000) long a;", "range"),
        ("@id(0x0fffbfff) long a; long b;", "reserved"),
        ("@id(-1) long a;", "unsigned"),
        ("@id(2) long a, b;", "multiple"),
        ("@id() long a;", "expected"),
        ("@hashid long a;", "hashid"),
    ]:
        generate("struct Bad {" + fields + "};", error=error)
    generate("@autoid(HASH) struct Bad { long a; };", error="HASH")
    generate("struct Base { @id(5) long a; }; struct Bad : Base { @id(5) long b; };", error="duplicate")
    generate("struct Base { long a; }; struct Bad : Base { long a; };", error="duplicate")
    generate("@autoid(SEQUENTIAL) struct Valid { @key(false) @optional @id(0x0fffbfff) long a; };")
    generate(xml.replace('id="3"', 'id="7"'), ".xml", error="duplicate")
    generate(xml.replace('id="3"', 'id="3" optional="true"'), ".xml", error="conflict")
    generate(xml.replace('id="3"', 'hashid="key"'), ".xml", error="hashid")
    generate(xml.replace('name="Item"', 'name="Item" autoid="HASH"'), ".xml", error="HASH")
print("PASS explicit and implicit member IDs, legacy and XCDR1 optional profiles")
