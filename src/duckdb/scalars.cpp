#include "columns.hpp"
#include "compat.hpp"
#include "functions.hpp"

#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_set>
#include <utility>

namespace duckdb_x12
{
using namespace duckdb;
namespace
{

constexpr std::uint64_t kNoKey = std::numeric_limits<std::uint64_t>::max();

// A parsed document has the same fields as read_x12 except filename.
LogicalType segment_list_type()
{
    child_list_t<LogicalType> fields;
    for (std::size_t i = 1; i < columns.size(); ++i) {
        fields.emplace_back(columns[i].name, column_type(columns[i]));
    }
    return LogicalType::LIST(LogicalType::STRUCT(std::move(fields)));
}

// Counts `term` and `sep` in 255-byte blocks with uint8 accumulators so compilers auto-vectorize.
std::pair<std::size_t, std::size_t> count_delimiters(std::string_view text, char term,
                                                     char sep) noexcept
{
    const auto *p = reinterpret_cast<const unsigned char *>(text.data());
    const std::size_t n = text.size();
    const auto u_term = static_cast<unsigned char>(term);
    const auto u_sep = static_cast<unsigned char>(sep);
    std::size_t total_term = 0;
    std::size_t total_sep = 0;
    std::size_t i = 0;
    while (i < n) {
        const std::size_t chunk = std::min<std::size_t>(255, n - i);
        unsigned char c_term = 0;
        unsigned char c_sep = 0;
        for (std::size_t j = 0; j < chunk; ++j) {
            const unsigned char b = p[i + j];
            c_term = static_cast<unsigned char>(c_term + static_cast<unsigned int>(b == u_term));
            c_sep = static_cast<unsigned char>(c_sep + static_cast<unsigned int>(b == u_sep));
        }
        total_term += c_term;
        total_sep += c_sep;
        i += chunk;
    }
    return {total_term, total_sep};
}

class SegmentListWriter
{
  public:
    explicit SegmentListWriter(Vector &output)
        : list_vector(output), size(ListVector::GetListSize(output)),
          capacity(ListVector::GetListCapacity(output))
    {
        refresh();
    }

    list_entry_t append_document(std::string_view text, x12::Reader &reader, bool empty_as_null)
    {
        const idx_t start = size;
        const x12::Segment *segment = reader.next();
        if (!segment) {
            return {start, 0};
        }

        // Pre-reserve once we have validated ISA and know the document's delimiters.
        if (text.size() >= 1024) {
            const std::size_t tail_off =
                std::min<std::size_t>(text.size(), static_cast<std::size_t>(segment->byte_offset) + 106);
            const auto [term_count, sep_count] = count_delimiters(
                text.substr(tail_off), reader.delimiters().segment, reader.delimiters().element);
            const idx_t est_segs =
                1 + std::min<idx_t>(static_cast<idx_t>(term_count) + 1,
                                    static_cast<idx_t>(text.size() / 8) + 64);
            const idx_t est_elems =
                static_cast<idx_t>(segment->elements.size()) +
                std::min<idx_t>(static_cast<idx_t>(sep_count) + 16,
                                static_cast<idx_t>(text.size() / 2) + 64);
            if (size + est_segs > capacity) {
                reserve_rows(std::max<idx_t>(std::max<idx_t>(64, capacity * 2), size + est_segs));
            }
            auto &elems = field(Column::elements);
            const idx_t want_elems = elems.list_size() + est_elems;
            elems.reserve_list(want_elems);
        }

        reset_scopes(size);
        while (segment) {
            if (size == capacity) {
                flush_all(size);
                reserve_rows(std::max<idx_t>(64, capacity * 2));
                reset_scopes(size);
            }

            const x12::Envelope &env = reader.envelope();
            if (env.interchange_index != isa_key) [[unlikely]] {
                flush_isa(size);
                load_isa(env, reader.delimiters(), size);
            }
            if (env.group_index != gs_key) [[unlikely]] {
                flush_gs(size);
                load_gs(env, size);
            }
            if (env.transaction_index != st_key) [[unlikely]] {
                flush_st(size);
                load_st(env, size);
            }

            seg_idx_data[size] = segment->segment_index;
            byte_off_data[size] = segment->byte_offset;
            tag_data[size] = store_text(*tag_vec, segment->tag);
            field(Column::elements).append(size, segment->elements, empty_as_null);
            if (segment->warnings.empty()) [[likely]] {
                auto &warn = field(Column::warnings);
                warn.list_entries()[size] = {warn.list_size(), 0};
            } else {
                field(Column::warnings).append(size, segment->warnings, false);
            }
            ++size;
            segment = reader.next();
        }
        flush_all(size);
        finish();
        return {start, size - start};
    }

  private:
    ColumnWriter &field(Column col) noexcept
    {
        return fields[static_cast<std::size_t>(col) - 1];
    }

    void reset_scopes(idx_t pos) noexcept
    {
        isa_key = kNoKey;
        gs_key = kNoKey;
        st_key = kNoKey;
        isa_start = pos;
        gs_start = pos;
        st_start = pos;
    }

    void load_isa(const x12::Envelope &env, const x12::Delimiters &delims, idx_t pos)
    {
        isa_key = env.interchange_index;
        isa_start = pos;
        isa_sender.set(*field(Column::sender_id).vector, env.isa06);
        isa_receiver.set(*field(Column::receiver_id).vector, env.isa08);
        isa_control.set(*field(Column::interchange_control).vector, env.isa13);
        isa_comp_sep.set_char(*field(Column::component_separator).vector, delims.component);
        isa_rep_sep.set_char(*field(Column::repetition_separator).vector, delims.repetition);
    }

    void flush_isa(idx_t end)
    {
        if (isa_key == kNoKey || isa_start >= end) {
            return;
        }
        auto &f_idx = field(Column::interchange_index);
        fill_index_run(static_cast<std::uint64_t *>(f_idx.data), f_idx.validity, isa_start, end,
                       isa_key);
        auto &f_sender = field(Column::sender_id);
        fill_string_run(static_cast<string_t *>(f_sender.data), f_sender.validity, isa_start, end,
                        isa_sender.value, isa_sender.is_null);
        auto &f_recv = field(Column::receiver_id);
        fill_string_run(static_cast<string_t *>(f_recv.data), f_recv.validity, isa_start, end,
                        isa_receiver.value, isa_receiver.is_null);
        auto &f_ctrl = field(Column::interchange_control);
        fill_string_run(static_cast<string_t *>(f_ctrl.data), f_ctrl.validity, isa_start, end,
                        isa_control.value, isa_control.is_null);
        auto &f_comp = field(Column::component_separator);
        fill_string_run(static_cast<string_t *>(f_comp.data), f_comp.validity, isa_start, end,
                        isa_comp_sep.value, isa_comp_sep.is_null);
        auto &f_rep = field(Column::repetition_separator);
        fill_string_run(static_cast<string_t *>(f_rep.data), f_rep.validity, isa_start, end,
                        isa_rep_sep.value, isa_rep_sep.is_null);
        isa_start = end;
    }

    void load_gs(const x12::Envelope &env, idx_t pos)
    {
        gs_key = env.group_index;
        gs_start = pos;
        gs_func.set(*field(Column::functional_id).vector, env.gs01);
        gs_sender.set(*field(Column::application_sender).vector, env.gs02);
        gs_receiver.set(*field(Column::application_receiver).vector, env.gs03);
        gs_control.set(*field(Column::group_control).vector, env.gs06);
        gs_version.set(*field(Column::version).vector, env.gs08);
    }

    void flush_gs(idx_t end)
    {
        if (gs_key == kNoKey || gs_start >= end) {
            return;
        }
        auto &f_idx = field(Column::group_index);
        fill_index_run(static_cast<std::uint64_t *>(f_idx.data), f_idx.validity, gs_start, end,
                       gs_key);
        auto &f_func = field(Column::functional_id);
        fill_string_run(static_cast<string_t *>(f_func.data), f_func.validity, gs_start, end,
                        gs_func.value, gs_func.is_null);
        auto &f_sender = field(Column::application_sender);
        fill_string_run(static_cast<string_t *>(f_sender.data), f_sender.validity, gs_start, end,
                        gs_sender.value, gs_sender.is_null);
        auto &f_recv = field(Column::application_receiver);
        fill_string_run(static_cast<string_t *>(f_recv.data), f_recv.validity, gs_start, end,
                        gs_receiver.value, gs_receiver.is_null);
        auto &f_ctrl = field(Column::group_control);
        fill_string_run(static_cast<string_t *>(f_ctrl.data), f_ctrl.validity, gs_start, end,
                        gs_control.value, gs_control.is_null);
        auto &f_ver = field(Column::version);
        fill_string_run(static_cast<string_t *>(f_ver.data), f_ver.validity, gs_start, end,
                        gs_version.value, gs_version.is_null);
        gs_start = end;
    }

    void load_st(const x12::Envelope &env, idx_t pos)
    {
        st_key = env.transaction_index;
        st_start = pos;
        st_type.set(*field(Column::transaction_type).vector, env.st01);
        st_control.set(*field(Column::transaction_control).vector, env.st02);
    }

    void flush_st(idx_t end)
    {
        if (st_key == kNoKey || st_start >= end) {
            return;
        }
        auto &f_idx = field(Column::transaction_index);
        fill_index_run(static_cast<std::uint64_t *>(f_idx.data), f_idx.validity, st_start, end,
                       st_key);
        auto &f_type = field(Column::transaction_type);
        fill_string_run(static_cast<string_t *>(f_type.data), f_type.validity, st_start, end,
                        st_type.value, st_type.is_null);
        auto &f_ctrl = field(Column::transaction_control);
        fill_string_run(static_cast<string_t *>(f_ctrl.data), f_ctrl.validity, st_start, end,
                        st_control.value, st_control.is_null);
        st_start = end;
    }

    void flush_all(idx_t end)
    {
        flush_st(end);
        flush_gs(end);
        flush_isa(end);
    }

    void reserve_rows(idx_t new_capacity)
    {
        finish();
        ListVector::Reserve(list_vector, new_capacity);
        capacity = ListVector::GetListCapacity(list_vector);
        refresh();
    }

    // Resizing a struct can invalidate all its field buffers.
    void refresh()
    {
        auto &rows = compat::list_child(list_vector);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fields[i].init(compat::struct_child(rows, i), i + 1);
        }
        seg_idx_data = static_cast<std::uint64_t *>(field(Column::segment_index).data);
        byte_off_data = static_cast<std::uint64_t *>(field(Column::byte_offset).data);
        tag_vec = field(Column::tag).vector;
        tag_data = static_cast<string_t *>(field(Column::tag).data);
    }

    void finish()
    {
        for (const auto &f : fields) {
            f.finish();
        }
        ListVector::SetListSize(list_vector, size);
    }

    Vector &list_vector;
    idx_t size;
    idx_t capacity;
    std::array<ColumnWriter, column_count - 1> fields{};

    std::uint64_t *seg_idx_data = nullptr;
    std::uint64_t *byte_off_data = nullptr;
    Vector *tag_vec = nullptr;
    string_t *tag_data = nullptr;

    std::uint64_t isa_key = kNoKey;
    idx_t isa_start = 0;
    CachedString isa_sender;
    CachedString isa_receiver;
    CachedString isa_control;
    CachedString isa_comp_sep;
    CachedString isa_rep_sep;

    std::uint64_t gs_key = kNoKey;
    idx_t gs_start = 0;
    CachedString gs_func;
    CachedString gs_sender;
    CachedString gs_receiver;
    CachedString gs_control;
    CachedString gs_version;

    std::uint64_t st_key = kNoKey;
    idx_t st_start = 0;
    CachedString st_type;
    CachedString st_control;
};

void parse(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat text_data;
    compat::to_unified_format(input.data[0], input.size(), text_data);
    const auto *texts = UnifiedVectorFormat::GetData<string_t>(text_data);

    UnifiedVectorFormat tolerant_data;
    const bool *tolerant_vals = nullptr;
    if (input.ColumnCount() > 1) {
        compat::to_unified_format(input.data[1], input.size(), tolerant_data);
        tolerant_vals = UnifiedVectorFormat::GetData<bool>(tolerant_data);
    }

    UnifiedVectorFormat nulls_data;
    const bool *nulls_vals = nullptr;
    if (input.ColumnCount() > 2) {
        compat::to_unified_format(input.data[2], input.size(), nulls_data);
        nulls_vals = UnifiedVectorFormat::GetData<bool>(nulls_data);
    }

    compat::set_flat_size(output, input.size());
    auto *entries = compat::flat_data<list_entry_t>(output);
    auto &out_validity = compat::flat_validity(output);
    SegmentListWriter writer(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto text_idx = text_data.sel->get_index(row);
        const auto tol_idx = tolerant_vals ? tolerant_data.sel->get_index(row) : 0;
        const auto null_idx = nulls_vals ? nulls_data.sel->get_index(row) : 0;
        if (!text_data.validity.RowIsValid(text_idx) ||
            (tolerant_vals && !tolerant_data.validity.RowIsValid(tol_idx)) ||
            (nulls_vals && !nulls_data.validity.RowIsValid(null_idx))) {
            entries[row] = {ListVector::GetListSize(output), 0};
            out_validity.SetInvalid(row);
            continue;
        }
        const auto &text = texts[text_idx];
        const std::string_view sv(text.GetData(), static_cast<std::size_t>(text.GetSize()));
        x12::Options options;
        options.tolerant = tolerant_vals && tolerant_vals[tol_idx];
        const bool nulls = nulls_vals && nulls_vals[null_idx];
        try {
            x12::Reader reader(sv, options);
            entries[row] = writer.append_document(sv, reader, nulls);
        } catch (const x12::Error &error) {
            throw InvalidInputException("x12_parse: %s", error.what());
        }
    }
}

// Search from the 1-based start position. A first match with a NULL value
// takes precedence over any later match.
template <bool any> void pair(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat lists_data;
    compat::to_unified_format(input.data[0], input.size(), lists_data);
    const auto *lists = UnifiedVectorFormat::GetData<list_entry_t>(lists_data);

    UnifiedVectorFormat items_data;
    compat::to_unified_format(compat::list_child(input.data[0]),
                              ListVector::GetListSize(input.data[0]), items_data);
    const auto *items = UnifiedVectorFormat::GetData<string_t>(items_data);

    UnifiedVectorFormat starts_data;
    compat::to_unified_format(input.data[1], input.size(), starts_data);
    const auto *starts = UnifiedVectorFormat::GetData<int64_t>(starts_data);

    UnifiedVectorFormat qualifiers_data;
    compat::to_unified_format(input.data[2], input.size(), qualifiers_data);
    UnifiedVectorFormat choices;
    if constexpr (any) {
        compat::to_unified_format(compat::list_child(input.data[2]),
                                  ListVector::GetListSize(input.data[2]), choices);
    }
    const auto &values = any ? choices : qualifiers_data;
    const auto *qualifiers = UnifiedVectorFormat::GetData<string_t>(values);

    compat::set_flat_size(output, input.size());
    auto *result = compat::flat_data<string_t>(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto list_idx = lists_data.sel->get_index(row);
        const auto start_idx = starts_data.sel->get_index(row);
        const auto qual_idx = qualifiers_data.sel->get_index(row);
        if (!lists_data.validity.RowIsValid(list_idx) ||
            !starts_data.validity.RowIsValid(start_idx) ||
            !qualifiers_data.validity.RowIsValid(qual_idx) || starts[start_idx] < 1) {
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &list = lists[list_idx];
        const auto start = static_cast<idx_t>(starts[start_idx] - 1);
        list_entry_t range(qual_idx, 1);
        if constexpr (any) {
            range = UnifiedVectorFormat::GetData<list_entry_t>(qualifiers_data)[qual_idx];
        }
        bool found = false;
        for (idx_t q = 0; q < range.length && !found; ++q) {
            const auto idx = any ? values.sel->get_index(range.offset + q) : qual_idx;
            if (!values.validity.RowIsValid(idx))
                continue;
            const auto &want = qualifiers[idx];
            for (idx_t i = start; i + 1 < list.length; i += 2) {
                const auto key_idx = items_data.sel->get_index(list.offset + i);
                if (!items_data.validity.RowIsValid(key_idx) || items[key_idx] != want) {
                    continue;
                }
                const auto val_idx = items_data.sel->get_index(list.offset + i + 1);
                if (items_data.validity.RowIsValid(val_idx) &&
                    (!any || items[val_idx].GetSize() != 0)) {
                    result[row] = StringVector::AddString(output, items[val_idx]);
                    found = true;
                }
                break;
            }
        }
        if (!found) {
            FlatVector::SetNull(output, row, true);
        }
    }
}

void pairs(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat lists_data;
    compat::to_unified_format(input.data[0], input.size(), lists_data);
    const auto *lists = UnifiedVectorFormat::GetData<list_entry_t>(lists_data);

    UnifiedVectorFormat items_data;
    compat::to_unified_format(compat::list_child(input.data[0]),
                              ListVector::GetListSize(input.data[0]), items_data);
    const auto *items = UnifiedVectorFormat::GetData<string_t>(items_data);

    UnifiedVectorFormat starts_data;
    compat::to_unified_format(input.data[1], input.size(), starts_data);
    const auto *starts = UnifiedVectorFormat::GetData<int64_t>(starts_data);

    compat::set_flat_size(output, input.size());
    auto *entries = compat::flat_data<list_entry_t>(output);
    idx_t capacity = 0;
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto li = lists_data.sel->get_index(row);
        const auto si = starts_data.sel->get_index(row);
        if (!lists_data.validity.RowIsValid(li) || !starts_data.validity.RowIsValid(si) ||
            starts[si] < 1) {
            FlatVector::SetNull(output, row, true);
            entries[row] = {0, 0};
            continue;
        }
        const auto &list = lists[li];
        const auto start = static_cast<idx_t>(starts[si] - 1);
        entries[row] = {list.offset + std::min(start, list.length),
                        (list.length - std::min(start, list.length)) / 2};
        capacity += entries[row].length;
    }
    ListVector::Reserve(output, capacity);
    ListVector::SetListSize(output, capacity);
    auto &child = compat::list_child(output);
    auto &keys = compat::struct_child(child, 0);
    auto &vals = compat::struct_child(child, 1);
    auto *k = compat::flat_data<string_t>(keys);
    auto *v = compat::flat_data<string_t>(vals);
    idx_t n = 0;
    std::unordered_set<std::string_view> seen;
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto source = entries[row];
        const auto begin = n;
        seen.clear();
        for (idx_t i = 0; i < source.length; ++i) {
            const auto key = items_data.sel->get_index(source.offset + 2 * i);
            if (!items_data.validity.RowIsValid(key) || !items[key].GetSize())
                continue;
            // Avoid hashing and allocation for short segment lists.
            if (source.length <= 16) {
                if (std::find(k + begin, k + n, items[key]) != k + n)
                    continue;
            } else if (!seen.emplace(items[key].GetData(), items[key].GetSize()).second)
                continue;
            k[n] = StringVector::AddString(keys, items[key]);
            const auto val = items_data.sel->get_index(source.offset + 2 * i + 1);
            if (items_data.validity.RowIsValid(val) && items[val].GetSize())
                v[n] = StringVector::AddString(vals, items[val]);
            else
                FlatVector::SetNull(vals, n, true);
            ++n;
        }
        entries[row] = {begin, n - begin};
    }
    ListVector::SetListSize(output, n);
}

// Count sorted loop starts at or before a segment, including tied starts.
void loop_ordinal(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat lists, starts, positions;
    compat::to_unified_format(input.data[0], input.size(), lists);
    compat::to_unified_format(compat::list_child(input.data[0]),
                              ListVector::GetListSize(input.data[0]), starts);
    compat::to_unified_format(input.data[1], input.size(), positions);
    const auto *entries = UnifiedVectorFormat::GetData<list_entry_t>(lists);
    const auto *indices = UnifiedVectorFormat::GetData<uint64_t>(starts);
    const auto *segments = UnifiedVectorFormat::GetData<uint64_t>(positions);
    compat::set_flat_size(output, input.size());
    auto *result = compat::flat_data<int64_t>(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto li = lists.sel->get_index(row);
        const auto pi = positions.sel->get_index(row);
        if (!lists.validity.RowIsValid(li) || !positions.validity.RowIsValid(pi)) {
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &entry = entries[li];
        idx_t lo = 0, hi = entry.length;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            const auto idx = starts.sel->get_index(entry.offset + mid);
            if (starts.validity.RowIsValid(idx) && indices[idx] <= segments[pi]) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        result[row] = static_cast<int64_t>(lo);
    }
}

} // namespace

void register_scalars(ExtensionLoader &loader)
{
    ScalarFunctionSet functions("x12_parse");
    const auto result = segment_list_type();
    for (const auto content : {LogicalType::VARCHAR, LogicalType::BLOB}) {
        for (std::size_t flags = 0; flags <= 2; ++flags) {
            vector<LogicalType> arguments{content};
            arguments.insert(arguments.end(), flags, LogicalType::BOOLEAN);
            ScalarFunction fn("x12_parse", std::move(arguments), result, parse);
            fn.SetFallible();
            functions.AddFunction(std::move(fn));
        }
    }
    CreateScalarFunctionInfo parse_info(std::move(functions));
    FunctionDescription parse_desc;
    parse_desc.description = "Parse an X12 EDI document into a list of segment structs";
    parse_desc.parameter_names = {"content", "tolerant", "empty_as_null"};
    parse_desc.examples = {"x12_parse('ISA*00*...')", "x12_parse(raw_blob, true, true)"};
    parse_desc.categories = {"x12"};
    parse_info.descriptions.push_back(std::move(parse_desc));
    loader.RegisterFunction(std::move(parse_info));

    loader.RegisterFunction(ScalarFunction(
        "x12_loop_ordinal", {LogicalType::LIST(LogicalType::UBIGINT), LogicalType::UBIGINT},
        LogicalType::BIGINT, loop_ordinal));
    const auto strings = LogicalType::LIST(LogicalType::VARCHAR);
    loader.RegisterFunction(ScalarFunction("x12_pair_any", {strings, LogicalType::BIGINT, strings},
                                           LogicalType::VARCHAR, pair<true>));
    loader.RegisterFunction(
        ScalarFunction("x12_pairs", {strings, LogicalType::BIGINT},
                       LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR), pairs));
    ScalarFunction lookup(
        "x12_pair",
        {LogicalType::LIST(LogicalType::VARCHAR), LogicalType::BIGINT, LogicalType::VARCHAR},
        LogicalType::VARCHAR, pair<false>);
    CreateScalarFunctionInfo pair_info(std::move(lookup));
    FunctionDescription pair_desc;
    pair_desc.description =
        "Look up a qualifier/value pair in a segment elements list starting at a 1-based index";
    pair_desc.parameter_names = {"elements", "start", "qualifier"};
    pair_desc.examples = {"x12_pair(elements, 1, 'REF')"};
    pair_desc.categories = {"x12"};
    pair_info.descriptions.push_back(std::move(pair_desc));
    loader.RegisterFunction(std::move(pair_info));
}

} // namespace duckdb_x12
