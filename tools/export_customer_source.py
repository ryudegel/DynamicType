"""Create a new, independent C++ source tree. No repository checkout or network is required."""
from argparse import ArgumentParser
from pathlib import Path
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# Explicit selection keeps optional third-party sources, internal fixtures,
# cached schemas and in-tree build products out of the source distribution.
FILES = """
CMakeLists.txt
cmake/DssRelease.cmake
build_windows_dll.bat
main.cpp
bench.cpp
verify_all_rules.cpp
include/CDynamicInstance.h
include/CTypeRegistry.h
include/CShmEventBus.h
include/CShmRobustMutex.h
include/DssExport.h
include/DssShmDataStore.h
include/DssUdpIpcAndAgent.h
include/dss_c_api.h
src/CDynamicInstance.cpp
src/CTypeRegistry.cpp
src/CShmEventBus.cpp
src/CShmRobustMutex.cpp
src/DssShmDataStore.cpp
src/DssUdpIpcAndAgent.cpp
src/DssText.hpp
src/RegistryAccess.hpp
src/NativeMapping.cpp
src/NativeMapping.hpp
src/NativeTable.cpp
src/NativeTable.hpp
src/dss_c_api.cpp
tools/dss_idl_gen.py
tools/size_summary.py
tools/analyze_native.sh
tools/check_misra.py
tests/Sensor.idl
tests/Reading.idl
tests/c_api_test.cpp
tests/codec_cache_test.cpp
tests/decode_reuse_test.cpp
tests/direct_read_test.cpp
tests/registry_id_test.cpp
tests/cdr_boundary_test.cpp
tests/member_access_test.cpp
tests/codegen_limits.py
tests/ipc_native_test.cpp
tests/store_test.cpp
tests/size_benchmark.cpp
tests/typed_benchmark.hpp
tests/table_model_test.cpp
tests/table_recovery_test.cpp
docs/INDEPENDENT_BUILD.md
""".split()


def export(destination: Path) -> None:
    if destination.exists() or destination.is_symlink():
        raise FileExistsError(f"Choose a new output directory: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        staged = Path(temp) / "source"
        for rel in FILES:
            origin = ROOT / rel
            if not origin.is_file() or origin.resolve() != origin:
                raise ValueError(f"Missing or redirected source: {rel}")
            target = staged / ("README.md" if rel == "docs/INDEPENDENT_BUILD.md" else rel)
            target.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(origin, target)
        staged.rename(destination)
    print(f"Exported {len(FILES)} files to {destination}")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    export(parser.parse_args().destination)
