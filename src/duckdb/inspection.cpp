#include "columns.hpp"
#include "functions.hpp"

#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

namespace duckdb_x12
{
using namespace duckdb;
namespace
{

void put_text(Vector &vec, idx_t row, std::string_view text)
{
    CachedString value;
    value.set(vec, text);
    if (value.is_null) {
        FlatVector::SetNull(vec, row, true);
    } else {
        compat::flat_data<string_t>(vec)[row] = value.value;
    }
}

void sniff(x12::Reader &reader, Vector &output, idx_t row)
{
    const auto *isa = reader.next();
    if (!isa) {
        FlatVector::SetNull(output, row, true);
        return;
    }
    const auto &d = reader.delimiters();
    const auto &env = reader.envelope();
    const auto delimiter = [&](size_t field, char c) {
        put_text(compat::struct_child(output, field), row,
                 c ? std::string_view(&c, 1) : std::string_view{});
    };
    delimiter(0, d.element);
    delimiter(1, d.segment);
    delimiter(2, d.component);
    delimiter(3, d.repetition);
    put_text(compat::struct_child(output, 4), row, isa->elements[11]);
    put_text(compat::struct_child(output, 5), row, env.isa06);
    put_text(compat::struct_child(output, 6), row, env.isa08);
}

void first_type(x12::Reader &reader, Vector &output, idx_t row)
{
    while (const auto *segment = reader.next()) {
        if (segment->tag == "ST") {
            put_text(output, row, segment->elements[0]);
            return;
        }
    }
    FlatVector::SetNull(output, row, true);
}

int64_t scan_all(x12::Reader &reader)
{
    int64_t count = 0;
    while (reader.next()) {
        ++count;
    }
    return count;
}

void count_segments(x12::Reader &reader, Vector &output, idx_t row)
{
    compat::flat_data<int64_t>(output)[row] = scan_all(reader);
}

void validate(x12::Reader &reader, Vector &output, idx_t row)
{
    x12::Issue issue{};
    try {
        if (scan_all(reader) == 0) {
            issue = {"X12.ENVELOPE.ISA_REQUIRED", "ISA", 0, 1, 0};
        }
    } catch (const x12::Error &error) {
        issue = error.issue();
    }
    const bool valid = issue.code.empty();
    compat::flat_data<bool>(compat::struct_child(output, 0))[row] = valid;
    if (valid) {
        for (size_t i = 1; i < 6; ++i) {
            FlatVector::SetNull(compat::struct_child(output, i), row, true);
        }
        return;
    }
    put_text(compat::struct_child(output, 1), row, issue.code);
    put_text(compat::struct_child(output, 2), row, issue.segment);
    auto &element = compat::struct_child(output, 3);
    if (issue.element) {
        compat::flat_data<uint64_t>(element)[row] = issue.element;
    } else {
        FlatVector::SetNull(element, row, true);
    }
    compat::flat_data<uint64_t>(compat::struct_child(output, 4))[row] = issue.segment_index;
    compat::flat_data<uint64_t>(compat::struct_child(output, 5))[row] = issue.byte_offset;
}

template <auto inspect> void run(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat data;
    compat::to_unified_format(input.data[0], input.size(), data);
    const auto *texts = UnifiedVectorFormat::GetData<string_t>(data);
    compat::set_flat_size(output, input.size());
    if (output.GetType().id() == LogicalTypeId::STRUCT) {
        for (size_t i = 0; i < StructType::GetChildCount(output.GetType()); ++i) {
            compat::set_flat_size(compat::struct_child(output, i), input.size());
        }
    }
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto index = data.sel->get_index(row);
        if (!data.validity.RowIsValid(index)) {
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &text = texts[index];
        x12::Reader reader(std::string_view(text.GetData(), text.GetSize()));
        try {
            inspect(reader, output, row);
        } catch (const x12::Error &error) {
            if constexpr (inspect == count_segments) {
                throw InvalidInputException("x12_count: %s", error.what());
            } else {
                // A malformed prefix has no usable header or transaction type.
                FlatVector::SetNull(output, row, true);
            }
        }
    }
}

void add(ExtensionLoader &loader, const char *name, const LogicalType &result,
         scalar_function_t callback, const string &description)
{
    ScalarFunctionSet functions(name);
    for (const auto content : {LogicalType::VARCHAR, LogicalType::BLOB}) {
        ScalarFunction fn(name, {content}, result, callback);
        fn.SetFallible();
        functions.AddFunction(std::move(fn));
    }
    CreateScalarFunctionInfo info(std::move(functions));
    FunctionDescription desc;
    desc.description = description;
    desc.parameter_names = {"content"};
    desc.examples = {string(name) + "(content)"};
    desc.categories = {"x12"};
    info.descriptions.push_back(std::move(desc));
    loader.RegisterFunction(std::move(info));
}

} // namespace

void register_inspection(ExtensionLoader &loader)
{
    const auto str = LogicalType::VARCHAR;
    const auto number = LogicalType::UBIGINT;
    add(loader, "x12_sniff",
        LogicalType::STRUCT({{"element_separator", str},
                             {"segment_terminator", str},
                             {"component_separator", str},
                             {"repetition_separator", str},
                             {"version", str},
                             {"sender_id", str},
                             {"receiver_id", str}}),
        run<sniff>, "Read delimiters and identifiers from the first ISA header, or NULL");
    add(loader, "x12_type", str, run<first_type>, "Read the first ST01 transaction type, or NULL");
    add(loader, "x12_count", LogicalType::BIGINT, run<count_segments>,
        "Count all X12 segments including envelopes with strict validation");
    add(loader, "x12_validate",
        LogicalType::STRUCT({{"valid", LogicalType::BOOLEAN},
                             {"code", str},
                             {"segment", str},
                             {"element", number},
                             {"segment_index", number},
                             {"byte_offset", number}}),
        run<validate>, "Check X12 envelopes and return the first error code and position");
}

} // namespace duckdb_x12
