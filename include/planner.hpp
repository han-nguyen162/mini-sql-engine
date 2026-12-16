// =============================================================================
// planner.hpp — stage 3 of the pipeline: AST -> QueryPlan (with predicate pushdown)
// =============================================================================
//
// WHAT:  Turns a parsed SelectStmt into a QueryPlan: a description of exactly
//        which filters to apply to which table, and in what order, before
//        the executor does any actual work. The one piece of "optimization"
//        this engine performs — predicate pushdown — happens entirely here.
//
// WHY PREDICATE PUSHDOWN MATTERS:
//        A naive executor for "SELECT ... FROM a JOIN b ON ... WHERE a.x = 5"
//        would (1) join ALL rows of a with ALL rows of b, producing up to
//        |a| * |b| combined rows, and only THEN (2) throw away every row
//        that fails `a.x = 5`. That's wasted work twice over: the join
//        itself is O(|a| * |b|) comparisons, and rows that could never have
//        passed the WHERE clause still paid the full cost of being joined.
//
//        Predicate pushdown instead applies `a.x = 5` to table `a` BEFORE
//        the join — shrinking |a| down to just the matching rows first. If
//        the filter is selective (say it keeps 1% of rows), the join's cost
//        drops from |a| * |b| to (0.01 * |a|) * |b|: a ~100x reduction in
//        this example, because the nested-loop join is quadratic in its
//        inputs' sizes, so shrinking either input pays off directly in the
//        number of pairwise comparisons it has to make.
//
//        This is only correct because of the grammar this engine supports:
//        every WHERE condition is `column OP literal` (see ast.hpp) — never
//        `table_a.col OP table_b.col`. That means every WHERE condition is
//        inherently about ONE table, and can always be evaluated using only
//        that table's own columns, independent of whether a join happens at
//        all. So "pushing down" here is really just: figure out which table
//        each condition belongs to, and apply it during that table's scan
//        instead of after the join. Cross-table conditions, where pushdown
//        would require more care, are confined to JOIN...ON by the grammar.
// =============================================================================

#pragma once

#include "ast.hpp"
#include "table.hpp"
#include <vector>
#include <string>
#include <optional>
#include <stdexcept>

namespace minisql {

// The fully-planned query: same information as the AST, but with WHERE
// conditions already partitioned by which table they apply to.
struct QueryPlan {
    // Pass straight through from the AST — the executor needs these as-is.
    std::vector<SelectColumn> selectList;
    std::optional<ColumnRef> groupBy;
    std::optional<OrderByClause> orderBy;
    std::optional<long long> limit;

    std::string fromTable;
    std::vector<Condition> fromFilters;   // WHERE conditions pushed onto fromTable's scan

    std::optional<std::string> joinTable;
    std::optional<Condition> joinCondition;  // the JOIN ... ON condition, if any
    std::vector<Condition> joinFilters;      // WHERE conditions pushed onto joinTable's scan
};

namespace detail {

enum class Owner { FROM_TABLE, JOIN_TABLE };

// Decides which table a (possibly unqualified) column reference belongs to.
// - If the reference is qualified (t.col), we just match the qualifier
//   against the known table names.
// - If it's unqualified (col), we look at which table(s) actually have a
//   column by that name. Exactly one must have it, or we can't tell which
//   table to push the filter down to (and the query is ambiguous anyway).
inline Owner resolveOwner(const ColumnRef& ref, const Table& fromTable,
                           const Table* joinTable) {
    if (!ref.table.empty()) {
        if (ref.table == fromTable.name) return Owner::FROM_TABLE;
        if (joinTable && ref.table == joinTable->name) return Owner::JOIN_TABLE;
        throw std::runtime_error("unknown table qualifier '" + ref.table +
                                  "' in column '" + ref.table + "." + ref.name + "'");
    }

    bool inFrom = fromTable.indexOf(ref.name) >= 0;
    bool inJoin = joinTable && joinTable->indexOf(ref.name) >= 0;

    if (inFrom && inJoin) {
        throw std::runtime_error("column '" + ref.name + "' is ambiguous "
                                  "(present in both joined tables) — qualify it as table.column");
    }
    if (inFrom) return Owner::FROM_TABLE;
    if (inJoin) return Owner::JOIN_TABLE;
    throw std::runtime_error("unknown column '" + ref.name + "'");
}

} // namespace detail

// Builds a QueryPlan from a parsed statement. `joinTable` is nullptr when
// the query has no JOIN clause.
inline QueryPlan buildPlan(const SelectStmt& stmt, const Table& fromTable, const Table* joinTable) {
    QueryPlan plan;
    plan.selectList = stmt.selectList;
    plan.groupBy = stmt.groupBy;
    plan.orderBy = stmt.orderBy;
    plan.limit = stmt.limit;
    plan.fromTable = stmt.fromTable;

    if (stmt.join) {
        plan.joinTable = stmt.join->table;
        plan.joinCondition = stmt.join->on;
    }

    // --- Predicate pushdown happens right here -----------------------------
    // Walk each WHERE condition once, decide which table it belongs to, and
    // file it into that table's filter list instead of a single flat list.
    // The executor will apply fromFilters while scanning fromTable, and
    // joinFilters while scanning joinTable — both BEFORE the nested-loop
    // join runs (see executor.hpp, buildFilteredIndices + executeJoin).
    for (const Condition& cond : stmt.whereConditions) {
        detail::Owner owner = detail::resolveOwner(cond.left, fromTable, joinTable);
        if (owner == detail::Owner::FROM_TABLE) {
            plan.fromFilters.push_back(cond);
        } else {
            plan.joinFilters.push_back(cond);
        }
    }

    return plan;
}

} // namespace minisql
