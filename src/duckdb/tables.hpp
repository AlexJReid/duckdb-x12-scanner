#pragma once

namespace duckdb {
class ClientContext;
class ExtensionLoader;
}

namespace duckdb_x12
{
void register_table_helpers(duckdb::ClientContext &context);
void register_table_helpers(duckdb::ExtensionLoader &loader);
} // namespace duckdb_x12
