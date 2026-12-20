#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace x12 {

inline constexpr std::size_t default_max_transaction_bytes = 64u * 1024u * 1024u;

// Forward-only byte stream. read() fills up to out.size() bytes and returns the count,
// or 0 at end of stream. Errors throw.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::size_t read(std::span<char> out) = 0;
};

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::string_view text) noexcept : remaining_(text) {}
    std::size_t read(std::span<char> out) override;

private:
    std::string_view remaining_;
};

// Diagnostic metadata for a hard error or tolerated warning.
// Never carries X12 payload values: `code` and `segment` are always string literals.
struct Issue {
    std::string_view code;
    std::string_view segment;
    std::size_t element = 0;
    std::uint64_t segment_index = 0;
    std::uint64_t byte_offset = 0;
};

class Error : public std::runtime_error {
public:
    explicit Error(const Issue &issue);
    [[nodiscard]] const Issue &issue() const noexcept { return issue_; }

private:
    Issue issue_;
};

struct Delimiters {
    char element = '\0';
    char component = '\0';
    char repetition = '\0';
    char segment = '\0';
    bool repetition_enabled = false;
};

// Active envelope context for the current segment. Fields are empty and indices 0
// when outside the corresponding envelope. Indices are 1-based across the stream.
struct Envelope {
    std::uint64_t interchange_index = 0;
    std::string isa06; // Interchange sender (right-trimmed).
    std::string isa08; // Interchange receiver (right-trimmed).
    std::string isa13;

    std::uint64_t group_index = 0;
    std::string gs01; // Functional identifier code.
    std::string gs02; // Application sender.
    std::string gs03; // Application receiver.
    std::string gs06;
    std::string gs08; // Version / release (e.g. 004010).

    std::uint64_t transaction_index = 0;
    std::string st01; // Transaction set ID, or "TA1" for interchange acknowledgement.
    std::string st02;
};

struct Segment {
    std::string_view tag;
    std::vector<std::string_view> elements; // elements[0] is element 01.
    std::uint64_t segment_index = 0;        // 1-based across the stream.
    std::uint64_t byte_offset = 0;
    std::vector<std::string_view> warnings; // Codes of tolerated violations on this segment.
};

// Strict by default: any envelope violation throws x12::Error.
// When tolerant is true, readable trailer mismatches (SE/GE/IEA count or control) and an
// EOF-terminated final IEA are recorded in Segment::warnings instead of throwing.
struct Options {
    bool tolerant = false;
    std::size_t max_transaction_bytes = default_max_transaction_bytes;
};

// Pull-based X12 EDI reader. Streams segments across one or more interchanges while validating
// 4010/5010 envelopes. Non-UTF-8 elements are decoded as Windows-1252 and flagged with
// X12.TEXT.WINDOWS_1252.
class Reader {
public:
    explicit Reader(ByteSource &source, Options options = {});
    explicit Reader(std::string_view text, Options options = {});
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    Reader(Reader &&) = delete;
    Reader &operator=(Reader &&) = delete;

    // Returns the next segment, or nullptr at EOF. Returned views remain valid until the next
    // next() call. Throws x12::Error on conformance failure.
    [[nodiscard]] const Segment *next();

    [[nodiscard]] const Envelope &envelope() const noexcept { return envelope_; }
    [[nodiscard]] const Delimiters &delimiters() const noexcept { return delimiters_; }
    [[nodiscard]] std::uint64_t transaction_count() const noexcept { return total_transactions_; }

private:
    enum class Scope { root, interchange, group, transaction };
    enum class TrailerStatus { ok, mismatch, invalid };
    enum class ReadStatus { eof, complete, unterminated };
    enum class ControlTag : std::uint8_t { none, isa, gs, st, se, ge, iea, ta1, bin };

    // Buffered forward-only byte cursor over ByteSource (or directly over contiguous memory)
    // with lookahead and offset tracking.
    class StreamCursor {
    public:
        explicit StreamCursor(ByteSource &source);
        explicit StreamCursor(std::string_view text) noexcept;

        [[nodiscard]] std::uint64_t offset() const noexcept { return offset_; }
        bool ensure(std::size_t count);
        [[nodiscard]] std::string_view available() const noexcept;
        void advance(std::size_t count) noexcept;
        bool skip_while(bool (*pred)(char) noexcept);
        bool skip_inter_segment_ws(char term, bool eol_term);
        void consume_utf8_bom();
        bool read_exact(std::string &out, std::size_t count);
        ReadStatus read_until(std::string_view &out, std::string &scratch, char delimiter,
                              std::size_t max_bytes, bool &exceeded);

    private:
        ByteSource *source_ = nullptr;
        std::vector<char> buf_;
        const char *data_ = nullptr;
        std::size_t head_ = 0;
        std::size_t tail_ = 0;
        std::uint64_t offset_ = 0;
    };

    void clear_closed_envelope() noexcept;
    bool open_interchange();
    bool read_next_segment();
    bool try_read_and_split_fast();
    void split_and_decode(std::string_view raw);
    void normalize_non_ascii(std::size_t raw_size);
    void validate_and_route(ControlTag kind);

    void handle_gs();
    void handle_st();
    void handle_transaction_segment(ControlTag kind);
    void handle_ta1();
    void handle_ge();
    void handle_iea();
    void charge_transaction_bytes(std::size_t segment_bytes);

    [[nodiscard]] std::string_view elem(std::size_t one_based) const noexcept;
    [[nodiscard]] TrailerStatus check_count(std::size_t expected) const;
    [[nodiscard]] TrailerStatus check_control(std::string_view expected) const;
    [[nodiscard]] bool is_hard_error(TrailerStatus status) const noexcept;
    void enforce_trailer(TrailerStatus status, std::string_view code, std::string_view tag,
                         std::size_t element);
    [[noreturn]] void raise(std::string_view code, std::string_view tag,
                            std::size_t element = 0) const;
    void add_warning(std::string_view code);

    StreamCursor cursor_;
    Options options_;

    std::string raw_segment_;
    std::string utf8_scratch_;
    std::vector<std::pair<std::size_t, std::size_t>> utf8_spans_;
    Segment current_;
    Delimiters delimiters_;
    Envelope envelope_;

    Scope scope_ = Scope::root;
    Scope pending_close_ = Scope::root;
    bool has_pending_close_ = false;
    bool bom_checked_ = false;

    std::uint64_t next_segment_index_ = 1;
    std::uint64_t current_offset_ = 0;
    std::uint64_t total_interchanges_ = 0;
    std::uint64_t total_groups_ = 0;
    std::uint64_t total_transactions_ = 0;

    std::size_t interchange_groups_ = 0;
    std::size_t group_transactions_ = 0;
    std::size_t transaction_segments_ = 0;
    std::size_t transaction_bytes_ = 0;
    std::size_t current_raw_size_ = 0;
};

} // namespace x12
