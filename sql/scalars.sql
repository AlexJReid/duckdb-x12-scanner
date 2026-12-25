-- Generic X12 scalar macros registered in the `x12` schema on LOAD.

-- Return the 1-based element from a segment elements list, normalizing empty strings to NULL
CREATE MACRO elem(elements, idx) AS
    CASE
        WHEN elements IS NULL OR idx IS NULL OR idx < 1 THEN NULL::VARCHAR
        ELSE NULLIF(elements[idx], '')
    END;

-- Parse an X12 R explicit-decimal numeric value into DECIMAL(18, 4)
CREATE MACRO num(val) AS
    TRY_CAST(NULLIF(trim(val), '') AS DECIMAL(18, 4));

-- Parse an X12 N0 integer value into BIGINT
CREATE MACRO n0(val) AS
    CASE
        WHEN val IS NOT NULL AND regexp_matches(trim(val), '^[+-]?[0-9]+$') THEN TRY_CAST(trim(val) AS BIGINT)
        ELSE NULL::BIGINT
    END;

-- Parse an X12 Nn implied-decimal integer (default N2 -> DECIMAL(18, 2); explicit scale 0..9 -> DECIMAL(18, 4))
CREATE MACRO nn(val) AS
    CASE
        WHEN val IS NOT NULL AND regexp_matches(trim(val), '^[+-]?[0-9]+$') THEN
            TRY_CAST(TRY_CAST(trim(val) AS BIGINT)::DECIMAL(18, 0) * DECIMAL '0.01' AS DECIMAL(18, 2))
        ELSE NULL::DECIMAL(18, 2)
    END,
    (val, scale) AS
    CASE
        WHEN val IS NULL OR scale IS NULL OR scale < 0 OR scale > 9
          OR NOT regexp_matches(trim(val), '^[+-]?[0-9]+$') THEN NULL::DECIMAL(18, 4)
        WHEN scale = 0 THEN TRY_CAST(TRY_CAST(trim(val) AS BIGINT) AS DECIMAL(18, 4))
        WHEN scale = 1 THEN TRY_CAST(TRY_CAST(trim(val) AS BIGINT)::DECIMAL(18, 0) * DECIMAL '0.1' AS DECIMAL(18, 4))
        WHEN scale = 2 THEN TRY_CAST(TRY_CAST(trim(val) AS BIGINT)::DECIMAL(18, 0) * DECIMAL '0.01' AS DECIMAL(18, 4))
        WHEN scale = 3 THEN TRY_CAST(TRY_CAST(trim(val) AS BIGINT)::DECIMAL(18, 0) * DECIMAL '0.001' AS DECIMAL(18, 4))
        WHEN scale = 4 THEN TRY_CAST(TRY_CAST(trim(val) AS BIGINT)::DECIMAL(18, 0) * DECIMAL '0.0001' AS DECIMAL(18, 4))
        ELSE TRY_CAST(TRY_CAST(trim(val) AS BIGINT) / pow(10, scale) AS DECIMAL(18, 4))
    END;

-- Parse an X12 8-digit CCYYMMDD (D8) or 6-digit YYMMDD (D6) string into DATE
CREATE MACRO dt(val) AS
    CASE
        WHEN val IS NULL THEN NULL::DATE
        WHEN regexp_matches(trim(val), '^[0-9]{8}$') THEN TRY_STRPTIME(trim(val), '%Y%m%d')::DATE
        WHEN regexp_matches(trim(val), '^[0-9]{6}$') THEN TRY_STRPTIME(trim(val), '%y%m%d')::DATE
        ELSE NULL::DATE
    END;

-- Parse an X12 RD8/RD6 date range (CCYYMMDD-CCYYMMDD) or single D8/D6 date into STRUCT(start_date DATE, end_date DATE)
CREATE MACRO dt_range(val) AS
    CASE
        WHEN val IS NULL THEN NULL::STRUCT(start_date DATE, end_date DATE)
        WHEN strpos(trim(val), '-') > 0 THEN
            CASE
                WHEN strpos(substr(trim(val), strpos(trim(val), '-') + 1), '-') = 0
                 AND x12.dt(split_part(trim(val), '-', 1)) IS NOT NULL
                 AND x12.dt(split_part(trim(val), '-', 2)) IS NOT NULL
                THEN {
                    'start_date': x12.dt(split_part(trim(val), '-', 1)),
                    'end_date': x12.dt(split_part(trim(val), '-', 2))
                }
                ELSE NULL::STRUCT(start_date DATE, end_date DATE)
            END
        WHEN x12.dt(val) IS NOT NULL THEN {
            'start_date': x12.dt(val),
            'end_date': x12.dt(val)
        }
        ELSE NULL::STRUCT(start_date DATE, end_date DATE)
    END;

-- Parse an X12 TM time string (HHMM, HHMMSS, HHMMSSD, or HHMMSSDD) into TIME
CREATE MACRO tm(val) AS
    CASE
        WHEN val IS NULL THEN NULL::TIME
        WHEN regexp_matches(trim(val), '^[0-9]{4}$') THEN TRY_STRPTIME(trim(val), '%H%M')::TIME
        WHEN regexp_matches(trim(val), '^[0-9]{6}$') THEN TRY_STRPTIME(trim(val), '%H%M%S')::TIME
        WHEN regexp_matches(trim(val), '^[0-9]{7,8}$') THEN
            TRY_STRPTIME(rpad(substr(trim(val), 1, 6) || '.' || substr(trim(val), 7), 10, '0'), '%H%M%S.%g')::TIME
        ELSE NULL::TIME
    END;

-- Split a composite element on component_separator, or extract a 1-based sub-element
CREATE MACRO comp(elem, sep := ':') AS
    CASE
        WHEN elem IS NULL OR elem = '' THEN NULL::VARCHAR[]
        WHEN sep IS NULL OR sep = '' THEN [elem]
        ELSE string_split(elem, sep)
    END,
    (elem, sep, idx) AS
    CASE
        WHEN elem IS NULL OR elem = '' OR idx IS NULL OR idx < 1 THEN NULL::VARCHAR
        WHEN sep IS NULL OR sep = '' THEN CASE WHEN idx = 1 THEN elem ELSE NULL::VARCHAR END
        ELSE NULLIF(string_split(elem, sep)[idx], '')
    END;

-- Split a 5010 repeated element on repetition_separator, preserving 4010 single values when separator is NULL
CREATE MACRO rep(elem, rep_sep := '^') AS
    CASE
        WHEN elem IS NULL OR elem = '' THEN NULL::VARCHAR[]
        WHEN rep_sep IS NULL OR rep_sep = '' THEN [elem]
        ELSE string_split(elem, rep_sep)
    END;

-- Look up the first non-empty value matching any qualifier in priority order starting at a 1-based index
CREATE MACRO pair_any(elements, start_idx, qualifiers) AS
    CASE
        WHEN elements IS NULL OR start_idx IS NULL OR start_idx < 1 OR qualifiers IS NULL THEN NULL::VARCHAR
        ELSE list_filter(
            list_transform(qualifiers, lambda q: NULLIF(x12_pair(elements, start_idx, q), '')),
            lambda v: v IS NOT NULL
        )[1]
    END;

-- Extract all alternating qualifier/value pairs from a 1-based start index into a MAP(VARCHAR, VARCHAR)
CREATE MACRO pairs(elements, start_idx := 1) AS
    CASE
        WHEN elements IS NULL OR start_idx IS NULL OR start_idx < 1 THEN NULL::MAP(VARCHAR, VARCHAR)
        WHEN start_idx + 1 > len(elements) THEN MAP {}::MAP(VARCHAR, VARCHAR)
        ELSE map_from_entries(
            list_transform(
                list_filter(
                    range(start_idx::BIGINT, len(elements)::BIGINT, 2),
                    lambda i: NULLIF(elements[i], '') IS NOT NULL
                          AND NOT list_contains(
                              list_transform(range(start_idx::BIGINT, i, 2), lambda j: elements[j]),
                              elements[i]
                          )
                ),
                lambda i: {'k': elements[i], 'v': NULLIF(elements[i + 1], '')}
            )
        )
    END;

-- Pack transaction envelope coordinates into a canonical struct key
CREATE MACRO tx_key(interchange_index, group_index, transaction_index) AS
    {
        'interchange_index': interchange_index,
        'group_index': group_index,
        'transaction_index': transaction_index
    },
    (filename, interchange_index, group_index, transaction_index) AS
    {
        'filename': filename,
        'interchange_index': interchange_index,
        'group_index': group_index,
        'transaction_index': transaction_index
    };
