#define DUCKDB_EXTENSION_MAIN
#include "x12_scanner_extension.hpp"
#include "functions.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb
{

void X12ScannerExtension::Load(ExtensionLoader &loader)
{
    duckdb_x12::register_read_x12(loader);
    duckdb_x12::register_scalars(loader);
    duckdb_x12::register_inspection(loader);
    duckdb_x12::register_macros(loader);
}

std::string X12ScannerExtension::Name() { return "x12_scanner"; }

std::string X12ScannerExtension::Version() const
{
#ifdef EXT_VERSION_X12_SCANNER
    return EXT_VERSION_X12_SCANNER;
#else
    return "";
#endif
}

} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(x12_scanner, loader) { duckdb::X12ScannerExtension().Load(loader); }
}
