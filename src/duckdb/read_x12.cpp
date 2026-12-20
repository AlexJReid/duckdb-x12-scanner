#include "columns.hpp"
#include "compat.hpp"
#include "functions.hpp"
#include "x12/reader.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <optional>
#include <vector>

namespace duckdb_x12
{
namespace
{

using namespace duckdb;

struct BindData final : TableFunctionData {
    std::vector<std::string> paths;
    x12::Options options;
    bool empty_as_null = false;
};

struct GlobalState final : GlobalTableFunctionState {
    explicit GlobalState(idx_t files) : file_count(files) {}
    idx_t MaxThreads() const override { return std::max<idx_t>(1, file_count); }

    idx_t file_count;
    std::atomic<std::size_t> next_input{0};
    std::atomic<std::size_t> completed_files{0};
};

class FileSource final : public x12::ByteSource
{
  public:
    FileSource(ClientContext &context, const std::string &path)
        : file_(FileSystem::GetFileSystem(context).OpenFile(path, FileFlags::FILE_FLAGS_READ))
    {
    }

    std::size_t read(std::span<char> out) override
    {
        const auto bytes = file_->Read(out.data(), out.size());
        if (bytes < 0) {
            throw IOException("read_x12: read failed for '%s'", file_->GetPath());
        }
        return static_cast<std::size_t>(bytes);
    }

  private:
    unique_ptr<FileHandle> file_;
};

// Each worker owns a whole file at a time. Keep the source alive until its reader is done.
struct LocalState final : LocalTableFunctionState {
    explicit LocalState(const vector<column_t> &ids) : projected(ids), writers(ids.size())
    {
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const idx_t col = ids[i];
            if (col >= column_count) {
                continue;
            }
            switch (col) {
            case Column::filename:
                file_cols.push_back(i);
                break;
            case Column::interchange_index:
            case Column::sender_id:
            case Column::receiver_id:
            case Column::interchange_control:
            case Column::component_separator:
            case Column::repetition_separator:
                isa_cols.push_back(i);
                break;
            case Column::group_index:
            case Column::functional_id:
            case Column::application_sender:
            case Column::application_receiver:
            case Column::group_control:
            case Column::version:
                gs_cols.push_back(i);
                break;
            case Column::transaction_index:
            case Column::transaction_type:
            case Column::transaction_control:
                st_cols.push_back(i);
                break;
            default:
                seg_cols.push_back(i);
                break;
            }
        }
    }

    vector<column_t> projected;
    std::vector<ColumnWriter> writers;
    std::vector<std::size_t> file_cols;
    std::vector<std::size_t> isa_cols;
    std::vector<std::size_t> gs_cols;
    std::vector<std::size_t> st_cols;
    std::vector<std::size_t> seg_cols;
    const std::string *path = nullptr;
    std::optional<FileSource> source;
    std::optional<x12::Reader> reader;
};

constexpr std::uint64_t kNoKey = std::numeric_limits<std::uint64_t>::max();

void load_scoped_value(ColumnWriter &col, const x12::Envelope &env, const x12::Delimiters &delims)
{
    auto set_str = [&](std::string_view text) {
        col.cached_null = text.empty() || !x12::is_utf8(text);
        if (!col.cached_null) {
            col.cached_str = store_text(*col.vector, text);
        }
    };
    auto set_char = [&](char c) {
        if (c == '\0') {
            col.cached_null = true;
        } else {
            set_str(std::string_view(&c, 1));
        }
    };
    switch (col.column) {
    case Column::interchange_index:
        col.cached_u64 = env.interchange_index;
        break;
    case Column::sender_id:
        set_str(env.isa06);
        break;
    case Column::receiver_id:
        set_str(env.isa08);
        break;
    case Column::interchange_control:
        set_str(env.isa13);
        break;
    case Column::component_separator:
        set_char(delims.component);
        break;
    case Column::repetition_separator:
        set_char(delims.repetition);
        break;
    case Column::group_index:
        col.cached_u64 = env.group_index;
        break;
    case Column::functional_id:
        set_str(env.gs01);
        break;
    case Column::application_sender:
        set_str(env.gs02);
        break;
    case Column::application_receiver:
        set_str(env.gs03);
        break;
    case Column::group_control:
        set_str(env.gs06);
        break;
    case Column::version:
        set_str(env.gs08);
        break;
    case Column::transaction_index:
        col.cached_u64 = env.transaction_index;
        break;
    case Column::transaction_type:
        set_str(env.st01);
        break;
    case Column::transaction_control:
        set_str(env.st02);
        break;
    default:
        break;
    }
}

bool is_index_column(idx_t col) noexcept
{
    return col == Column::interchange_index || col == Column::group_index ||
           col == Column::transaction_index;
}

void flush_scope_run(std::vector<ColumnWriter> &writers, const std::vector<std::size_t> &indices,
                     idx_t begin, idx_t end)
{
    if (begin >= end) {
        return;
    }
    for (const std::size_t idx : indices) {
        auto &col = writers[idx];
        if (is_index_column(col.column)) {
            fill_index_run(static_cast<std::uint64_t *>(col.data), col.validity, begin, end,
                           col.cached_u64);
        } else {
            fill_string_run(static_cast<string_t *>(col.data), col.validity, begin, end,
                            col.cached_str, col.cached_null);
        }
    }
}

void emit_scope_constant(std::vector<ColumnWriter> &writers,
                         const std::vector<std::size_t> &indices)
{
    for (const std::size_t idx : indices) {
        auto &col = writers[idx];
        if (is_index_column(col.column)) {
            if (col.cached_u64 == 0) {
                col.validity->SetInvalid(0);
            } else {
                static_cast<std::uint64_t *>(col.data)[0] = col.cached_u64;
            }
        } else {
            if (col.cached_null) {
                col.validity->SetInvalid(0);
            } else {
                static_cast<string_t *>(col.data)[0] = col.cached_str;
            }
        }
        col.vector->SetVectorType(VectorType::CONSTANT_VECTOR);
    }
}

void finish_scope(std::vector<ColumnWriter> &writers, const std::vector<std::size_t> &indices,
                  std::uint64_t key, idx_t start, idx_t row)
{
    if (indices.empty() || key == kNoKey || row == 0) {
        return;
    }
    if (start == 0) {
        emit_scope_constant(writers, indices);
    } else {
        flush_scope_run(writers, indices, start, row);
    }
}

void append_glob_paths(FileSystem &fs, const std::string &pattern, std::vector<std::string> &out)
{
    for (auto &info : fs.GlobFiles(pattern)) {
        out.push_back(std::move(info.path));
    }
}

unique_ptr<FunctionData> bind_read_x12(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &types, compat::ColumnNameList &names)
{
    auto bind = make_uniq<BindData>();
    auto &fs = FileSystem::GetFileSystem(context);
    const auto &arg = input.inputs[0];
    if (arg.IsNull()) {
        throw BinderException("read_x12: path must not be NULL");
    }
    if (arg.type().id() == LogicalTypeId::LIST) {
        for (const auto &item : ListValue::GetChildren(arg)) {
            if (item.IsNull()) {
                throw BinderException("read_x12: paths must not be NULL");
            }
            if (item.type().id() != LogicalTypeId::VARCHAR) {
                throw BinderException("read_x12: paths must be VARCHAR");
            }
            append_glob_paths(fs, StringValue::Get(item), bind->paths);
        }
    } else if (arg.type().id() == LogicalTypeId::VARCHAR) {
        append_glob_paths(fs, StringValue::Get(arg), bind->paths);
    } else {
        throw BinderException("read_x12: path must be VARCHAR or VARCHAR[]");
    }

    for (const auto &[name, value] : input.named_parameters) {
        if (value.IsNull()) {
            continue;
        }
        if (name == "tolerant") {
            bind->options.tolerant = value.GetValue<bool>();
        } else if (name == "empty_as_null") {
            bind->empty_as_null = value.GetValue<bool>();
        } else if (name == "max_transaction_bytes") {
            const auto bytes = value.GetValue<std::uint64_t>();
            if (bytes == 0) {
                throw BinderException("max_transaction_bytes must be positive");
            }
            bind->options.max_transaction_bytes = static_cast<std::size_t>(
                std::min<std::uint64_t>(bytes, std::numeric_limits<std::size_t>::max()));
        }
    }
    for (const auto &column : columns) {
        names.emplace_back(column.name);
        types.push_back(column_type(column));
    }
    return bind;
}

unique_ptr<GlobalTableFunctionState> init_global(ClientContext &, TableFunctionInitInput &input)
{
    return make_uniq<GlobalState>(input.bind_data->Cast<BindData>().paths.size());
}

unique_ptr<LocalTableFunctionState> init_local(ExecutionContext &, TableFunctionInitInput &input,
                                               GlobalTableFunctionState *)
{
    return make_uniq<LocalState>(input.column_ids);
}

void scan(ClientContext &context, TableFunctionInput &input, DataChunk &output)
{
    const auto &bind = input.bind_data->Cast<BindData>();
    auto &global = input.global_state->Cast<GlobalState>();
    auto &local = input.local_state->Cast<LocalState>();
    for (std::size_t i = 0; i < local.projected.size(); ++i) {
        if (local.projected[i] < column_count) {
            local.writers[i].init(output.data[i], local.projected[i]);
        }
    }

    const bool has_isa = !local.isa_cols.empty();
    const bool has_gs = !local.gs_cols.empty();
    const bool has_st = !local.st_cols.empty();
    const bool has_seg = !local.seg_cols.empty();

    std::uint64_t isa_key = kNoKey;
    idx_t isa_start = 0;
    std::uint64_t gs_key = kNoKey;
    idx_t gs_start = 0;
    std::uint64_t st_key = kNoKey;
    idx_t st_start = 0;

    idx_t row = 0;
    const auto capacity = output.GetCapacity();
    while (row < capacity) {
        if (!local.reader) {
            const auto index = global.next_input.fetch_add(1, std::memory_order_relaxed);
            if (index >= bind.paths.size()) {
                break;
            }
            local.path = &bind.paths[index];
            local.source.emplace(context, *local.path);
            local.reader.emplace(*local.source, bind.options);
        }

        const x12::Segment *segment;
        try {
            segment = local.reader->next();
        } catch (const x12::Error &error) {
            throw InvalidInputException("%s in '%s'", error.what(), *local.path);
        }
        if (!segment) {
            local.reader.reset();
            local.source.reset();
            global.completed_files.fetch_add(1, std::memory_order_relaxed);
            // Envelope indexes used by the writers' caches restart in each file.
            // Only return an empty chunk when this worker has exhausted all files.
            if (row > 0) {
                break;
            }
            continue;
        }

        if (has_isa) {
            const auto &env = local.reader->envelope();
            if (env.interchange_index != isa_key) [[unlikely]] {
                if (isa_key != kNoKey) {
                    flush_scope_run(local.writers, local.isa_cols, isa_start, row);
                }
                isa_key = env.interchange_index;
                isa_start = row;
                const auto &delims = local.reader->delimiters();
                for (const std::size_t idx : local.isa_cols) {
                    load_scoped_value(local.writers[idx], env, delims);
                }
            }
        }
        if (has_gs) {
            const auto &env = local.reader->envelope();
            if (env.group_index != gs_key) [[unlikely]] {
                if (gs_key != kNoKey) {
                    flush_scope_run(local.writers, local.gs_cols, gs_start, row);
                }
                gs_key = env.group_index;
                gs_start = row;
                const auto &delims = local.reader->delimiters();
                for (const std::size_t idx : local.gs_cols) {
                    load_scoped_value(local.writers[idx], env, delims);
                }
            }
        }
        if (has_st) {
            const auto &env = local.reader->envelope();
            if (env.transaction_index != st_key) [[unlikely]] {
                if (st_key != kNoKey) {
                    flush_scope_run(local.writers, local.st_cols, st_start, row);
                }
                st_key = env.transaction_index;
                st_start = row;
                const auto &delims = local.reader->delimiters();
                for (const std::size_t idx : local.st_cols) {
                    load_scoped_value(local.writers[idx], env, delims);
                }
            }
        }
        if (has_seg) {
            for (const std::size_t idx : local.seg_cols) {
                auto &w = local.writers[idx];
                switch (w.column) {
                case Column::segment_index:
                    static_cast<std::uint64_t *>(w.data)[row] = segment->segment_index;
                    break;
                case Column::byte_offset:
                    static_cast<std::uint64_t *>(w.data)[row] = segment->byte_offset;
                    break;
                case Column::tag:
                    static_cast<string_t *>(w.data)[row] = store_text(*w.vector, segment->tag);
                    break;
                case Column::elements:
                    w.append(row, segment->elements, bind.empty_as_null);
                    break;
                case Column::warnings:
                    if (segment->warnings.empty()) [[likely]] {
                        w.list_entries()[row] = {w.list_size(), 0};
                    } else {
                        w.append(row, segment->warnings, false);
                    }
                    break;
                default:
                    break;
                }
            }
        }
        ++row;
    }

    if (row > 0) {
        if (!local.file_cols.empty()) {
            const std::string_view path_sv =
                local.path ? std::string_view(*local.path) : std::string_view{};
            const bool valid_path = !path_sv.empty() && x12::is_utf8(path_sv);
            for (const std::size_t idx : local.file_cols) {
                auto &w = local.writers[idx];
                if (!valid_path) {
                    w.validity->SetInvalid(0);
                } else {
                    static_cast<string_t *>(w.data)[0] = store_text(*w.vector, path_sv);
                }
                w.vector->SetVectorType(VectorType::CONSTANT_VECTOR);
            }
        }
        finish_scope(local.writers, local.isa_cols, isa_key, isa_start, row);
        finish_scope(local.writers, local.gs_cols, gs_key, gs_start, row);
        finish_scope(local.writers, local.st_cols, st_key, st_start, row);
    }

    for (const std::size_t idx : local.seg_cols) {
        local.writers[idx].finish();
    }
    output.SetChildCardinality(row);
}

double scan_progress(ClientContext &, const FunctionData *,
                     const GlobalTableFunctionState *global_state)
{
    if (!global_state) {
        return 0.0;
    }
    const auto &global = global_state->Cast<GlobalState>();
    if (global.file_count == 0) {
        return 100.0;
    }
    const auto completed = global.completed_files.load(std::memory_order_relaxed);
    return 100.0 * static_cast<double>(completed) / static_cast<double>(global.file_count);
}

} // namespace

void register_read_x12(duckdb::ExtensionLoader &loader)
{
    duckdb::TableFunction function("read_x12", {duckdb::LogicalType::ANY}, scan, bind_read_x12,
                                   init_global, init_local);
#if DUCKDB_X12_V2
    function.GetSignature().WithTypedKwargs("options", [](duckdb::TypedKwargs &options) {
        options.Add("tolerant", duckdb::LogicalType::BOOLEAN)
            .Add("empty_as_null", duckdb::LogicalType::BOOLEAN)
            .Add("max_transaction_bytes", duckdb::LogicalType::UBIGINT);
    });
#else
    function.named_parameters["tolerant"] = duckdb::LogicalType::BOOLEAN;
    function.named_parameters["empty_as_null"] = duckdb::LogicalType::BOOLEAN;
    function.named_parameters["max_transaction_bytes"] = duckdb::LogicalType::UBIGINT;
#endif
    function.projection_pushdown = true;
    function.table_scan_progress = scan_progress;

    duckdb::CreateTableFunctionInfo info(std::move(function));
    duckdb::FunctionDescription desc;
    desc.parameter_types = {duckdb::LogicalType::ANY};
    desc.parameter_names = {"path"};
    desc.description =
        "Reads one or more X12 EDI files (or glob patterns) and returns one row per segment.";
    desc.examples = {"SELECT * FROM read_x12('test/fixtures/order_ack_855.edi')"};
    desc.categories = {"x12"};
    info.descriptions.push_back(std::move(desc));
    loader.RegisterFunction(std::move(info));
}

} // namespace duckdb_x12
