-- Generic X12 table macros registered in the `x12` schema on LOAD.
-- Every table macro accepts a table or view name (`rel`) produced from `read_x12` or `unnest(x12_parse(...))`.

-- Summarize one row per ST..SE transaction (plus standalone TA1 acknowledgements) across a segment relation
CREATE MACRO transactions(rel) AS TABLE
    WITH base AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.* EXCLUDE (_default_fn)
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE transaction_index IS NOT NULL OR tag = 'TA1'
    )
    SELECT
        _fn AS filename,
        interchange_index,
        group_index,
        transaction_index,
        any_value(sender_id) AS sender_id,
        any_value(receiver_id) AS receiver_id,
        any_value(interchange_control) AS interchange_control,
        any_value(functional_id) AS functional_id,
        any_value(application_sender) AS application_sender,
        any_value(application_receiver) AS application_receiver,
        any_value(group_control) AS group_control,
        any_value(version) AS version,
        COALESCE(any_value(transaction_type), any_value(tag)) AS transaction_type,
        any_value(transaction_control) AS transaction_control,
        min(segment_index) AS start_segment_index,
        max(segment_index) AS end_segment_index,
        count(*) AS segment_count,
        min(byte_offset) AS byte_offset,
        count_if(len(warnings) > 0) AS warning_segments
    FROM base
    GROUP BY
        _fn,
        interchange_index,
        group_index,
        transaction_index,
        CASE WHEN transaction_index IS NULL THEN segment_index ELSE 0 END
    ORDER BY
        filename NULLS FIRST,
        interchange_index,
        group_index NULLS FIRST,
        transaction_index NULLS FIRST,
        start_segment_index;

-- Unnest envelope and text encoding warnings across a segment relation with segment and byte context
CREATE MACRO warnings(rel) AS TABLE
    WITH base AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.* EXCLUDE (_default_fn)
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE len(warnings) > 0
    )
    SELECT
        s._fn AS filename,
        s.interchange_index,
        s.group_index,
        s.transaction_index,
        s.sender_id,
        s.receiver_id,
        s.interchange_control,
        s.group_control,
        s.transaction_type,
        s.transaction_control,
        s.segment_index,
        s.byte_offset,
        s.tag,
        u.warning
    FROM base s, unnest(s.warnings) AS u(warning)
    ORDER BY filename NULLS FIRST, s.segment_index;

-- Assign a 1-based loop_index to repeating segment loops starting at start_tag and stopping before stop_tags
CREATE MACRO loops(rel, start_tag, stop_tags := ['CTT', 'TDS', 'SE']) AS TABLE
    WITH scoped AS (
        SELECT
            *,
            SUM(CASE WHEN tag = start_tag THEN 1 ELSE 0 END) OVER (
                PARTITION BY COLUMNS(lambda c: c IN ('filename', 'interchange_index', 'group_index', 'transaction_index'))
                ORDER BY segment_index
            ) AS loop_index,
            SUM(CASE WHEN tag <> start_tag AND list_contains(stop_tags, tag) THEN 1 ELSE 0 END) OVER (
                PARTITION BY COLUMNS(lambda c: c IN ('filename', 'interchange_index', 'group_index', 'transaction_index'))
                ORDER BY segment_index
            ) AS _in_stop
        FROM query_table(rel)
        WHERE transaction_index IS NOT NULL
    )
    SELECT * EXCLUDE (_in_stop)
    FROM scoped
    WHERE loop_index > 0 AND _in_stop = 0;

-- Unroll universal X12 HL hierarchies (856, 837, 270/271, 277) with depth, hl_path, and level_path on every segment
CREATE MACRO hl_tree(rel) AS TABLE
    WITH RECURSIVE scoped AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.* EXCLUDE (_default_fn),
            SUM(CASE WHEN b.tag = 'HL' THEN 1 ELSE 0 END) OVER (
                PARTITION BY [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1],
                             b.interchange_index, b.group_index, b.transaction_index
                ORDER BY b.segment_index
            ) AS hl_loop,
            SUM(CASE WHEN b.tag IN ('CTT', 'SE') THEN 1 ELSE 0 END) OVER (
                PARTITION BY [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1],
                             b.interchange_index, b.group_index, b.transaction_index
                ORDER BY b.segment_index
            ) AS _in_trailer
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE b.transaction_index IS NOT NULL
    ),
    raw_nodes AS (
        SELECT
            _fn,
            interchange_index,
            group_index,
            transaction_index,
            hl_loop,
            x12.elem(elements, 1) AS hl_id,
            x12.elem(elements, 2) AS parent_hl_id,
            x12.elem(elements, 3) AS level_code,
            x12.elem(elements, 4) AS child_code
        FROM scoped
        WHERE tag = 'HL' AND _in_trailer = 0
    ),
    unique_parents AS (
        SELECT *
        FROM raw_nodes
        WHERE hl_id IS NOT NULL
        QUALIFY row_number() OVER (
            PARTITION BY _fn, interchange_index, group_index, transaction_index, hl_id
            ORDER BY hl_loop
        ) = 1
    ),
    tree AS (
        SELECT
            n._fn,
            n.interchange_index,
            n.group_index,
            n.transaction_index,
            n.hl_loop,
            n.hl_id,
            n.parent_hl_id,
            n.level_code,
            n.child_code,
            1 AS depth,
            [COALESCE(n.hl_id, '')] AS hl_path,
            [COALESCE(n.level_code, '')] AS level_path
        FROM raw_nodes n
        WHERE n.parent_hl_id IS NULL
           OR n.parent_hl_id = n.hl_id
           OR NOT EXISTS (
               SELECT 1
               FROM unique_parents p
               WHERE p._fn IS NOT DISTINCT FROM n._fn
                 AND p.interchange_index = n.interchange_index
                 AND p.group_index = n.group_index
                 AND p.transaction_index = n.transaction_index
                 AND p.hl_id = n.parent_hl_id
           )
        UNION ALL
        SELECT
            c._fn,
            c.interchange_index,
            c.group_index,
            c.transaction_index,
            c.hl_loop,
            c.hl_id,
            c.parent_hl_id,
            c.level_code,
            c.child_code,
            t.depth + 1 AS depth,
            list_append(t.hl_path, COALESCE(c.hl_id, '')) AS hl_path,
            list_append(t.level_path, COALESCE(c.level_code, '')) AS level_path
        FROM raw_nodes c
        JOIN unique_parents p
          ON c._fn IS NOT DISTINCT FROM p._fn
         AND c.interchange_index = p.interchange_index
         AND c.group_index = p.group_index
         AND c.transaction_index = p.transaction_index
         AND c.parent_hl_id = p.hl_id
         AND c.parent_hl_id <> COALESCE(c.hl_id, '')
        JOIN tree t
          ON p._fn IS NOT DISTINCT FROM t._fn
         AND p.interchange_index = t.interchange_index
         AND p.group_index = t.group_index
         AND p.transaction_index = t.transaction_index
         AND p.hl_loop = t.hl_loop
        WHERE t.depth < 32
          AND (c.hl_id IS NULL OR NOT list_contains(t.hl_path, c.hl_id))
    )
    SELECT
        s.* EXCLUDE (_fn, hl_loop, _in_trailer),
        s.hl_loop,
        t.hl_id,
        t.parent_hl_id,
        t.level_code,
        t.child_code,
        t.depth,
        t.hl_path,
        t.level_path
    FROM scoped s
    LEFT JOIN tree t
      ON s._fn IS NOT DISTINCT FROM t._fn
     AND s.interchange_index = t.interchange_index
     AND s.group_index = t.group_index
     AND s.transaction_index = t.transaction_index
     AND s.hl_loop = t.hl_loop
    WHERE s.hl_loop > 0 AND s._in_trailer = 0
    ORDER BY s._fn NULLS FIRST, s.segment_index;

-- Extract universal N1/N2/N3/N4/PER party and address blocks across supply-chain and financial transaction sets
CREATE MACRO parties(rel) AS TABLE
    WITH blocks AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.interchange_index,
            b.group_index,
            b.transaction_index,
            b.transaction_type,
            b.transaction_control,
            b.segment_index,
            b.tag,
            b.elements,
            SUM(CASE WHEN b.tag NOT IN ('N2', 'N3', 'N4', 'REF', 'PER') THEN 1 ELSE 0 END) OVER (
                PARTITION BY [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1],
                             b.interchange_index, b.group_index, b.transaction_index
                ORDER BY b.segment_index
            ) AS _block_id
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE b.transaction_index IS NOT NULL
    ),
    grouped AS (
        SELECT
            _fn AS filename,
            interchange_index,
            group_index,
            transaction_index,
            any_value(transaction_type) AS transaction_type,
            any_value(transaction_control) AS transaction_control,
            min(segment_index) AS segment_index,
            first(tag ORDER BY segment_index) AS _anchor_tag,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N1') AS role_code,
            first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'N1') AS name,
            first(x12.elem(elements, 3) ORDER BY segment_index) FILTER (WHERE tag = 'N1') AS id_qualifier,
            first(x12.elem(elements, 4) ORDER BY segment_index) FILTER (WHERE tag = 'N1') AS party_id,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N2') AS additional_name,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3') AS address_1,
            COALESCE(
                first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'N3'),
                (list(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3'))[2]
            ) AS address_2,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS city,
            first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS state,
            first(x12.elem(elements, 3) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS postal_code,
            first(x12.elem(elements, 4) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS country,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'PER') AS contact_function,
            first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'PER') AS contact_name
        FROM blocks
        GROUP BY _fn, interchange_index, group_index, transaction_index, _block_id
    )
    SELECT
        filename,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        row_number() OVER (
            PARTITION BY filename, interchange_index, group_index, transaction_index
            ORDER BY segment_index
        ) AS party_loop,
        segment_index,
        role_code,
        name,
        id_qualifier,
        party_id,
        additional_name,
        address_1,
        address_2,
        city,
        state,
        postal_code,
        country,
        contact_function,
        contact_name
    FROM grouped
    WHERE _anchor_tag = 'N1'
    ORDER BY filename NULLS FIRST, segment_index;

-- Extract universal NM1/N3/N4 healthcare and insurance entity blocks across 837, 835, 270/271, and 276/277 sets
CREATE MACRO entities(rel) AS TABLE
    WITH blocks AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.interchange_index,
            b.group_index,
            b.transaction_index,
            b.transaction_type,
            b.transaction_control,
            b.segment_index,
            b.tag,
            b.elements,
            SUM(CASE WHEN b.tag NOT IN ('N2', 'N3', 'N4', 'REF', 'PER', 'DMG', 'PRV') THEN 1 ELSE 0 END) OVER (
                PARTITION BY [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1],
                             b.interchange_index, b.group_index, b.transaction_index
                ORDER BY b.segment_index
            ) AS _block_id
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE b.transaction_index IS NOT NULL
    ),
    grouped AS (
        SELECT
            _fn AS filename,
            interchange_index,
            group_index,
            transaction_index,
            any_value(transaction_type) AS transaction_type,
            any_value(transaction_control) AS transaction_control,
            min(segment_index) AS segment_index,
            first(tag ORDER BY segment_index) AS _anchor_tag,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS role_code,
            first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS entity_type,
            first(x12.elem(elements, 3) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS last_or_org_name,
            first(x12.elem(elements, 4) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS first_name,
            first(x12.elem(elements, 5) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS middle_name,
            first(x12.elem(elements, 6) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS name_prefix,
            first(x12.elem(elements, 7) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS name_suffix,
            first(x12.elem(elements, 8) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS id_qualifier,
            first(x12.elem(elements, 9) ORDER BY segment_index) FILTER (WHERE tag = 'NM1') AS entity_id,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3') AS address_1,
            COALESCE(
                first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'N3'),
                (list(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3'))[2]
            ) AS address_2,
            first(x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS city,
            first(x12.elem(elements, 2) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS state,
            first(x12.elem(elements, 3) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS postal_code,
            first(x12.elem(elements, 4) ORDER BY segment_index) FILTER (WHERE tag = 'N4') AS country
        FROM blocks
        GROUP BY _fn, interchange_index, group_index, transaction_index, _block_id
    )
    SELECT
        filename,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        row_number() OVER (
            PARTITION BY filename, interchange_index, group_index, transaction_index
            ORDER BY segment_index
        ) AS entity_loop,
        segment_index,
        role_code,
        entity_type,
        last_or_org_name,
        first_name,
        middle_name,
        name_prefix,
        name_suffix,
        id_qualifier,
        entity_id,
        address_1,
        address_2,
        city,
        state,
        postal_code,
        country
    FROM grouped
    WHERE _anchor_tag = 'NM1'
    ORDER BY filename NULLS FIRST, segment_index;

-- Extract universal REF reference identification segments across transaction sets
CREATE MACRO refs(rel) AS TABLE
    WITH base AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.* EXCLUDE (_default_fn)
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE b.transaction_index IS NOT NULL AND b.tag = 'REF'
    )
    SELECT
        _fn AS filename,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        segment_index,
        x12.elem(elements, 1) AS qualifier,
        x12.elem(elements, 2) AS reference_id,
        x12.elem(elements, 3) AS description,
        x12.elem(elements, 4) AS extra
    FROM base
    ORDER BY filename NULLS FIRST, segment_index;

-- Extract and decode universal DTM and DTP date, time, and period segments across transaction sets
CREATE MACRO dates(rel) AS TABLE
    WITH base AS (
        SELECT
            [COLUMNS(lambda c: c IN ('filename', '_default_fn'))][1] AS _fn,
            b.* EXCLUDE (_default_fn)
        FROM (SELECT *, NULL::VARCHAR AS _default_fn FROM query_table(rel)) b
        WHERE b.transaction_index IS NOT NULL AND b.tag IN ('DTM', 'DTP')
    ),
    decoded AS (
        SELECT
            _fn AS filename,
            interchange_index,
            group_index,
            transaction_index,
            transaction_type,
            transaction_control,
            segment_index,
            tag,
            x12.elem(elements, 1) AS qualifier,
            CASE
                WHEN tag = 'DTP' THEN x12.elem(elements, 2)
                ELSE x12.elem(elements, 5)
            END AS format_qualifier,
            CASE
                WHEN tag = 'DTP' THEN x12.elem(elements, 3)
                ELSE COALESCE(x12.elem(elements, 2), x12.elem(elements, 6))
            END AS raw_value,
            CASE
                WHEN tag = 'DTP' THEN
                    CASE
                        WHEN x12.elem(elements, 2) = 'TM' THEN NULL::STRUCT(start_date DATE, end_date DATE)
                        WHEN x12.elem(elements, 2) = 'DT' AND length(trim(COALESCE(x12.elem(elements, 3), ''))) >= 8 THEN
                            x12.dt_range(substr(trim(x12.elem(elements, 3)), 1, 8))
                        ELSE x12.dt_range(x12.elem(elements, 3))
                    END
                WHEN x12.elem(elements, 2) IS NOT NULL THEN x12.dt_range(x12.elem(elements, 2))
                ELSE x12.dt_range(x12.elem(elements, 6))
            END AS _period,
            CASE
                WHEN tag = 'DTP' THEN
                    CASE
                        WHEN x12.elem(elements, 2) = 'TM' THEN x12.tm(x12.elem(elements, 3))
                        WHEN x12.elem(elements, 2) = 'DT' AND length(trim(COALESCE(x12.elem(elements, 3), ''))) > 8 THEN
                            x12.tm(substr(trim(x12.elem(elements, 3)), 9))
                        ELSE NULL::TIME
                    END
                ELSE x12.tm(x12.elem(elements, 3))
            END AS time_value,
            CASE
                WHEN tag = 'DTM' THEN x12.elem(elements, 4)
                ELSE NULL::VARCHAR
            END AS time_code
        FROM base
    )
    SELECT
        filename,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        segment_index,
        tag,
        qualifier,
        format_qualifier,
        raw_value,
        _period.start_date AS start_date,
        _period.end_date AS end_date,
        time_value,
        time_code
    FROM decoded
    ORDER BY filename NULLS FIRST, segment_index;
