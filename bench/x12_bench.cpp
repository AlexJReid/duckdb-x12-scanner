// Generates synthetic X12 855 files, then times file scans and document queries through libduckdb.
// Usage: x12_bench <x12_scanner.duckdb_extension> [megabytes per file, default 256] [files, default 4] [--vs-x12]
#include "duckdb.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

duckdb_connection con = nullptr;

void run(const std::string &sql, bool check = false)
{
    duckdb_result result;
    if (duckdb_query(con, sql.c_str(), &result) == DuckDBError) {
        std::fprintf(stderr, "query failed: %s\n  %s\n", duckdb_result_error(&result), sql.c_str());
        std::exit(1);
    }
    if (check && !duckdb_value_boolean(&result, 0, 0)) {
        std::fprintf(stderr, "unexpected benchmark result: %s\n", sql.c_str());
        std::exit(1);
    }
    duckdb_destroy_result(&result);
}

double best_of(int runs, const std::string &sql)
{
    double best = 1e300;
    for (int i = 0; i < runs; i++) {
        const auto start = std::chrono::steady_clock::now();
        run(sql);
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        best = std::min(best, elapsed.count());
    }
    return best;
}

// One interchange, one group, and as many 855s as fit in `bytes`, with valid control numbers and
// counts so a strict read accepts it.
std::uint64_t generate(const fs::path &path, std::uint64_t bytes)
{
    std::ofstream out(path, std::ios::binary);
    out << "ISA*00*          *00*          *ZZ*APEX_SUPPLY    *ZZ*NORTHSTAR_RET  "
           "*260315*1425*U*00401*000004201*0*P*:~\n"
           "GS*PR*APEX_SUPPLY*NORTHSTAR_RET*20260315*1425*14*X*004010~\n";
    std::uint64_t written = 164;
    std::uint64_t transactions = 0;
    std::uint64_t segments = 4;
    char buf[1024];
    while (written < bytes) {
        transactions++;
        const unsigned long long n = transactions;
        const int len = std::snprintf(
            buf, sizeof(buf),
            "ST*855*%09llu~\nBAK*00*AC*PO-%llu*20260315~\n"
            "PO1*1*12*EA*24.50**VP*SKU-4410~\nACK*IA*12*EA~\n"
            "PO1*2*6*EA*64.00**VP*SKU-7825~\nACK*IB*6*EA*068*20260322~\n"
            "PO1*3*3*EA*19.75**VP*SKU-9103~\nACK*IR*0*EA~\nCTT*3~\nSE*10*%09llu~\n",
            n, n, n);
        out.write(buf, len);
        written += static_cast<std::uint64_t>(len);
        segments += 10;
    }
    out << "GE*" << transactions << "*14~\nIEA*1*000004201~\n";
    return segments;
}

// Both extensions read the same materialized VARCHAR column. Consume each result
// and verify it against the generator before timing. Prefix queries do not scan
// the full input, so report wall time rather than extrapolated MB/s.
void inspect_documents(std::uint64_t segments, bool compare)
{
    struct Inspection {
        const char *name;
        std::string predicate;
        const char *other;
        std::string other_predicate;
    };
    // Each generated document has exactly one ISA/GS/GE/IEA envelope.
    const std::vector<Inspection> cases = {
        {"x12_sniff", "x12_sniff(content).element_separator = '*'", "x12_delimiters",
         "x12_delimiters(content).element = '*'"},
        {"x12_type", "x12_type(content) = '855'", "x12_transaction_type",
         "x12_transaction_type(content) = '855'"},
        {"x12_count", "x12_count(content) = " + std::to_string(segments), "x12_segment_count",
         "x12_segment_count(content) = " + std::to_string(segments - 4)},
        {"x12_validate", "x12_validate(content).valid", nullptr, ""},
    };
    const auto measure = [](const std::string &predicate) {
        const auto sql = "SELECT bool_and((" + predicate + ") IS TRUE) FROM docs";
        run(sql, true);
        return best_of(3, sql) * 1000;
    };
    std::printf("| x12_scanner | ms |");
    if (compare) {
        std::printf(" community x12 | ms | speedup |");
    }
    std::printf("\n|---|---:|%s\n", compare ? "---|---:|---:|" : "");
    for (const auto &c : cases) {
        if (compare && !c.other) {
            continue;
        }
        const double ms = measure(c.predicate);
        std::printf("| %s | %.3f |", c.name, ms);
        if (compare) {
            const double other_ms = measure(c.other_predicate);
            std::printf(" %s | %.3f | %.2fx |", c.other, other_ms, other_ms / ms);
        }
        std::printf("\n");
    }
    run("DROP TABLE docs");
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 5 || (argc == 5 && std::string(argv[4]) != "--vs-x12")) {
        std::fprintf(stderr, "usage: x12_bench <x12_scanner.duckdb_extension> [MB per file] [files] [--vs-x12]\n");
        return 2;
    }
    const std::uint64_t megabytes = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 256;
    const int files = argc > 3 ? std::atoi(argv[3]) : 4;
    const bool compare = argc == 5;
    if (files <= 0 || megabytes == 0) {
        std::fprintf(stderr, "MB per file and files must be positive\n");
        return 2;
    }

    duckdb_config config;
    duckdb_create_config(&config);
    duckdb_set_config(config, "allow_unsigned_extensions", "true");
    duckdb_database db;
    if (duckdb_open_ext(nullptr, &db, config, nullptr) == DuckDBError) {
        std::fprintf(stderr, "cannot open DuckDB\n");
        return 1;
    }
    duckdb_destroy_config(&config);
    duckdb_connect(db, &con);
    run(std::string("LOAD '") + argv[1] + "'");

    if (compare) {
        run("LOAD x12");
    }

    const fs::path dir =
        fs::temp_directory_path() /
        ("x12_bench_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    std::vector<std::string> paths;
    std::uint64_t segments = 0;
    for (int i = 0; i < (compare ? 1 : files); i++) {
        const fs::path path = dir / ("bench_" + std::to_string(i) + ".edi");
        segments = generate(path, megabytes * 1000 * 1000);
        paths.push_back(path.string());
    }
    const double mb = static_cast<double>(fs::file_size(paths[0])) / 1e6;

    if (!compare) {
        const std::string one = "read_x12('" + paths[0] + "')";
        std::string list = "read_x12([";
        for (std::size_t i = 0; i < paths.size(); i++) {
            list += (i ? ", '" : "'") + paths[i] + "'";
        }
        list += "])";

        struct Case {
            std::string name;
            std::string sql;
            double scale; // Files read.
        };
        const std::vector<Case> cases = {
            {"count(*), one file", "SELECT count(*) FROM " + one, 1},
            {"tag + elements, one file",
             "SELECT tag, count(*), sum(len(elements)) FROM " + one + " GROUP BY ALL", 1},
            {"wide, one file",
             "SELECT max(filename), max(sender_id), max(interchange_control), max(group_control), "
             "max(transaction_control), max(transaction_index), sum(len(elements)), "
             "max(component_separator) FROM " +
                 one,
             1},
            {"PO1 line items, one file",
             "SELECT transaction_control, elements[7] AS sku, elements[2]::INT AS qty FROM " + one +
                 " WHERE tag = 'PO1' ORDER BY ALL LIMIT 1",
             1},
            {"count(*), " + std::to_string(files) + " files in parallel",
             "SELECT count(*) FROM " + list, static_cast<double>(files)},
            {"x12_parse over read_blob, one file",
             "SELECT sum(len(x12_parse(content))) FROM read_blob('" + paths[0] + "')", 1},
        };

        std::printf("%llu MB x %d files, %llu segments per file, %s\n\n",
                    static_cast<unsigned long long>(megabytes), files,
                    static_cast<unsigned long long>(segments), duckdb_library_version());
        std::printf("| query | seconds | MB/s | M segments/s |\n|---|---:|---:|---:|\n");
        for (const Case &c : cases) {
            const double seconds = best_of(3, c.sql);
            std::printf("| %s | %.3f | %.0f | %.1f |\n", c.name.c_str(), seconds, mb * c.scale / seconds,
                        static_cast<double>(segments) * c.scale / seconds / 1e6);
        }
    }

    std::printf("\nIn memory, one %.2f MB document (best of three)\n\n", mb);
    run("CREATE TEMP TABLE docs AS SELECT content FROM read_text('" + paths[0] + "')");
    inspect_documents(segments, compare);

    const auto small = dir / "small.edi";
    const auto small_segments = generate(small, 2200);
    // Vary ISA13 and IEA02 together to keep the documents distinct and valid.
    run("CREATE TEMP TABLE docs AS SELECT replace(content, '000004201', "
        "lpad(i::VARCHAR, 9, '0')) AS content FROM read_text('" + small.string() +
        "'), range(1, 10001) t(i)");
    std::printf("\nIn memory, 10,000 documents of %llu bytes each (best of three)\n\n",
                static_cast<unsigned long long>(fs::file_size(small)));
    inspect_documents(small_segments, compare);

    duckdb_disconnect(&con);
    duckdb_close(&db);
    fs::remove_all(dir);
    return 0;
}
