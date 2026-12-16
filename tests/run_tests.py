#!/usr/bin/env python3
"""
run_tests.py — correctness harness: runs the same queries through
minisql and through sqlite3, diffs the two result sets, and reports
PASS/FAIL per query.

WHY THIS EXISTS: TESTING.md documents a manual sqlite3 cross-check, but
"I eyeballed it once and it matched" isn't a regression test — if a
future change to executor.hpp subtly breaks GROUP BY, nothing would
catch it. This script makes the same cross-check repeatable and
automatic: run it after any change to the engine and it tells you
immediately whether every query's output still matches the reference
implementation (sqlite3), not just whether the code compiles.

HOW IT COMPARES ROWS: minisql prints an aligned, whitespace-padded text
table; sqlite3 (asked for `.mode list .separator "|"`) prints
pipe-delimited fields. Both get parsed down to a list of rows, each a
list of trimmed field strings, then compared field-by-field. If BOTH
fields in a pair parse as numbers, they're compared with a small
tolerance instead of exact string equality — this is deliberate: the two
engines format doubles differently (minisql prints 6 significant digits,
sqlite3 prints full double precision), so e.g. AVG(salary) showing up as
"63333.3" vs "63333.3333333333" is the SAME value and must PASS, not
fail on a string mismatch. This mirrors the numeric-aware comparison the
engine itself uses for WHERE/ORDER BY (see value.hpp) — apply the same
idea to testing the engine as the engine applies to querying data.

USAGE:
    python3 tests/run_tests.py
    SQLITE3_BIN=/path/to/sqlite3 python3 tests/run_tests.py   # if sqlite3 isn't on PATH
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SQLITE3_BIN = os.environ.get("SQLITE3_BIN", "sqlite3")


def find_or_build_minisql():
    """Looks for an already-built minisql binary; if none exists, builds
    it with the exact required command so this harness works from a
    clean clone without a separate manual build step."""
    for candidate in ("minisql.exe", "minisql"):
        path = os.path.join(ROOT, candidate)
        if os.path.isfile(path):
            return path

    print("minisql binary not found -- building it with the required command...")
    built_path = os.path.join(ROOT, "minisql.exe" if os.name == "nt" else "minisql")
    subprocess.run(
        ["g++", "-O2", "-std=c++17", "minisql.cpp", "-o", built_path],
        cwd=ROOT, check=True,
    )
    return built_path


MINISQL_BIN = None  # resolved in main()

# Each test case: a human-readable name, the .load commands minisql needs,
# the matching sqlite3 setup (typed CREATE TABLE + .import, see TESTING.md
# for why the explicit types matter), and the query itself.
TEST_CASES = [
    {
        "name": "Q1 SELECT * (storage + projection)",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT * FROM employees;",
    },
    {
        "name": "Q2 WHERE string equality",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT name, salary FROM employees WHERE department = 'Engineering';",
    },
    {
        "name": "Q3 WHERE ... AND ... numeric",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT name, salary FROM employees WHERE salary > 70000 AND age < 40;",
    },
    {
        "name": "Q4 JOIN + predicate pushdown",
        "loads": [("tests/employees.csv", "employees"), ("tests/departments.csv", "departments")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            "CREATE TABLE departments(department TEXT, manager TEXT, building TEXT);",
            ".import --skip 1 tests/employees.csv employees",
            ".import --skip 1 tests/departments.csv departments",
        ],
        "query": "SELECT employees.name, departments.manager FROM employees JOIN departments "
                 "ON employees.department = departments.department WHERE salary > 80000;",
    },
    {
        "name": "Q5 GROUP BY + COUNT/AVG",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT department, COUNT(*), AVG(salary) FROM employees GROUP BY department ORDER BY department;",
    },
    {
        "name": "Q6 ORDER BY DESC + LIMIT",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT name, salary FROM employees ORDER BY salary DESC LIMIT 3;",
    },
    {
        "name": "Q7 GROUP BY + MIN/MAX",
        "loads": [("tests/employees.csv", "employees")],
        "sqlite_setup": [
            "CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);",
            ".import --skip 1 tests/employees.csv employees",
        ],
        "query": "SELECT department, MIN(salary), MAX(salary) FROM employees GROUP BY department ORDER BY department;",
    },
]

PROMPT = "minisql> "
LOADED_RE = re.compile(r"^Loaded '")
ROWCOUNT_RE = re.compile(r"^\d+ row\(s\) in")


def run_minisql(case):
    script = "".join(f".load {path} {name}\n" for path, name in case["loads"])
    script += case["query"] + "\n.quit\n"

    result = subprocess.run([MINISQL_BIN], input=script, cwd=ROOT,
                             capture_output=True, text=True, timeout=30)
    cleaned = result.stdout.replace(PROMPT, "")

    lines = [ln for ln in cleaned.split("\n")
             if ln.strip() != ""
             and ln not in ("Mini SQL Engine",)
             and not ln.startswith("Type .help")
             and not LOADED_RE.match(ln)
             and not ROWCOUNT_RE.match(ln)
             and ln != "Goodbye."]

    # First remaining line is the header, second is the "----" separator
    # printQueryResult() always prints before any data row (see minisql.cpp).
    data_lines = lines[2:]
    return [split_padded_row(ln) for ln in data_lines]


def split_padded_row(line):
    # Columns are padded with >=2 spaces (see printQueryResult in
    # minisql.cpp), so splitting on runs of 2+ spaces safely separates
    # columns while leaving single spaces inside a value (e.g. "Alice
    # Johnson") intact.
    return [f.strip() for f in re.split(r" {2,}", line.strip()) if f != ""]


def run_sqlite3(case):
    # `.import` parses the CSV using whatever mode is active at the time,
    # not whatever mode is active later — so .mode csv has to come BEFORE
    # the imports, and we only switch to the pipe-delimited `.mode list`
    # afterwards, for the query's own output.
    script = ".mode csv\n"
    script += "\n".join(case["sqlite_setup"])
    script += "\n.mode list\n.separator |\n.headers off\n"
    script += case["query"] + "\n"

    result = subprocess.run([SQLITE3_BIN], input=script, cwd=ROOT,
                             capture_output=True, text=True, timeout=30)
    lines = [ln for ln in result.stdout.split("\n") if ln.strip() != ""]
    return [[f.strip() for f in ln.split("|")] for ln in lines]


def try_float(s):
    try:
        return float(s)
    except ValueError:
        return None


def fields_match(a, b):
    fa, fb = try_float(a), try_float(b)
    if fa is not None and fb is not None:
        return abs(fa - fb) <= 1e-6 * max(1.0, abs(fa), abs(fb))
    return a == b


def rows_match(rows_a, rows_b):
    if len(rows_a) != len(rows_b):
        return False
    for ra, rb in zip(rows_a, rows_b):
        if len(ra) != len(rb):
            return False
        if not all(fields_match(a, b) for a, b in zip(ra, rb)):
            return False
    return True


def main():
    global MINISQL_BIN
    MINISQL_BIN = find_or_build_minisql()

    passed = 0
    for case in TEST_CASES:
        try:
            minisql_rows = run_minisql(case)
            sqlite_rows = run_sqlite3(case)
        except Exception as e:
            print(f"ERROR  {case['name']}: {e}")
            continue

        if rows_match(minisql_rows, sqlite_rows):
            print(f"PASS   {case['name']}")
            passed += 1
        else:
            print(f"FAIL   {case['name']}")
            print(f"       minisql : {minisql_rows}")
            print(f"       sqlite3 : {sqlite_rows}")

    total = len(TEST_CASES)
    print(f"\n{passed}/{total} passed")
    sys.exit(0 if passed == total else 1)


if __name__ == "__main__":
    main()
