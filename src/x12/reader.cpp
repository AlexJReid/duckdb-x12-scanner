#include "reader.hpp"

#include "text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <optional>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#define X12_SIMD_SSE2 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define X12_SIMD_NEON 1
#endif

namespace x12 {
namespace {

constexpr std::size_t kReadBufferBytes = 256u * 1024u;
constexpr std::size_t kIsaRecordLength = 106;
constexpr std::size_t kMaxControlLength = 63;
constexpr std::size_t kMaxCountDigits = 31;

// Standard X12 fixed widths for ISA01..ISA16.
constexpr std::array<std::size_t, 16> kIsaFieldWidths = {
    2, 10, 2, 10, 2, 15, 2, 15, 6, 4, 1, 5, 9, 1, 1, 1,
};

constexpr bool is_eol(char c) noexcept { return c == '\r' || c == '\n'; }
constexpr bool is_ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_whitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::optional<std::size_t> parse_unsigned(std::string_view text) noexcept
{
    if (text.empty() || text.size() > kMaxCountDigits) {
        return std::nullopt;
    }
    std::size_t value = 0;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<unsigned> parse_digits(std::string_view text) noexcept
{
    if (text.empty() || !std::ranges::all_of(text, is_ascii_digit)) {
        return std::nullopt;
    }
    unsigned value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

// GS04 is CCYYMMDD (004010+) or legacy YYMMDD (interpreted in 20xx).
bool is_valid_gs_date(std::string_view text) noexcept
{
    if (text.size() != 8 && text.size() != 6) {
        return false;
    }
    const bool six_digit = text.size() == 6;
    const auto year_raw = parse_digits(text.substr(0, six_digit ? 2 : 4));
    const auto month_raw = parse_digits(text.substr(six_digit ? 2 : 4, 2));
    const auto day_raw = parse_digits(text.substr(six_digit ? 4 : 6, 2));
    if (!year_raw || !month_raw || !day_raw) {
        return false;
    }
    const int year = static_cast<int>(six_digit ? 2000u + *year_raw : *year_raw);
    const std::chrono::year_month_day ymd{
        std::chrono::year{year},
        std::chrono::month{*month_raw},
        std::chrono::day{*day_raw},
    };
    return ymd.ok();
}

std::string_view rtrim_spaces(std::string_view text) noexcept
{
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    return text;
}

bool is_valid_isa_version(std::string_view version) noexcept
{
    return version.size() == 5 && std::ranges::all_of(version, is_ascii_digit);
}

bool delimiters_valid(const Delimiters &d) noexcept
{
    const auto forbidden = [](char c) { return c == '\0' || is_eol(c); };
    if (forbidden(d.element) || forbidden(d.component)) {
        return false;
    }
    // Pre-00402 interchanges may use CR/LF as segment terminator.
    const bool allow_eol_term = !d.repetition_enabled;
    if (d.segment == '\0' || (!allow_eol_term && is_eol(d.segment))) {
        return false;
    }
    if (d.element == d.component || d.element == d.segment || d.component == d.segment) {
        return false;
    }
    if (d.repetition_enabled) {
        if (forbidden(d.repetition) || d.repetition == d.element || d.repetition == d.component ||
            d.repetition == d.segment) {
            return false;
        }
    }
    return true;
}

std::string format_issue(const Issue &issue)
{
    std::string out(issue.code);
    out += " at segment ";
    out += std::to_string(issue.segment_index);
    if (issue.element != 0 && issue.segment != "UNK") {
        out += " (";
        out += issue.segment;
        if (issue.element < 10) {
            out += '0';
        }
        out += std::to_string(issue.element);
        out += ')';
    }
    out += ", byte ";
    out += std::to_string(issue.byte_offset);
    return out;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// MemorySource & Error

std::size_t MemorySource::read(std::span<char> out)
{
    const std::size_t count = std::min(out.size(), remaining_.size());
    if (count == 0) {
        return 0;
    }
    std::memcpy(out.data(), remaining_.data(), count);
    remaining_.remove_prefix(count);
    return count;
}

Error::Error(const Issue &issue) : std::runtime_error(format_issue(issue)), issue_(issue) {}

// ---------------------------------------------------------------------------------------------
// Reader::StreamCursor

Reader::StreamCursor::StreamCursor(ByteSource &source)
    : source_(&source), buf_(kReadBufferBytes), data_(buf_.data())
{
}

Reader::StreamCursor::StreamCursor(std::string_view text) noexcept
    : data_(text.data()), tail_(text.size())
{
}

std::string_view Reader::StreamCursor::available() const noexcept
{
    return {data_ + head_, tail_ - head_};
}

void Reader::StreamCursor::advance(std::size_t count) noexcept
{
    head_ += count;
    offset_ += count;
    if (head_ == tail_ && source_) {
        head_ = 0;
        tail_ = 0;
    }
}

bool Reader::StreamCursor::ensure(std::size_t count)
{
    if (tail_ - head_ >= count) {
        return true;
    }
    if (!source_) {
        return false;
    }
    if (head_ > 0) {
        const std::size_t remaining = tail_ - head_;
        if (remaining > 0) {
            std::memmove(buf_.data(), buf_.data() + head_, remaining);
        }
        head_ = 0;
        tail_ = remaining;
    }
    if (buf_.size() < count) {
        buf_.resize(std::max(count, buf_.size() * 2));
        data_ = buf_.data();
    }
    while (tail_ < count) {
        const std::size_t got =
            source_->read(std::span<char>(buf_.data() + tail_, buf_.size() - tail_));
        if (got == 0) {
            return false;
        }
        tail_ += got;
    }
    return true;
}

bool Reader::StreamCursor::skip_while(bool (*pred)(char) noexcept)
{
    while (true) {
        if (head_ == tail_ && !ensure(1)) {
            return false;
        }
        const std::string_view chunk = available();
        std::size_t i = 0;
        while (i < chunk.size() && pred(chunk[i])) {
            i++;
        }
        if (i > 0) {
            advance(i);
        }
        if (head_ < tail_) {
            return true;
        }
    }
}

bool Reader::StreamCursor::skip_inter_segment_ws(char term, bool eol_term)
{
    while (true) {
        if (head_ == tail_ && !ensure(1)) {
            return false;
        }
        const std::size_t start = head_;
        if (!eol_term) {
            while (head_ < tail_ && is_eol(data_[head_])) {
                head_++;
            }
        } else {
            while (head_ < tail_) {
                const char ch = data_[head_];
                if (ch == term || !(is_eol(ch) || ch == ' ' || ch == '\t')) {
                    break;
                }
                head_++;
            }
        }
        offset_ += head_ - start;
        if (head_ < tail_) {
            return true;
        }
        if (!source_) {
            return false;
        }
        head_ = 0;
        tail_ = 0;
    }
}

void Reader::StreamCursor::consume_utf8_bom()
{
    if (offset_ != 0) {
        return;
    }
    if (!ensure(3)) {
        return;
    }
    const std::string_view prefix = available();
    if (static_cast<unsigned char>(prefix[0]) == 0xef &&
        static_cast<unsigned char>(prefix[1]) == 0xbb &&
        static_cast<unsigned char>(prefix[2]) == 0xbf) {
        advance(3);
    }
}

bool Reader::StreamCursor::read_exact(std::string &out, std::size_t count)
{
    out.clear();
    out.reserve(count);
    while (out.size() < count) {
        if (head_ == tail_ && !ensure(1)) {
            return false;
        }
        const std::string_view chunk = available();
        const std::size_t take = std::min(chunk.size(), count - out.size());
        out.append(chunk.data(), take);
        advance(take);
    }
    return true;
}

Reader::ReadStatus Reader::StreamCursor::read_until(std::string_view &out, std::string &scratch,
                                                    char delimiter, std::size_t max_bytes,
                                                    bool &exceeded)
{
    exceeded = false;
    if (head_ == tail_ && !ensure(1)) {
        out = {};
        return ReadStatus::eof;
    }

    const std::string_view first_chunk = available();
    const auto *first_hit =
        static_cast<const char *>(std::memchr(first_chunk.data(), delimiter, first_chunk.size()));
    if (first_hit != nullptr) {
        const std::size_t run = static_cast<std::size_t>(first_hit - first_chunk.data());
        if (run > max_bytes) {
            exceeded = true;
            return ReadStatus::unterminated;
        }
        out = std::string_view(first_chunk.data(), run);
        advance(run + 1); // Consume the segment and its terminator; buffer stays valid until next ensure().
        return ReadStatus::complete;
    }

    scratch.clear();
    if (first_chunk.size() > max_bytes) {
        exceeded = true;
        return ReadStatus::unterminated;
    }
    scratch.append(first_chunk.data(), first_chunk.size());
    advance(first_chunk.size());

    while (true) {
        if (head_ == tail_ && !ensure(1)) {
            out = scratch;
            return scratch.empty() ? ReadStatus::eof : ReadStatus::unterminated;
        }
        const std::string_view chunk = available();
        const auto *hit = static_cast<const char *>(std::memchr(chunk.data(), delimiter, chunk.size()));
        const std::size_t run = hit != nullptr ? static_cast<std::size_t>(hit - chunk.data())
                                               : chunk.size();
        if (run > max_bytes - scratch.size()) {
            exceeded = true;
            return ReadStatus::unterminated;
        }
        if (run > 0) {
            scratch.append(chunk.data(), run);
            advance(run);
        }
        if (hit != nullptr) {
            advance(1); // Consume the segment terminator.
            out = scratch;
            return ReadStatus::complete;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Reader lifecycle

Reader::Reader(ByteSource &source, Options options) : cursor_(source), options_(options)
{
    if (options_.max_transaction_bytes == 0) {
        throw std::invalid_argument("max_transaction_bytes must be positive");
    }
    current_.elements.reserve(32);
}

Reader::Reader(std::string_view text, Options options) : cursor_(text), options_(options)
{
    if (options_.max_transaction_bytes == 0) {
        throw std::invalid_argument("max_transaction_bytes must be positive");
    }
    current_.elements.reserve(32);
}

void Reader::clear_closed_envelope() noexcept
{
    if (!has_pending_close_) {
        return;
    }
    has_pending_close_ = false;
    switch (pending_close_) {
    case Scope::root:
        break;
    case Scope::interchange:
        envelope_ = Envelope{};
        break;
    case Scope::group:
        envelope_.group_index = 0;
        envelope_.gs01.clear();
        envelope_.gs02.clear();
        envelope_.gs03.clear();
        envelope_.gs06.clear();
        envelope_.gs08.clear();
        break;
    case Scope::transaction:
        envelope_.transaction_index = 0;
        envelope_.st01.clear();
        envelope_.st02.clear();
        break;
    }
}

const Segment *Reader::next()
{
    current_.warnings.clear();
    clear_closed_envelope();

    while (true) {
        if (scope_ == Scope::root) {
            if (!open_interchange()) {
                return nullptr;
            }
        } else {
            if (!read_next_segment()) {
                continue;
            }
            const auto classify = [](std::string_view tag) noexcept -> ControlTag {
                const std::size_t n = tag.size();
                if (n == 2) {
                    const unsigned int code =
                        (static_cast<unsigned int>(static_cast<unsigned char>(tag[0])) << 8u) |
                        static_cast<unsigned int>(static_cast<unsigned char>(tag[1]));
                    switch (code) {
                    case (static_cast<unsigned int>('S') << 8u) | static_cast<unsigned int>('E'):
                        return ControlTag::se;
                    case (static_cast<unsigned int>('S') << 8u) | static_cast<unsigned int>('T'):
                        return ControlTag::st;
                    case (static_cast<unsigned int>('G') << 8u) | static_cast<unsigned int>('S'):
                        return ControlTag::gs;
                    case (static_cast<unsigned int>('G') << 8u) | static_cast<unsigned int>('E'):
                        return ControlTag::ge;
                    default:
                        return ControlTag::none;
                    }
                }
                if (n == 3) {
                    const unsigned int code =
                        (static_cast<unsigned int>(static_cast<unsigned char>(tag[0])) << 16u) |
                        (static_cast<unsigned int>(static_cast<unsigned char>(tag[1])) << 8u) |
                        static_cast<unsigned int>(static_cast<unsigned char>(tag[2]));
                    switch (code) {
                    case (static_cast<unsigned int>('I') << 16u) |
                        (static_cast<unsigned int>('E') << 8u) | static_cast<unsigned int>('A'):
                        return ControlTag::iea;
                    case (static_cast<unsigned int>('I') << 16u) |
                        (static_cast<unsigned int>('S') << 8u) | static_cast<unsigned int>('A'):
                        return ControlTag::isa;
                    case (static_cast<unsigned int>('B') << 16u) |
                        (static_cast<unsigned int>('I') << 8u) | static_cast<unsigned int>('N'):
                        return ControlTag::bin;
                    case (static_cast<unsigned int>('T') << 16u) |
                        (static_cast<unsigned int>('A') << 8u) | static_cast<unsigned int>('1'):
                        return ControlTag::ta1;
                    default:
                        return ControlTag::none;
                    }
                }
                return ControlTag::none;
            };
            const ControlTag kind = classify(current_.tag);
            if (kind == ControlTag::bin) [[unlikely]] {
                raise("X12.SYNTAX.BINARY_UNSUPPORTED", "BIN");
            }
            if (kind == ControlTag::isa) [[unlikely]] {
                raise("X12.ENVELOPE.ISA_NESTED", "ISA");
            }
            validate_and_route(kind);
        }
        next_segment_index_++;
        return &current_;
    }
}

// ---------------------------------------------------------------------------------------------
// Interchange header (ISA)

bool Reader::open_interchange()
{
    if (!bom_checked_) {
        bom_checked_ = true;
        cursor_.consume_utf8_bom();
    }
    if (!cursor_.skip_while(is_whitespace)) {
        return false;
    }
    current_offset_ = cursor_.offset();
    if (!cursor_.read_exact(raw_segment_, kIsaRecordLength)) {
        raise("X12.ENVELOPE.ISA_FIXED_WIDTH", "ISA");
    }

    const std::string_view isa = raw_segment_;
    if (!isa.starts_with("ISA")) {
        raise("X12.ENVELOPE.ISA_TAG", "ISA");
    }
    if (isa.find('\0') != std::string_view::npos) {
        raise("X12.ENVELOPE.NUL_BYTE", "ISA");
    }

    // Verify fixed widths for ISA01..ISA16 using the element separator at byte 3.
    const char elem_sep = isa[3];
    std::size_t pos = 3;
    for (const std::size_t width : kIsaFieldWidths) {
        if (isa[pos] != elem_sep) {
            raise("X12.ENVELOPE.ISA_FIXED_WIDTH", "ISA");
        }
        const std::string_view field_slice = isa.substr(pos + 1, width);
        if (field_slice.find(elem_sep) != std::string_view::npos) {
            raise("X12.ENVELOPE.ISA_FIXED_WIDTH", "ISA");
        }
        pos += 1 + width;
    }

    const std::string_view version = isa.substr(84, 5);
    if (!is_valid_isa_version(version)) {
        raise("X12.ENVELOPE.ISA_VERSION", "ISA", 12);
    }

    const bool has_repetition = version >= "00402";
    const Delimiters parsed_delims{
        .element = elem_sep,
        .component = isa[104],
        .repetition = has_repetition ? isa[82] : '\0',
        .segment = isa[105],
        .repetition_enabled = has_repetition,
    };
    if (!delimiters_valid(parsed_delims)) {
        raise("X12.ENVELOPE.DELIMITER_INVALID", "ISA");
    }
    delimiters_ = parsed_delims;

    const std::string_view isa_body = isa.substr(0, kIsaRecordLength - 1);
    split_and_decode(isa_body);

    const std::string_view isa13 = elem(13);
    if (isa13.empty()) {
        raise("X12.ENVELOPE.ISA_CONTROL_REQUIRED", "ISA", 13);
    }

    envelope_ = Envelope{};
    envelope_.interchange_index = ++total_interchanges_;
    envelope_.isa06 = rtrim_spaces(elem(6));
    envelope_.isa08 = rtrim_spaces(elem(8));
    envelope_.isa13 = isa13;

    scope_ = Scope::interchange;
    interchange_groups_ = 0;
    group_transactions_ = 0;
    transaction_segments_ = 0;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Segment reading, splitting, and UTF-8 normalization

bool Reader::try_read_and_split_fast()
{
    const std::string_view avail = cursor_.available();
    if (avail.empty()) [[unlikely]] {
        return false;
    }
    const char term = delimiters_.segment;
    const char sep = delimiters_.element;
    const char first = avail[0];
    if (first == term || first == sep || first == '\0' || is_whitespace(first)) [[unlikely]] {
        return false;
    }

    const std::size_t max_bytes = options_.max_transaction_bytes;
    const std::size_t scan_limit = avail.size() > max_bytes ? max_bytes + 1 : avail.size();

    current_.segment_index = next_segment_index_;
    current_.byte_offset = current_offset_;
    current_.elements.clear();

    const char *const begin = avail.data();
    const char *const end = begin + scan_limit;
    const char *p = begin;
    const char *field_start = begin;
    bool have_tag = false;
    bool has_non_ascii = false;
    auto &elems = current_.elements;

    auto emit_sep = [&](const char *sep_pos) {
        const std::string_view field(field_start, static_cast<std::size_t>(sep_pos - field_start));
        if (!have_tag) {
            current_.tag = field;
            have_tag = true;
        } else {
            elems.push_back(field);
        }
        field_start = sep_pos + 1;
    };

#if defined(X12_SIMD_SSE2)
    {
        const __m128i v_term = _mm_set1_epi8(term);
        const __m128i v_sep = _mm_set1_epi8(sep);
        const __m128i v_zero = _mm_setzero_si128();
        __m128i v_or = _mm_setzero_si128();
        while (p + 16 <= end) {
            const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
            const unsigned int m_term =
                static_cast<unsigned int>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, v_term)));
            const unsigned int m_sep =
                static_cast<unsigned int>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, v_sep)));
            const unsigned int m_nul =
                static_cast<unsigned int>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, v_zero)));
            if (m_term != 0) {
                const unsigned int t_idx = static_cast<unsigned int>(std::countr_zero(m_term));
                const unsigned int before_mask = (1u << t_idx) - 1u;
                if ((m_nul & before_mask) != 0) [[unlikely]] {
                    return false;
                }
                const unsigned int m_hi =
                    static_cast<unsigned int>(_mm_movemask_epi8(chunk)) & before_mask;
                has_non_ascii = (m_hi != 0) || (_mm_movemask_epi8(v_or) != 0);
                unsigned int seps = m_sep & before_mask;
                while (seps != 0) {
                    const unsigned int s_idx = static_cast<unsigned int>(std::countr_zero(seps));
                    emit_sep(p + s_idx);
                    seps &= seps - 1u;
                }
                p += t_idx;
                goto found_term;
            }
            if (m_nul != 0) [[unlikely]] {
                return false;
            }
            v_or = _mm_or_si128(v_or, chunk);
            unsigned int seps = m_sep;
            while (seps != 0) {
                const unsigned int s_idx = static_cast<unsigned int>(std::countr_zero(seps));
                emit_sep(p + s_idx);
                seps &= seps - 1u;
            }
            p += 16;
        }
        has_non_ascii = (_mm_movemask_epi8(v_or) != 0);
    }
#elif defined(X12_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_term = vdupq_n_u8(static_cast<std::uint8_t>(term));
        const uint8x16_t v_sep = vdupq_n_u8(static_cast<std::uint8_t>(sep));
        const uint8x16_t v_zero = vdupq_n_u8(0);
        uint8x16_t v_or = vdupq_n_u8(0);
        constexpr std::uint64_t kNibbleLsb = 0x1111111111111111ULL;
        auto nibble_mask = [](uint8x16_t cmp) noexcept -> std::uint64_t {
            const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(cmp), 4);
            return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0) & kNibbleLsb;
        };
        while (p + 16 <= end) {
            const uint8x16_t chunk = vld1q_u8(reinterpret_cast<const std::uint8_t *>(p));
            const std::uint64_t m_term = nibble_mask(vceqq_u8(chunk, v_term));
            const std::uint64_t m_sep = nibble_mask(vceqq_u8(chunk, v_sep));
            const std::uint64_t m_nul = nibble_mask(vceqq_u8(chunk, v_zero));
            if (m_term != 0) {
                const unsigned int t_idx =
                    static_cast<unsigned int>(std::countr_zero(m_term)) >> 2u;
                const std::uint64_t before_mask = (std::uint64_t{1} << (t_idx * 4u)) - 1ULL;
                if ((m_nul & before_mask) != 0) [[unlikely]] {
                    return false;
                }
                const std::uint64_t m_hi =
                    nibble_mask(vcgeq_u8(chunk, vdupq_n_u8(static_cast<std::uint8_t>(0x80u)))) &
                    before_mask;
                has_non_ascii = (m_hi != 0) || ((vmaxvq_u8(v_or) & 0x80u) != 0);
                std::uint64_t seps = m_sep & before_mask;
                while (seps != 0) {
                    const unsigned int s_idx =
                        static_cast<unsigned int>(std::countr_zero(seps)) >> 2u;
                    emit_sep(p + s_idx);
                    seps &= seps - 1ULL;
                }
                p += t_idx;
                goto found_term;
            }
            if (m_nul != 0) [[unlikely]] {
                return false;
            }
            v_or = vorrq_u8(v_or, chunk);
            std::uint64_t seps = m_sep;
            while (seps != 0) {
                const unsigned int s_idx =
                    static_cast<unsigned int>(std::countr_zero(seps)) >> 2u;
                emit_sep(p + s_idx);
                seps &= seps - 1ULL;
            }
            p += 16;
        }
        has_non_ascii = (vmaxvq_u8(v_or) & 0x80u) != 0;
    }
#endif

    {
        unsigned int or_tail = 0;
        while (p < end) {
            const char c = *p;
            if (c == term) {
                has_non_ascii = has_non_ascii || ((or_tail & 0x80u) != 0);
                goto found_term;
            }
            if (c == '\0') [[unlikely]] {
                return false;
            }
            or_tail |= static_cast<unsigned char>(c);
            if (c == sep) {
                emit_sep(p);
            }
            ++p;
        }
        return false;
    }

found_term:
    const std::size_t raw_len = static_cast<std::size_t>(p - begin);
    if (raw_len > max_bytes) [[unlikely]] {
        return false;
    }
    const char *last_end = p;
    while (last_end > field_start && is_eol(last_end[-1])) [[unlikely]] {
        --last_end;
    }
    const std::string_view last_field(field_start, static_cast<std::size_t>(last_end - field_start));
    if (!have_tag) {
        current_.tag = last_field;
    } else {
        elems.push_back(last_field);
    }
    cursor_.advance(raw_len + 1);
    current_raw_size_ = raw_len;
    if (has_non_ascii) [[unlikely]] {
        normalize_non_ascii(raw_len);
    }
    return true;
}

bool Reader::read_next_segment()
{
    const char term = delimiters_.segment;
    const bool eol_term = is_eol(term);

    // Advance past inter-segment whitespace before recording byte_offset.
    if (!cursor_.skip_inter_segment_ws(term, eol_term)) {
        current_offset_ = cursor_.offset();
        raise("X12.ENVELOPE.IEA_MISSING", "IEA");
    }

    current_offset_ = cursor_.offset();
    if (try_read_and_split_fast()) [[likely]] {
        return true;
    }

    bool limit_hit = false;
    std::string_view raw;
    const ReadStatus status =
        cursor_.read_until(raw, raw_segment_, term, options_.max_transaction_bytes, limit_hit);
    if (limit_hit) {
        raise("X12.LIMIT.TRANSACTION_TOO_LARGE", "UNK");
    }
    if (status == ReadStatus::eof) {
        current_offset_ = cursor_.offset();
        raise("X12.ENVELOPE.IEA_MISSING", "IEA");
    }

    if (raw.empty() || raw.front() == delimiters_.element) {
        raise("X12.ENVELOPE.EMPTY_SEGMENT", "UNK");
    }
    if (status == ReadStatus::complete && is_whitespace(raw.front()) &&
        std::ranges::all_of(raw, is_whitespace)) {
        return false;
    }

    current_raw_size_ = raw.size();
    split_and_decode(raw);

    if (status == ReadStatus::unterminated) {
        // Tolerant mode allows EOF to terminate a final, well-formed IEA with 2 numeric fields.
        const bool ok_eof_iea = options_.tolerant && scope_ == Scope::interchange &&
                                current_.tag == "IEA" && current_.elements.size() == 2 &&
                                check_count(interchange_groups_) != TrailerStatus::invalid &&
                                !elem(2).empty() && elem(2).size() <= 9 &&
                                std::ranges::all_of(elem(2), is_ascii_digit);
        if (!ok_eof_iea) {
            raise("X12.ENVELOPE.SEGMENT_TERMINATOR", "UNK");
        }
        add_warning("X12.ENVELOPE.SEGMENT_TERMINATOR");
    }
    return true;
}

void Reader::split_and_decode(std::string_view raw)
{
    while (!raw.empty() && is_eol(raw.back())) {
        raw.remove_suffix(1);
    }

    current_.segment_index = next_segment_index_;
    current_.byte_offset = current_offset_;
    current_.elements.clear();

    const char sep = delimiters_.element;
    const char *const begin = raw.data();
    const char *const end = begin + raw.size();
    const char *field_start = begin;
    bool have_tag = false;
    unsigned int or_all = 0;

    for (const char *p = begin; p < end; ++p) {
        const char c = *p;
        if (c == '\0') [[unlikely]] {
            raise("X12.ENVELOPE.NUL_BYTE", "UNK");
        }
        or_all |= static_cast<unsigned char>(c);
        if (c == sep) {
            const std::string_view field(field_start, static_cast<std::size_t>(p - field_start));
            if (!have_tag) {
                current_.tag = field;
                have_tag = true;
            } else {
                current_.elements.push_back(field);
            }
            field_start = p + 1;
        }
    }
    const std::string_view last_field(field_start, static_cast<std::size_t>(end - field_start));
    if (!have_tag) {
        current_.tag = last_field;
    } else {
        current_.elements.push_back(last_field);
    }

    // Fast path: pure ASCII segments need no UTF-8 validation or transcoding.
    if ((or_all & 0x80u) == 0) [[likely]] {
        return;
    }

    normalize_non_ascii(raw.size());
}

void Reader::normalize_non_ascii(std::size_t raw_size)
{
    utf8_scratch_.clear();
    utf8_scratch_.reserve(raw_size * 3);
    bool decoded_cp1252 = false;

    auto normalize = [&](std::string_view field) -> std::pair<std::size_t, std::size_t> {
        const std::size_t start = utf8_scratch_.size();
        if (is_utf8(field)) {
            utf8_scratch_.append(field);
        } else {
            append_windows_1252(utf8_scratch_, field);
            decoded_cp1252 = true;
        }
        return {start, utf8_scratch_.size() - start};
    };

    const auto tag_span = normalize(current_.tag);
    utf8_spans_.clear();
    utf8_spans_.reserve(current_.elements.size());
    for (const std::string_view field : current_.elements) {
        utf8_spans_.push_back(normalize(field));
    }

    const std::string_view backing(utf8_scratch_);
    current_.tag = backing.substr(tag_span.first, tag_span.second);
    for (std::size_t i = 0; i < utf8_spans_.size(); i++) {
        current_.elements[i] = backing.substr(utf8_spans_[i].first, utf8_spans_[i].second);
    }
    if (decoded_cp1252) {
        add_warning("X12.TEXT.WINDOWS_1252");
    }
}

// ---------------------------------------------------------------------------------------------
// Envelope state machine

void Reader::validate_and_route(ControlTag kind)
{
    if (scope_ == Scope::transaction) {
        handle_transaction_segment(kind);
        return;
    }
    switch (kind) {
    case ControlTag::gs:
        handle_gs();
        break;
    case ControlTag::st:
        handle_st();
        break;
    case ControlTag::ta1:
        handle_ta1();
        break;
    case ControlTag::ge:
        handle_ge();
        break;
    case ControlTag::iea:
        handle_iea();
        break;
    default:
        raise("X12.ENVELOPE.SEGMENT_OUTSIDE_GROUP", "UNK");
    }
}

void Reader::handle_gs()
{
    if (scope_ == Scope::group) {
        raise("X12.ENVELOPE.GS_NESTED", "GS");
    }
    if (!is_valid_gs_date(elem(4))) {
        raise("X12.ENVELOPE.GS_DATE", "GS", 4);
    }
    const std::string_view gs06 = elem(6);
    if (gs06.empty() || gs06.size() > kMaxControlLength) {
        raise("X12.ENVELOPE.GS_CONTROL_REQUIRED", "GS", 6);
    }

    envelope_.group_index = ++total_groups_;
    envelope_.gs01 = elem(1);
    envelope_.gs02 = elem(2);
    envelope_.gs03 = elem(3);
    envelope_.gs06 = gs06;
    envelope_.gs08 = elem(8);

    scope_ = Scope::group;
    interchange_groups_++;
    group_transactions_ = 0;
}

void Reader::handle_st()
{
    if (scope_ != Scope::group) {
        raise("X12.ENVELOPE.ST_OUTSIDE_GS", "ST");
    }
    if (current_.elements.size() < 2 || elem(1).size() > 31 || elem(2).size() > kMaxControlLength) {
        raise("X12.ENVELOPE.ST_HEADER", "ST");
    }
    const std::string_view st02 = elem(2);
    if (st02.empty()) {
        raise("X12.ENVELOPE.ST_CONTROL_REQUIRED", "ST", 2);
    }

    envelope_.transaction_index = total_transactions_ + 1;
    envelope_.st01 = elem(1);
    envelope_.st02 = st02;

    transaction_bytes_ = 0;
    charge_transaction_bytes(current_raw_size_ + 1);
    scope_ = Scope::transaction;
    transaction_segments_ = 1;
}

void Reader::handle_transaction_segment(ControlTag kind)
{
    if (kind == ControlTag::none || kind == ControlTag::ta1) [[likely]] {
        charge_transaction_bytes(current_raw_size_ + 1);
        transaction_segments_++;
        return;
    }
    if (kind == ControlTag::st || kind == ControlTag::gs || kind == ControlTag::ge ||
        kind == ControlTag::iea) {
        raise("X12.ENVELOPE.TRANSACTION_NESTING", current_.tag);
    }
    charge_transaction_bytes(current_raw_size_ + 1);
    transaction_segments_++;

    enforce_trailer(check_count(transaction_segments_), "X12.ENVELOPE.SE_COUNT", "SE", 1);
    enforce_trailer(check_control(envelope_.st02), "X12.ENVELOPE.SE_CONTROL", "SE", 2);

    total_transactions_++;
    group_transactions_++;
    scope_ = Scope::group;
    transaction_segments_ = 0;
    transaction_bytes_ = 0;
    pending_close_ = Scope::transaction;
    has_pending_close_ = true;
}

void Reader::handle_ta1()
{
    if (scope_ == Scope::group) {
        raise("X12.ENVELOPE.TA1_INSIDE_GS", "TA1");
    }
    envelope_.transaction_index = total_transactions_ + 1;
    envelope_.st01 = "TA1";
    envelope_.st02.clear();

    if (current_raw_size_ + 1 > options_.max_transaction_bytes) {
        raise("X12.LIMIT.TRANSACTION_TOO_LARGE", "UNK");
    }
    total_transactions_++;
    pending_close_ = Scope::transaction;
    has_pending_close_ = true;
}

void Reader::handle_ge()
{
    if (scope_ != Scope::group) {
        raise("X12.ENVELOPE.GE_WITHOUT_GS", "GE");
    }
    enforce_trailer(check_count(group_transactions_), "X12.ENVELOPE.GE_COUNT", "GE", 1);
    enforce_trailer(check_control(envelope_.gs06), "X12.ENVELOPE.GE_CONTROL", "GE", 2);

    scope_ = Scope::interchange;
    pending_close_ = Scope::group;
    has_pending_close_ = true;
}

void Reader::handle_iea()
{
    if (scope_ == Scope::group) {
        raise("X12.ENVELOPE.GE_MISSING", "GE");
    }
    enforce_trailer(check_count(interchange_groups_), "X12.ENVELOPE.IEA_COUNT", "IEA", 1);
    enforce_trailer(check_control(envelope_.isa13), "X12.ENVELOPE.IEA_CONTROL", "IEA", 2);

    scope_ = Scope::root;
    pending_close_ = Scope::interchange;
    has_pending_close_ = true;
}

void Reader::charge_transaction_bytes(std::size_t segment_bytes)
{
    const std::size_t limit = options_.max_transaction_bytes;
    if (segment_bytes > limit || transaction_bytes_ > limit - segment_bytes) {
        raise("X12.LIMIT.TRANSACTION_TOO_LARGE", "UNK");
    }
    transaction_bytes_ += segment_bytes;
}

// ---------------------------------------------------------------------------------------------
// Trailer & element helpers

std::string_view Reader::elem(std::size_t one_based) const noexcept
{
    if (one_based == 0 || one_based > current_.elements.size()) {
        return {};
    }
    return current_.elements[one_based - 1];
}

Reader::TrailerStatus Reader::check_count(std::size_t expected) const
{
    const auto parsed = parse_unsigned(elem(1));
    if (!parsed) {
        return TrailerStatus::invalid;
    }
    return *parsed == expected ? TrailerStatus::ok : TrailerStatus::mismatch;
}

Reader::TrailerStatus Reader::check_control(std::string_view expected) const
{
    const std::string_view actual = elem(2);
    if (actual.empty() || actual.size() > kMaxControlLength) {
        return TrailerStatus::invalid;
    }
    return actual == expected ? TrailerStatus::ok : TrailerStatus::mismatch;
}

bool Reader::is_hard_error(TrailerStatus status) const noexcept
{
    return status == TrailerStatus::invalid ||
           (status == TrailerStatus::mismatch && !options_.tolerant);
}

void Reader::enforce_trailer(TrailerStatus status, std::string_view code, std::string_view tag,
                             std::size_t element)
{
    if (is_hard_error(status)) {
        raise(code, tag, element);
    }
    if (status == TrailerStatus::mismatch) {
        add_warning(code);
    }
}

void Reader::raise(std::string_view code, std::string_view tag, std::size_t element) const
{
    throw Error(Issue{
        .code = code,
        .segment = tag,
        .element = element,
        .segment_index = next_segment_index_,
        .byte_offset = current_offset_,
    });
}

void Reader::add_warning(std::string_view code) { current_.warnings.push_back(code); }

} // namespace x12
