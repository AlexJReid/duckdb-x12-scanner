# duckdb-x12-scanner

**Use DuckDB over X12 files.**

This extension lets you query X12 EDI straight from DuckDB. You get one row per segment, including envelopes. Query the elements directly with SQL or map them to typed columns and export the results to Parquet. On an Apple M4, a `count(*)` across 128 synthetic 855 files reads just over 2 GB in 0.26 seconds (~8 GB/s). See the [benchmarks](#benchmarks) for the full setup.

[X12](https://x12.org/) is a venerable EDI incumbent, dating back to the early 1980s (like the author of this repo), that still quietly moves a lot of money (unlike the author). It covers retail and supply chain paperwork (purchase orders, invoices, acknowledgements, ship notices: 850, 810, 855, 856), freight and logistics (load tenders, freight bills, shipment status: 204, 210, 214), healthcare (claims, remittances, eligibility: 837, 835, 270/271), and corporate banking/payments (820, 823). It looks like this:

```
ISA*00*          *00*          *ZZ*APEX_SUPPLY    *ZZ*NORTHSTAR_RET  *260315*1425*U*00401*000004201*0*P*:~
GS*PR*APEX_SUPPLY*NORTHSTAR_RET*20260315*1425*14*X*004010~
ST*855*0001~
BAK*00*AC*PO-90412*20260315~
PO1*1*12*EA*24.50**VP*SKU-4410~
ACK*IA*12*EA~
CTT*1~
SE*6*0001~
GE*1*14~
IEA*1*000004201~
```

As you can see, it's not going to win any prizes for beauty. It is much more palatable to use SQL to read these files.

![DuckDB CLI showing the first five X12 segments and a purchase order query returning SKUs and quantities](duckterminal.png)

## Use cases

- **Query EDI in place.** Read from X12 on your Data Lake (including any storage extensions you have loaded, i.e. s3://, az://). Pull SKUs and quantities from purchase orders, check which lines were backordered in an 855 acknowledgement, or inspect envelope warnings by trading partner.
- **Reconcile transactions.** Group segments into invoice headers, line items, and charges, then compare the calculated total with the total reported in `TDS`.
- **Build Parquet or JSON datasets.** Map elements to typed columns and export invoice lines to Parquet, or write every segment to newline-delimited JSON.

See the [SQL examples](#example-views-and-queries).

## Getting started

Run the query examples from the root of this checkout so the relative file paths resolve.

Install the extension from DuckDB's community repository:

```sql
INSTALL x12_scanner FROM community;
LOAD x12_scanner;
```

Alternatively, install the signed extension from this project's HTTPS
repository. It serves DuckDB 2.0.1 on Linux x64 and arm64, macOS arm64, and
Windows x64.

```sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY x12_repo WITH PREFIX 'https://alexjreid.github.io/duckdb-x12-scanner';
INSTALL AND LOAD x12_scanner FROM x12_repo;
```

In later sessions, set `allow_extension_repositories` as above and run
`LOAD x12_scanner FROM x12_repo;`.

For an offline install, extract the [signed repository archive](https://github.com/AlexJReid/duckdb-x12-scanner/releases/latest/download/x12-scanner-extension-repository.tar.gz)
and use the extracted directory's absolute path as the prefix.

For a direct local load of a [source build](#build), start the DuckDB CLI
with `-unsigned`:

```sh
duckdb -unsigned
```

```sql
LOAD './build/release/extension/x12_scanner/x12_scanner.duckdb_extension';
```

## Which extension should I use?

`x12_scanner` works at the segment level across X12 transaction sets. Its
low-level table function, `read_x12`, uses a single-pass 16-byte SIMD scanner
(ARM64 NEON, x86-64 SSE2, scalar fallback) to stream segment rows in parallel
across files with projection pushdown and strict envelope validation. In the
128-file segment-count benchmark, it ran about 58 times faster than the community
`x12` extension. See [vs. community `x12`](#vs-community-x12). The business context comes from the
SQL views and helper macros you write for each transaction set and trading
partner. The [invoice views](examples/invoice_810.sql) show how to turn those rows
into headers, line items, and charges.

The community `x12` extension handles lookups such as the first transaction
type, delimiters, segment count, or elements from a particular segment in a
column of X12 or UN-EDIFACT text. It can run alongside `x12_scanner` in the same
DuckDB session. [Community `x12`](https://duckdb.org/community_extensions/extensions/x12)

For X12 835 remittances, `oxedi` provides ready-made tables for claims,
services, payments, and adjustments, and can write 835 files.
[Community `oxedi`](https://duckdb.org/community_extensions/extensions/oxedi)

## Usage

The [SQL reference](MACROS.md#native-functions) covers all native functions,
including qualifier lookups (`x12_pair`, `x12_pair_any`, `x12_pairs`) and
`x12_loop_ordinal`, plus the optional `x12` schema.

For a `VARCHAR` or `BLOB` column, [inspect documents](MACROS.md#document-inspection)
with `x12_sniff` (ISA header), `x12_type` (first transaction), `x12_count` (all
segments) or `x12_validate` (first envelope error). These functions are available
as soon as you load the extension.

```sql
-- A path, a list of paths, /dev/stdin, or s3:// and https:// with httpfs loaded.
SELECT transaction_control, elements[7] AS sku, elements[2]::INT AS qty
FROM read_x12('samples/orders.edi')
WHERE tag = 'PO1';

-- read_x12 also accepts globs directly, including in a list of paths.
SELECT filename, tag, elements
FROM read_x12('samples/*.edi');

-- For X12 content in a BLOB or VARCHAR column, x12_parse returns a list of segment structs.
-- Here read_blob supplies the BLOB column.
SELECT f.filename, s.tag, s.elements
FROM read_blob('samples/*.edi') f, unnest(x12_parse(f.content)) AS u(s);
```

Every row carries its envelope (interchange, group and transaction indexes, control numbers, sender, receiver, version) next to `segment_index`, `byte_offset`, `tag` and `elements`. `elements[1]` is element 01, which is the one nice thing about 1-based lists.

Envelopes are checked strictly: counts, control numbers, nesting. `tolerant = true` lets mismatched trailers through as `warnings` instead, and `empty_as_null = true` maps empty elements (`**`) to `NULL` instead of `''`. Text that isn't UTF-8 is read as Windows-1252 and flagged. Errors give a code and a position, never the data.

The default size limit is 64 MiB per transaction or segment. Set the named
`max_transaction_bytes` option on `read_x12` to change it. `x12_parse` accepts
`VARCHAR` or `BLOB` and uses the default limit, with `tolerant` and
`empty_as_null` as its second and third positional arguments.

`x12_scanner` also ships an opt-in library of SQL helpers in the `x12` schema:
scalar macros for X12 dates, times, implied decimals, composites, and qualifier
pairs, plus table functions taking subqueries for loop and `HL` reconstruction,
transaction summaries, warnings, and universal segments (`N1`, `NM1`, `REF`,
`DTM`/`DTP`). DuckDB can push column projections down to `read_x12` where the
query allows it. Enable the helpers per session with
`PRAGMA x12_macros;` (or on load with `x12_scanner_macros = true`);
see [MACROS.md](MACROS.md) for the full reference.

For example, decoding an invoice total (`TDS01`) takes just
`x12.nn(elements[1]) AS invoice_total`. Without the macro, each query would
need to trim the value, check that it is an integer, and scale it by `0.01`
using exact decimal arithmetic.

## Example views and queries

[Run these SQL scripts](examples/) from the repository root after loading the extension.

- **855 acknowledgements** – [Total accepted and backordered quantities per order line](examples/ack_855.sql) or [keep every status, quantity and date for split acknowledgements](examples/split_ack_855.sql).
- **810 invoices** – [Reconcile line items and charges against the invoice total](examples/invoice_810.sql).
- **856 ship notices** – [Trace items through the shipment, order and pack hierarchy](examples/ship_notice_856.sql).
- **Other queries** – [Find parties and addresses](examples/parties.sql), [extract 837 procedure codes](examples/claims_837.sql) or [audit warnings](examples/warnings.sql).
- **Exports** – [Write invoice lines to Parquet and raw segments to NDJSON](examples/exports.sql).

## Build

The extension uses DuckDB's C++ extension toolchain. From this checkout, build
with CMake 3.24 or later, Ninja, Make, Python 3, and a C++20 compiler.
Use DuckDB 2.0.1 to load the build below. The two clones are local build dependencies.

```sh
git clone --branch v2.0.1 --depth 1 https://github.com/duckdb/duckdb.git
git clone --branch v2.0-cyanoptera --depth 1 https://github.com/duckdb/extension-ci-tools.git
make GEN=ninja OVERRIDE_GIT_DESCRIBE=v2.0.1
make test_release
```

The build produces `build/release/extension/x12_scanner/x12_scanner.duckdb_extension`, which
you can load with `duckdb -unsigned`. Set `DUCKDB_SRCDIR` and `CI_TOOLS_DIR`
on the Make command line to use existing checkouts. DuckDB's test runner reads
the SQLLogicTests in `test/sql/`. If you have a `build/release` directory
from the old standalone build, move it aside before running Make.

For VS Code with clangd, run `make editor GEN=ninja` after cloning the two
dependencies above. This configures the compile database without building DuckDB.

The standalone CMake presets build the parser tests in `build/check/<preset>`.

```sh
cmake --preset release && cmake --build --preset release && ctest --preset release
```

On macOS, the standalone release preset defaults to Apple Clang. The `asan`
preset builds the parser with ASan and UBSan and prefers Homebrew LLVM when
available. Run sanitizer tests with a timeout:

```sh
cmake --preset asan && cmake --build --preset asan
ctest --preset asan --timeout 60 -R '^core$'
```

## Benchmarks

The scanner uses a single-pass 16-byte SIMD delimiter and validation loop (SSE2
on x86-64, NEON on ARM64, with a scalar fallback elsewhere), emits constant
vectors for unchanged envelope columns in `read_x12`, and parses in-memory
inputs zero-copy in `x12_parse`.

Synthetic 855 files, DuckDB 2.0.1. Times are the fastest of three runs from warm OS page cache and exclude fixture generation.

Apple M4 (10 cores, 16 GB), AppleClang 17.0.0 release build. Four 128 MB files (`scripts/bench.sh 128 4`), 5,849,824 segments each.

| query | seconds | MB/s | M segments/s |
|---|---:|---:|---:|
| `count(*)`, one file | 0.090 | 1424 | 65.1 |
| tag + elements, one file | 0.207 | 618 | 28.2 |
| wide, one file | 0.313 | 408 | 18.7 |
| PO1 line items, one file | 0.208 | 617 | 28.2 |
| `count(*)`, 4 files in parallel | 0.103 | 4993 | 228.2 |
| `x12_parse` over `read_blob`, one file | 0.180 | 713 | 32.6 |

`scripts/bench.sh 16 128` (128 × 16 MB, 2.05 GB, 94.0M segments): `count(*)` took
0.258 s, 7,951 MB/s (365.0M segments/s), about 5.6× the single-file rate.

Apple M2 (8 cores, 16 GB), AppleClang 17.0.0 release build. Same files.

| query | seconds | MB/s | M segments/s |
|---|---:|---:|---:|
| `count(*)`, one file | 0.128 | 997 | 45.6 |
| tag + elements, one file | 0.284 | 450 | 20.6 |
| wide, one file | 0.412 | 311 | 14.2 |
| PO1 line items, one file | 0.282 | 453 | 20.7 |
| `count(*)`, 4 files in parallel | 0.136 | 3756 | 171.7 |
| `x12_parse` over `read_blob`, one file | 0.258 | 496 | 22.7 |

128 × 16 MB: `count(*)` took 0.420 s, 4,876 MB/s (223.8M segments/s), about 4.9× the single-file rate.

### GitHub Actions runners

Four 128 MB files (5,849,824 segments each, `scripts/bench.sh 128 4`) on the
four release builds:

- **`linux_amd64`** (`ubuntu-24.04`): Intel Xeon Platinum 8370C, 4 cores, GCC 13.3.0
- **`linux_arm64`** (`ubuntu-24.04-arm`): ARM64, 4 cores, GCC 13.3.0
- **`osx_arm64`** (`macos-15`): Apple M1 (virtual), 3 cores, AppleClang 17.0.0
- **`windows_amd64`** (`windows-2025`): AMD EPYC 7763, 4 cores, MSVC 19.52

| query | `linux_amd64` | `linux_arm64` | `osx_arm64` | `windows_amd64` |
|---|---:|---:|---:|---:|
| `count(*)`, one file | 0.160 s · 799 MB/s | 0.179 s · 715 MB/s | 0.169 s · 758 MB/s | 0.300 s · 427 MB/s |
| tag + elements, one file | 0.682 s · 188 MB/s | 0.565 s · 227 MB/s | 0.372 s · 344 MB/s | 0.700 s · 183 MB/s |
| wide, one file | 0.851 s · 150 MB/s | 0.725 s · 177 MB/s | 0.555 s · 231 MB/s | 1.140 s · 112 MB/s |
| PO1 line items, one file | 0.636 s · 201 MB/s | 0.576 s · 222 MB/s | 0.403 s · 318 MB/s | 0.774 s · 165 MB/s |
| `count(*)`, 4 files in parallel | 0.389 s · 1,318 MB/s | 0.180 s · 2,840 MB/s | 0.445 s · 1,150 MB/s | 0.476 s · 1,076 MB/s |
| `x12_parse` over `read_blob`, one file | 1.156 s · 111 MB/s | 0.920 s · 139 MB/s | 1.149 s · 111 MB/s | 1.099 s · 116 MB/s |

Peak throughput on `linux_arm64` is 129.8M segments/s (3.98× single-file across 4
cores); `osx_arm64` runs 4 files across 3 cores in two waves.

### vs. community `x12`

Overlapping operations on the same synthetic 855 workloads: Apple M2 (8 cores,
16 GB), DuckDB 2.0.1, `x12_scanner` `v0.0.19` (`osx_arm64` release binary) vs.
community `x12` (`3390c59`), warm OS page cache, fastest of three runs.

| workload | `x12_scanner` (`v0.0.19`) | community `x12` (`3390c59`) | speedup |
|---|---:|---:|---:|
| count segments, 1 × 128 MB file (5.85M segs) | 0.134 s · 956 MB/s | 1.526 s · 84 MB/s | 11.4× |
| count segments, 4 × 128 MB files (512 MB) | 0.144 s · 3,555 MB/s | 5.997 s · 85 MB/s | 41.6× |
| count segments, 128 × 16 MB files (2.05 GB) | 0.409 s · 5,003 MB/s | 23.810 s · 86 MB/s | 58.2× |
| count segments, 128 MB in-memory `VARCHAR` (`x12_parse`) | 0.261 s · 490 MB/s | 1.464 s · 87 MB/s | 5.6× |
| count segments, 10,000 × 2.4 KB in-memory docs (23.8 MB) | 0.066 s · 359 MB/s | 0.245 s · 97 MB/s | 3.7× |
| first transaction type, 1 × 128 MB file | 0.0003 s (streaming `LIMIT 1`) | 1.500 s · 85 MB/s | ~5,000× |
| extract `PO1` elements, 1 × 128 MB file | 0.257 s · 498 MB/s (all 1.75M `PO1`s) | 2.190 s · 58 MB/s (1 segment) | 8.5× |

`x12_scanner` combines a 16-byte SIMD scanner (ARM64 NEON / x86-64 SSE2),
streaming I/O with early stop on `LIMIT`, one-file-per-thread parallelism, and
zero-copy parsing in `x12_parse` — even though `x12_parse` materializes full
segment/element structs and validates envelopes while `x12_segment_count` only
counts transaction segments (`read_x12` also counts the 4 envelope segments per
file; filtering to transaction segments only took 0.140 s / 914 MB/s on one
128 MB file).

The large speedup for first-transaction lookup comes from stopping early.
The file query above uses `LIMIT 1`. In the [in-memory benchmarks](bench/),
`x12_type` stops at the first `ST` and leaves the rest of the document unchecked.
For a full envelope check, use `x12_validate`. Community `x12` has no equivalent
validation function.

### Run it on your machine

```sh
# Defaults: 256 MB per file, 4 files
scripts/bench.sh

# Smaller run: 64 MB per file, 3 files
scripts/bench.sh 64 3

# Many-file run: 16 MB per file, 128 files
scripts/bench.sh 16 128

# Compare with an installed community x12 extension (in-memory inspection only)
scripts/bench.sh --vs-x12 128
```

Build the release extension first as shown above. The benchmark script
downloads DuckDB 2.0.1's shared library into `third_party/libduckdb/` if needed,
builds the benchmark executable, and generates synthetic 855 files. Set
`DUCKDB_X12_EXTENSION` to benchmark another compatible release binary.

DuckDB's reusable GitHub Actions workflow builds the extension and runs the
SQLLogicTests. The benchmark job uses the Linux x86-64 release binary on pushes
to `main` and pull requests that trigger CI. To benchmark all four release
platforms, run the workflow manually with `bench` enabled. Results appear in the
GitHub Actions run summary.

## References

- [x12.org](https://x12.org/): ASC X12 standards body, transaction set directories, and implementation guides.
- [CMS Electronic Billing & EDI](https://www.cms.gov/medicare/coding-billing/electronic-billing): US healthcare EDI guidance (837, 835, 270/271, 276/277).
- [WEDI](https://www.wedi.org/): Workgroup for Electronic Data Interchange (healthcare EDI standards and implementation workgroups).
- [ASC X12 on Wikipedia](https://en.wikipedia.org/wiki/ASC_X12): quick overview of transaction sets and envelope structure.

## Licence

MIT. Copyright (c) 2026 Alex Reid.
