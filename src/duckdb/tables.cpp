#include "tables.hpp"
#include "compat.hpp"

#if DUCKDB_X12_V2
#include "columns.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/bound_ref_wrapper.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <array>
#include <string>

namespace duckdb_x12
{
using namespace duckdb;
namespace
{

enum class Helper {
    Transactions,
    Warnings,
    Loops,
    Hierarchy,
    Parties,
    Entities,
    Refs,
    Dates,
};

constexpr std::array<Column, 4> kKeyCols = {
    Column::filename,
    Column::interchange_index,
    Column::group_index,
    Column::transaction_index,
};

constexpr std::array<Column, 7> kContextCols = {
    Column::filename,
    Column::interchange_index,
    Column::group_index,
    Column::transaction_index,
    Column::transaction_type,
    Column::transaction_control,
    Column::segment_index,
};

constexpr std::array<Column, 10> kTransactionCols = {
    Column::sender_id,
    Column::receiver_id,
    Column::interchange_control,
    Column::functional_id,
    Column::application_sender,
    Column::application_receiver,
    Column::group_control,
    Column::version,
    Column::transaction_type,
    Column::transaction_control,
};

std::string quote_ident(const Identifier &ident)
{
    std::string out = "\"";
    for (char c : ident.GetIdentifierName()) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

template <Helper helper>
std::string build_helper_sql(const TableFunctionBindInput &input, bool has_filename,
                             const std::string &fn_col, idx_t segment_column)
{
    const std::string fn_expr = has_filename ? ("b." + fn_col) : "NULL::VARCHAR";

    if constexpr (helper == Helper::Transactions) {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS __x12_fn,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.sender_id,
        b.receiver_id,
        b.interchange_control,
        b.functional_id,
        b.application_sender,
        b.application_receiver,
        b.group_control,
        b.version,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        b.byte_offset,
        b.tag,
        b.warnings
    FROM __x12_input b
    WHERE b.transaction_index IS NOT NULL OR b.tag = 'TA1'
)
SELECT
    __x12_fn AS filename,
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
    CASE
        WHEN count(warnings) = 0 THEN NULL::HUGEINT
        ELSE count_if(len(warnings) > 0)::HUGEINT
    END AS warning_segments
FROM _x12_in
GROUP BY
    __x12_fn,
    interchange_index,
    group_index,
    transaction_index,
    CASE WHEN transaction_index IS NULL THEN segment_index ELSE NULL END
ORDER BY
    filename NULLS FIRST,
    interchange_index NULLS FIRST,
    group_index NULLS FIRST,
    transaction_index NULLS FIRST,
    start_segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    } else if constexpr (helper == Helper::Warnings) {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS __x12_fn,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.sender_id,
        b.receiver_id,
        b.interchange_control,
        b.group_control,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        b.byte_offset,
        b.tag,
        b.warnings
    FROM __x12_input b
    WHERE len(b.warnings) > 0
)
SELECT
    s.__x12_fn AS filename,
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
    u.warning AS warning
FROM _x12_in s, unnest(s.warnings) AS u(warning)
ORDER BY filename NULLS FIRST, s.segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    } else if constexpr (helper == Helper::Loops) {
        const std::string start_sql = input.inputs[1].ToSQLString();
        const Value &stops_val = input.named_parameters.at(Identifier("stop_tags"));
        const std::string stops_sql =
            stops_val.IsNull() ? "[]::VARCHAR[]" : stops_val.ToSQLString();
        std::string part_cols =
            has_filename ? (fn_col + ", interchange_index, group_index, transaction_index")
                         : "interchange_index, group_index, transaction_index";
        const auto &key = input.named_parameters.at(Identifier("transaction_key"));
        if (!key.IsNull()) {
            const Identifier name(key.GetValue<std::string>());
            bool found = false;
            for (const auto &column : input.input_table_names) {
                if (column == name) {
                    if (found) {
                        throw BinderException("X12 loop transaction key is ambiguous");
                    }
                    part_cols = quote_ident(column);
                    found = true;
                }
            }
            if (!found) {
                throw BinderException("X12 loop transaction key column missing");
            }
        }
        const auto &include_start = input.named_parameters.at(Identifier("include_start"));
        const bool emit_start = !include_start.IsNull() && include_start.GetValue<bool>();
        // With a compact transaction key, sort just the starts and probe one
        // list per segment. The earliest stop closes all later loops too.
        if (!key.IsNull() && input.input_table_types[segment_column] == LogicalType::UBIGINT) {
            const std::string extra =
                emit_start
                    ? ", b.starts[x12_loop_ordinal(b.starts, s.segment_index)] AS loop_start_index"
                    : "";
            return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT * FROM __x12_input WHERE transaction_index IS NOT NULL
), bounds AS (
    SELECT %s AS tx,
           list_sort(list(segment_index) FILTER (WHERE tag = %s), 'ASC', 'NULLS LAST') AS starts,
           min(segment_index) FILTER (WHERE tag <> %s) AS stop_idx
    FROM _x12_in
    WHERE tag = %s OR list_contains(%s, tag)
    GROUP BY 1
)
SELECT s.*, x12_loop_ordinal(b.starts, s.segment_index)::HUGEINT AS loop_index %s
FROM _x12_in s JOIN bounds b ON s.%s IS NOT DISTINCT FROM b.tx
WHERE s.segment_index >= b.starts[1] AND (b.stop_idx IS NULL OR s.segment_index < b.stop_idx)
)SQL",
                                      part_cols, start_sql, start_sql, start_sql, stops_sql, extra,
                                      part_cols);
        }
        const std::string extra = emit_start
                                      ? ", MAX(segment_index) FILTER (WHERE tag = " + start_sql +
                                            ") OVER w AS loop_start_index"
                                      : "";
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT * FROM __x12_input
),
scoped AS (
    SELECT
        *,
        (COUNT(*) FILTER (WHERE tag = %s) OVER w)::HUGEINT AS loop_index,
        COUNT(*) FILTER (WHERE tag <> %s AND list_contains(%s, tag)) OVER w AS __x12_in_stop
        %s
    FROM _x12_in
    WHERE transaction_index IS NOT NULL
    WINDOW w AS (PARTITION BY %s ORDER BY segment_index)
)
SELECT * EXCLUDE (__x12_in_stop)
FROM scoped
WHERE %s AND __x12_in_stop = 0
)SQL",
                                  start_sql, start_sql, stops_sql, extra, part_cols,
                                  extra.empty() ? "loop_index > 0"
                                                : "loop_start_index IS NOT NULL");
    } else if constexpr (helper == Helper::Hierarchy) {
        return StringUtil::Format(R"SQL(
WITH RECURSIVE _x12_in AS (
    SELECT * FROM __x12_input
),
scoped AS (
    SELECT
        %s AS __x12_fn,
        b.*,
        SUM(CASE WHEN b.tag = 'HL' THEN 1 ELSE 0 END) OVER (
            PARTITION BY %s, b.interchange_index, b.group_index, b.transaction_index
            ORDER BY b.segment_index
        ) AS __x12_hl_loop,
        SUM(CASE WHEN b.tag IN ('CTT', 'SE') THEN 1 ELSE 0 END) OVER (
            PARTITION BY %s, b.interchange_index, b.group_index, b.transaction_index
            ORDER BY b.segment_index
        ) AS __x12_in_trailer
    FROM _x12_in b
    WHERE b.transaction_index IS NOT NULL
),
raw_nodes AS (
    SELECT
        __x12_fn,
        interchange_index,
        group_index,
        transaction_index,
        __x12_hl_loop,
        system.x12.elem(elements, 1) AS hl_id,
        system.x12.elem(elements, 2) AS parent_hl_id,
        system.x12.elem(elements, 3) AS level_code,
        system.x12.elem(elements, 4) AS child_code
    FROM scoped
    WHERE tag = 'HL' AND __x12_in_trailer = 0
),
unique_parents AS (
    SELECT *
    FROM raw_nodes
    WHERE hl_id IS NOT NULL
    QUALIFY row_number() OVER (
        PARTITION BY __x12_fn, interchange_index, group_index, transaction_index, hl_id
        ORDER BY __x12_hl_loop
    ) = 1
),
tree AS (
    SELECT
        n.__x12_fn,
        n.interchange_index,
        n.group_index,
        n.transaction_index,
        n.__x12_hl_loop,
        n.hl_id,
        n.parent_hl_id,
        n.level_code,
        n.child_code,
        1 AS depth,
        [COALESCE(n.hl_id, '')] AS hl_path,
        [COALESCE(n.level_code, '')] AS level_path
    FROM raw_nodes n
    WHERE n.interchange_index IS NOT NULL
      AND n.group_index IS NOT NULL
      AND (n.parent_hl_id IS NULL
           OR n.parent_hl_id = n.hl_id
           OR NOT EXISTS (
               SELECT 1
               FROM unique_parents p
               WHERE p.__x12_fn IS NOT DISTINCT FROM n.__x12_fn
                 AND p.interchange_index = n.interchange_index
                 AND p.group_index = n.group_index
                 AND p.transaction_index = n.transaction_index
                 AND p.hl_id = n.parent_hl_id
           ))
    UNION ALL
    SELECT
        c.__x12_fn,
        c.interchange_index,
        c.group_index,
        c.transaction_index,
        c.__x12_hl_loop,
        c.hl_id,
        c.parent_hl_id,
        c.level_code,
        c.child_code,
        t.depth + 1 AS depth,
        list_append(t.hl_path, COALESCE(c.hl_id, '')) AS hl_path,
        list_append(t.level_path, COALESCE(c.level_code, '')) AS level_path
    FROM raw_nodes c
    JOIN unique_parents p
      ON c.__x12_fn IS NOT DISTINCT FROM p.__x12_fn
     AND c.interchange_index = p.interchange_index
     AND c.group_index = p.group_index
     AND c.transaction_index = p.transaction_index
     AND c.parent_hl_id = p.hl_id
     AND c.parent_hl_id <> COALESCE(c.hl_id, '')
    JOIN tree t
      ON p.__x12_fn IS NOT DISTINCT FROM t.__x12_fn
     AND p.interchange_index = t.interchange_index
     AND p.group_index = t.group_index
     AND p.transaction_index = t.transaction_index
     AND p.__x12_hl_loop = t.__x12_hl_loop
    WHERE t.depth < 32
      AND (c.hl_id IS NULL OR NOT list_contains(t.hl_path, c.hl_id))
)
SELECT
    s.* EXCLUDE (__x12_fn, __x12_hl_loop, __x12_in_trailer),
    s.__x12_hl_loop AS hl_loop,
    t.hl_id,
    t.parent_hl_id,
    t.level_code,
    t.child_code,
    t.depth,
    t.hl_path,
    t.level_path
FROM scoped s
LEFT JOIN tree t
  ON s.__x12_fn IS NOT DISTINCT FROM t.__x12_fn
 AND s.interchange_index = t.interchange_index
 AND s.group_index = t.group_index
 AND s.transaction_index = t.transaction_index
 AND s.__x12_hl_loop = t.__x12_hl_loop
WHERE s.__x12_hl_loop > 0 AND s.__x12_in_trailer = 0
ORDER BY s.__x12_fn NULLS FIRST, s.segment_index NULLS FIRST
)SQL",
                                  fn_expr, fn_expr, fn_expr);
    } else if constexpr (helper == Helper::Parties) {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS __x12_fn,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        b.tag,
        b.elements
    FROM __x12_input b
    WHERE b.transaction_index IS NOT NULL
),
blocks AS (
    SELECT
        __x12_fn,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        segment_index,
        tag,
        CASE WHEN tag IN ('N1', 'N2', 'N3', 'N4', 'PER') THEN COALESCE(elements, []::VARCHAR[]) END AS elements,
        SUM(CASE WHEN tag IS NOT NULL AND tag NOT IN ('N2', 'N3', 'N4', 'REF', 'PER') THEN 1 ELSE 0 END) OVER (
            PARTITION BY __x12_fn, interchange_index, group_index, transaction_index
            ORDER BY segment_index
        ) AS __x12_block_id
    FROM _x12_in
),
grouped AS (
    SELECT
        __x12_fn AS filename,
        interchange_index,
        group_index,
        transaction_index,
        any_value(transaction_type) AS transaction_type,
        any_value(transaction_control) AS transaction_control,
        min(segment_index) FILTER (WHERE tag = 'N1') AS segment_index,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N1') AS _n1,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N2') AS _n2,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N3') AS _n3_1,
        (list(system.x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3'))[2] AS _n3_2_1,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N4') AS _n4,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'PER') AS _per
    FROM blocks
    GROUP BY __x12_fn, interchange_index, group_index, transaction_index, __x12_block_id
    HAVING count_if(tag = 'N1') > 0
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
    system.x12.elem(_n1, 1) AS role_code,
    system.x12.elem(_n1, 2) AS name,
    system.x12.elem(_n1, 3) AS id_qualifier,
    system.x12.elem(_n1, 4) AS party_id,
    system.x12.elem(_n2, 1) AS additional_name,
    system.x12.elem(_n3_1, 1) AS address_1,
    COALESCE(system.x12.elem(_n3_1, 2), _n3_2_1) AS address_2,
    system.x12.elem(_n4, 1) AS city,
    system.x12.elem(_n4, 2) AS state,
    system.x12.elem(_n4, 3) AS postal_code,
    system.x12.elem(_n4, 4) AS country,
    system.x12.elem(_per, 1) AS contact_function,
    system.x12.elem(_per, 2) AS contact_name
FROM grouped
ORDER BY filename NULLS FIRST, segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    } else if constexpr (helper == Helper::Entities) {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS __x12_fn,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        b.tag,
        b.elements
    FROM __x12_input b
    WHERE b.transaction_index IS NOT NULL
),
blocks AS (
    SELECT
        __x12_fn,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        segment_index,
        tag,
        CASE WHEN tag IN ('NM1', 'N3', 'N4') THEN COALESCE(elements, []::VARCHAR[]) END AS elements,
        SUM(CASE WHEN tag IS NOT NULL AND tag NOT IN ('N2', 'N3', 'N4', 'REF', 'PER', 'DMG', 'PRV') THEN 1 ELSE 0 END) OVER (
            PARTITION BY __x12_fn, interchange_index, group_index, transaction_index
            ORDER BY segment_index
        ) AS __x12_block_id
    FROM _x12_in
),
grouped AS (
    SELECT
        __x12_fn AS filename,
        interchange_index,
        group_index,
        transaction_index,
        any_value(transaction_type) AS transaction_type,
        any_value(transaction_control) AS transaction_control,
        min(segment_index) FILTER (WHERE tag = 'NM1') AS segment_index,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'NM1') AS _nm1,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N3') AS _n3_1,
        (list(system.x12.elem(elements, 1) ORDER BY segment_index) FILTER (WHERE tag = 'N3'))[2] AS _n3_2_1,
        arg_min(elements, segment_index) FILTER (WHERE tag = 'N4') AS _n4
    FROM blocks
    GROUP BY __x12_fn, interchange_index, group_index, transaction_index, __x12_block_id
    HAVING count_if(tag = 'NM1') > 0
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
    system.x12.elem(_nm1, 1) AS role_code,
    system.x12.elem(_nm1, 2) AS entity_type,
    system.x12.elem(_nm1, 3) AS last_or_org_name,
    system.x12.elem(_nm1, 4) AS first_name,
    system.x12.elem(_nm1, 5) AS middle_name,
    system.x12.elem(_nm1, 6) AS name_prefix,
    system.x12.elem(_nm1, 7) AS name_suffix,
    system.x12.elem(_nm1, 8) AS id_qualifier,
    system.x12.elem(_nm1, 9) AS entity_id,
    system.x12.elem(_n3_1, 1) AS address_1,
    COALESCE(system.x12.elem(_n3_1, 2), _n3_2_1) AS address_2,
    system.x12.elem(_n4, 1) AS city,
    system.x12.elem(_n4, 2) AS state,
    system.x12.elem(_n4, 3) AS postal_code,
    system.x12.elem(_n4, 4) AS country
FROM grouped
ORDER BY filename NULLS FIRST, segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    } else if constexpr (helper == Helper::Refs) {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS filename,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        system.x12.elem(b.elements, 1) AS qualifier,
        system.x12.elem(b.elements, 2) AS reference_id,
        system.x12.elem(b.elements, 3) AS description,
        system.x12.elem(b.elements, 4) AS extra
    FROM __x12_input b
    WHERE b.transaction_index IS NOT NULL AND b.tag = 'REF'
)
SELECT *
FROM _x12_in
ORDER BY filename NULLS FIRST, segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    } else {
        return StringUtil::Format(R"SQL(
WITH _x12_in AS (
    SELECT
        %s AS filename,
        b.interchange_index,
        b.group_index,
        b.transaction_index,
        b.transaction_type,
        b.transaction_control,
        b.segment_index,
        b.tag,
        b.elements
    FROM __x12_input b
    WHERE b.transaction_index IS NOT NULL AND b.tag IN ('DTM', 'DTP')
),
decoded AS (
    SELECT
        filename,
        interchange_index,
        group_index,
        transaction_index,
        transaction_type,
        transaction_control,
        segment_index,
        tag,
        system.x12.elem(elements, 1) AS qualifier,
        CASE
            WHEN tag = 'DTP' THEN system.x12.elem(elements, 2)
            ELSE system.x12.elem(elements, 5)
        END AS format_qualifier,
        CASE
            WHEN tag = 'DTP' THEN system.x12.elem(elements, 3)
            ELSE COALESCE(system.x12.elem(elements, 2), system.x12.elem(elements, 6))
        END AS raw_value,
        CASE
            WHEN tag = 'DTP' THEN
                CASE
                    WHEN system.x12.elem(elements, 2) = 'TM' THEN NULL::STRUCT(start_date DATE, end_date DATE)
                    WHEN system.x12.elem(elements, 2) = 'DT' AND length(trim(COALESCE(system.x12.elem(elements, 3), ''))) >= 8 THEN
                        system.x12.dt_range(substr(trim(system.x12.elem(elements, 3)), 1, 8))
                    ELSE system.x12.dt_range(system.x12.elem(elements, 3))
                END
            WHEN system.x12.elem(elements, 2) IS NOT NULL THEN system.x12.dt_range(system.x12.elem(elements, 2))
            ELSE system.x12.dt_range(system.x12.elem(elements, 6))
        END AS _period,
        CASE
            WHEN tag = 'DTP' THEN
                CASE
                    WHEN system.x12.elem(elements, 2) = 'TM' THEN system.x12.tm(system.x12.elem(elements, 3))
                    WHEN system.x12.elem(elements, 2) = 'DT' AND length(trim(COALESCE(system.x12.elem(elements, 3), ''))) > 8 THEN
                        system.x12.tm(substr(trim(system.x12.elem(elements, 3)), 9))
                    ELSE NULL::TIME
                END
            ELSE system.x12.tm(system.x12.elem(elements, 3))
        END AS time_value,
        CASE
            WHEN tag = 'DTM' THEN system.x12.elem(elements, 4)
            ELSE NULL::VARCHAR
        END AS time_code
    FROM _x12_in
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
ORDER BY filename NULLS FIRST, segment_index NULLS FIRST
)SQL",
                                  fn_expr);
    }
}

template <Helper helper>
unique_ptr<TableRef> bind_table_replace(ClientContext &context, TableFunctionBindInput &input)
{
    if (!input.input_plan || !*input.input_plan || !input.binder) {
        throw BinderException("X12 table helper requires a subquery input");
    }

    auto require = [&](Column column) -> idx_t {
        idx_t found = DConstants::INVALID_INDEX;
        for (idx_t i = 0; i < input.input_table_names.size(); ++i) {
            if (input.input_table_names[i] == Identifier(columns[column].name)) {
                found = i;
                break;
            }
        }
        if (column != Column::filename && found == DConstants::INVALID_INDEX) {
            throw BinderException("X12 table input requires column %s", columns[column].name);
        }
        if (found != DConstants::INVALID_INDEX) {
            const LogicalType expected = column_type(columns[column]);
            const LogicalType &actual = input.input_table_types[found];
            if ((column == Column::tag || column == Column::elements ||
                 column == Column::warnings) &&
                actual != expected && actual != LogicalType::SQLNULL) {
                throw BinderException("X12 table input requires column %s to have type %s",
                                      columns[column].name, expected.ToString());
            }
        }
        return found;
    };

    const idx_t fn_idx = require(Column::filename);
    for (auto column : kKeyCols) {
        require(column);
    }
    const auto segment_column = require(Column::segment_index);
    require(Column::tag);

    if constexpr (helper == Helper::Hierarchy) {
        require(Column::elements);
    } else if constexpr (helper == Helper::Transactions) {
        for (auto column : kTransactionCols) {
            require(column);
        }
        require(Column::byte_offset);
        require(Column::warnings);
    } else if constexpr (helper == Helper::Warnings) {
        for (auto column : {Column::sender_id, Column::receiver_id, Column::interchange_control,
                            Column::group_control, Column::transaction_type,
                            Column::transaction_control, Column::byte_offset, Column::warnings}) {
            require(column);
        }
    } else if constexpr (helper != Helper::Loops) {
        for (auto column : kContextCols) {
            require(column);
        }
        require(Column::elements);
    }

    // Consume *input.input_plan so Binder::Bind(TableFunctionRef&) does not re-attach it below.
    auto child_plan = std::move(*input.input_plan);
    child_plan->ResolveOperatorTypes();
    const auto child_bindings = child_plan->GetColumnBindings();

    bool single_table = !child_bindings.empty();
    for (idx_t i = 1; single_table && i < child_bindings.size(); ++i) {
        single_table = (child_bindings[i].table_index == child_bindings[0].table_index);
    }
    if (!single_table) {
        const TableIndex proj_idx = input.binder->GenerateTableIndex();
        vector<unique_ptr<Expression>> proj_exprs;
        proj_exprs.reserve(input.input_table_types.size());
        for (idx_t i = 0; i < input.input_table_types.size(); ++i) {
            proj_exprs.push_back(make_uniq<BoundColumnRefExpression>(input.input_table_types[i],
                                                                     child_bindings[i]));
        }
        auto proj = make_uniq<LogicalProjection>(proj_idx, std::move(proj_exprs));
        proj->children.push_back(std::move(child_plan));
        proj->ResolveOperatorTypes();
        child_plan = std::move(proj);
    }

    vector<Identifier> deduped_names = input.input_table_names;
    QueryResult::DeduplicateColumns(deduped_names);
    const bool has_filename = (fn_idx != DConstants::INVALID_INDEX);
    const std::string fn_col = has_filename ? quote_ident(deduped_names[fn_idx]) : "";

    BoundStatement bound_src;
    bound_src.types = input.input_table_types;
    bound_src.names = deduped_names;
    const TableIndex root_idx = child_plan->GetRootIndex();
    bound_src.plan = std::move(child_plan);

    auto src_binder = Binder::CreateBinder(context, input.binder);
    src_binder->bind_context.AddGenericBinding(root_idx, Identifier("b"), deduped_names,
                                               input.input_table_types);

    const std::string sql = build_helper_sql<helper>(input, has_filename, fn_col, segment_column);
    auto parser = Parser::GetBuiltinParser();
    parser.ParseQuery(sql);
    auto select_stmt =
        unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));

    auto cte_it = select_stmt->node->cte_map.map.find(Identifier("_x12_in"));
    auto &in_select = cte_it->second->query_node->Cast<SelectNode>();
    auto wrapper = make_uniq<BoundRefWrapper>(std::move(bound_src), std::move(src_binder));
    wrapper->alias = Identifier("b");
    in_select.from_table = std::move(wrapper);

    return make_uniq<SubqueryRef>(std::move(select_stmt));
}

template <Helper helper>
CreateTableFunctionInfo make_function(const char *name, const char *description)
{
    auto signature = FunctionSignature().AddPositionalOnly("input", LogicalType::TABLE);
    if constexpr (helper == Helper::Loops) {
        signature.AddPositionalOnly("start_tag", LogicalType::VARCHAR);
        signature.AddKeywordOnly("transaction_key", LogicalType::VARCHAR,
                                 Value(LogicalType::VARCHAR));
        signature.AddKeywordOnly("include_start", LogicalType::BOOLEAN, Value(false));
        signature.AddKeywordOnly(
            "stop_tags", LogicalType::LIST(LogicalType::VARCHAR),
            Value::LIST(LogicalType::VARCHAR, {Value("CTT"), Value("TDS"), Value("SE")}));
    }
    TableFunction function(name, std::move(signature), nullptr, nullptr);
    function.bind_replace = bind_table_replace<helper>;
    CreateTableFunctionInfo info(std::move(function));
    info.SetSchema(Identifier("x12"));
    info.internal = true;
    info.temporary = true;
    info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
    FunctionDescription desc;
    desc.description = description;
    desc.categories = {"x12"};
    info.descriptions.push_back(std::move(desc));
    return info;
}

template <class Register>
void register_functions(Register register_function)
{
    register_function(make_function<Helper::Transactions>(
        "transactions", "Summarize transactions and TA1 acknowledgements"));
    register_function(
        make_function<Helper::Warnings>("warnings", "Expand parser warnings with segment context"));
    register_function(
        make_function<Helper::Loops>("loops", "Assign loop indices to repeating segment blocks"));
    register_function(
        make_function<Helper::Hierarchy>("hl_tree", "Resolve X12 HL hierarchy paths"));
    register_function(
        make_function<Helper::Parties>("parties", "Extract N1 party and address blocks"));
    register_function(
        make_function<Helper::Entities>("entities", "Extract NM1 entity and address blocks"));
    register_function(
        make_function<Helper::Refs>("refs", "Extract REF reference identification segments"));
    register_function(make_function<Helper::Dates>(
        "dates", "Decode DTM and DTP date, time, and period segments"));
}

} // namespace

void register_table_helpers(ClientContext &context)
{
    auto &catalog = Catalog::GetSystemCatalog(context);
    register_functions([&](CreateTableFunctionInfo info) {
        info.extension_name = Identifier("x12_scanner");
        catalog.CreateFunction(context, info);
    });
}

void register_table_helpers(ExtensionLoader &loader)
{
    register_functions(
        [&](CreateTableFunctionInfo info) { loader.RegisterFunction(std::move(info)); });
}

} // namespace duckdb_x12
#endif
