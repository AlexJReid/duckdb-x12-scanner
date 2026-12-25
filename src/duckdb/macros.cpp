#include "duckdb/macros.hpp"
#include "compat.hpp"
#include "embedded_sql.hpp"
#include "functions.hpp"
#include "tables.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace duckdb_x12
{
using namespace duckdb;
namespace
{

constexpr const char *kMacroSchema = "x12";
constexpr const char *kExtensionName = "x12_scanner";
constexpr const char *kMacrosOption = "x12_scanner_macros";

struct MacroKey {
    CatalogType type;
    std::string schema;
    std::string name;

    bool operator==(const MacroKey &other) const
    {
        return type == other.type && schema == other.schema && name == other.name;
    }
};

struct MacroKeyHash {
    std::size_t operator()(const MacroKey &key) const noexcept
    {
        std::size_t seed = std::hash<int>{}(static_cast<int>(key.type));
        seed ^= std::hash<std::string>{}(key.schema) + 0x9e3779b9U + (seed << 6U) + (seed >> 2U);
        seed ^= std::hash<std::string>{}(key.name) + 0x9e3779b9U + (seed << 6U) + (seed >> 2U);
        return seed;
    }
};

std::string_view trim_ascii(std::string_view sv) noexcept
{
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

// Advance `cursor` to the next statement's code start, returning the last contiguous `--` comment
// block immediately before it, and then move `cursor` past the statement's terminating `;`.
std::string next_statement_doc_comment(std::string_view sql, std::size_t &cursor)
{
    std::vector<std::string_view> block;
    std::size_t pos = cursor;
    while (pos < sql.size()) {
        const std::size_t nl = sql.find('\n', pos);
        const std::string_view raw_line =
            nl == std::string_view::npos ? sql.substr(pos) : sql.substr(pos, nl - pos);
        const std::string_view line = trim_ascii(raw_line);
        if (line.size() >= 2 && line[0] == '-' && line[1] == '-') {
            const std::string_view body = trim_ascii(line.substr(2));
            if (!body.empty()) {
                block.push_back(body);
            }
        } else if (line.empty()) {
            // Blank lines separate file headers from per-macro doc comments.
            block.clear();
        } else {
            break;
        }
        if (nl == std::string_view::npos) {
            pos = sql.size();
            break;
        }
        pos = nl + 1;
    }

    // Advance `pos` past the statement's terminating `;` (skipping `'...'` strings and `--` lines).
    while (pos < sql.size()) {
        const char ch = sql[pos];
        if (ch == '\'') {
            ++pos;
            while (pos < sql.size()) {
                if (sql[pos] == '\'') {
                    ++pos;
                    if (pos < sql.size() && sql[pos] == '\'') {
                        ++pos;
                        continue;
                    }
                    break;
                }
                ++pos;
            }
            continue;
        }
        if (ch == '-' && pos + 1 < sql.size() && sql[pos + 1] == '-') {
            const std::size_t nl = sql.find('\n', pos + 2);
            pos = nl == std::string_view::npos ? sql.size() : nl + 1;
            continue;
        }
        if (ch == ';') {
            ++pos;
            break;
        }
        ++pos;
    }
    cursor = pos;

    std::string out;
    for (std::size_t i = 0; i < block.size(); ++i) {
        if (i > 0) {
            out.push_back(' ');
        }
        out.append(block[i]);
    }
    return out;
}

#if DUCKDB_X12_V2
std::vector<unique_ptr<CreateMacroInfo>> parse_macro_chunks(const SqlChunk *chunks,
                                                            std::size_t chunk_count,
                                                            const Identifier &default_schema,
                                                            const Identifier &extension_name,
                                                            OnCreateConflict final_conflict)
{
    if (chunk_count > 0 && chunks == nullptr) {
        throw InvalidInputException("x12_scanner: embedded SQL chunks pointer is null");
    }

    std::vector<unique_ptr<CreateMacroInfo>> merged;
    std::unordered_map<MacroKey, std::size_t, MacroKeyHash> index_by_key;

    for (std::size_t i = 0; i < chunk_count; ++i) {
        const SqlChunk &chunk = chunks[i];
        const char *chunk_name = chunk.name ? chunk.name : "<embedded>";
        std::string sql;
        if (chunk.data && chunk.size > 0) {
            sql.assign(reinterpret_cast<const char *>(chunk.data), chunk.size);
        }

        auto parser = Parser::GetBuiltinParser();
        try {
            parser.ParseQuery(sql);
        } catch (const std::exception &ex) {
            throw InvalidInputException("x12_scanner: failed to parse embedded SQL '%s': %s",
                                        chunk_name, ex.what());
        }

        std::size_t cursor = 0;
        const std::string_view sql_view(sql);

        for (auto &stmt : parser.statements) {
            if (stmt->type != StatementType::CREATE_STATEMENT) {
                throw InvalidInputException("x12_scanner: only CREATE MACRO / CREATE TABLE MACRO "
                                            "statements are allowed (in '%s')",
                                            chunk_name);
            }
            auto &create_stmt = stmt->Cast<CreateStatement>();
            if (!create_stmt.info || (create_stmt.info->type != CatalogType::MACRO_ENTRY &&
                                      create_stmt.info->type != CatalogType::TABLE_MACRO_ENTRY)) {
                throw InvalidInputException("x12_scanner: only CREATE MACRO / CREATE TABLE MACRO "
                                            "statements are allowed (in '%s')",
                                            chunk_name);
            }

            std::string doc_comment = next_statement_doc_comment(sql_view, cursor);

            unique_ptr<CreateMacroInfo> info(
                static_cast<CreateMacroInfo *>(create_stmt.info.release()));

            const auto &qname = info->GetQualifiedName();
            if (!qname.Catalog().empty()) {
                throw InvalidInputException(
                    "x12_scanner: catalog-qualified macro names are not allowed ('%s' in '%s')",
                    qname.ToString(), chunk_name);
            }
            if (qname.Schema().empty()) {
                info->SetSchema(default_schema);
            }
            const std::string schema_str = info->GetQualifiedName().Schema().GetIdentifierName();
            const std::string name_str = info->GetQualifiedName().Name().GetIdentifierName();

            for (auto &macro : info->macros) {
                for (auto &type : macro->types) {
                    if (type.IsUnbound()) {
                        type = UnboundType::TryDefaultBind(type);
                    }
                }
            }

            info->temporary = true;
            info->internal = true;
            info->extension_name = extension_name;

            FunctionDescription desc;
            desc.description = std::move(doc_comment);
            desc.categories = {"x12"};
            info->descriptions.push_back(std::move(desc));

            MacroKey key{info->type, StringUtil::Lower(schema_str), StringUtil::Lower(name_str)};
            auto it = index_by_key.find(key);
            if (it == index_by_key.end()) {
                index_by_key.emplace(std::move(key), merged.size());
                merged.push_back(std::move(info));
            } else {
                switch (info->on_conflict) {
                case OnCreateConflict::REPLACE_ON_CONFLICT:
                    merged[it->second]->macros = std::move(info->macros);
                    merged[it->second]->descriptions = std::move(info->descriptions);
                    merged[it->second]->on_conflict = info->on_conflict;
                    break;
                case OnCreateConflict::IGNORE_ON_CONFLICT:
                    break;
                case OnCreateConflict::ALTER_ON_CONFLICT: {
                    auto &target_macros = merged[it->second]->macros;
                    for (auto &macro : info->macros) {
                        target_macros.push_back(std::move(macro));
                    }
                    break;
                }
                case OnCreateConflict::ERROR_ON_CONFLICT:
                default:
                    throw InvalidInputException(
                        "x12_scanner: duplicate macro definition '%s' (in '%s')", name_str,
                        chunk_name);
                }
            }
        }
    }

    for (auto &info : merged) {
        info->on_conflict = final_conflict;
    }
    return merged;
}

void add_x12_to_search_path(ClientContext &context)
{
    auto &search_path = *ClientData::Get(context).catalog_search_path;
    const Identifier sys_cat(SYSTEM_CATALOG);
    const Identifier schema_ident(kMacroSchema);
    if (search_path.SchemaInSearchPath(context, sys_cat, schema_ident)) {
        return;
    }

    // Clone an existing non-nested entry so we rely exclusively on DUCKDB_API and inline methods.
    const auto all_entries = search_path.Get();
    auto tmpl = std::find_if(all_entries.begin(), all_entries.end(),
                             [](const CatalogSearchEntry &e) { return !e.IsNested(); });
    if (tmpl == all_entries.end()) {
        return;
    }
    CatalogSearchEntry x12_entry = *tmpl;
    x12_entry.SetCatalog(sys_cat);
    x12_entry.SetSchema(schema_ident);

    vector<CatalogSearchEntry> next = search_path.GetSetPaths();
    if (next.empty()) {
        next.push_back(search_path.GetDefault());
    }
    next.push_back(std::move(x12_entry));
    search_path.Set(std::move(next), CatalogSetPathType::SET_SCHEMAS);
}

void remove_x12_from_search_path(ClientContext &context)
{
    auto &search_path = *ClientData::Get(context).catalog_search_path;
    const Identifier sys_cat(SYSTEM_CATALOG);
    const Identifier schema_ident(kMacroSchema);

    const auto &current = search_path.GetSetPaths();
    vector<CatalogSearchEntry> next;
    bool removed = false;
    for (const auto &entry : current) {
        if (!entry.IsNested() && entry.GetCatalog() == sys_cat &&
            entry.GetSchema() == schema_ident) {
            removed = true;
            continue;
        }
        next.push_back(entry);
    }
    if (!removed) {
        return;
    }
    if (next.empty() ||
        (next.size() == 1 && !next[0].IsNested() && next[0].GetCatalog().empty() &&
         next[0].GetSchema() == Identifier(DEFAULT_SCHEMA))) {
        search_path.Reset();
    } else {
        search_path.Set(std::move(next), CatalogSetPathType::SET_SCHEMAS);
    }
}

void on_set_macros_option(ClientContext &context, SetScope, Value &parameter)
{
    if (!parameter.IsNull() && parameter.GetValue<bool>()) {
        register_sql_chunks(context, embedded_sql::kSqlChunks, embedded_sql::kSqlChunkCount);
    } else {
        remove_x12_from_search_path(context);
    }
}

void pragma_enable_macros(ClientContext &context, const FunctionParameters &)
{
    register_sql_chunks(context, embedded_sql::kSqlChunks, embedded_sql::kSqlChunkCount);
}
#endif

} // namespace

void register_sql_chunks(ExtensionLoader &loader, const SqlChunk *chunks, std::size_t chunk_count)
{
#if DUCKDB_X12_V2
    const Identifier default_schema(kMacroSchema);
    auto merged = parse_macro_chunks(chunks, chunk_count, default_schema,
                                     loader.GetRegisteredExtensionName(),
                                     OnCreateConflict::REPLACE_ON_CONFLICT);
    loader.UseDedicatedSchemaForExtension(default_schema);
    for (auto &info : merged) {
        loader.RegisterFunction(*info);
    }
#else
    (void)loader;
    (void)chunks;
    (void)chunk_count;
#endif
}

void register_sql_chunks(ClientContext &context, const SqlChunk *chunks, std::size_t chunk_count)
{
#if DUCKDB_X12_V2
    const Identifier default_schema(kMacroSchema);
    const Identifier ext_name(kExtensionName);
    auto merged = parse_macro_chunks(chunks, chunk_count, default_schema, ext_name,
                                     OnCreateConflict::REPLACE_ON_CONFLICT);

    auto &system_catalog = Catalog::GetSystemCatalog(context);

    auto schema_parser = Parser::GetBuiltinParser();
    schema_parser.ParseQuery("CREATE SCHEMA IF NOT EXISTS x12;");
    auto &schema_stmt = schema_parser.statements[0]->Cast<CreateStatement>();
    schema_stmt.info->internal = true;
    system_catalog.CreateSchema(context, schema_stmt.info->Cast<CreateSchemaInfo>());

    for (auto &info : merged) {
        system_catalog.CreateFunction(context, *info);
    }

    register_table_helpers(context);
    add_x12_to_search_path(context);
#else
    (void)context;
    (void)chunks;
    (void)chunk_count;
#endif
}

void register_macros(ExtensionLoader &loader)
{
#if DUCKDB_X12_V2
    auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
    const Identifier option_name(kMacrosOption);

    bool enable_on_load = false;
    const auto unrecognized = config.options.unrecognized_options.find(option_name);
    if (unrecognized != config.options.unrecognized_options.end() &&
        !unrecognized->second.IsNull()) {
        enable_on_load = unrecognized->second.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
    }

    config.AddExtensionOption(
        option_name,
        "Register X12 SQL helpers in the dedicated x12 schema and add it to search_path",
        LogicalType::BOOLEAN, Value::BOOLEAN(false), on_set_macros_option);

    PragmaFunctionSet pragmas("x12_macros");
    pragmas.AddFunction(PragmaFunction::PragmaStatement("x12_macros", pragma_enable_macros));
    CreatePragmaFunctionInfo pragma_info(std::move(pragmas));
    FunctionDescription desc;
    desc.description =
        "Register X12 SQL helpers in the dedicated x12 schema and add it to search_path";
    desc.examples = {"PRAGMA x12_macros;"};
    desc.categories = {"x12"};
    pragma_info.descriptions.push_back(std::move(desc));
    loader.RegisterFunction(std::move(pragma_info));

    if (enable_on_load) {
        register_sql_chunks(loader, embedded_sql::kSqlChunks, embedded_sql::kSqlChunkCount);
        register_table_helpers(loader);
    }
#else
    (void)loader;
#endif
}

} // namespace duckdb_x12
