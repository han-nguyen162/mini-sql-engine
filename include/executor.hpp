// =============================================================================
// executor.hpp — stage 4 of the pipeline: QueryPlan -> actual result rows
// =============================================================================
//
// WHAT:  Implements every relational-algebra operator the engine supports,
//        each as its own clearly-named function, run in this fixed order:
//
//            σ  scanAndFilter()        — selection: keep rows matching WHERE
//            ⋈  executeNestedLoopJoin() — join the two filtered row sets
//            γ  executeGroupBy()        — GROUP BY + aggregate functions
//            τ  sortResultSet()         — ORDER BY
//            -  LIMIT (just a vector resize, inlined in executeQuery)
//            π  project()               — keep only the SELECT-ed columns
//
//        executeQuery() at the bottom wires these together in exactly that
//        order — which is also the textbook relational-algebra evaluation
//        order: filter and join first (so later stages work on the smallest
//        possible data), group/aggregate next, then sort, then cut down to
//        the row LIMIT, and only right at the end discard unneeded columns.
//
// WHY THIS ORDER:
//        ORDER BY is allowed to reference a column that isn't in the SELECT
//        list (e.g. `SELECT name FROM t ORDER BY age`), so projection (π)
//        has to be the LAST step — if we projected first we might throw away
//        the very column ORDER BY needs. LIMIT must happen after ORDER BY
//        (otherwise "top 5" wouldn't mean anything), and GROUP BY must
//        happen before ORDER BY/LIMIT because those operate on the grouped
//        rows, not the raw ones.
//
// PERFORMANCE NOTE: scanAndFilter() and sortResultSet() avoid redundant work
//        inside their hot loops (compiling WHERE literals once instead of
//        per-row, and computing each row's sort key once instead of
//        re-parsing it on every comparison during the sort) — see the
//        comments on CompiledFilter and sortResultSet. This is what keeps a
//        100k-row SELECT/WHERE/ORDER BY query comfortably under the 50ms
//        target described in the README.
// =============================================================================

#pragma once

#include "ast.hpp"
#include "table.hpp"
#include "value.hpp"
#include "planner.hpp"
#include <vector>
#include <string>
#include <unordered_map>
#include <optional>
#include <algorithm>
#include <numeric>
#include <stdexcept>
#include <cstdio>

namespace minisql {

// -----------------------------------------------------------------------
// Intermediate and final result shapes
// -----------------------------------------------------------------------

// Tracks which table a materialized column came from, so later stages can
// resolve `t1.col` / `col` references against it (see findColumn below).
struct ColumnMeta {
    std::string table; // which table this column came from ("" once columns have been collapsed, e.g. after GROUP BY)
    std::string name;
};

// The pipeline's working data between join/group-by and the final
// projection step. Still "wide" (may have more columns than the user
// selected) so ORDER BY can see columns that weren't in the SELECT list.
struct ResultSet {
    std::vector<ColumnMeta> columns;
    std::vector<Row> rows;
};

// What actually gets handed back to the REPL to print: just the selected
// columns' display headers and the final rows, in final order.
struct QueryResult {
    std::vector<std::string> headers;
    std::vector<Row> rows;
};

// -----------------------------------------------------------------------
// Column resolution helpers (shared by every stage below)
// -----------------------------------------------------------------------

// Finds `ref` among `rs.columns`, honoring a table qualifier if present and
// requiring an unqualified reference to be unambiguous. This is the same
// rule the planner uses to resolve WHERE columns (see planner.hpp) — we
// can't just reuse that function because here we're resolving against an
// already-materialized ResultSet's column list rather than raw Tables.
inline int findColumn(const ResultSet& rs, const ColumnRef& ref) {
    if (!ref.table.empty()) {
        for (size_t i = 0; i < rs.columns.size(); i++) {
            if (rs.columns[i].table == ref.table && rs.columns[i].name == ref.name) {
                return static_cast<int>(i);
            }
        }
        throw std::runtime_error("unknown column '" + ref.table + "." + ref.name + "'");
    }

    int found = -1;
    for (size_t i = 0; i < rs.columns.size(); i++) {
        if (rs.columns[i].name == ref.name) {
            if (found != -1) {
                throw std::runtime_error("column '" + ref.name + "' is ambiguous — qualify it as table.column");
            }
            found = static_cast<int>(i);
        }
    }
    if (found == -1) throw std::runtime_error("unknown column '" + ref.name + "'");
    return found;
}

// Looks a column up by its exact display name only (ignoring table), with
// the same ambiguity check as findColumn. Used by project() to find
// aggregate output columns like "COUNT(*)" that don't correspond to any
// single real ColumnRef.
inline bool tryFindColumnByName(const ResultSet& rs, const std::string& name, int& outIndex) {
    int found = -1;
    for (size_t i = 0; i < rs.columns.size(); i++) {
        if (rs.columns[i].name == name) {
            if (found != -1) return false; // ambiguous; let the caller fall back
            found = static_cast<int>(i);
        }
    }
    if (found == -1) return false;
    outIndex = found;
    return true;
}

inline std::string aggFuncName(AggFunc f) {
    switch (f) {
        case AggFunc::COUNT: return "COUNT";
        case AggFunc::SUM:   return "SUM";
        case AggFunc::AVG:   return "AVG";
        case AggFunc::MIN:   return "MIN";
        case AggFunc::MAX:   return "MAX";
        default:             return "";
    }
}

// The display header for one SELECT list entry: "age", "t1.age",
// "COUNT(*)", "SUM(price)", etc. Computed the same way everywhere a header
// is needed, so the projection step and the GROUP BY step always agree on
// what a given SelectColumn should be called.
inline std::string headerNameFor(const SelectColumn& sc) {
    auto qualifiedColumnText = [](const ColumnRef& c) {
        return c.table.empty() ? c.name : c.table + "." + c.name;
    };
    if (sc.agg != AggFunc::NONE) {
        std::string arg = sc.aggStar ? "*" : qualifiedColumnText(sc.column);
        return aggFuncName(sc.agg) + "(" + arg + ")";
    }
    return qualifiedColumnText(sc.column);
}

// -----------------------------------------------------------------------
// σ  Selection — scanAndFilter()
// -----------------------------------------------------------------------

// A WHERE condition, pre-processed once before scanning any rows: we look
// up the column's index and parse the literal to a number (if it is one) a
// single time, instead of redoing that work on every one of potentially
// hundreds of thousands of rows. This is the main trick that keeps
// scanAndFilter() fast (see the performance note at the top of the file).
struct CompiledFilter {
    int colIndex;
    CompOp op;
    std::string literalText;
    bool literalIsNumeric;
    double literalNumeric;
};

inline CompiledFilter compileFilter(const Condition& cond, const Table& table) {
    CompiledFilter f;
    f.colIndex = table.indexOf(cond.left.name);
    if (f.colIndex < 0) {
        throw std::runtime_error("unknown column '" + cond.left.name + "' in table '" + table.name + "'");
    }
    f.op = cond.op;
    f.literalText = trim(cond.rightLiteral);
    f.literalIsNumeric = tryParseNumber(f.literalText, f.literalNumeric);
    return f;
}

inline bool rowPassesFilter(const Table& table, int rowIndex, const CompiledFilter& f) {
    const std::string& cell = table.rows[rowIndex][f.colIndex];

    // Numeric-aware comparison: only compare as numbers if BOTH the cell and
    // the literal parse as numbers (mirrors compareValues() in value.hpp,
    // but reuses the literal's already-parsed value instead of reparsing it).
    int cmp;
    double cellNumeric;
    if (f.literalIsNumeric && tryParseNumber(cell, cellNumeric)) {
        cmp = (cellNumeric < f.literalNumeric) ? -1 : (cellNumeric > f.literalNumeric ? 1 : 0);
    } else {
        cmp = cell.compare(f.literalText) < 0 ? -1 : (cell == f.literalText ? 0 : 1);
    }

    switch (f.op) {
        case CompOp::EQ: return cmp == 0;
        case CompOp::NE: return cmp != 0;
        case CompOp::LT: return cmp < 0;
        case CompOp::GT: return cmp > 0;
        case CompOp::LE: return cmp <= 0;
        case CompOp::GE: return cmp >= 0;
    }
    return false; // unreachable
}

// Scans every row of `table` and returns the indices of rows that satisfy
// ALL of `conditions` (WHERE clauses are implicitly AND-ed together).
// Deliberately returns indices rather than copies of matching rows — this
// is the selection (σ) operator, and it's the one that runs over the FULL
// table, so avoiding row copies here matters most for large tables.
inline std::vector<int> scanAndFilter(const Table& table, const std::vector<Condition>& conditions) {
    std::vector<CompiledFilter> compiled;
    compiled.reserve(conditions.size());
    for (const Condition& c : conditions) compiled.push_back(compileFilter(c, table));

    std::vector<int> matched;
    matched.reserve(table.rows.size());
    for (int i = 0; i < static_cast<int>(table.rows.size()); i++) {
        bool passesAll = true;
        for (const CompiledFilter& f : compiled) {
            if (!rowPassesFilter(table, i, f)) { passesAll = false; break; }
        }
        if (passesAll) matched.push_back(i);
    }
    return matched;
}

// -----------------------------------------------------------------------
// ⋈  Join — executeNestedLoopJoin()
// -----------------------------------------------------------------------

// Figures out which side of a JOIN...ON condition's two columns belongs to
// `left` vs `right`. Reuses the planner's column-ownership logic (it solves
// exactly the same problem: "which table does this column reference
// belong to?") rather than duplicating it.
inline bool joinColumnBelongsToLeft(const ColumnRef& ref, const Table& left, const Table& right) {
    return detail::resolveOwner(ref, left, &right) == detail::Owner::FROM_TABLE;
}

// Nested-loop join: for every surviving row on the left, scan every
// surviving row on the right and keep the pairs whose join columns are
// equal. This is the simplest possible join algorithm — O(|left| *
// |right|) — chosen deliberately so this loop IS the ⋈ operator in an
// obvious, readable way, with no auxiliary index to explain. Predicate
// pushdown (planner.hpp) is what keeps |left| and |right| small by the time
// we get here, which is where the real performance win comes from.
inline std::vector<std::pair<int, int>> executeNestedLoopJoin(
        const Table& left, const std::vector<int>& leftIndices,
        const Table& right, const std::vector<int>& rightIndices,
        const Condition& on) {

    bool leftRefIsLeftTable = joinColumnBelongsToLeft(on.left, left, right);
    bool rightRefIsLeftTable = joinColumnBelongsToLeft(on.rightColumn, left, right);
    if (leftRefIsLeftTable == rightRefIsLeftTable) {
        throw std::runtime_error("JOIN ... ON condition must reference one column from each table");
    }

    int leftColIdx = left.indexOf(leftRefIsLeftTable ? on.left.name : on.rightColumn.name);
    int rightColIdx = right.indexOf(leftRefIsLeftTable ? on.rightColumn.name : on.left.name);

    std::vector<std::pair<int, int>> pairs;
    for (int li : leftIndices) {
        const std::string& leftVal = left.rows[li][leftColIdx];
        for (int ri : rightIndices) {
            if (compareValues(leftVal, right.rows[ri][rightColIdx]) == 0) {
                pairs.emplace_back(li, ri);
            }
        }
    }
    return pairs;
}

// -----------------------------------------------------------------------
// Materialization — turn filtered indices / joined pairs into a ResultSet
// -----------------------------------------------------------------------
// This is the one point in the pipeline where we actually copy row data.
// Everything upstream (scanAndFilter, executeNestedLoopJoin) worked with
// cheap integer indices into the original Tables; now that we know exactly
// which rows survive, we copy just those rows into a combined structure
// that later stages (GROUP BY, ORDER BY, projection) can work with
// directly, using qualified column names so `table.column` lookups work.

inline ResultSet materializeSingleTable(const Table& table, const std::vector<int>& indices) {
    ResultSet rs;
    rs.columns.reserve(table.columns.size());
    for (const std::string& col : table.columns) rs.columns.push_back({table.name, col});

    rs.rows.reserve(indices.size());
    for (int i : indices) rs.rows.push_back(table.rows[i]);
    return rs;
}

inline ResultSet materializeJoin(const Table& left, const Table& right,
                                  const std::vector<std::pair<int, int>>& pairs) {
    ResultSet rs;
    rs.columns.reserve(left.columns.size() + right.columns.size());
    for (const std::string& col : left.columns) rs.columns.push_back({left.name, col});
    for (const std::string& col : right.columns) rs.columns.push_back({right.name, col});

    rs.rows.reserve(pairs.size());
    for (const auto& [li, ri] : pairs) {
        Row combined;
        combined.reserve(left.columns.size() + right.columns.size());
        combined.insert(combined.end(), left.rows[li].begin(), left.rows[li].end());
        combined.insert(combined.end(), right.rows[ri].begin(), right.rows[ri].end());
        rs.rows.push_back(std::move(combined));
    }
    return rs;
}

// -----------------------------------------------------------------------
// γ  GROUP BY + aggregates — executeGroupBy()
// -----------------------------------------------------------------------

// Formats a double for display without useless trailing zeros (so AVG(x)
// shows "12.5" rather than "12.500000"). Six significant digits is plenty
// for a demo engine; this isn't meant to reproduce exact SQL NUMERIC/DECIMAL
// formatting rules.
inline std::string formatNumber(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return std::string(buf);
}

// Evaluates one SELECT list entry (plain column or aggregate) over one
// group of rows (identified by their indices into `input`). A non-grouped
// query is handled as a single implicit group per output row — see
// executeGroupBy's "no GROUP BY but has aggregates" branch for the other
// implicit-grouping case (the whole table as one group).
inline std::string evaluateForGroup(const ResultSet& input, const std::vector<int>& rowIndices,
                                     const SelectColumn& sc) {
    if (sc.agg == AggFunc::NONE) {
        // A bare column inside a GROUP BY query takes its value from an
        // arbitrary row of the group. This matches SQLite's own documented
        // behavior for columns that aren't part of the GROUP BY expression,
        // so it's not a shortcut we're taking — it's consistent with what
        // the reference engine (sqlite3) used in TESTING.md actually does.
        int idx = findColumn(input, sc.column);
        return rowIndices.empty() ? "" : input.rows[rowIndices[0]][idx];
    }

    if (sc.agg == AggFunc::COUNT) {
        if (sc.aggStar) return std::to_string(rowIndices.size());
        int idx = findColumn(input, sc.column);
        int count = 0;
        for (int r : rowIndices) if (!input.rows[r][idx].empty()) count++;
        return std::to_string(count);
    }

    int idx = findColumn(input, sc.column);

    if (sc.agg == AggFunc::SUM || sc.agg == AggFunc::AVG) {
        double total = 0.0;
        int n = 0;
        for (int r : rowIndices) {
            double v;
            const std::string& cell = input.rows[r][idx];
            if (!tryParseNumber(cell, v)) {
                throw std::runtime_error("cannot compute " + aggFuncName(sc.agg) +
                                          "(" + sc.column.name + "): non-numeric value '" + cell + "'");
            }
            total += v;
            n++;
        }
        if (sc.agg == AggFunc::SUM) return formatNumber(total);
        return n > 0 ? formatNumber(total / n) : "0";
    }

    // MIN / MAX: numeric-aware like ORDER BY, so they work sensibly on both
    // numeric columns (MIN(price)) and text columns (MIN(name) = alphabetically first).
    if (rowIndices.empty()) return "";
    std::string best = input.rows[rowIndices[0]][idx];
    for (size_t k = 1; k < rowIndices.size(); k++) {
        const std::string& cur = input.rows[rowIndices[k]][idx];
        int cmp = compareValues(cur, best);
        if ((sc.agg == AggFunc::MIN && cmp < 0) || (sc.agg == AggFunc::MAX && cmp > 0)) {
            best = cur;
        }
    }
    return best;
}

// Groups `input`'s rows by `groupByCol` (or, if absent, treats the whole
// input as one implicit group — e.g. `SELECT COUNT(*) FROM t` with no
// GROUP BY) using a hash map keyed by the group column's text value, then
// evaluates every SELECT list entry once per group.
inline ResultSet executeGroupBy(const ResultSet& input, const std::optional<ColumnRef>& groupByCol,
                                 const std::vector<SelectColumn>& selectList) {
    for (const SelectColumn& sc : selectList) {
        if (sc.isStar) {
            throw std::runtime_error("SELECT * cannot be combined with GROUP BY or aggregate functions");
        }
    }

    // groups[i] = {group key, row indices in that group}; a vector (not just
    // the hash map) so the first-seen order of group keys is preserved,
    // giving stable/readable output when the caller doesn't add an ORDER BY.
    std::vector<std::pair<std::string, std::vector<int>>> groups;
    std::unordered_map<std::string, int> keyToGroupPos;

    if (groupByCol) {
        int groupColIdx = findColumn(input, *groupByCol);
        for (int r = 0; r < static_cast<int>(input.rows.size()); r++) {
            const std::string& key = input.rows[r][groupColIdx];
            auto it = keyToGroupPos.find(key);
            if (it == keyToGroupPos.end()) {
                keyToGroupPos[key] = static_cast<int>(groups.size());
                groups.push_back({key, {r}});
            } else {
                groups[it->second].second.push_back(r);
            }
        }
    } else {
        // No GROUP BY, but the SELECT list has aggregates (e.g. COUNT(*) FROM t):
        // the whole table is one implicit group. Note this still produces
        // exactly one output row even if the table is empty, matching
        // standard SQL global-aggregate semantics.
        std::vector<int> all(input.rows.size());
        std::iota(all.begin(), all.end(), 0);
        groups.push_back({"", std::move(all)});
    }

    ResultSet out;
    for (const SelectColumn& sc : selectList) out.columns.push_back({"", headerNameFor(sc)});

    out.rows.reserve(groups.size());
    for (const auto& [key, rowIndices] : groups) {
        Row outRow;
        outRow.reserve(selectList.size());
        for (const SelectColumn& sc : selectList) outRow.push_back(evaluateForGroup(input, rowIndices, sc));
        out.rows.push_back(std::move(outRow));
    }
    return out;
}

// -----------------------------------------------------------------------
// τ  ORDER BY — sortResultSet()
// -----------------------------------------------------------------------

// Sorts `rs.rows` in place by the ORDER BY column, numeric-aware (numbers
// compare as numbers, everything else compares as text).
//
// PERFORMANCE: we compute each row's sort key exactly once up front (a
// "decorate-sort-undecorate" / Schwartzian transform) instead of letting
// std::sort's comparator re-parse the cell as a number on every one of its
// O(n log n) comparisons. For 100k rows that's the difference between
// ~100k number-parses and several million of them — this is what keeps
// ORDER BY fast enough to hit the 50ms target in the README's benchmark.
inline void sortResultSet(ResultSet& rs, const OrderByClause& orderBy) {
    int colIdx = findColumn(rs, orderBy.column);
    size_t n = rs.rows.size();

    struct SortKey {
        bool isNumeric;
        double numericValue;
        const std::string* textValue; // points into rs.rows, valid until rs.rows is reassigned below
        size_t rowIndex;
    };

    std::vector<SortKey> keys;
    keys.reserve(n);
    for (size_t i = 0; i < n; i++) {
        const std::string& cell = rs.rows[i][colIdx];
        double v;
        bool isNum = tryParseNumber(cell, v);
        keys.push_back({isNum, isNum ? v : 0.0, &cell, i});
    }

    bool descending = (orderBy.direction == SortDirection::DESC);
    std::sort(keys.begin(), keys.end(), [&](const SortKey& a, const SortKey& b) {
        int cmp;
        if (a.isNumeric && b.isNumeric) {
            cmp = (a.numericValue < b.numericValue) ? -1 : (a.numericValue > b.numericValue ? 1 : 0);
        } else {
            cmp = a.textValue->compare(*b.textValue) < 0 ? -1 : (*a.textValue == *b.textValue ? 0 : 1);
        }
        return descending ? cmp > 0 : cmp < 0;
    });

    std::vector<Row> sortedRows;
    sortedRows.reserve(n);
    for (const SortKey& k : keys) sortedRows.push_back(std::move(rs.rows[k.rowIndex]));
    rs.rows = std::move(sortedRows);
}

// -----------------------------------------------------------------------
// π  Projection — project()
// -----------------------------------------------------------------------

// Reduces the wide ResultSet down to exactly the columns the user asked
// for, in the order they asked for them, with display headers. Also
// handles `SELECT *` expansion. This is always the LAST step (see the
// file-level comment on why).
inline QueryResult project(const ResultSet& rs, const std::vector<SelectColumn>& selectList) {
    // When a SELECT * result could come from more than one table (i.e. a
    // JOIN happened), qualify each expanded column as table.column so the
    // output header stays unambiguous; for a single-table query, plain
    // column names read more naturally.
    bool qualifyStar = false;
    for (size_t i = 1; i < rs.columns.size(); i++) {
        if (rs.columns[i].table != rs.columns[0].table) { qualifyStar = true; break; }
    }

    std::vector<std::string> headers;
    std::vector<int> sourceIndices;

    for (const SelectColumn& sc : selectList) {
        if (sc.isStar) {
            for (size_t i = 0; i < rs.columns.size(); i++) {
                const ColumnMeta& col = rs.columns[i];
                headers.push_back(qualifyStar && !col.table.empty() ? col.table + "." + col.name : col.name);
                sourceIndices.push_back(static_cast<int>(i));
            }
            continue;
        }

        std::string header = headerNameFor(sc);
        int idx;
        if (!tryFindColumnByName(rs, header, idx)) {
            if (sc.agg != AggFunc::NONE) {
                throw std::runtime_error("internal error: aggregate column not found: " + header);
            }
            idx = findColumn(rs, sc.column);
        }
        headers.push_back(header);
        sourceIndices.push_back(idx);
    }

    QueryResult result;
    result.headers = std::move(headers);
    result.rows.reserve(rs.rows.size());
    for (const Row& row : rs.rows) {
        Row outRow;
        outRow.reserve(sourceIndices.size());
        for (int idx : sourceIndices) outRow.push_back(row[idx]);
        result.rows.push_back(std::move(outRow));
    }
    return result;
}

// -----------------------------------------------------------------------
// executeQuery() — wires every stage above together in the correct order
// -----------------------------------------------------------------------

inline QueryResult executeQuery(const QueryPlan& plan, std::unordered_map<std::string, Table>& tables) {
    auto fromIt = tables.find(plan.fromTable);
    if (fromIt == tables.end()) throw std::runtime_error("no such table: " + plan.fromTable);
    const Table& fromTable = fromIt->second;

    const Table* joinTable = nullptr;
    if (plan.joinTable) {
        auto joinIt = tables.find(*plan.joinTable);
        if (joinIt == tables.end()) throw std::runtime_error("no such table: " + *plan.joinTable);
        joinTable = &joinIt->second;
    }

    // σ — filter each table with its pushed-down predicates BEFORE joining.
    std::vector<int> fromIndices = scanAndFilter(fromTable, plan.fromFilters);

    ResultSet rs;
    if (joinTable) {
        std::vector<int> joinIndices = scanAndFilter(*joinTable, plan.joinFilters);
        // ⋈ — nested-loop join the two already-filtered row sets.
        auto pairs = executeNestedLoopJoin(fromTable, fromIndices, *joinTable, joinIndices, *plan.joinCondition);
        rs = materializeJoin(fromTable, *joinTable, pairs);
    } else {
        rs = materializeSingleTable(fromTable, fromIndices);
    }

    // γ — GROUP BY / aggregates, only if the query actually asked for them.
    bool hasAggregate = std::any_of(plan.selectList.begin(), plan.selectList.end(),
                                     [](const SelectColumn& sc) { return sc.agg != AggFunc::NONE; });
    if (plan.groupBy || hasAggregate) {
        rs = executeGroupBy(rs, plan.groupBy, plan.selectList);
    }

    // τ — ORDER BY.
    if (plan.orderBy) sortResultSet(rs, *plan.orderBy);

    // LIMIT — cut down to at most N rows, after sorting.
    if (plan.limit && *plan.limit >= 0 && static_cast<size_t>(*plan.limit) < rs.rows.size()) {
        rs.rows.resize(static_cast<size_t>(*plan.limit));
    }

    // π — finally, keep only the columns that were actually selected.
    return project(rs, plan.selectList);
}

} // namespace minisql
