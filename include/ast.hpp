// =============================================================================
// ast.hpp — the Abstract Syntax Tree the parser builds and the planner reads
// =============================================================================
//
// WHAT:  Plain data structures describing a parsed SELECT statement: which
//        columns to output, which table(s) to read from, how to join them,
//        which rows to keep (WHERE), how to group/aggregate, how to order,
//        and how to limit.
//
// WHY:   The AST is the contract between the parser and everything
//        downstream. The parser's only job is "turn tokens into one of
//        these structs correctly"; the planner/executor's only job is
//        "given one of these structs, produce the right rows". Neither side
//        needs to know how the other works, which is why we can read the
//        parser and the executor as two independent, self-contained stories.
//
//        This AST intentionally only supports the subset of SQL described in
//        the README (no subqueries, no OR, no multi-column GROUP BY/ORDER BY,
//        no arbitrary expressions) — enough to demonstrate a real query
//        pipeline without the AST becoming a general-purpose expression tree.
// =============================================================================

#pragma once

#include <string>
#include <vector>
#include <optional>

namespace minisql {

// A reference to a column, optionally qualified with a table name, e.g.
// "orders.id" -> {table="orders", name="id"}, or just "id" -> {table="", name="id"}.
struct ColumnRef {
    std::string table; // empty if the column wasn't qualified
    std::string name;
};

enum class CompOp { EQ, NE, LT, GT, LE, GE };

// A single WHERE/ON condition: <column> <op> <right-hand side>.
// The right-hand side is either a literal (WHERE col = 'value' / col > 10)
// or another column (JOIN ... ON t1.col = t2.col) — never both.
struct Condition {
    ColumnRef left;
    CompOp op = CompOp::EQ;

    bool rightIsColumn = false;
    std::string rightLiteral;     // valid when rightIsColumn == false
    ColumnRef rightColumn;        // valid when rightIsColumn == true
};

struct JoinClause {
    std::string table;   // name of the table being joined in
    Condition on;         // equality condition linking it to the FROM table
};

enum class AggFunc { NONE, COUNT, SUM, AVG, MIN, MAX };

// One entry in the SELECT list. Either:
//   - isStar: `SELECT *`
//   - agg != NONE: an aggregate call like COUNT(*) or SUM(price)
//   - otherwise: a plain column reference
struct SelectColumn {
    bool isStar = false;
    AggFunc agg = AggFunc::NONE;
    bool aggStar = false;   // true for COUNT(*) specifically (no column argument)
    ColumnRef column;
};

enum class SortDirection { ASC, DESC };

struct OrderByClause {
    ColumnRef column;
    SortDirection direction = SortDirection::ASC;
};

// The full parsed statement for:
//   SELECT <cols|*> FROM <table>
//   [JOIN <table2> ON <t1.col> = <t2.col>]
//   [WHERE <cond> [AND <cond> ...]]
//   [GROUP BY <col>]
//   [ORDER BY <col> [ASC|DESC]]
//   [LIMIT <n>]
struct SelectStmt {
    std::vector<SelectColumn> selectList;

    std::string fromTable;
    std::optional<JoinClause> join;

    std::vector<Condition> whereConditions; // implicitly AND-ed together

    std::optional<ColumnRef> groupBy;
    std::optional<OrderByClause> orderBy;
    std::optional<long long> limit;
};

} // namespace minisql
