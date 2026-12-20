#include "columns.hpp"

#include <algorithm>

namespace duckdb_x12
{
using namespace duckdb;

LogicalType column_type(const ColumnDef &column)
{
    const LogicalType type(column.type);
    return column.list ? LogicalType::LIST(type) : type;
}

void ColumnWriter::init(Vector &output, idx_t index)
{
    column = index;
    vector = &output;
    data = compat::flat_data_raw(output);
    validity = &compat::flat_validity(output);
    reset_cache();
    child = nullptr;
    child_data = nullptr;
    child_validity = nullptr;
    if (column < column_count && columns[static_cast<std::size_t>(column)].list) {
        child = &compat::list_child(output);
        size = ListVector::GetListSize(output);
        capacity = ListVector::GetListCapacity(output);
        child_data = compat::flat_data<string_t>(*child);
        child_validity = &compat::flat_validity(*child);
    }
}

void ColumnWriter::reset_cache() noexcept
{
    cached_key = std::numeric_limits<std::uint64_t>::max();
}

void ColumnWriter::reserve_list(idx_t target_capacity)
{
    if (!child || target_capacity <= capacity) {
        return;
    }
    ListVector::SetListSize(*vector, size);
    ListVector::Reserve(*vector, target_capacity);
    capacity = ListVector::GetListCapacity(*vector);
    child = &compat::list_child(*vector);
    child_data = compat::flat_data<string_t>(*child);
    child_validity = &compat::flat_validity(*child);
}

void ColumnWriter::finish() const
{
    if (child) {
        ListVector::SetListSize(*vector, size);
    }
}

} // namespace duckdb_x12
