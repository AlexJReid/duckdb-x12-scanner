# Agent notes

DuckDB extension for X12 EDI

## Layout

- `src/x12/` contains the reader. It pulls one segment per `Reader::next()` from any `ByteSource` (or zero-copy `std::string_view`), using a single-pass 16-byte SIMD scanner (SSE2 on x86-64, NEON on ARM64, scalar fallback elsewhere), and is independent of DuckDB.
- `src/duckdb/` contains the C++ extension entry point and SQL bindings. `read_x12` streams through DuckDB's filesystem with one file per thread, projection pushdown, and `ConstantVector` emission for unchanged envelope columns. `x12_parse` pre-reserves output vectors and returns `LIST<STRUCT>`, and `x12_pair` looks up qualifier/value pairs.
- `test/core_tests.cpp`: reader tests (envelope validation, strict/tolerant modes, chunk boundaries, Windows-1252 fallback, limits).
- `test/sql/` contains the SQLLogicTests that run through DuckDB's extension test runner.
- `bench/`, `scripts/bench.sh`: synthetic benchmark.

## Invariants

- Errors and warnings carry a stable code and position (`X12.ENVELOPE.SE_COUNT at segment 12 (SE01), byte 345`). **Never put X12 data values in a message.** The filename is fine.
- The C++ callbacks report failures through DuckDB's exception mechanism. Preserve stable parser diagnostics when reporting failures.
- Element text handed to DuckDB is valid UTF-8 because the reader falls back to Windows-1252 per element. Validate raw envelope fields when writing them to DuckDB.
- Envelope validation covers 4010/5010 ISA/GS/ST/SE/GE/IEA and TA1 rules. Change behaviour only on purpose, with a test.
- Fixtures are byte-exact (`.gitattributes` marks them `-text`).
- DuckDB's `build_loadable_extension` adds the metadata footer. Build and load the extension with matching DuckDB versions.

## Build and test

```sh
git clone --branch v2.0.1 --depth 1 https://github.com/duckdb/duckdb.git
git clone --branch v2.0-cyanoptera --depth 1 https://github.com/duckdb/extension-ci-tools.git
make GEN=ninja OVERRIDE_GIT_DESCRIBE=v2.0.1
make test_release
```

The extension artifact is `build/release/extension/x12_scanner/x12_scanner.duckdb_extension`.
The standalone parser tests use `build/check/<preset>`. The benchmark loads the
extension above by default. Set `DUCKDB_X12_EXTENSION` to benchmark a different
binary.

```sh
cmake --preset release && cmake --build --preset release && ctest --preset release
cmake --preset asan && cmake --build --preset asan
ctest --preset asan --timeout 60 -R '^core$'
```

On macOS, the `release` preset uses the default system compiler (Apple Clang). The `asan` preset prefers Homebrew LLVM (`/opt/homebrew/opt/llvm`) when no compiler is given because Apple Clang's ASan runtime deadlocks at startup on macOS 26. Put a timeout on any sanitizer run. Benchmarks must use the `release` preset. `scripts/bench.sh` refuses anything else.

Warnings are errors (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`, `/W4 /WX` on MSVC). CI (`.github/workflows/ci.yml`) builds through DuckDB’s distribution workflow and runs SQLLogicTests and Linux parser sanitizers.
