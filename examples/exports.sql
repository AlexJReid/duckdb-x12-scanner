-- Run invoice_810.sql first to create v_810_lines.
COPY (SELECT * FROM v_810_lines)
TO 'invoice_lines.parquet' (FORMAT PARQUET);

-- Export an X12 file as newline-delimited JSON (.ndjson).
COPY (SELECT * FROM read_x12('samples/orders.edi'))
TO 'orders.ndjson' (FORMAT JSON);
