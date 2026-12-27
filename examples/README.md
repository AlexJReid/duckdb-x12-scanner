# X12 SQL examples

Start the DuckDB CLI in the repository root and [load x12_scanner](../README.md#getting-started).
Run a script with `.read examples/ack_855.sql`. Each script runs independently
except for the exports, which use the invoice views.

## Working with segments

- **Opt-in SQL helpers**: run `PRAGMA x12_macros;` (or `SET x12_scanner_macros = true;`) to register `x12.dt`, `x12.nn`, `x12.num`, `x12.comp`, `x12.pair_any`, `x12.loops`, `x12.hl_tree`, `x12.parties`, `x12.entities`, and more in the `x12` schema without writing to your database file.
- **Empty elements**: pass `empty_as_null = true` to `read_x12` (or `x12_parse(content, tolerant, true)`), or use `x12.elem(elements, idx)` so empty `**` elements come back as `NULL` instead of `''`.
- **Transaction key**: `(filename, interchange_index, group_index, transaction_index)` uniquely identifies a transaction across files, interchanges, and groups.
- **Reconstructing loops**: use `x12.loops((SELECT * FROM x12_raw), 'IT1')` for flat repeating loops and `x12.hl_tree((SELECT * FROM read_x12('samples/ship_notice_856.edi')))` for `HL` hierarchies.
- **Qualifier/value pairs**: segments like `IT1`, `PO1`, and `LIN` carry pairs whose order varies by trading partner. Use `x12_pair(elements, start_idx, qualifier)` or `x12.pair_any(elements, start_idx, ['UP', 'EN', ...])` instead of hardcoding positions.

> The examples were drafted with generative AI.
