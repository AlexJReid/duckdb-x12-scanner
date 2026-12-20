// Unit tests for the DuckDB-free X12 reader. Usage: core_tests <fixtures-dir>
#include "x12/reader.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path fixtures;
int failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n";             \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

std::string slurp(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

std::string replace_once(std::string text, std::string_view from, std::string_view to)
{
    const std::size_t pos = text.find(from);
    if (pos != std::string::npos) {
        text.replace(pos, from.size(), to);
    }
    return text;
}

// Hands out at most `step` bytes per read to stress chunk boundaries in the reader.
class TrickleSource final : public x12::ByteSource {
public:
    TrickleSource(std::string_view text, std::size_t step) : rest_(text), step_(step) {}
    std::size_t read(std::span<char> out) override
    {
        const std::size_t n = std::min({out.size(), rest_.size(), step_});
        std::copy_n(rest_.data(), n, out.data());
        rest_.remove_prefix(n);
        return n;
    }

private:
    std::string_view rest_;
    std::size_t step_;
};

struct Row {
    std::string tag;
    std::vector<std::string> elements;
    std::uint64_t segment_index;
    std::uint64_t byte_offset;
    std::vector<std::string> warnings;
    x12::Envelope envelope;
};

struct Result {
    std::vector<Row> rows;
    std::optional<x12::Issue> error;
};

Result read_all(x12::ByteSource &source, x12::Options options = {})
{
    Result result;
    x12::Reader reader(source, options);
    try {
        while (const x12::Segment *s = reader.next()) {
            Row row{std::string(s->tag), {}, s->segment_index, s->byte_offset, {},
                    reader.envelope()};
            for (auto e : s->elements) {
                row.elements.emplace_back(e);
            }
            for (auto w : s->warnings) {
                row.warnings.emplace_back(w);
            }
            result.rows.push_back(std::move(row));
        }
    } catch (const x12::Error &e) {
        result.error = e.issue();
    }
    return result;
}

Result read_text(std::string_view text, x12::Options options = {})
{
    x12::MemorySource source(text);
    return read_all(source, options);
}

Result read_fixture(const std::string &name, x12::Options options = {})
{
    return read_text(slurp(fixtures / name), options);
}

using WarningSet = std::set<std::pair<std::string, std::uint64_t>>;

WarningSet warnings_of(const Result &result)
{
    WarningSet out;
    for (const Row &row : result.rows) {
        for (const std::string &w : row.warnings) {
            out.emplace(w, row.segment_index);
        }
    }
    return out;
}

void test_order_ack_855()
{
    const Result r = read_fixture("order_ack_855.edi");
    CHECK(!r.error);
    CHECK(r.rows.size() == 14);
    CHECK(r.rows.front().tag == "ISA");
    CHECK(r.rows.front().elements.size() == 16);
    CHECK(r.rows.front().elements[15] == ":");
    CHECK(r.rows.front().envelope.isa06 == "APEX_SUPPLY");
    CHECK(r.rows.front().envelope.isa08 == "NORTHSTAR_RET");
    CHECK(r.rows.front().envelope.isa13 == "000004201");
    CHECK(r.rows.front().envelope.gs06.empty());

    const Row &st = r.rows[2];
    CHECK(st.tag == "ST");
    CHECK(st.envelope.st01 == "855");
    CHECK(st.envelope.st02 == "0001");
    CHECK(st.envelope.gs06 == "14");
    CHECK(st.envelope.gs08 == "004010");
    CHECK(st.envelope.transaction_index == 1);

    const Row &po1 = r.rows[4];
    CHECK(po1.tag == "PO1");
    CHECK(po1.elements.size() == 7);
    CHECK(po1.elements[4].empty());
    CHECK(po1.elements[6] == "SKU-4410");

    const Row &se = r.rows[11];
    CHECK(se.tag == "SE");
    CHECK(se.envelope.transaction_index == 1);
    CHECK(r.rows[12].tag == "GE");
    CHECK(r.rows[12].envelope.transaction_index == 0);
    CHECK(r.rows[12].envelope.st01.empty());
    CHECK(r.rows[13].tag == "IEA");
    CHECK(r.rows[13].envelope.gs06.empty());
    CHECK(r.rows[13].envelope.isa13 == "000004201");
    CHECK(r.rows[13].segment_index == 14);
}

void test_chunk_boundaries()
{
    const std::string base = slurp(fixtures / "order_ack_855.edi");
    const std::string eof_iea = replace_once(base, "IEA*1*000004201~\n", "IEA*1*000004201");
    const std::vector<std::string> inputs = {
        base,
        slurp(fixtures / "claims_837_multi.edi"),
        slurp(fixtures / "catalog_832_cp1252.edi"),
        eof_iea,
    };
    for (const std::string &text : inputs) {
        const Result whole = read_text(text, {.tolerant = true});
        for (const std::size_t step : {1u, 2u, 7u, 105u, 106u, 107u}) {
            TrickleSource source(text, step);
            const Result trickled = read_all(source, {.tolerant = true});
            CHECK(trickled.rows.size() == whole.rows.size());
            CHECK(trickled.error.has_value() == whole.error.has_value());
            for (std::size_t i = 0; i < std::min(whole.rows.size(), trickled.rows.size()); i++) {
                CHECK(trickled.rows[i].elements == whole.rows[i].elements);
                CHECK(trickled.rows[i].byte_offset == whole.rows[i].byte_offset);
            }
        }
    }
}

void test_two_interchanges()
{
    const Result r = read_fixture("claims_837_multi.edi");
    CHECK(!r.error);
    std::uint64_t interchanges = 0;
    for (const Row &row : r.rows) {
        interchanges = std::max(interchanges, row.envelope.interchange_index);
    }
    CHECK(interchanges == 2);
    CHECK(r.rows.back().tag == "IEA");
}

void test_ta1()
{
    const Result r = read_fixture("ack_ta1.edi");
    CHECK(!r.error);
    const auto ta1 = std::ranges::find(r.rows, "TA1", &Row::tag);
    CHECK(ta1 != r.rows.end());
    if (ta1 != r.rows.end()) {
        CHECK(ta1->envelope.st01 == "TA1");
        CHECK(ta1->envelope.transaction_index == 1);
    }
}

void test_strict_failures()
{
    const std::string base = slurp(fixtures / "order_ack_855.edi");
    struct Case {
        std::string name;
        std::string text;
        std::string_view strict_code;
        std::optional<std::string_view> tolerant_code; // nullopt => succeeds in tolerant mode.
    };
    const std::vector<Case> cases = {
        {"malformed_se_count", slurp(fixtures / "invalid_855_se_count.edi"),
         "X12.ENVELOPE.SE_COUNT", "X12.ENVELOPE.SE_COUNT"},
        {"se_count_no_iea",
         replace_once(replace_once(base, "SE*10*0001~", "SE*9*0001~"), "IEA*1*000004201~\n", ""),
         "X12.ENVELOPE.SE_COUNT", "X12.ENVELOPE.IEA_MISSING"},
        {"missing_iea_control", replace_once(base, "IEA*1*000004201~", "IEA*1~"),
         "X12.ENVELOPE.IEA_CONTROL", "X12.ENVELOPE.IEA_CONTROL"},
        {"eof_empty_control", replace_once(base, "IEA*1*000004201~\n", "IEA*1*"),
         "X12.ENVELOPE.SEGMENT_TERMINATOR", "X12.ENVELOPE.SEGMENT_TERMINATOR"},
        {"eof_extra_sep", replace_once(base, "IEA*1*000004201~\n", "IEA*1*000004201*"),
         "X12.ENVELOPE.SEGMENT_TERMINATOR", "X12.ENVELOPE.SEGMENT_TERMINATOR"},
        {"eof_at_ge", replace_once(base, "GE*1*14~\nIEA*1*000004201~\n", "GE*1*14"),
         "X12.ENVELOPE.SEGMENT_TERMINATOR", "X12.ENVELOPE.SEGMENT_TERMINATOR"},
        {"eof_junk_control", replace_once(base, "IEA*1*000004201~\n", "IEA*1*000004201ISA"),
         "X12.ENVELOPE.SEGMENT_TERMINATOR", "X12.ENVELOPE.SEGMENT_TERMINATOR"},
        {"se_count_mismatch", replace_once(base, "SE*10*0001~", "SE*9*0001~"),
         "X12.ENVELOPE.SE_COUNT", std::nullopt},
        {"ge_control_mismatch", slurp(fixtures / "warn_855_ge_control.edi"),
         "X12.ENVELOPE.GE_CONTROL", std::nullopt},
        {"iea_eof_valid", replace_once(base, "IEA*1*000004201~\n", "IEA*1*000004201"),
         "X12.ENVELOPE.SEGMENT_TERMINATOR", std::nullopt},
    };

    for (const Case &c : cases) {
        const Result strict = read_text(c.text, {.tolerant = false});
        if (!strict.error || strict.error->code != c.strict_code) {
            std::cerr << c.name << " (strict): expected " << c.strict_code << ", got "
                      << (strict.error ? strict.error->code : "no error") << "\n";
            failures++;
        }
        const Result tol = read_text(c.text, {.tolerant = true});
        if (c.tolerant_code) {
            if (!tol.error || tol.error->code != *c.tolerant_code) {
                std::cerr << c.name << " (tolerant): expected " << *c.tolerant_code << ", got "
                          << (tol.error ? tol.error->code : "no error") << "\n";
                failures++;
            }
        } else if (tol.error) {
            std::cerr << c.name << " (tolerant): unexpected " << tol.error->code << "\n";
            failures++;
        }
    }
}

void test_tolerant_warnings()
{
    const std::string base = slurp(fixtures / "order_ack_855.edi");
    struct Case {
        std::string name;
        std::string text;
        bool tolerant;
        WarningSet expected;
    };
    const std::vector<Case> cases = {
        {"se_count", replace_once(base, "SE*10*0001~", "SE*9*0001~"), true,
         {{"X12.ENVELOPE.SE_COUNT", 12}}},
        {"se_control", replace_once(base, "SE*10*0001~", "SE*10*0002~"), true,
         {{"X12.ENVELOPE.SE_CONTROL", 12}}},
        {"ge_count", replace_once(base, "GE*1*14~", "GE*2*14~"), true,
         {{"X12.ENVELOPE.GE_COUNT", 13}}},
        {"ge_control", slurp(fixtures / "warn_855_ge_control.edi"), true,
         {{"X12.ENVELOPE.GE_CONTROL", 13}}},
        {"iea_count", replace_once(base, "IEA*1*000004201~", "IEA*2*000004201~"), true,
         {{"X12.ENVELOPE.IEA_COUNT", 14}}},
        {"iea_control", replace_once(base, "IEA*1*000004201~", "IEA*1*000009999~"), true,
         {{"X12.ENVELOPE.IEA_CONTROL", 14}}},
        {"iea_eof", replace_once(base, "IEA*1*000004201~\n", "IEA*1*000004201"), true,
         {{"X12.ENVELOPE.SEGMENT_TERMINATOR", 14}}},
        {"iea_eof_mismatch", replace_once(base, "IEA*1*000004201~\n", "IEA*2*000009999"), true,
         {{"X12.ENVELOPE.SEGMENT_TERMINATOR", 14},
          {"X12.ENVELOPE.IEA_COUNT", 14},
          {"X12.ENVELOPE.IEA_CONTROL", 14}}},
        {"cp1252_strict", slurp(fixtures / "catalog_832_cp1252.edi"), false,
         {{"X12.TEXT.WINDOWS_1252", 6}, {"X12.TEXT.WINDOWS_1252", 9}}},
    };

    for (const Case &c : cases) {
        const Result r = read_text(c.text, {.tolerant = c.tolerant});
        if (r.error) {
            std::cerr << c.name << ": unexpected " << r.error->code << "\n";
            failures++;
            continue;
        }
        const WarningSet actual = warnings_of(r);
        if (actual != c.expected) {
            std::cerr << c.name << ": warnings mismatch\n";
            for (const auto &[code, idx] : actual) {
                std::cerr << "  got  " << code << " at " << idx << "\n";
            }
            for (const auto &[code, idx] : c.expected) {
                std::cerr << "  want " << code << " at " << idx << "\n";
            }
            failures++;
        }
    }

    // Multiple warnings across many transactions in a single interchange.
    std::string many =
        "ISA*00*          *00*          *ZZ*APEX_SUPPLY    *ZZ*NORTHSTAR_RET  "
        "*260315*1425*U*00401*000004201*0*P*:~\n"
        "GS*PR*APEX_SUPPLY*NORTHSTAR_RET*20260315*1425*14*X*004010~\n";
    for (int i = 1; i <= 20; i++) {
        const std::string ctrl = (i < 10 ? "000" : "00") + std::to_string(i);
        many += "ST*855*" + ctrl + "~\n";
        many += "BAK*00*AC*PO-" + std::to_string(90000 + i) + "*20260315~\n";
        many += "SE*9*" + ctrl + "~\n"; // Wrong count (3 actual).
    }
    many += "GE*20*14~\nIEA*1*000004201~\n";
    const Result r_many = read_text(many, {.tolerant = true});
    CHECK(!r_many.error);
    CHECK(warnings_of(r_many).size() == 20);
}

void test_windows_1252()
{
    const Result r = read_fixture("catalog_832_cp1252.edi");
    CHECK(!r.error);
    bool found_eacute = false;
    bool found_euro = false;
    bool found_rsquote = false;
    for (const Row &row : r.rows) {
        for (const std::string &e : row.elements) {
            found_eacute = found_eacute || e.find("\xc3\xa9") != std::string::npos;   // é
            found_euro = found_euro || e.find("\xe2\x82\xac") != std::string::npos;   // €
            found_rsquote = found_rsquote || e.find("\xe2\x80\x99") != std::string::npos; // ’
        }
    }
    CHECK(found_eacute);
    CHECK(found_euro);
    CHECK(found_rsquote);
}

void test_bom_and_whitespace()
{
    const std::string text = slurp(fixtures / "order_ack_855.edi");
    const Result plain = read_text(text);
    const Result bom = read_text("\xef\xbb\xbf" + text + "\r\n\r\n");
    CHECK(!bom.error);
    CHECK(bom.rows.size() == plain.rows.size());
    CHECK(bom.rows.front().byte_offset == 3);
}

void test_empty_input()
{
    const Result r = read_text("");
    CHECK(!r.error);
    CHECK(r.rows.empty());
    const Result junk = read_text("hello");
    CHECK(junk.error && junk.error->code == "X12.ENVELOPE.ISA_FIXED_WIDTH");
}

void test_limit()
{
    const Result r = read_fixture("order_ack_855.edi", {.max_transaction_bytes = 64});
    CHECK(r.error && r.error->code == "X12.LIMIT.TRANSACTION_TOO_LARGE");
}

void test_error_message_has_no_data()
{
    const std::string text = slurp(fixtures / "invalid_855_se_count.edi");
    x12::MemorySource source(text);
    x12::Reader reader(source);
    try {
        while (reader.next() != nullptr) {
        }
        CHECK(false);
    } catch (const x12::Error &e) {
        const std::string message = e.what();
        CHECK(message.starts_with("X12.ENVELOPE.SE_COUNT at segment "));
        CHECK(message.find("(SE01)") != std::string::npos);
        CHECK(message.find('*') == std::string::npos);
        CHECK(message.find("BAD") == std::string::npos);
    }
}

Result read_view(std::string_view text, x12::Options options = {})
{
    Result result;
    x12::Reader reader(text, options);
    try {
        while (const x12::Segment *s = reader.next()) {
            Row row{std::string(s->tag), {}, s->segment_index, s->byte_offset, {},
                    reader.envelope()};
            for (auto e : s->elements) {
                row.elements.emplace_back(e);
            }
            for (auto w : s->warnings) {
                row.warnings.emplace_back(w);
            }
            result.rows.push_back(std::move(row));
        }
    } catch (const x12::Error &e) {
        result.error = e.issue();
    }
    return result;
}

void check_same_result(const Result &a, const Result &b)
{
    CHECK(a.error.has_value() == b.error.has_value());
    if (a.error && b.error) {
        CHECK(a.error->code == b.error->code);
        CHECK(a.error->segment_index == b.error->segment_index);
        CHECK(a.error->byte_offset == b.error->byte_offset);
    }
    CHECK(a.rows.size() == b.rows.size());
    for (std::size_t i = 0; i < std::min(a.rows.size(), b.rows.size()); ++i) {
        CHECK(a.rows[i].tag == b.rows[i].tag);
        CHECK(a.rows[i].elements == b.rows[i].elements);
        CHECK(a.rows[i].segment_index == b.rows[i].segment_index);
        CHECK(a.rows[i].byte_offset == b.rows[i].byte_offset);
        CHECK(a.rows[i].warnings == b.rows[i].warnings);
        CHECK(a.rows[i].envelope.interchange_index == b.rows[i].envelope.interchange_index);
        CHECK(a.rows[i].envelope.group_index == b.rows[i].envelope.group_index);
        CHECK(a.rows[i].envelope.transaction_index == b.rows[i].envelope.transaction_index);
        CHECK(a.rows[i].envelope.st02 == b.rows[i].envelope.st02);
    }
}

void test_zero_copy_reader()
{
    for (const char *name : {"order_ack_855.edi", "claims_837_multi.edi", "catalog_832_cp1252.edi",
                             "invalid_855_se_count.edi", "warn_855_ge_control.edi"}) {
        const std::string text = slurp(fixtures / name);
        check_same_result(read_text(text), read_view(text));
        check_same_result(read_text(text, {.tolerant = true}), read_view(text, {.tolerant = true}));
    }
    check_same_result(read_text(""), read_view(""));
    const std::string with_bom = "\xef\xbb\xbf" + slurp(fixtures / "order_ack_855.edi") + "\r\n";
    check_same_result(read_text(with_bom), read_view(with_bom));
}

void test_simd_boundaries()
{
    const std::string header =
        "ISA*00*          *00*          *ZZ*APEX_SUPPLY    *ZZ*NORTHSTAR_RET  "
        "*260315*1425*U*00401*000004201*0*P*:~\n"
        "GS*PR*APEX_SUPPLY*NORTHSTAR_RET*20260315*1425*14*X*004010~\n"
        "ST*855*0001~\n";

    // Varying payload lengths across 16-byte SIMD boundaries, with and without trailing CR before ~.
    for (std::size_t pad = 0; pad <= 36; ++pad) {
        const std::string payload(pad, 'A');
        const std::string doc =
            header + "N9*ZZ*" + payload + "*END~\n" + "N9*ZZ*" + payload + "\r~\n" +
            "SE*4*0001~\nGE*1*14~\nIEA*1*000004201~\n";
        const Result r = read_view(doc);
        CHECK(!r.error);
        CHECK(r.rows.size() == 8);
        CHECK(r.rows[3].tag == "N9");
        CHECK(r.rows[3].elements.size() == 3);
        CHECK(r.rows[3].elements[1] == payload);
        CHECK(r.rows[3].elements[2] == "END");
        CHECK(r.rows[4].elements.size() == 2);
        CHECK(r.rows[4].elements[1] == payload);
        // Must match 1-byte TrickleSource (slow path) identically.
        TrickleSource trickle(doc, 1);
        check_same_result(r, read_all(trickle));
    }

    // High-bit Windows-1252 byte in the next segment within the same 16-byte vector must not
    // bleed warnings into the preceding pure-ASCII segment.
    for (std::size_t pad = 0; pad <= 20; ++pad) {
        const std::string doc =
            header + "A*" + std::string(pad, 'x') + "~B*caf\xe9~SE*4*0001~GE*1*14~IEA*1*000004201~";
        const Result r = read_view(doc);
        CHECK(!r.error);
        CHECK(r.rows.size() == 8);
        CHECK(r.rows[3].warnings.empty());
        CHECK(r.rows[4].warnings.size() == 1);
        CHECK(r.rows[4].warnings[0] == "X12.TEXT.WINDOWS_1252");
        CHECK(r.rows[4].elements[0] == "caf\xc3\xa9");
    }

    // NUL byte at every offset 0..31 raises NUL_BYTE at the exact segment containing it,
    // without leaking into the preceding segment in the same 16-byte chunk.
    for (std::size_t pad = 0; pad <= 31; ++pad) {
        std::string seg = "N9*" + std::string(pad, 'x');
        seg.push_back('\0');
        seg += "y~";
        const std::string doc = header + "A*1~" + seg + "SE*4*0001~GE*1*14~IEA*1*000004201~";
        const Result r = read_view(doc);
        CHECK(r.error && r.error->code == "X12.ENVELOPE.NUL_BYTE");
        CHECK(r.error->segment_index == 5);
        CHECK(r.rows.size() == 4);
        CHECK(r.rows[3].tag == "A");
    }
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: core_tests <fixtures-dir>\n";
        return 2;
    }
    fixtures = argv[1];
    const std::vector<std::pair<const char *, std::function<void()>>> tests = {
        {"order_ack_855", test_order_ack_855},
        {"chunk_boundaries", test_chunk_boundaries},
        {"two_interchanges", test_two_interchanges},
        {"ta1", test_ta1},
        {"strict_failures", test_strict_failures},
        {"tolerant_warnings", test_tolerant_warnings},
        {"windows_1252", test_windows_1252},
        {"bom_and_whitespace", test_bom_and_whitespace},
        {"empty_input", test_empty_input},
        {"limit", test_limit},
        {"error_message_has_no_data", test_error_message_has_no_data},
        {"zero_copy_reader", test_zero_copy_reader},
        {"simd_boundaries", test_simd_boundaries},
    };
    for (const auto &[name, test] : tests) {
        const int before = failures;
        test();
        std::cout << (failures == before ? "ok   " : "FAIL ") << name << "\n";
    }
    return failures == 0 ? 0 : 1;
}
