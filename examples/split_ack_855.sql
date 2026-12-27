PRAGMA x12_macros;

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
