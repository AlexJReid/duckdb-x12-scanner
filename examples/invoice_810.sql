PRAGMA x12_macros;

-- Point downstream views at read_x12 with a path or glob.
CREATE OR REPLACE VIEW x12_raw AS
SELECT * FROM read_x12('test/fixtures/invoice_810_legacy.edi', empty_as_null = true);

-- TDS01 and SAC05 use two implied decimal places. x12.nn converts 47740 to 477.40.
-- One row per invoice (BIG, ITD, N1, TDS, CTT).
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
