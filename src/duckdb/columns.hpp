#pragma once

#include "compat.hpp"
#include "x12/reader.hpp"
#include "x12/text.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace duckdb_x12
{

// One row per segment. The envelope columns repeat on every row so a query can filter or group
// by them without a self-join; projection pushdown means unused ones cost nothing.
enum Column : duckdb::idx_t {
    filename,
    interchange_index,
    sender_id,
    receiver_id,
    interchange_control,
    group_index,
    functional_id,
    application_sender,
    application_receiver,
    group_control,
    version,
    transaction_index,
    transaction_type,
    transaction_control,
    segment_index,
    byte_offset,
    tag,
    elements,
    component_separator,
    repetition_separator,
    warnings,
    column_count,
};

struct ColumnDef {
    const char *name;
    duckdb::LogicalTypeId type;
    bool list = false;
};

inline constexpr std::array<ColumnDef, column_count> columns = {{
    {"filename", duckdb::LogicalTypeId::VARCHAR},
    {"interchange_index", duckdb::LogicalTypeId::UBIGINT},
    {"sender_id", duckdb::LogicalTypeId::VARCHAR},
    {"receiver_id", duckdb::LogicalTypeId::VARCHAR},
    {"interchange_control", duckdb::LogicalTypeId::VARCHAR},
    {"group_index", duckdb::LogicalTypeId::UBIGINT},
    {"functional_id", duckdb::LogicalTypeId::VARCHAR},
    {"application_sender", duckdb::LogicalTypeId::VARCHAR},
    {"application_receiver", duckdb::LogicalTypeId::VARCHAR},
    {"group_control", duckdb::LogicalTypeId::VARCHAR},
    {"version", duckdb::LogicalTypeId::VARCHAR},
    {"transaction_index", duckdb::LogicalTypeId::UBIGINT},
    {"transaction_type", duckdb::LogicalTypeId::VARCHAR},
    {"transaction_control", duckdb::LogicalTypeId::VARCHAR},
    {"segment_index", duckdb::LogicalTypeId::UBIGINT},
    {"byte_offset", duckdb::LogicalTypeId::UBIGINT},
    {"tag", duckdb::LogicalTypeId::VARCHAR},
    {"elements", duckdb::LogicalTypeId::VARCHAR, true},
    {"component_separator", duckdb::LogicalTypeId::VARCHAR},
    {"repetition_separator", duckdb::LogicalTypeId::VARCHAR},
    {"warnings", duckdb::LogicalTypeId::VARCHAR, true},
}};

duckdb::LogicalType column_type(const ColumnDef &column);

// The reader already guarantees valid UTF-8 for segment tags and elements.
inline duckdb::string_t store_text(duckdb::Vector &output, std::string_view text)
{
    if (text.size() <= duckdb::string_t::INLINE_LENGTH) {
        duckdb::string_t result(static_cast<std::uint32_t>(text.size()));
        if (!text.empty()) {
            std::memcpy(result.GetPrefixWriteable(), text.data(), text.size());
        }
        return result;
    }
    return duckdb::StringVector::AddStringOrBlob(output, text.data(),
                                                 static_cast<duckdb::idx_t>(text.size()));
}

inline void set_invalid_range(duckdb::ValidityMask &v, duckdb::idx_t begin, duckdb::idx_t end)
{
    if (begin >= end) {
        return;
    }
    // Initialize the mask to the vector's full capacity via SetInvalid on the first slot.
    v.SetInvalid(begin);
    ++begin;
    if (begin >= end) {
        return;
    }
    auto *words = v.GetData();
    constexpr duckdb::idx_t kBits = duckdb::ValidityMask::BITS_PER_VALUE;
    const duckdb::idx_t first_word = begin / kBits;
    const duckdb::idx_t first_bit = begin % kBits;
    const duckdb::idx_t last_word = (end - 1) / kBits;
    const duckdb::idx_t last_bit = (end - 1) % kBits;

    using word_t = duckdb::validity_t;
    constexpr word_t all_ones = ~word_t{0};
    if (first_word == last_word) {
        const word_t mask = (all_ones << first_bit) & (all_ones >> (kBits - 1 - last_bit));
        words[first_word] &= ~mask;
        return;
    }
    words[first_word] &= ~(all_ones << first_bit);
    for (duckdb::idx_t w = first_word + 1; w < last_word; ++w) {
        words[w] = 0;
    }
    words[last_word] &= ~(all_ones >> (kBits - 1 - last_bit));
}

inline void fill_string_run(duckdb::string_t *data, duckdb::ValidityMask *validity,
                            duckdb::idx_t begin, duckdb::idx_t end, duckdb::string_t value,
                            bool is_null)
{
    if (begin >= end) {
        return;
    }
    if (is_null) {
        set_invalid_range(*validity, begin, end);
    } else {
        std::fill_n(data + begin, end - begin, value);
    }
}

inline void fill_index_run(std::uint64_t *data, duckdb::ValidityMask *validity,
                           duckdb::idx_t begin, duckdb::idx_t end, std::uint64_t value)
{
    if (begin >= end) {
        return;
    }
    if (value == 0) {
        set_invalid_range(*validity, begin, end);
    } else {
        std::fill_n(data + begin, end - begin, value);
    }
}

struct CachedString {
    duckdb::string_t value{};
    bool is_null = true;

    void set(duckdb::Vector &vec, std::string_view text)
    {
        is_null = text.empty() || !x12::is_utf8(text);
        if (!is_null) {
            value = store_text(vec, text);
        }
    }

    void set_char(duckdb::Vector &vec, char c)
    {
        if (c == '\0') {
            is_null = true;
        } else {
            set(vec, std::string_view(&c, 1));
        }
    }
};

// Reinitialize when the input document changes or the backing vector grows.
struct ColumnWriter {
    duckdb::idx_t column = 0;
    duckdb::Vector *vector = nullptr;
    void *data = nullptr;
    duckdb::ValidityMask *validity = nullptr;
    std::uint64_t cached_key = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t cached_u64 = 0;
    duckdb::string_t cached_str{};
    bool cached_null = false;

    void init(duckdb::Vector &output, duckdb::idx_t index);
    void reset_cache() noexcept;
    void reserve_list(duckdb::idx_t target_capacity);
    void finish() const;

    void append(duckdb::idx_t row, const std::vector<std::string_view> &items, bool empty_as_null)
    {
        const duckdb::idx_t count = static_cast<duckdb::idx_t>(items.size());
        const duckdb::idx_t end = size + count;
        if (end > capacity) [[unlikely]] {
            reserve_list(std::max(capacity * 2, end));
        }
        static_cast<duckdb::list_entry_t *>(data)[row] = {size, count};
        if (empty_as_null) {
            for (const auto item : items) {
                if (item.empty()) {
                    child_validity->SetInvalid(size);
                } else {
                    child_data[size] = store_text(*child, item);
                }
                ++size;
            }
        } else {
            for (const auto item : items) {
                child_data[size] = store_text(*child, item);
                ++size;
            }
        }
    }

    [[nodiscard]] duckdb::idx_t list_size() const noexcept { return size; }
    [[nodiscard]] duckdb::list_entry_t *list_entries() const noexcept
    {
        return static_cast<duckdb::list_entry_t *>(data);
    }

  private:
    duckdb::Vector *child = nullptr;
    duckdb::string_t *child_data = nullptr;
    duckdb::ValidityMask *child_validity = nullptr;
    duckdb::idx_t size = 0;
    duckdb::idx_t capacity = 0;
};

} // namespace duckdb_x12
