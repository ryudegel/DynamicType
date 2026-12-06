# Early runtime comparison candidate
Baseline DynamicType f0ab7e7294096a0bcffc5bd92877ad9ca2dbd88b; dds-cdr 07fe7c197abe2f221fa7be645e63e7f0f223eca3; dds-xtypes 7a195d17f13b46fe88b371d74c3c74a6b34ed4d2. This optional consumer benchmark is intentionally not dependent on SHM, Boost, transport or vendor SDK.
```sh
cmake -G Ninja -S tests/standalone_serialization -B build-fixture -DDSS_COMPARE_FIXTURE_ONLY=ON -DDDS_CDR_SOURCE=/local/dds-cdr -DCMAKE_BUILD_TYPE=Release
cmake --build build-fixture
ctest --test-dir build-fixture -V
# Complete pinned source checkouts required; not yet linked/executed here:
cmake -G Ninja -S tests/standalone_serialization -B build-runtime -DDSS_RUNTIME_COMPARE=ON -DDSS_COMPARE_XTYPES=ON -DDDS_CDR_SOURCE=/local/dds-cdr -DDDS_XTYPES_SOURCE=/local/dds-xtypes -DCMAKE_BUILD_TYPE=Release
cmake --build build-runtime
ctest --test-dir build-runtime -V
./build-runtime/bench_runtime_compare 10000 > runtime.csv
```
Use pinned matching sources, CPU affinity and repeated runs. Fixture only is tested; DSS branch syntax-only; XTypes branch not compiled; no real-runtime timings. For sanitizer fixture use clang++ with -fsanitize=address,undefined -fno-omit-frame-pointer in CMAKE_CXX_FLAGS. Common decode fresh writeback includes creation and setter cost; compare same lifecycle before final performance claims. The source fixture is synthetic; actual UMAA and bulk/nested coverage remain pending. Archive SHA256 61ef94882eac7c169c22fbcdd9eb8aa79d381d45c955b0b3a49771aa0f153396.
Source blobs:
ce6466c952d18f07b9f28593b07b6f6e59988403  tests/standalone_serialization/CMakeLists.txt
ae618dc10e07227880ec0cbd99cd2de0c820beaf  tests/standalone_serialization/RuntimeCompareFixture.h
732dcde691efded6e7b2120e993e6941844f81b3  tests/standalone_serialization/bench_runtime_compare.cpp
436731c6993583ccbb5df62c5ce113921fc9363c  tests/standalone_serialization/test_runtime_compare_fixture.cpp
Exact legacy header dependencies: 6c12a4a7993582543684b6e7938965453521d401 CDynamicInstance.h; 391ddc393d617db5517a1e814bb281004c0e2589 CTypeRegistry.h; 9a85fd7d93e37bc609f5b1cb01cb0240f0921e37 DssExport.h; 46895cd440986cbe2c9967e54a3cd37826165028 FinalSchemaBinding.h.
