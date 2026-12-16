// =============================================================================
// table.hpp — in-memory storage layer
// =============================================================================
//
// WHAT:  A Table is the engine's only storage structure: a name, an ordered
//        list of column names, and rows of text cells. loadCsv() turns a CSV
//        file into one of these. There is no disk I/O anywhere else in the
//        engine — once loaded, everything (lexer, parser, planner, executor)
//        operates purely on in-memory Tables.
//
// WHY:   Keeping storage this simple (vector<vector<string>>, no indexes, no
//        page files, no buffer pool) is a deliberate scope decision: this
//        project is about the *query processing* pipeline (parsing,
//        planning, predicate pushdown, joins, aggregation), not about
//        building a storage engine. A real database would memory-map pages,
//        use a B-tree for lookups, etc. Here, "storage" is intentionally the
//        most boring part of the codebase so the interesting parts stand out.
// =============================================================================

#pragma once

#include "value.hpp"
#include <string>
#include <vector>
#include <unordered_map>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace minisql {

// One row is just a vector of text cells, in column order.
using Row = std::vector<std::string>;

struct Table {
    std::string name;
    std::vector<std::string> columns;
    std::vector<Row> rows;

    // column name -> its index in `columns` / each Row. Built once at load
    // time so every later column lookup (in WHERE, SELECT, JOIN, ORDER BY)
    // is an O(1) hash lookup instead of a linear scan over column names.
    std::unordered_map<std::string, int> columnIndex;

    // Returns the index of `colName`, or -1 if the table has no such column.
    int indexOf(const std::string& colName) const {
        auto it = columnIndex.find(colName);
        return it == columnIndex.end() ? -1 : it->second;
    }

    void rebuildColumnIndex() {
        columnIndex.clear();
        for (size_t i = 0; i < columns.size(); i++) {
            columnIndex[columns[i]] = static_cast<int>(i);
        }
    }
};

// -----------------------------------------------------------------------
// splitCsvLine — parse one line of CSV into fields.
//
// Handles the two things that make CSV parsing non-trivial:
//   1. Commas inside double-quoted fields don't end the field
//      (e.g. "Smith, John",42 is 2 fields, not 3).
//   2. A doubled quote "" inside a quoted field is an escaped literal quote.
// This is a small hand-written state machine rather than a regex or a
// pulled-in library, since CSV's quoting rule is simple enough to express
// directly and a dependency would be overkill for a portfolio project.
// -----------------------------------------------------------------------
inline std::vector<std::string> splitCsvLine(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool inQuotes = false;

    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    field += '"';   // escaped quote
                    i++;
                } else {
                    inQuotes = false;
                }
            } else {
                field += c;
            }
        } else {
            if (c == '"') {
                inQuotes = true;
            } else if (c == ',') {
                fields.push_back(field);
                field.clear();
            } else {
                field += c;
            }
        }
    }
    fields.push_back(field);
    return fields;
}

// Loads a CSV file (first line = header) into a Table. Throws
// std::runtime_error if the file can't be opened.
inline Table loadCsv(const std::string& path, const std::string& tableName) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        throw std::runtime_error("could not open file: " + path);
    }

    Table table;
    table.name = tableName;

    std::string line;
    bool isHeader = true;

    // Reserve a generous row count up front so pushing rows for a large CSV
    // (e.g. 100k rows) doesn't repeatedly reallocate/copy the rows vector.
    table.rows.reserve(1024);

    while (std::getline(file, line)) {
        // Handle trailing '\r' from Windows-style line endings (CRLF) so a
        // CSV edited/saved on Windows doesn't leave a stray \r in the last
        // field of every row.
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::vector<std::string> fields = splitCsvLine(line);

        // Trim stray whitespace around each field (e.g. "a, b" -> fields
        // "a" and " b"). This keeps comparisons consistent: WHERE literals
        // typed in a query never have incidental whitespace, so CSV cells
        // shouldn't either, or `name = 'Bob'` would silently fail to match
        // a cell that was loaded as " Bob".
        for (std::string& field : fields) field = trim(field);

        if (isHeader) {
            table.columns = fields;
            table.rebuildColumnIndex();
            isHeader = false;
        } else {
            table.rows.push_back(std::move(fields));
        }
    }

    return table;
}

} // namespace minisql
