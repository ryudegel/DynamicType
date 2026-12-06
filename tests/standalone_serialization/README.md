# SHM-free legacy serialization baseline candidate
Owner requirement: evaluate actual type generation and serialization before shared-memory integration. No existing runtime implementation change. Exact legacy production baseline bea16edda4dfb84d2bf6e1eb0e42f9068dd909a9, source blob IDs and status in AGENTS. This standalone project compiles only the existing CTypeRegistry and CDynamicInstance sources; no Boost, dss_core, SHM, IPC, CDR dependency or DDS transport target. It has not been fully linked or run here. Syntax-only test passed with GCC14.2 and Clang17, original three public header blob hashes in header-syntax.log.
```sh
cmake -S tests/standalone_serialization -B build-legacy -DCMAKE_BUILD_TYPE=Release
cmake --build build-legacy
ctest --test-dir build-legacy --output-on-failure
# Local original IDL and fully qualified type, with adequate iterations:
./build-legacy/bench_legacy_serialization /local/UMAA 'Exact::Type' 1000
# For a type with a compatible octet sequence:
./build-legacy/bench_legacy_serialization /local/UMAA 'Exact::Type' 100 payload 10485760
```
Exact::Type and payload are placeholders, not claimed UMAA names. --smoke uses synthetic IDL, no claim of actual UMAA. Record source and original IDL SHA256, compiler/flags, environment, schema, data construction and raw CSV, separate parse/type creation from encode/decode, actual length, warmup, 5 repeated runs, clock overhead, and compare matched old/new options and legacy framing. Future extend data generator to nested/optional/union/array/sequence and static-generated samples; compare decoded values independently, direct byte equality only where wire semantics equivalent, no vendor or SHM claims. Public UMAA 6.0 archive location verified from https://www.auvsi.org/advocacy/advocacy-initiatives/unmanned-maritime-autonomy-architecture/ ; download failed, not imported. Need actual original inputs and associated license. No CI.
