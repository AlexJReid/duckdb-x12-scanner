# X12 SQL Helpers

`x12_scanner` includes [scalar SQL macros](sql/scalars.sql) for decoding
individual X12 elements and table functions taking subqueries for summarizing
transactions, reconstructing loops and `HL` hierarchies, and extracting common
segments (`N1`, `NM1`, `REF`, `DTM`/`DTP`).

Both the scalar macros and table functions expand into native DuckDB query
plans during binding, so column projection pushdown, filter pushdown, parallel
execution, and out-of-core spilling apply automatically.

## Native functions

These functions and the [document inspection functions](#document-inspection)
are available immediately after `LOAD x12_scanner;`.

| Function | Result |
| --- | --- |
| `read_x12(path, tolerant = false, empty_as_null = false, max_transaction_bytes = 67108864)` | Streams one row per segment, including envelopes. Accepts a path, glob or list of either. The byte limit applies to each transaction or segment. |
| `x12_parse(content [, tolerant [, empty_as_null]])` | Returns a list of segment structs for a `VARCHAR` or `BLOB`. Both positional flags default to false. The byte limit is fixed at 64 MiB. |
| `x12_pair(elements, start_idx, qualifier)` | Returns the first matching value as `VARCHAR`, preserving empty strings and `NULL`. A missing qualifier returns `NULL`. |
| `x12_pair_any(elements, start_idx, qualifiers)` | Tries qualifiers in list order. For each qualifier, checks only its first occurrence. Returns the first non-empty value as `VARCHAR`, or `NULL` if none qualifies. |
| `x12_pairs(elements, start_idx)` | Returns a `MAP(VARCHAR, VARCHAR)`. Skips empty or null keys, keeps the first occurrence of each key and maps empty values to `NULL`. |
| `x12_loop_ordinal(starts, segment_index)` | Returns a `BIGINT` count of loop starts at or before the segment, including ties. Supply sorted ascending `UBIGINT[]` starts and a `UBIGINT` index. Returns zero before the first start. |

For both readers, `tolerant` turns recoverable envelope errors into warnings
and `empty_as_null` converts empty elements to SQL `NULL`. See the
[reader examples](README.md#usage) for file and column queries.

The three pair functions read alternating qualifiers and values from a
`VARCHAR[]` starting at the 1-based `start_idx`. They ignore a trailing
qualifier without a value. A start below 1 returns `NULL`.

```sql
SELECT x12_pair(['BP', '123', 'VP', '456'], 1, 'VP') AS vendor_id, -- 456
       x12_pair_any(['BP', '123', 'VP', '456'], 1, ['VP', 'BP']) AS preferred_id, -- 456
       x12_pairs(['BP', '123', 'VP', '456'], 1) AS ids,
       x12_loop_ordinal([3, 7, 7]::UBIGINT[], 7::UBIGINT) AS ordinal; -- 3
```

## Document inspection

Each inspection function accepts a single `VARCHAR` or `BLOB`
and returns `NULL` for SQL `NULL`. They use the reader directly without building
the list of segments returned by `x12_parse`.

| Function | Result |
| --- | --- |
| `x12_sniff(content)` | First ISA header as a struct with `element_separator`, `segment_terminator`, `component_separator`, `repetition_separator`, `version` (ISA12), `sender_id` and `receiver_id`. The repetition separator is `NULL` for 4010. |
| `x12_type(content)` | First ST01 as `VARCHAR`, or `NULL` when there is no ST, including TA1-only input. |
| `x12_count(content)` | `BIGINT` count across all interchanges including envelopes. Empty input returns zero. A parser error aborts the query with its code and position. |
| `x12_validate(content)` | Struct with `valid` and the first parser error's `code`, `segment`, `element`, `segment_index` and `byte_offset`. Error fields are `NULL` on success. Empty input fails with `X12.ENVELOPE.ISA_REQUIRED`. |

`x12_sniff` and `x12_type` stop at the requested segment and return `NULL` if
the reader fails before returning it. Later errors leave those results intact.
Use `x12_validate` to check the entire envelope structure under the reader's
strict rules and default 64 MiB limit. Segment and element indexes start at 1,
byte offsets at 0. An error without a specific element has a `NULL` element.
Trading-partner business rules are outside the scope of this check.

```sql
SELECT filename, result.code, result.segment_index, result.byte_offset
FROM (SELECT filename, x12_validate(content) AS result
      FROM read_blob('test/fixtures/*.edi'))
WHERE NOT result.valid;
```

## Opting in

The SQL macros and table functions in the `x12` schema are opt-in.

### Enable in a SQL session

```sql
LOAD x12_scanner;
PRAGMA x12_macros;
-- or:
SET x12_scanner_macros = true;
```

### Enable at CLI startup

```sh
duckdb -cmd "LOAD x12_scanner; PRAGMA x12_macros;"
```

### Scoping and catalogue guarantees

- Helpers register as temporary internal entries in the `system.x12` schema, so
  they work on `-readonly` databases and leave `.duckdb` files untouched.
- Enabling the helpers appends `system.x12` after `main` on `search_path`. Both
  schema-qualified calls (`x12.dt(...)`, `FROM x12.parties((SELECT * FROM x12_raw))`) and
  unqualified calls (`dt(...)`, `FROM parties((SELECT * FROM x12_raw))`) work, while user
  tables, views, and macros in `main` or `temp` always take precedence.
- Run `SET x12_scanner_macros = false;` to remove `system.x12` from the current
  session's `search_path`.
- Inspect all registered helpers and their descriptions with:

  ```sql
  SELECT function_name, function_type, parameters, description
  FROM duckdb_functions()
  WHERE schema_name = 'x12'
  ORDER BY function_type, function_name;
  ```

---

## Scalar macros

| Macro | Returns | Purpose |
| --- | --- | --- |
| `x12.elem(elements, idx)` | `VARCHAR` | 1-based element lookup normalizing `''` and out-of-range/`idx < 1` indices to `NULL` (even when `empty_as_null = false`). |
| `x12.num(val)` | `DECIMAL(18, 4)` | Parse an X12 `R` explicit-decimal numeric string (`'24.50'`, `'-3.125'`). Empty or malformed inputs return `NULL`. |
| `x12.n0(val)` | `BIGINT` | Parse an X12 `N0` integer (`CTT01`, `SE01`, counts). Empty or non-integer inputs return `NULL`. |
| `x12.nn(val)` | `DECIMAL(18, 2)` | Parse an X12 `N2` implied-2-decimal integer (`'29400'` $\rightarrow$ `294.00`, `'-1500'` $\rightarrow$ `-15.00`) using exact `DECIMAL` arithmetic. Rejects explicit decimals (`'12.5'` $\rightarrow$ `NULL`). |
| `x12.nn(val, scale)` | `DECIMAL(18, 4)` | Parse an X12 `Nn` implied-decimal integer with explicit `scale` (`0..9`). |
| `x12.dt(val)` | `DATE` | Parse an 8-digit `CCYYMMDD` (`D8`, `BIG01`) or 6-digit `YYMMDD` (`D6`, `ISA09`, `TA102`, legacy `GS04`) date. |
| `x12.dt_range(val)` | `STRUCT(start_date DATE, end_date DATE)` | Parse an `RD8`/`RD6` date range (`'20260409-20260410'`) or single `D8`/`D6` date (`start_date = end_date`). |
| `x12.tm(val)` | `TIME` | Parse an X12 `TM` time string (`HHMM`, `HHMMSS`, `HHMMSSD`, or `HHMMSSDD`). |
| `x12.comp(elem, sep := ':')` | `VARCHAR[]` | Split a composite element on `component_separator` (`'HC:99213'` $\rightarrow$ `['HC', '99213']`). |
| `x12.comp(elem, sep, idx)` | `VARCHAR` | Extract the 1-based sub-element from a composite element, returning `NULL` for empty sub-elements (`'HC:99213::25'`, `':'`, `3` $\rightarrow$ `NULL`). |
| `x12.rep(elem, rep_sep := '^')` | `VARCHAR[]` | Split a 5010 repeated element on `repetition_separator`. Safely returns `[elem]` when `rep_sep` is `NULL` (4010 interchanges). |
| `x12.pair_any(elements, start_idx, qualifiers)` | `VARCHAR` | Calls `x12_pair_any` with the same arguments and qualifier priority. |
| `x12.pairs(elements, start_idx := 1)` | `MAP(VARCHAR, VARCHAR)` | Calls `x12_pairs` with a default start of 1. Empty values become `NULL` and the first occurrence of each qualifier wins. |
| `x12.tx_key([filename,] interchange_index, group_index, transaction_index)` | `STRUCT` | Pack transaction envelope coordinates (3-arg or 4-arg) into a struct key. |

### Scalar examples

```sql
PRAGMA x12_macros;

SELECT
    x12.dt('260315')                                         AS isa_date,
    x12.dt_range('20260409-20260410')                        AS statement_period,
    x12.tm('14253075')                                       AS event_time,
    x12.nn('69300')                                          AS tds_total,
    x12.comp('HC:99213::25', ':', 2)                         AS cpt_code,
    x12.pair_any(['1', '12', 'EA', '24.50', '', 'VN', 'SKU-4410', 'UP', '012345678905'],
                 6, ['UP', 'EN', 'VN'])                      AS preferred_id,
    x12.pairs(['1', '12', 'EA', '24.50', '', 'VN', 'SKU-4410', 'UP', '012345678905'], 6)
                                                             AS all_ids;
```

---

## Table functions

Every table function takes a subquery over segment rows. The subquery can read
from `read_x12(...)`, `unnest(x12_parse(...))` (with or without a `filename`
column), a table, a view, or an exported Parquet file.

### `x12.transactions(rel)`

One row per `ST`..`SE` transaction (plus standalone `TA1` acknowledgements):
`filename`, `interchange_index`, `group_index`, `transaction_index`,
`sender_id`, `receiver_id`, `interchange_control`, `functional_id`,
`application_sender`, `application_receiver`, `group_control`, `version`,
`transaction_type`, `transaction_control`, `start_segment_index`,
`end_segment_index`, `segment_count`, `byte_offset`, and `warning_segments`.

```sql
SELECT filename, sender_id, transaction_type, version, segment_count
FROM x12.transactions((SELECT * FROM read_x12(['samples/*.edi', 'test/fixtures/ack_ta1.edi'])));
```

### `x12.warnings(rel)`

Unnests `warnings` across a tolerant scan with full envelope and byte-offset
context (`filename`, `interchange_index`, `group_index`, `transaction_index`,
`sender_id`, `receiver_id`, `interchange_control`, `group_control`,
`transaction_type`, `transaction_control`, `segment_index`, `byte_offset`,
`tag`, `warning`).

```sql
SELECT filename, segment_index, tag, warning
FROM x12.warnings((SELECT * FROM read_x12('test/fixtures/warn_855_ge_control.edi', tolerant = true)));
```

### `x12.loops(rel, start_tag, stop_tags => ['CTT', 'TDS', 'SE'], include_start => false, transaction_key => NULL)`

Reconstructs flat repeating loops (`PO1`, `IT1`, `LIN`, `LX`, `CLP`, `ENT`,
etc.). Preserves all columns of `rel` and appends a 1-based `loop_index` per
transaction, excluding header segments before the first `start_tag` and
summary/trailer segments from `stop_tags` onward.

Set `include_start => true` to append `loop_start_index`, the original
`segment_index` of the opening segment. If the input already has a non-null
key unique to each transaction across all files, pass its column name with
`transaction_key => '_tx_id'` to partition by that key alone. Reused keys
will combine unrelated transactions. The default uses the envelope indices
and filename when present. With a supplied key and the reader's non-null
`UBIGINT` segment indices, the helper sorts the start indices within each
transaction and uses binary search to find the current loop. Segment indices
may have gaps and the input may arrive out of order.

Each loop retains all its child segments. For example, a single 855 PO1 line
can have several ACKs. Use `any_value` for fields on the single PO1 segment.
Keep each ACK's status, quantity, unit, date qualifier and date together in
segment order. Only sum quantities when they are additive and share a unit.

```sql
SELECT
    transaction_control,
    loop_index,
    any_value(x12.pair_any(elements, 6, ['UP', 'VP', 'VN'])) FILTER (WHERE tag = 'PO1') AS sku,
    any_value(x12.num(elements[2]))                          FILTER (WHERE tag = 'PO1') AS qty,
    any_value(x12.num(elements[4]))                          FILTER (WHERE tag = 'PO1') AS unit_price,
    string_agg(x12.elem(elements, 5), ' ' ORDER BY segment_index) FILTER (WHERE tag = 'PID') AS description
FROM x12.loops((SELECT * FROM read_x12('samples/orders.edi')), 'PO1')
GROUP BY transaction_control, loop_index
ORDER BY loop_index;
```

### `x12.hl_tree(rel)`

Unrolls universal X12 `HL` hierarchies (`HL01` ID, `HL02` parent ID, `HL03`
level code, `HL04` child code — shared by 856 ASNs, 837 claims, 270/271
eligibility, and 276/277 claim status). Preserves all columns of `rel` inside
the `HL` region and appends `hl_loop`, `hl_id`, `parent_hl_id`, `level_code`,
`child_code`, `depth`, `hl_path` (`VARCHAR[]`), and `level_path` (`VARCHAR[]`),
with cycle and duplicate-ID protection.

```sql
SELECT segment_index, tag, hl_id, parent_hl_id, level_code, depth, hl_path, level_path
FROM x12.hl_tree((SELECT * FROM read_x12('samples/ship_notice_856.edi')));
```

### `x12.parties(rel)`

Extracts universal `N1` party and address blocks (`N1` + contiguous
`N2`/`N3`/`N4`/`PER`/`REF`) across 810, 850, 855, 856, 820, 832, 204, 210, and
214 transactions. Stops each `N1` block as soon as a non-`N1`-child segment
appears so detail-level segments are never misattributed to header parties, and
supports both `N3*line1*line2` and two-segment `N3*line1` / `N3*line2` layouts.

Columns: `filename`, `interchange_index`, `group_index`, `transaction_index`,
`transaction_type`, `transaction_control`, `party_loop`, `segment_index`,
`role_code`, `name`, `id_qualifier`, `party_id`, `additional_name`, `address_1`,
`address_2`, `city`, `state`, `postal_code`, `country`, `contact_function`,
`contact_name`.

### `x12.entities(rel)`

Extracts universal `NM1` healthcare and insurance entity blocks (`NM1` +
contiguous `N2`/`N3`/`N4`/`PER`/`REF`/`DMG`/`PRV`) across 837, 835, 270/271,
and 276/277 transactions.

Columns: `filename`, `interchange_index`, `group_index`, `transaction_index`,
`transaction_type`, `transaction_control`, `entity_loop`, `segment_index`,
`role_code`, `entity_type`, `last_or_org_name`, `first_name`, `middle_name`,
`name_prefix`, `name_suffix`, `id_qualifier`, `entity_id`, `address_1`,
`address_2`, `city`, `state`, `postal_code`, `country`.

```sql
SELECT interchange_index, entity_loop, role_code, entity_type,
       last_or_org_name, first_name, id_qualifier, entity_id
FROM x12.entities((SELECT * FROM read_x12('test/fixtures/claims_837_multi.edi')));
```

### `x12.refs(rel)`

Extracts universal `REF` reference identification segments (`filename`,
`interchange_index`, `group_index`, `transaction_index`, `transaction_type`,
`transaction_control`, `segment_index`, `qualifier`, `reference_id`,
`description`, `extra`).

### `x12.dates(rel)`

Extracts and decodes both `DTM` (supply chain/finance) and `DTP`
(healthcare/insurance, supporting `D8`, `D6`, `RD8`, `RD6`, `DT`, and `TM`
format qualifiers) into normalized date/time columns: `filename`,
`interchange_index`, `group_index`, `transaction_index`, `transaction_type`,
`transaction_control`, `segment_index`, `tag`, `qualifier`, `format_qualifier`,
`raw_value`, `start_date`, `end_date`, `time_value`, `time_code`.

```sql
SELECT interchange_index, qualifier, format_qualifier, start_date, end_date
FROM x12.dates((SELECT * FROM read_x12('test/fixtures/claims_837_multi.edi')));
```
