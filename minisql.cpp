// =============================================================================
// minisql.cpp — the REPL: ties the whole pipeline together for a human to use
// =============================================================================
//
// WHAT:  A small interactive loop. Every line the user types is either a
//        dot-command (.load, .tables, .quit) or a SQL query, which is run
//        through the full pipeline:
//
//            SQL text --[Lexer]--> tokens --[Parser]--> AST
//                     --[Planner]--> QueryPlan --[Executor]--> QueryResult
//
//        and printed as an aligned text table, along with the row count and
//        how long the query took to plan + execute.
//
// WHY A SINGLE FILE HERE: All the actual engine logic lives in include/*.hpp
//        (storage, lexer, parser, planner, executor), each with its own
//        explanatory header comment. This file is just the "front door" —
//        reading input, dispatching to the pipeline, and formatting output —
//        kept separate so the engine itself has no I/O concerns baked in.
//
// BUILD: g++ -O2 -std=c++17 minisql.cpp -o minisql
// =============================================================================

#include "include/value.hpp"
#include "include/table.hpp"
#include "include/lexer.hpp"
#include "include/ast.hpp"
#include "include/parser.hpp"
#include "include/planner.hpp"
#include "include/executor.hpp"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <iomanip>

using namespace minisql;

// -----------------------------------------------------------------------
// Output formatting: a simple aligned text table, sized to fit the widest
// value in each column (including the header itself).
// -----------------------------------------------------------------------
static void printQueryResult(const QueryResult& result) {
    size_t numCols = result.headers.size();
    if (numCols == 0) {
        std::cout << "(no columns)\n";
        return;
    }

    std::vector<size_t> width(numCols);
    for (size_t c = 0; c < numCols; c++) width[c] = result.headers[c].size();
    for (const Row& row : result.rows) {
        for (size_t c = 0; c < numCols; c++) width[c] = std::max(width[c], row[c].size());
    }

    auto printRow = [&](const std::vector<std::string>& cells) {
        for (size_t c = 0; c < numCols; c++) {
            std::cout << cells[c] << std::string(width[c] - cells[c].size() + 2, ' ');
        }
        std::cout << "\n";
    };

    printRow(result.headers);
    size_t separatorWidth = 0;
    for (size_t w : width) separatorWidth += w + 2;
    std::cout << std::string(separatorWidth, '-') << "\n";

    for (const Row& row : result.rows) printRow(row);
}

static void printHelp() {
    std::cout <<
        "Commands:\n"
        "  .load <file.csv> <name>   load a CSV file as table <name>\n"
        "  .tables                   list currently loaded tables\n"
        "  .help                     show this message\n"
        "  .quit                     exit\n"
        "\n"
        "Anything else is run as a SQL query, e.g.:\n"
        "  SELECT * FROM employees WHERE salary > 50000 ORDER BY salary DESC LIMIT 5;\n";
}

// Runs one dot-command. Returns false if the REPL should exit.
static bool runCommand(const std::string& line, std::unordered_map<std::string, Table>& tables) {
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;

    if (cmd == ".quit" || cmd == ".exit") {
        return false;
    }
    if (cmd == ".help") {
        printHelp();
        return true;
    }
    if (cmd == ".tables") {
        if (tables.empty()) {
            std::cout << "(no tables loaded)\n";
        } else {
            for (const auto& [name, table] : tables) {
                std::cout << "  " << name << "  (" << table.rows.size() << " rows, "
                          << table.columns.size() << " columns)\n";
            }
        }
        return true;
    }
    if (cmd == ".load") {
        std::string path, name;
        iss >> path >> name;
        if (path.empty() || name.empty()) {
            std::cout << "usage: .load <file.csv> <table_name>\n";
            return true;
        }
        try {
            auto t0 = std::chrono::high_resolution_clock::now();
            Table table = loadCsv(path, name);
            auto t1 = std::chrono::high_resolution_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

            std::cout << "Loaded '" << name << "' from " << path << ": "
                      << table.rows.size() << " rows, " << table.columns.size() << " columns "
                      << "(" << std::fixed << std::setprecision(3) << ms << " ms)\n";
            tables[name] = std::move(table);
        } catch (const std::exception& e) {
            std::cout << "Error: " << e.what() << "\n";
        }
        return true;
    }

    std::cout << "Unknown command: " << cmd << " (try .help)\n";
    return true;
}

// Runs one SQL query through the full Lexer -> Parser -> Planner -> Executor
// pipeline and prints the result, or an error if any stage fails.
static void runQuery(const std::string& sql, std::unordered_map<std::string, Table>& tables) {
    try {
        auto t0 = std::chrono::high_resolution_clock::now();

        // Stage 1: SQL text -> tokens.
        Lexer lexer(sql);
        std::vector<Token> tokens = lexer.tokenize();

        // Stage 2: tokens -> AST.
        Parser parser(std::move(tokens));
        SelectStmt stmt = parser.parseSelectStatement();

        // Resolve the table(s) the query refers to before planning, so the
        // planner can inspect their columns (needed for predicate pushdown's
        // "which table does this column belong to?" logic).
        auto fromIt = tables.find(stmt.fromTable);
        if (fromIt == tables.end()) {
            throw std::runtime_error("no such table: '" + stmt.fromTable +
                                      "' (use .load to load it, or .tables to list loaded tables)");
        }
        const Table* joinTable = nullptr;
        if (stmt.join) {
            auto joinIt = tables.find(stmt.join->table);
            if (joinIt == tables.end()) {
                throw std::runtime_error("no such table: '" + stmt.join->table + "'");
            }
            joinTable = &joinIt->second;
        }

        // Stage 3: AST -> QueryPlan (predicate pushdown happens here).
        QueryPlan plan = buildPlan(stmt, fromIt->second, joinTable);

        // Stage 4: QueryPlan -> result rows.
        QueryResult result = executeQuery(plan, tables);

        auto t1 = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

        printQueryResult(result);
        std::cout << result.rows.size() << " row(s) in "
                  << std::fixed << std::setprecision(3) << ms << " ms\n";
    } catch (const std::exception& e) {
        std::cout << "Error: " << e.what() << "\n";
    }
}

int main() {
    std::unordered_map<std::string, Table> tables;

    std::cout << "Mini SQL Engine\n"
              << "Type .help for commands, .quit to exit.\n\n";

    std::string line;
    for (;;) {
        std::cout << "minisql> " << std::flush;
        if (!std::getline(std::cin, line)) break; // EOF (e.g. piped input ran out)

        std::string trimmed = trim(line);
        if (trimmed.empty()) continue;

        if (trimmed[0] == '.') {
            if (!runCommand(trimmed, tables)) break;
        } else {
            runQuery(trimmed, tables);
        }
    }

    std::cout << "Goodbye.\n";
    return 0;
}
