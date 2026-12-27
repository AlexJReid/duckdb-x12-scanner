#pragma once

namespace duckdb
{
class ExtensionLoader;
}

namespace duckdb_x12
{

void register_read_x12(duckdb::ExtensionLoader &loader);
void register_scalars(duckdb::ExtensionLoader &loader);
void register_inspection(duckdb::ExtensionLoader &loader);
void register_macros(duckdb::ExtensionLoader &loader);

} // namespace duckdb_x12
