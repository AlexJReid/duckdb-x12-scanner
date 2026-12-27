# X12 document inspection benchmarks

Run `scripts/bench.sh 128 4` from the repository root with a release build.
This runs the file benchmarks and all four document inspection functions.
For a side-by-side comparison, install the community extension once in the
matching DuckDB version with `INSTALL x12 FROM community;`, then run

```sh
scripts/bench.sh --vs-x12 128 4
```

The comparison uses the same in-memory `VARCHAR` column for both extensions.
The first workload uses one file of the requested size. The second uses
10,000 synthetic 855 documents with distinct interchange control numbers.
The file count controls the parallel file scan only.

Each query checks every row against the expected value with `bool_and`.
The runner verifies the result once, then reports the fastest of three
executions in milliseconds, including SQL planning and aggregation.
Reading files and preparing the temporary tables happen outside the timer.

## Sample release run

DuckDB 2.0.1, macOS arm64, 8 cores, Apple Clang 17, local scanner build
with the inspection functions and community `x12` at `3390c59`.

| Scanner | Community | 128 MB (ms) | 10,000 × 2,334 bytes (ms) |
|---|---|---:|---:|
| `x12_sniff` | `x12_delimiters` | 0.281 vs 7.122 | 3.087 vs 3.297 |
| `x12_type` | `x12_transaction_type` | 0.198 vs 1,460.993 | 3.263 vs 239.578 |
| `x12_count` | `x12_segment_count` | 114.839 vs 1,421.250 | 23.574 vs 238.816 |
| `x12_validate` | — | 115.018 | 24.612 |

- Header queries extract the element separator. The two structs have different fields.
- `x12_type` returns ST01 as soon as it reaches the first `ST`. In the 128 MB
  document, that's the third segment, immediately after `ISA` and `GS`. The
  scanner skips the remaining 5.85 million segments, including the trailers.
  This early exit explains the roughly 7,377× speedup for this lookup. The
  ratio says little about full-document parsing speed. Sub-millisecond timings
  also include fixed query overhead.
- Counts include all segments for the scanner and only transaction segments
  for community `x12`. The generator emits one ISA, GS, GE and IEA per document,
  so the expected counts differ by four.
- `x12_validate` checks envelope structure through the end of each valid document
  and reports the first error on invalid input. Community `x12` has no equivalent
  validation function, so the table shows only scanner timings for this row.
