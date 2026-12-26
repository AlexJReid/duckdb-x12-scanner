"""Run a trusted Segmenter checkout's benchmarks with this release build.

Usage: python3 scripts/bench_segmenter.py ~/Craneware/Data.X12.Segmenter
Requires Segmenter's scripts/bench_qualifiers.py, scripts/bench_x12_loops.sql
and generated samples. Does not replace the installed signed extension.
"""

from pathlib import Path
import re
import runpy
from statistics import median
import subprocess
import sys


def main(root):
    build = Path(__file__).resolve().parents[1] / "build/release"
    extension = build / "extension/x12_scanner/x12_scanner.duckdb_extension"
    load = "LOAD '" + str(extension).replace("'", "''") + "';"

    def execute(sql, rounds):
        result = subprocess.run(
            [build / "duckdb", "-unsigned", "-no-agent", "-batch", "-bail",
             "-init", "/dev/null", "-csv", "-noheader"],
            cwd=root, input=sql, text=True, capture_output=True,
        )
        if result.returncode:
            raise SystemExit(result.stderr)
        times = re.findall(r"Run Time \(s\): real ([0-9.]+)", result.stdout)
        if len(times) != rounds:
            raise SystemExit("Unexpected number of benchmark timings")
        return result.stdout, [1000 * float(t) for t in times]

    query = runpy.run_path(str(root / "scripts/bench_qualifiers.py"))["query"]
    methods = ["x12_pair", "pair_any", "pairs"]
    output, times = execute(f"""
{load}
PRAGMA x12_macros;
SET threads = 1;
CREATE TEMP TABLE lines AS
SELECT elements AS elm FROM read_x12('samples/850_orders.edi')
CROSS JOIN range(32) WHERE tag = 'PO1';
.timer on
""" + "".join(map(query, methods)) * 6, 18)
    hashes = re.findall(r"^(\d+),(\d+)$", output, re.MULTILINE)
    if len(hashes) != 18 or len(set(hashes)) != 1 or hashes[0][0] == "0":
        raise SystemExit("Expected matching nonempty qualifier outputs")
    print(f"{hashes[0][0]} rows with matching hashes")
    for i, method in enumerate(methods):
        print(f"{method}: {median(times[3+i::3]):.1f} ms")

    sql = (root / "scripts/bench_x12_loops.sql").read_text()
    for old, new in [
        ("LOAD x12_scanner FROM x12_repo;", load),
        ("min(segment_index) OVER (PARTITION BY _tx_id, loop_index)", "loop_start_index"),
        ("stop_tags =>", "include_start => true, transaction_key => '_tx_id', stop_tags =>"),
    ]:
        if sql.count(old) != 1:
            raise SystemExit("Segmenter loop benchmark changed. Check the SQL adapter.")
        sql = sql.replace(old, new)
    output, times = execute(sql, 6)
    counts = re.findall(r"^\d+$", output, re.MULTILINE)
    if len(counts) != 8 or counts[1] == "0" or len(set(counts[2:])) != 1:
        raise SystemExit("Expected matching nonempty loop outputs")
    print(f"{counts[1]} matching loop rows from {counts[0]} segments")
    print(f"ASOF: {median(times[::2]):.1f} ms")
    print(f"loops: {median(times[1::2]):.1f} ms")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
