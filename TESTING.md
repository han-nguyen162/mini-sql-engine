# Testing & Validation

This project is validated by running the same 8 queries through **Mini SQL
Engine** and through **sqlite3** (the reference implementation) and
confirming the results match. The sample data lives in `tests/`:

Queries 1–7 below are also automated: `tests/run_tests.py` (or the
`tests/run_tests.sh` wrapper) runs each one through both engines and
diffs the results, printing PASS/FAIL per query — see "Automated
correctness harness" at the bottom of this file.

| File                      | Rows    | Purpose                                   |
|----------------------------|---------|--------------------------------------------|
| `tests/employees.csv`      | 15      | functional tests (WHERE/JOIN/GROUP BY/...) |
| `tests/departments.csv`    | 4       | JOIN partner table for `employees`         |
| `tests/sales_large.csv`    | 100,000 | performance test (regenerate with `tests/gen_large_csv.py`) |

## One important sqlite3 gotcha

`sqlite3`'s `.import` command, when it auto-creates a table from a CSV
header, gives every column **no declared type** (effectively TEXT
affinity) — including numeric-looking columns like `salary`. Comparing a
TEXT-affinity column against a numeric literal (`salary > 80000`) then
follows SQLite's storage-class comparison rules, which can silently
produce wrong-looking results for rows whose numeric value doesn't fit
how SQLite compares TEXT vs INTEGER storage classes.

**The fix:** create the table with explicit column types *before*
importing, then `.import` into it:

```sql
CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);
.mode csv
.import --skip 1 tests/employees.csv employees
```

(`--skip 1` skips the CSV header row, since the table already defines
column names.) Every sqlite3 command below assumes this pattern. This
is also a nice real-world illustration of why Mini SQL Engine's
"numeric-aware comparison" (see `value.hpp`) checks the *value* rather
than trusting a declared type: it sidesteps this whole class of
type-affinity surprise by design.

## Setup

```bash
g++ -O2 -std=c++17 minisql.cpp -o minisql
```

Start the REPL and load the small sample tables once:

```
./minisql
minisql> .load tests/employees.csv employees
minisql> .load tests/departments.csv departments
```

For sqlite3, run once per session:

```sql
CREATE TABLE employees(id INTEGER, name TEXT, department TEXT, salary INTEGER, age INTEGER);
CREATE TABLE departments(department TEXT, manager TEXT, building TEXT);
.mode csv
.import --skip 1 tests/employees.csv employees
.import --skip 1 tests/departments.csv departments
.mode column
.headers on
```

---

## Q1 — Storage + `SELECT *`

```sql
SELECT * FROM employees;
```

Exercises: CSV loading, full-table scan, `SELECT *` projection.

**minisql:** 15 rows, all columns, in CSV order.
**sqlite3:** identical 15 rows.
✅ Match.

---

## Q2 — `WHERE` with string equality

```sql
SELECT name, salary FROM employees WHERE department = 'Engineering';
```

Exercises: the lexer's string-literal token, the σ (selection) operator.

**Both engines return:** Alice Johnson (95000), Bob Smith (87000), Carol Lee
(76000), Karen Diaz (110000), Olivia Ferreira (99000).
✅ Match.

---

## Q3 — `WHERE ... AND ...` with numeric comparison

```sql
SELECT name, salary FROM employees WHERE salary > 70000 AND age < 40;
```

Exercises: multiple AND-ed conditions, numeric-aware `>`/`<` (comparing
`salary`/`age` as numbers, not lexicographically — "9" would otherwise
sort after "70000" as text).

**Both engines return:** Alice Johnson, Bob Smith, David Kim, Mona Patel,
Olivia Ferreira.
✅ Match.

---

## Q4 — `JOIN ... ON` with a single-table `WHERE` (predicate pushdown)

```sql
SELECT employees.name, departments.manager
FROM employees JOIN departments ON employees.department = departments.department
WHERE salary > 80000;
```

Exercises: the nested-loop join, qualified column references, and
predicate pushdown — `salary > 80000` only mentions `employees`, so the
planner filters `employees` down to 5 rows *before* the join runs,
instead of joining all 15 employees × 4 departments (60 pairs) and
discarding most of them afterward (see `planner.hpp` for the full
rationale).

**Both engines return:** Alice Johnson, Bob Smith, Frank Ortiz, Karen Diaz,
Olivia Ferreira, each paired with their department's manager.
✅ Match (same 5 rows, same order).

---

## Q5 — `GROUP BY` with `COUNT` and `AVG`

```sql
SELECT department, COUNT(*), AVG(salary) FROM employees GROUP BY department ORDER BY department;
```

Exercises: hash-map grouping, two different aggregate functions in one
query, sorting the grouped output.

**Both engines return:**

| department  | COUNT(\*) | AVG(salary) |
|-------------|-----------|-------------|
| Engineering | 5         | 93400       |
| HR          | 3         | 58000       |
| Marketing   | 3         | 63333.3     |
| Sales       | 4         | 73750       |

✅ Match (sqlite3 prints `AVG(salary)` for Marketing as
`63333.3333333333`; Mini SQL Engine prints `63333.3`. Both represent the
exact same value, 190000/3 — Mini SQL Engine just formats doubles to 6
significant digits for readability, see `formatNumber()` in
`executor.hpp`, rather than printing full double precision).

---

## Q6 — `ORDER BY ... DESC` + `LIMIT`

```sql
SELECT name, salary FROM employees ORDER BY salary DESC LIMIT 3;
```

Exercises: descending numeric sort, row limiting.

**Both engines return:** Karen Diaz (110000), Olivia Ferreira (99000),
Alice Johnson (95000).
✅ Match.

---

## Q7 — `GROUP BY` with `MIN`/`MAX`

```sql
SELECT department, MIN(salary), MAX(salary) FROM employees GROUP BY department ORDER BY department;
```

Exercises: two more aggregate functions, confirming MIN/MAX work
alongside COUNT/AVG without changing the grouping logic.

**Both engines return:**

| department  | MIN(salary) | MAX(salary) |
|-------------|-------------|-------------|
| Engineering | 76000       | 110000      |
| HR          | 55000       | 61000       |
| Marketing   | 59000       | 67000       |
| Sales       | 68000       | 81000       |

✅ Match.

---

## Q8 — Performance: `WHERE` + `ORDER BY` on 100,000 rows

Setup (once):

```bash
python3 tests/gen_large_csv.py        # regenerates tests/sales_large.csv (100,000 rows, seeded)
```

```sql
.load tests/sales_large.csv sales
SELECT id, region, amount FROM sales WHERE amount > 500 AND region = 'North' ORDER BY amount DESC LIMIT 10;
```

sqlite3 cross-check:

```sql
CREATE TABLE sales(id INTEGER, region TEXT, amount REAL, quantity INTEGER);
.mode csv
.import --skip 1 tests/sales_large.csv sales
.mode column
.headers on
SELECT id, region, amount FROM sales WHERE amount > 500 AND region = 'North' ORDER BY amount DESC LIMIT 10;
```

**Both engines return the same 10 (id, region, amount) rows**, topped by
id 64721 (999.93) and id 71450 (999.92). Two rows tie at amount 999.61
(ids 85330 and 95014); the two engines happen to break that tie in
opposite order, which is expected and correct — SQL doesn't guarantee an
order among rows that are equal on every ORDER BY column unless the
query adds a tiebreaker column.

**Performance:** Mini SQL Engine's REPL prints the elapsed time after
every query. Measured on this 100,000-row file:

| Query                                                         | Rows out | Time       |
|----------------------------------------------------------------|---------:|-----------:|
| `WHERE amount>500 AND region='North' ORDER BY amount DESC LIMIT 10` | 10       | **~5–6 ms** |
| `WHERE quantity>25 ORDER BY amount ASC LIMIT 5` (fewer rows filtered out) | 5        | **~15–17 ms** |
| `ORDER BY amount DESC LIMIT 20` (no WHERE — worst case, sorts all 100k rows) | 20       | **~25–26 ms** |

All comfortably under the 50ms target, including the worst case (sorting
the entire unfiltered table). See the README's "Performance" section for
why this is fast (compiled filters, a single-pass sort-key precompute,
and a hand-rolled numeric parser).

---

## Reproducing these results yourself

```bash
g++ -O2 -std=c++17 minisql.cpp -o minisql
./minisql
.load tests/employees.csv employees
.load tests/departments.csv departments
.load tests/sales_large.csv sales
-- paste any query above
```

and, for comparison, run the matching sqlite3 block shown under each
query (after the one-time `CREATE TABLE` + `.import --skip 1` setup
described at the top of this file).

---

## Automated correctness harness

`tests/run_tests.py` does the Q1–Q7 cross-check above automatically: for
each query it runs it through the real `minisql` binary and through
`sqlite3`, parses both outputs into rows of fields, and compares them
(numeric fields with a small tolerance, to tolerate the two engines'
different double-formatting — see the file's top comment for why that
matters). It builds `minisql` itself if the binary isn't present yet, so
it works straight after cloning.

```bash
python3 tests/run_tests.py
# or, if sqlite3 isn't on PATH:
SQLITE3_BIN=/path/to/sqlite3 python3 tests/run_tests.py
# equivalently:
./tests/run_tests.sh
```

Expected output:

```
PASS   Q1 SELECT * (storage + projection)
PASS   Q2 WHERE string equality
PASS   Q3 WHERE ... AND ... numeric
PASS   Q4 JOIN + predicate pushdown
PASS   Q5 GROUP BY + COUNT/AVG
PASS   Q6 ORDER BY DESC + LIMIT
PASS   Q7 GROUP BY + MIN/MAX

7/7 passed
```

It exits with status 1 if anything fails, so it can be dropped straight
into a CI pipeline. Q8 (the 100k-row performance query) is deliberately
left out of the automated diff: two rows tie on `amount`, and the two
engines break that tie in opposite (equally valid) order, which would
make a naive positional diff flag a false failure — see Q8 above for why
that's expected, not a bug.
