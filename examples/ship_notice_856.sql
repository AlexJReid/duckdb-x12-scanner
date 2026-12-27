PRAGMA x12_macros;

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
