# UMAA source fixture intake (2026-12-06)
Owner supplied archive through ChatGPT Library, not a public repository addition.
- Filename: umaa-6.0-idl-with-exp-services.zip
- Library file: libfile_defbb288539c819195e51181a34a5347
- Original bytes: 720878
- SHA256: 15e71e24df4663e8b4891c461f0e37823bce5087f0b5d5a52667f3c25cb56d08
- ZIP CRC test passed. 734 regular file entries: 594 IDL, 139 Markdown, 1 LICENSE; total uncompressed bytes 1469350.
- All 594 IDLs decoded as UTF-8 with optional BOM. Lexical scan strips block/line comments, then counts files containing tokens: struct 587, string 382, sequence 40, enum 20, union 17, typedef 6, bracket array syntax 1. Annotation occurrences/files: key 739/381, optional 453/180, nested 222/205. No cond annotation observed in this scan. These are lexical counts, not parser/semantic conformance or complete grammar coverage.
- 1705 include references (278 unique target strings), all matched archive-root or including-file-relative paths by lexical normalization. This is not compiler/preprocessor validation.
- LICENSE is UMAA IDL Software Terms of Use; preserve original terms, do not assume unrestricted redistribution. Do not add original archive/IDL content to repository or externally transmit without rights review.
## Test gate
Use exact local archive as external fixture, verify SHA256 before extraction. Keep generic type/parser/serialization testing independent of SHM, Boost, DDS vendor/transport; actual UMAA and synthetic exhaustive XTypes tests separate. Test parser acceptance, static/dynamic generation, semantic and where valid byte-level equivalence, size and serialization/deserialization performance against immutable legacy baseline. Exercise actual supported nested/optional/union/sequence definitions in type-only tests; do not assert payload sizes from lexical counts. Build and measure actual CDynamicInstance after exact legacy implementation source available; existing harness syntax-only. Current intake is archive integrity and lexical analysis only, no parser/runtime/benchmark execution. Original ZIP retained in Library; no source archive redistribution. No CI/paid resources.
