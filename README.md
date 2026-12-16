# Mini SQL Engine

A small SQL query engine written from scratch in C++17: a lexer, a
recursive-descent parser, a query planner that does predicate pushdown,
and an executor that implements the relational-algebra operators
(selection, join, aggregation, sort, projection) by hand. Data lives in
in-memory tables loaded from CSV files. No external SQL/parsing library
is used anywhere — every stage is written out so it can be read
top-to-bottom.

This is a portfolio project: the priority throughout is **readable,
explainable code** over cleverness. Every file under `include/` opens
with a comment explaining what that stage does and, more importantly,
*why* it's built that way.

## Architecture

```
                                   ┌───────────────────────────┐
                                   │   Table (in-memory, from   │
                                   │   .load <file.csv> <name>) │
                                   └──────────────┬─────────────┘
                                                   │
 "SELECT name FROM t         ┌────────┐      ┌────────┐      ┌──────────┐      ┌──────────┐
  WHERE age > 30     ──────> │ Lexer  │ ───> │ Parser │ ───> │ Planner  │ ───> │ Executor │ ──> printed table
  ORDER BY name"             └────────┘      └────────┘      └──────────┘      └──────────┘      + row count
                              text ->          tokens ->       AST ->            QueryPlan ->      + elapsed ms
                              tokens           AST             QueryPlan         result rows
```

Inside the **Executor**, the stages run in this fixed order — which is
also the order relational algebra evaluates a query in:

```
  σ  scanAndFilter()         selection:  keep rows matching WHERE (pushed down per-table)
  ⋈  executeNestedLoopJoin() join:       nested-loop join the two filtered row sets
  γ  executeGroupBy()        grouping:   GROUP BY + COUNT/SUM/AVG/MIN/MAX
  τ  sortResultSet()         sorting:    ORDER BY
  -  (LIMIT)                 truncate:   keep only the first N rows
  π  project()                projection: keep only the SELECT-ed columns
```

Projection is deliberately last: `ORDER BY` is allowed to reference a
column that isn't in the `SELECT` list, so the columns it needs can't be
thrown away before it runs.

### File layout

```
minisql.cpp              REPL: reads input, dispatches to the pipeline, prints results
include/
  value.hpp               numeric-aware value parsing & comparison (the "is this a number?" logic)
  table.hpp               Table struct + CSV loader (the only storage in this engine)
  lexer.hpp               SQL text -> tokens
  ast.hpp                 the AST shapes the parser builds and the planner/executor read
  parser.hpp              tokens -> AST (recursive descent)
  planner.hpp             AST -> QueryPlan, including predicate pushdown
  executor.hpp            QueryPlan -> result rows (σ, ⋈, γ, τ, π)
tests/
  employees.csv           15-row sample table (for functional tests + JOIN/GROUP BY)
  departments.csv         4-row table to JOIN against employees.csv
  sales_large.csv         100,000-row generated table (for the performance test)
  gen_large_csv.py        regenerates sales_large.csv (seeded, reproducible)
  run_tests.py            automated harness: diffs minisql vs sqlite3 per query, PASS/FAIL
  run_tests.sh            thin wrapper around run_tests.py
TESTING.md                8 test queries, cross-checked against sqlite3, + perf numbers
```

## Build

Single required command, no dependencies beyond a C++17 compiler:

```bash
g++ -O2 -std=c++17 minisql.cpp -o minisql
```

> **Windows/MSYS2 note:** if you see a crash immediately on startup,
> check `ldd ./minisql.exe` (or `.exe`) — if `libstdc++-6.dll` resolves
> to a *different* MinGW/MSYS2 installation than the `g++` you built
> with (common when Git for Windows' bundled MinGW64 and MSYS2's own
> UCRT64 toolchain are both on `PATH`), the binary loads a mismatched
> C++ runtime and segfaults on the first `std::ifstream`/`std::string`
> use. Fix: put the toolchain's own `bin/` directory first on `PATH`
> (e.g. `export PATH="/c/msys64/ucrt64/bin:$PATH"`) before building and
> running. This is purely an environment PATH ordering issue, not a bug
> in the code — on Linux/macOS it doesn't come up at all.

## Run

```
$ ./minisql
Mini SQL Engine
Type .help for commands, .quit to exit.

minisql> .load tests/employees.csv employees
Loaded 'employees' from tests/employees.csv: 15 rows, 5 columns (0.142 ms)
minisql> SELECT name, salary FROM employees WHERE salary > 70000 ORDER BY salary DESC LIMIT 3;
name             salary
-------------------------
Karen Diaz       110000
Olivia Ferreira  99000
Alice Johnson    95000
3 row(s) in 0.007 ms
minisql> .quit
```

### REPL commands

| Command                      | Effect                                      |
|-------------------------------|----------------------------------------------|
| `.load <file.csv> <name>`     | load a CSV (first line = header) as table `<name>` |
| `.tables`                     | list currently loaded tables and their sizes  |
| `.help`                        | show a command summary                        |
| `.quit`                        | exit                                           |
| anything else                 | run as a SQL query                            |

## Supported SQL

```
SELECT <col, col, ...> | *
FROM <table>
[JOIN <table2> ON <t1.col> = <t2.col>]
[WHERE <col> <op> <value> [AND <col> <op> <value> ...]]
[GROUP BY <col>]
[ORDER BY <col> [ASC|DESC]]
[LIMIT <n>]
```

- Columns may be qualified (`table.column`) or bare, as long as bare
  names aren't ambiguous across a join.
- `<op>` is one of `= != < > <= >=`.
- `<value>` is a number (`42`, `3.14`) or a `'quoted string'` — never
  another column; cross-column comparisons only happen in `JOIN ... ON`.
- SELECT list entries can be aggregates: `COUNT(*)`, `COUNT(col)`,
  `SUM(col)`, `AVG(col)`, `MIN(col)`, `MAX(col)`.
- `WHERE` conditions are implicitly AND-ed (no `OR`, no parentheses).
- One join, one GROUP BY column, one ORDER BY column — this is a
  deliberately small subset (see Design decisions), not the full
  SQL grammar.

Comparisons are **numeric-aware**: if both sides of `<op>` look like
numbers, they're compared as numbers (so `"9" < "10"`); otherwise
they're compared as text.

## Performance

Measured end-to-end (lex + parse + plan + execute, as printed by the
REPL) on the 100,000-row `tests/sales_large.csv`:

| Query | Time |
|---|---|
| `WHERE amount>500 AND region='North' ORDER BY amount DESC LIMIT 10` | ~5–6 ms |
| `WHERE quantity>25 ORDER BY amount ASC LIMIT 5` | ~15–17 ms |
| `ORDER BY amount DESC LIMIT 20` (no WHERE — worst case) | ~25–26 ms |

All well under the 50ms target. See TESTING.md for exact reproduction
steps and the sqlite3 cross-checks confirming correctness alongside
these numbers.

## Design decisions

**Storage is deliberately the most boring part of the codebase.**
`Table` is just `vector<string> columns` + `vector<vector<string>> rows`
— every cell is text, always. There's no typed `Value` union, no column
schema beyond names, no indexes. This project is about the *query
processing* pipeline (parsing, planning, joins, aggregation) — keeping
storage this plain means the interesting parts stand out, instead of
competing with a half-built mini storage engine.

**Numeric-awareness lives in comparison, not storage.** Because cells
are always text, `compareValues()`/`tryParseNumber()` in `value.hpp`
decide at comparison time whether two values should be compared as
numbers or as strings. This is also closer to how SQLite (used for
cross-checking, see TESTING.md) actually behaves in practice when a
column's declared type doesn't match the literal being compared against
it — except here the rule is simple and explicit instead of being a
function of column type affinity.

**Predicate pushdown is the one optimization implemented.** WHERE
conditions are always `column OP literal` (per the supported grammar),
so every condition is inherently about one table — the planner
(`planner.hpp`) resolves which table each condition belongs to and
filters that table *before* the join runs, instead of joining
everything and filtering the (much larger) result afterward. Since the
nested-loop join is O(|left| × |right|), shrinking either input pays off
quadratically.

**The join is a plain nested loop, on purpose.** A hash join would be
faster, but this project optimizes for *the join being an obvious,
one-to-one mapping to the ⋈ operator* — anyone reading
`executeNestedLoopJoin()` sees exactly what a join means, with no
auxiliary index to explain. The real performance lever is predicate
pushdown shrinking the inputs beforehand, not a smarter join algorithm.

**A hand-rolled numeric parser, not `strtod()`, in the hot path.**
`tryParseNumber()` scans digits directly rather than calling the C
library's `strtod()`. This isn't premature optimization — on this
project's build toolchain, `strtod()` measured roughly 40× slower per
call than the direct scan (locale-handling overhead inside the CRT),
which was the difference between a 100k-row WHERE+ORDER BY query taking
~40ms and ~5ms. Scientific notation still falls back to `strtod()`,
since that path is rare enough in real CSV data that its cost doesn't
matter.

**ORDER BY precomputes sort keys once (decorate-sort-undecorate).**
`sortResultSet()` parses each row's sort column exactly once before
calling `std::sort`, instead of letting the comparator re-parse it on
every one of `std::sort`'s O(n log n) comparisons. For 100k rows that's
the difference between ~100k parses and several million.

**Non-goals.** No subqueries, no `OR`, no multi-column GROUP BY/ORDER
BY, no `INSERT`/`UPDATE`/`DELETE`, no NULLs, no persistence (every
`.load` is read-only and in-memory). These are scope cuts, not
oversights — the goal is a complete, correct pipeline for a clearly
bounded subset of SQL, not a partial implementation of all of it.

## Testing

See [TESTING.md](TESTING.md) for 8 queries exercising every feature
above, each cross-checked against `sqlite3` for correctness, plus the
performance measurements.
