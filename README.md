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
- **Build Parquet or JSON datasets.** DuckDB is a Swiss Army knife! It can map, aggregate, clean, format, export... and that is not even scratching the surface. Map elements to named, typed columns, perhaps with views for ease of use, and export the result with `COPY`. For example, after creating the [810 invoice views](#810-invoice) below, export one row per invoice line item to Parquet, or dump an X12 file straight to `.ndjson`:

  ```sql
  COPY (SELECT * FROM v_810_lines)
  TO 'invoice_lines.parquet' (FORMAT PARQUET);

  COPY (SELECT * FROM read_x12('samples/orders.edi'))
  TO 'orders.ndjson' (FORMAT JSON);
  ```

More examples [below](#example-views-and-queries).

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

SELECT segment_index, tag, elements
FROM read_x12('samples/orders.edi')
LIMIT 5;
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

SELECT segment_index, tag, elements
FROM read_x12('samples/orders.edi')
LIMIT 5;
```

## Which extension should I use?

`x12_scanner` works at the segment level across X12 transaction sets. Its
low-level table function, `read_x12`, uses a single-pass 16-byte SIMD scanner
(ARM64 NEON, x86-64 SSE2, scalar fallback) to stream segment rows in parallel
across files with projection pushdown and strict envelope validation. In the
128-file segment-count benchmark, it ran about 58 times faster than the community
`x12` extension. See [vs. community `x12`](#vs-community-x12). The business context comes from the
SQL views and helper macros you write for each transaction set and trading
partner. The [invoice views below](#810-invoice) show how to turn those rows
into headers, line items, and charges.

The community `x12` extension handles lookups such as the first transaction
type, delimiters, segment count, or elements from a particular segment in a
column of X12 or UN-EDIFACT text. It can run alongside `x12_scanner` in the same
DuckDB session. [Community `x12`](https://duckdb.org/community_extensions/extensions/x12)

For X12 835 remittances, `oxedi` provides ready-made tables for claims,
services, payments, and adjustments, and can write 835 files.
[Community `oxedi`](https://duckdb.org/community_extensions/extensions/oxedi)

## Usage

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

These examples enable the built-in `x12` SQL helpers ([MACROS.md](MACROS.md))
to build views over common transaction sets.

> The examples were drafted with generative AI.

A few conventions make SQL on top of flat segments much cleaner:

- **Opt-in SQL helpers**: run `PRAGMA x12_macros;` (or `SET x12_scanner_macros = true;`) to register `x12.dt`, `x12.nn`, `x12.num`, `x12.comp`, `x12.pair_any`, `x12.loops`, `x12.hl_tree`, `x12.parties`, `x12.entities`, and more in the `x12` schema without writing to your database file.
- **Empty elements**: pass `empty_as_null = true` to `read_x12` (or `x12_parse(content, tolerant, true)`), or use `x12.elem(elements, idx)` so empty `**` elements come back as `NULL` instead of `''`.
- **Transaction key**: `(filename, interchange_index, group_index, transaction_index)` uniquely identifies a transaction across files, interchanges, and groups.
- **Reconstructing loops**: use `x12.loops((SELECT * FROM x12_raw), 'IT1')` for flat repeating loops and `x12.hl_tree((SELECT * FROM read_x12('samples/ship_notice_856.edi')))` for `HL` hierarchies.
- **Qualifier/value pairs**: segments like `IT1`, `PO1`, and `LIN` carry pairs whose order varies by trading partner; use `x12_pair(elements, start_idx, qualifier)` or `x12.pair_any(elements, start_idx, ['UP', 'EN', ...])` instead of hardcoding positions.

### Staging view

Enable the `x12` helpers and create this view before running the invoice example.

```sql
PRAGMA x12_macros;

-- Point downstream views at read_x12 with a path or glob.
CREATE OR REPLACE VIEW x12_raw AS
SELECT * FROM read_x12('test/fixtures/invoice_810_legacy.edi', empty_as_null = true);
```

### 810 Invoice

`TDS01` and `SAC05` are implied-2-decimal (`N2`) integers (`47740` is `477.40`), decoded as exact `DECIMAL(18, 2)` values with `x12.nn(...)`.

```sql
-- One row per invoice (BIG, ITD, N1, TDS, CTT).
-- Ensure you've run PRAGMA x12_macros and CREATE OR REPLACE VIEW x12_raw first.
CREATE OR REPLACE VIEW v_810_headers AS
SELECT
    filename,
    interchange_index,
    group_index,
    transaction_index,
    sender_id,
    receiver_id,
    transaction_control,
    version,
    any_value(x12.dt(elements[1])) FILTER (WHERE tag = 'BIG') AS invoice_date,
    any_value(elements[2])         FILTER (WHERE tag = 'BIG') AS invoice_number,
    any_value(x12.dt(elements[3])) FILTER (WHERE tag = 'BIG') AS po_date,
    any_value(elements[4])         FILTER (WHERE tag = 'BIG') AS po_number,
    any_value(elements[7])         FILTER (WHERE tag = 'BIG') AS transaction_code,
    any_value(elements[12])        FILTER (WHERE tag = 'ITD') AS payment_terms,
    any_value(elements[2])         FILTER (WHERE tag = 'N1' AND elements[1] IN ('BT', 'BS', 'BY')) AS buyer_name,
    any_value(elements[4])         FILTER (WHERE tag = 'N1' AND elements[1] IN ('BT', 'BS', 'BY')) AS buyer_id,
    any_value(elements[2])         FILTER (WHERE tag = 'N1' AND elements[1] IN ('SE', 'RI', 'VN')) AS seller_name,
    any_value(x12.nn(elements[1])) FILTER (WHERE tag = 'TDS') AS invoice_total,
    any_value(x12.n0(elements[1])) FILTER (WHERE tag = 'CTT') AS reported_line_count
FROM x12_raw
WHERE transaction_type = '810'
  AND transaction_index IS NOT NULL
GROUP BY ALL;

-- One row per line item (IT1 and any PID descriptions in its loop).
CREATE OR REPLACE VIEW v_810_lines AS
SELECT
    filename,
    interchange_index,
    group_index,
    transaction_index,
    transaction_control,
    loop_index AS line_loop,
    any_value(elements[1])                                           FILTER (WHERE tag = 'IT1') AS line_id,
    any_value(x12.num(elements[2]))                                  FILTER (WHERE tag = 'IT1') AS qty_invoiced,
    any_value(elements[3])                                           FILTER (WHERE tag = 'IT1') AS uom,
    any_value(x12.num(elements[4]))                                  FILTER (WHERE tag = 'IT1') AS unit_price,
    any_value(x12_pair(elements, 6, 'VN'))                           FILTER (WHERE tag = 'IT1') AS vendor_sku,
    any_value(x12.pair_any(elements, 6, ['UP', 'EN', 'SK', 'BP']))   FILTER (WHERE tag = 'IT1') AS item_code,
    string_agg(elements[5], ' ' ORDER BY segment_index)              FILTER (WHERE tag = 'PID') AS description
FROM x12.loops((SELECT * FROM x12_raw), 'IT1')
WHERE transaction_type = '810'
GROUP BY filename, interchange_index, group_index, transaction_index, transaction_control, line_loop;

-- Charges and allowances (SAC): 'C' = charge, 'A' = allowance.
CREATE OR REPLACE VIEW v_810_charges AS
SELECT
    filename,
    interchange_index,
    group_index,
    transaction_index,
    transaction_control,
    segment_index,
    elements[1] AS indicator,
    elements[2] AS service_code,
    CASE elements[1]
        WHEN 'A' THEN -x12.nn(elements[5])
        ELSE           x12.nn(elements[5])
    END AS signed_amount,
    elements[15] AS description
FROM x12_raw
WHERE transaction_type = '810'
  AND tag = 'SAC';

-- Reconcile line totals + charges against TDS.
WITH line_totals AS (
    SELECT filename, interchange_index, group_index, transaction_index,
           COUNT(*) AS actual_lines,
           SUM(qty_invoiced * unit_price) AS lines_subtotal
    FROM v_810_lines
    GROUP BY ALL
),
charge_totals AS (
    SELECT filename, interchange_index, group_index, transaction_index,
           SUM(signed_amount) AS net_charges
    FROM v_810_charges
    GROUP BY ALL
)
SELECT
    h.invoice_number,
    h.po_number,
    h.invoice_date,
    h.invoice_total,
    COALESCE(l.lines_subtotal, 0) AS lines_subtotal,
    COALESCE(c.net_charges, 0)    AS net_charges,
    ROUND(COALESCE(l.lines_subtotal, 0) + COALESCE(c.net_charges, 0) - h.invoice_total, 2) AS variance,
    h.reported_line_count,
    l.actual_lines
FROM v_810_headers h
LEFT JOIN line_totals   l USING (filename, interchange_index, group_index, transaction_index)
LEFT JOIN charge_totals c USING (filename, interchange_index, group_index, transaction_index);
```

### Reusable patterns for other sets

```sql
-- Parties and addresses (N1/N2/N3/N4/PER) across 810, 850, 855, 856, 832, etc.
SELECT party_loop, role_code, name, party_id, address_1, city, state, postal_code
FROM x12.parties((SELECT * FROM read_x12('samples/orders.edi')));

-- 855 PO acknowledgement line status (one row per PO1, an ordered list of ACKs).
-- ACK tuples preserve status, quantity, unit, and qualified date. ACK04=068 means
-- scheduled ship; other qualifiers can convey other dates. Only sum ACK02 when
-- quantities are additive and in the same unit. The total can include backorders.
WITH x12_855 AS (
    SELECT * FROM read_x12('test/fixtures/split_ack_855.edi', empty_as_null = true)
),
headers AS (
    SELECT filename, interchange_index, group_index, transaction_index,
           any_value(elements[3]) FILTER (WHERE tag = 'BAK') AS po_number
    FROM x12_855
    WHERE transaction_type = '855'
    GROUP BY filename, interchange_index, group_index, transaction_index
),
lines AS (
    SELECT
        filename, interchange_index, group_index, transaction_index, transaction_control,
        loop_index,
        any_value(x12.elem(elements, 1)) FILTER (WHERE tag = 'PO1') AS line_id,
        any_value(x12.pair_any(elements, 6, ['UP', 'VP', 'VN'])) FILTER (WHERE tag = 'PO1') AS sku,
        any_value(x12.num(elements[2])) FILTER (WHERE tag = 'PO1') AS qty_ordered,
        count(*) FILTER (WHERE tag = 'ACK') AS ack_count,
        sum(x12.num(elements[2])) FILTER (WHERE tag = 'ACK') AS reported_ack_qty,
        list(struct_pack(status := x12.elem(elements, 1),
                         quantity := x12.num(elements[2]),
                         uom := x12.elem(elements, 3),
                         date_qualifier := x12.elem(elements, 4),
                         ack_date := x12.dt(elements[5]))
             ORDER BY segment_index) FILTER (WHERE tag = 'ACK') AS acknowledgements
    FROM x12.loops((SELECT * FROM x12_855), 'PO1')
    WHERE transaction_type = '855'
    GROUP BY filename, interchange_index, group_index, transaction_index, transaction_control, loop_index
)
SELECT l.*, h.po_number
FROM lines l
JOIN headers h USING (filename, interchange_index, group_index, transaction_index)
ORDER BY filename, interchange_index, group_index, transaction_index, loop_index;

-- 856 ASN hierarchy (HL01 node ID, HL02 parent ID, HL03 level: S/O/P/I, plus hl_path and level_path).
SELECT
    filename, interchange_index, group_index, transaction_index,
    hl_id, parent_hl_id, level_code, depth, hl_path, level_path,
    any_value(elements[1])                 FILTER (WHERE tag = 'PRF') AS po_number,
    any_value(elements[2])                 FILTER (WHERE tag = 'MAN' AND elements[1] = 'GM') AS sscc_18,
    any_value(x12_pair(elements, 2, 'UP')) FILTER (WHERE tag = 'LIN') AS upc,
    any_value(x12.num(elements[2]))        FILTER (WHERE tag = 'SN1') AS qty_shipped
FROM x12.hl_tree((SELECT * FROM read_x12('samples/ship_notice_856.edi', empty_as_null = true)))
WHERE transaction_type = '856'
GROUP BY ALL;

-- Split composite elements or extract a 1-based sub-element with component_separator.
SELECT
    x12.comp(elements[1], component_separator)    AS sub_elements,
    x12.comp(elements[1], component_separator, 2) AS procedure_code
FROM read_x12('test/fixtures/claims_837_multi.edi')
WHERE tag = 'SV1';

-- Audit envelope/encoding warnings in tolerant mode.
SELECT filename, sender_id, transaction_type, segment_index, tag, warning
FROM x12.warnings((SELECT * FROM read_x12('test/fixtures/warn_855_ge_control.edi', tolerant = true)));

-- Export an X12 file as newline-delimited JSON (.ndjson).
COPY (SELECT * FROM read_x12('samples/orders.edi'))
TO 'orders.ndjson' (FORMAT JSON);
```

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
128 MB file). Community `x12` is a better fit when you need UN-EDIFACT support
or header-only delimiter sniffing on an existing `VARCHAR` column
(`x12_delimiters` across the 10,000 in-memory docs took 0.003 s, as it only
inspects the ISA prefix).

### Run it on your machine

```sh
# Defaults: 256 MB per file, 4 files
scripts/bench.sh

# Smaller run: 64 MB per file, 3 files
scripts/bench.sh 64 3

# Many-file run: 16 MB per file, 128 files
scripts/bench.sh 16 128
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
