#pragma once

#include "duckdb/common/types/vector.hpp"

#if __has_include("duckdb/common/vector/flat_vector.hpp")
#define DUCKDB_X12_V2 1
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#else
#define DUCKDB_X12_V2 0
#endif

namespace duckdb_x12::compat
{

#if DUCKDB_X12_V2
using ColumnNameList = duckdb::vector<duckdb::Identifier>;
#else
using ColumnNameList = duckdb::vector<duckdb::string>;
#endif

template <class T> inline T *flat_data(duckdb::Vector &vec)
{
#if DUCKDB_X12_V2
    return duckdb::FlatVector::GetDataMutable<T>(vec);
#else
    return duckdb::FlatVector::GetData<T>(vec);
#endif
}

inline duckdb::data_ptr_t flat_data_raw(duckdb::Vector &vec)
{
#if DUCKDB_X12_V2
    return duckdb::FlatVector::GetDataMutable(vec);
#else
    return duckdb::FlatVector::GetData(vec);
#endif
}

inline duckdb::ValidityMask &flat_validity(duckdb::Vector &vec)
{
#if DUCKDB_X12_V2
    return duckdb::FlatVector::ValidityMutable(vec);
#else
    return duckdb::FlatVector::Validity(vec);
#endif
}

inline duckdb::Vector &list_child(duckdb::Vector &vec)
{
#if DUCKDB_X12_V2
    return duckdb::ListVector::GetChildMutable(vec);
#else
    return duckdb::ListVector::GetEntry(vec);
#endif
}

inline const duckdb::Vector &list_child(const duckdb::Vector &vec)
{
#if DUCKDB_X12_V2
    return duckdb::ListVector::GetChild(vec);
#else
    return duckdb::ListVector::GetEntry(vec);
#endif
}

inline duckdb::Vector &struct_child(duckdb::Vector &vec, std::size_t index)
{
    auto &children = duckdb::StructVector::GetEntries(vec);
#if DUCKDB_X12_V2
    return children[index];
#else
    return *children[index];
#endif
}

inline void set_flat_size(duckdb::Vector &vec, duckdb::idx_t size)
{
#if DUCKDB_X12_V2
    duckdb::FlatVector::SetSize(vec, size);
#else
    (void)vec;
    (void)size;
#endif
}

inline void to_unified_format(const duckdb::Vector &vec, duckdb::idx_t count,
                              duckdb::UnifiedVectorFormat &data)
{
#if DUCKDB_X12_V2
    (void)count;
    vec.ToUnifiedFormat(data);
#else
    const_cast<duckdb::Vector &>(vec).ToUnifiedFormat(count, data);
#endif
}

} // namespace duckdb_x12::compat
