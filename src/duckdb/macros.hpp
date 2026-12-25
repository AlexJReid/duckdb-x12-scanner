#pragma once

#include <cstddef>
#include <cstdint>

namespace duckdb
{
class ClientContext;
class ExtensionLoader;
}

namespace duckdb_x12
{

struct SqlChunk {
    const char *name;
    const std::uint8_t *data;
    std::size_t size;
};

void register_sql_chunks(duckdb::ExtensionLoader &loader, const SqlChunk *chunks,
                         std::size_t chunk_count);
void register_sql_chunks(duckdb::ClientContext &context, const SqlChunk *chunks,
                         std::size_t chunk_count);

} // namespace duckdb_x12
