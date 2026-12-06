# DSS-owned schema binding and index metadata evidence
Base DynamicType fb680623fe25e743b305fd9d6110ad1748fc006c, CDR dependency 3116c130d0750d710c3efa55a7385593f0c95092. Source snapshot assembled from exact two public DSS headers (see original log and AGENTS), not full runtime. Archive 4828 bytes SHA256 7c2df659a95fdc5e665fa2f2b4b5c5ff4d2c34679bd5117b777546d12725a0a1, Git blob 3a61433ebbb1feb85fe6f48de483cc707afd7397. Extract tar -xJf originals.tar.xz; sha256sum -c SHA256SUMS.txt. Replay in full pinned checkout, using local CDR checkout only:
```sh
cmake -G Ninja -S modules/index_metadata -B build-index -DDSS_INDEX_METADATA_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-index
ctest --test-dir build-index -V
cmake -G Ninja -S adapters/dds_cdr/schema_binding -B build-binding -DDSS_SCHEMA_BINDING_TESTS=ON -DDDS_CDR_SOURCE=/local/dds-cdr -DCMAKE_BUILD_TYPE=Release
cmake --build build-binding
ctest --test-dir build-binding -V
# Repeat each in clean build dirs with Clang and Debug:
# -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Debug
# '-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer'
```
Actual Release and sanitizer 1/1 index + 1/1 binding in each configuration; binding rerun after adding unbounded/representation checks. No actual linked DSS runtime or parser/SHM validation; no old/new performance. Independent index target includes only existing descriptor header and C++ stdlib, no CDR. Plan adapter must receive independently validated standard FINAL metadata and matching consumer slot views; no new type model, no default activation. Tested new blobs:
1caa3fa39fb7b51f3153c7082959cdcec7531a86  modules/index_metadata/IndexMetadata.h
c8b6df199e9b39b8df5c32c3089f2b5322ce6026  modules/index_metadata/test_index_metadata.cpp
9b47d09a5bbd4efca26ccf9286645ad70d4b1fd8  modules/index_metadata/CMakeLists.txt
46895cd440986cbe2c9967e54a3cd37826165028  adapters/dds_cdr/FinalSchemaBinding.h
7e5de11d3fea00b9c0db2246fb45e81105d5ef57  adapters/dds_cdr/test_schema_binding.cpp
47a32f485d93ef460f3730730151243b7cf1653b  adapters/dds_cdr/schema_binding/CMakeLists.txt
3a61433ebbb1feb85fe6f48de483cc707afd7397  evidence/phase2-schema-binding/20261206/originals.tar.xz
