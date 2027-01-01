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
