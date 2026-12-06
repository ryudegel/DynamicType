# Experimental DynamicType-owned dds-cdr adapter
Owner requested separate module repositories on 2026-12-05. This is a relocation of the existing experimental FINAL bridge, not a completed integration or production activation. Five source/test files preserved byte-for-byte from private dds-cdr d05af08e4d5a6ec12f95071221d7885cf354a5db. DynamicType original API baseline dd626f6ca699eb2ee8dffe7ff269cacf1f153063; intended pinned dds-cdr standalone test candidate 0e8fd72de87d635ce505be0d192a00d2cc86c8a5 (production identical to fb36e7d). Verify the actual local dependency SHA or exact source manifest before claiming pinned results.

No network fetching, vendoring, or changes to default DSS build, public ABI, SHM layout, existing CDR behavior or C/Python/C# bindings. Only consumers depend on the generic dds-cdr core. Future production linkage must place the CDR object code within the intended DSS shared library; do not expose core C++ types through the established public ABI or duplicate core symbols across linked objects. Do not activate this prototype by default.

Scope: caller must establish FINAL extensibility; frozen non-inherited struct with primitive scalars, UTF-8 strings and primitive arrays/sequences only. Reject unsupported types. Registry/schema lifetime and independent immutable input are caller contracts. Existing stage-and-publish implementation is not yet integrated with reusable workspace. Actual DSS field representation, padding, bit fidelity, raw legacy CDR, logical framing, allocation/alias contracts and old-vs-new performance require full validation. No zero-copy SHM claim.

Offline standalone opt-in build:
```sh
cmake -S adapters/dds_cdr -B build-adapter-layout -DCMAKE_BUILD_TYPE=Release
cmake --build build-adapter-layout
ctest --test-dir build-adapter-layout --output-on-failure
# Full experimental integration needs both complete local source trees:
cmake -S adapters/dds_cdr -B build-adapter -DDDS_CDR_SOURCE=/path/to/dds-cdr -DCMAKE_BUILD_TYPE=Release
cmake --build build-adapter --target test_layout test_final_adapter
ctest --test-dir build-adapter --output-on-failure
```
Status: layout test previously passed; full bridge and round-trip not yet compiled/executed with DSS. This move does not constitute that validation. No Actions or external transmission. Next: complete local exact snapshots, compile/test bridge, compare existing CDR_LE, extend schema metadata and reusable staging, large synthetic/actual UMAA differential testing.

## Post-relocation local verification (2026-12-05)
The relocated PrimitiveLayout.h and test_layout.cpp match original blobs cb176bee9989513e6b846ecc267482c277051d88 and 3055d461f1aa2eb3486f4d18d4483d04d8445c6e; relocated CMakeLists.txt matches tested d5cf58742a132eaa08d5b17efe1e28b70197d2fb. Actual GCC14.2/CMake local Release and ASan+UBSan builds, adapter_layout CTest 1/1 in both. No full DSS-linked adapter build or data round-trip performed; do not claim integration or performance. No Actions.

## 2026-12-06: Owner clarification — functional redesign allowed
The original goal is shared DDS-standard type/serialization technology across DSS and SMART DDS XTypes. DynamicType internal code, type/data storage and SHM implementation may be rewritten if equivalent required functions are retained and verified. Do not require permanent legacy layout or dual serialization engines. Preserve exact baseline bea16edda4dfb84d2bf6e1eb0e42f9068dd909a9 for functional and performance comparison. Evaluate reuse of dds-xtypes standard metadata/DynamicType/DynamicData and common dds_serialization without importing DDS transport or duplicating CDR/type models. Retain CRUD, key/cond/field search, dynamic/static interoperability, multiprocess consistency, crash recovery, notifications and supported bindings/codegen. Rewrite permission does not by itself authorize breaking public ABI/API or persisted SHM; document version/migration and seek approval before incompatible default rollout. Opt-in measured spike first, compare reuse/refactor/redesign, then integrate after framework validation. See private dds-cdr 50196f1036927ede8ec686e17639b204c058ec8d docs/integration/SHARED_TYPE_AND_DSS_REDESIGN.md. Existing bridge remains experimental. No production/test change, Actions, paid resources or external publication in this checkpoint.
