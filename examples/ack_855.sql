-- Sum quantities in the same unit per line. Missing statuses yield NULL,
-- so a rejected line (IR) has NULL in both quantity columns.
PRAGMA x12_macros;

CREATE OR REPLACE TEMP VIEW ack_raw AS
SELECT * FROM read_x12('test/fixtures/order_ack_855.edi');

SELECT
    loop_index,
    any_value(x12_pair(elements, 6, 'VP'))
        FILTER (WHERE tag = 'PO1') AS sku,
    sum(x12.num(elements[2]))
        FILTER (WHERE tag = 'ACK' AND elements[1] = 'IA') AS accepted,
    sum(x12.num(elements[2]))
        FILTER (WHERE tag = 'ACK' AND elements[1] = 'IB') AS backordered
FROM x12.loops((SELECT * FROM ack_raw), 'PO1')
GROUP BY filename, interchange_index, group_index,
         transaction_index, loop_index
ORDER BY filename, interchange_index, group_index, transaction_index, loop_index;
