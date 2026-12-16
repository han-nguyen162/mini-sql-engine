// =============================================================================
// parser.hpp — stage 2 of the pipeline: tokens -> AST
// =============================================================================
//
// WHAT:  A classic recursive-descent parser. Each SQL clause (SELECT list,
//        FROM, JOIN...ON, WHERE, GROUP BY, ORDER BY, LIMIT) gets its own
//        parseXxx() method that consumes exactly the tokens for that clause
//        and returns a piece of the AST (see ast.hpp).
//
// WHY:   Recursive descent means the code *reads like the grammar*: the
//        order the parseXxx() methods are called in parseSelectStatement()
//        is the order clauses must appear in a query, and each method's body
//        mirrors the English description of that clause in the README. This
//        is why recursive descent is the standard teaching/portfolio choice
//        over a parser generator (yacc/ANTLR) or a Pratt parser — there's no
//        generated code or precedence-climbing tables to explain, just
//        "read a token, decide what it means, maybe recurse".
//
//        The lexer deliberately doesn't know about keywords (see lexer.hpp),
//        so this is also where SELECT/FROM/WHERE/... are recognized: they're
//        just IDENTIFIER tokens whose text happens to match a keyword,
//        checked case-insensitively so `select`, `Select`, and `SELECT` are
//        all valid.
// =============================================================================

#pragma once

#include "lexer.hpp"
#include "ast.hpp"
#include <vector>
#include <string>
#include <stdexcept>
#include <cctype>
#include <algorithm>

namespace minisql {

inline std::string toUpper(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                    [](unsigned char c) { return std::toupper(c); });
    return out;
}

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : tokens_(std::move(tokens)), pos_(0) {}

    // Entry point: parses one full SELECT statement and makes sure there's
    // nothing left over afterwards (catches typos like a stray extra clause).
    SelectStmt parseSelectStatement() {
        SelectStmt stmt;

        expectKeyword("SELECT");
        stmt.selectList = parseSelectList();

        expectKeyword("FROM");
        stmt.fromTable = expect(TokenType::IDENTIFIER, "table name after FROM").text;

        if (matchKeyword("JOIN")) {
            JoinClause join;
            join.table = expect(TokenType::IDENTIFIER, "table name after JOIN").text;
            expectKeyword("ON");
            join.on = parseJoinCondition();
            stmt.join = join;
        }

        if (matchKeyword("WHERE")) {
            stmt.whereConditions.push_back(parseWhereCondition());
            while (matchKeyword("AND")) {
                stmt.whereConditions.push_back(parseWhereCondition());
            }
        }

        if (matchKeyword("GROUP")) {
            expectKeyword("BY");
            stmt.groupBy = parseColumnRef();
        }

        if (matchKeyword("ORDER")) {
            expectKeyword("BY");
            OrderByClause orderBy;
            orderBy.column = parseColumnRef();
            if (matchKeyword("ASC")) {
                orderBy.direction = SortDirection::ASC;
            } else if (matchKeyword("DESC")) {
                orderBy.direction = SortDirection::DESC;
            }
            stmt.orderBy = orderBy;
        }

        if (matchKeyword("LIMIT")) {
            Token n = expect(TokenType::NUMBER, "a number after LIMIT");
            stmt.limit = std::stoll(n.text);
        }

        expect(TokenType::END_OF_INPUT, "end of query (unexpected trailing tokens)");
        return stmt;
    }

private:
    std::vector<Token> tokens_;
    size_t pos_;

    const Token& peek() const { return tokens_[pos_]; }

    const Token& advance() { return tokens_[pos_++]; }

    // Is the current token an IDENTIFIER whose text matches this keyword
    // (case-insensitively)? Does NOT consume the token.
    bool checkKeyword(const std::string& kw) const {
        return peek().type == TokenType::IDENTIFIER && toUpper(peek().text) == kw;
    }

    // If the current token matches the keyword, consume it and return true.
    bool matchKeyword(const std::string& kw) {
        if (checkKeyword(kw)) { advance(); return true; }
        return false;
    }

    void expectKeyword(const std::string& kw) {
        if (!matchKeyword(kw)) {
            throw std::runtime_error("parse error: expected keyword '" + kw +
                                      "' but found '" + peek().text + "'");
        }
    }

    Token expect(TokenType type, const std::string& what) {
        if (peek().type != type) {
            throw std::runtime_error("parse error: expected " + what +
                                      " but found '" + peek().text + "'");
        }
        return advance();
    }

    // column        := IDENTIFIER
    // qualified col := IDENTIFIER '.' IDENTIFIER   (e.g. orders.id)
    ColumnRef parseColumnRef() {
        Token first = expect(TokenType::IDENTIFIER, "a column name");
        ColumnRef ref;
        if (peek().type == TokenType::DOT) {
            advance();
            Token second = expect(TokenType::IDENTIFIER, "a column name after '.'");
            ref.table = first.text;
            ref.name = second.text;
        } else {
            ref.name = first.text;
        }
        return ref;
    }

    // selectList := '*' | selectColumn (',' selectColumn)*
    std::vector<SelectColumn> parseSelectList() {
        std::vector<SelectColumn> cols;
        if (peek().type == TokenType::STAR) {
            advance();
            SelectColumn c;
            c.isStar = true;
            cols.push_back(c);
            return cols;
        }
        cols.push_back(parseSelectColumn());
        while (peek().type == TokenType::COMMA) {
            advance();
            cols.push_back(parseSelectColumn());
        }
        return cols;
    }

    static AggFunc aggFuncFromKeyword(const std::string& upperName) {
        if (upperName == "COUNT") return AggFunc::COUNT;
        if (upperName == "SUM") return AggFunc::SUM;
        if (upperName == "AVG") return AggFunc::AVG;
        if (upperName == "MIN") return AggFunc::MIN;
        if (upperName == "MAX") return AggFunc::MAX;
        return AggFunc::NONE;
    }

    // selectColumn := AGGFUNC '(' ( '*' | column ) ')'   -- e.g. COUNT(*), SUM(price)
    //               | column
    SelectColumn parseSelectColumn() {
        if (peek().type == TokenType::IDENTIFIER) {
            AggFunc fn = aggFuncFromKeyword(toUpper(peek().text));
            // Only treat the identifier as an aggregate call if it's
            // immediately followed by '(' — otherwise a table/column that
            // happens to be named "count" would be misread as a function.
            if (fn != AggFunc::NONE && pos_ + 1 < tokens_.size() &&
                tokens_[pos_ + 1].type == TokenType::LPAREN) {
                advance();          // consume function name
                advance();          // consume '('
                SelectColumn col;
                col.agg = fn;
                if (peek().type == TokenType::STAR) {
                    advance();
                    col.aggStar = true;
                } else {
                    col.column = parseColumnRef();
                }
                expect(TokenType::RPAREN, "')' to close aggregate function call");
                return col;
            }
        }
        SelectColumn col;
        col.column = parseColumnRef();
        return col;
    }

    CompOp parseCompOp() {
        switch (peek().type) {
            case TokenType::OP_EQ: advance(); return CompOp::EQ;
            case TokenType::OP_NE: advance(); return CompOp::NE;
            case TokenType::OP_LT: advance(); return CompOp::LT;
            case TokenType::OP_GT: advance(); return CompOp::GT;
            case TokenType::OP_LE: advance(); return CompOp::LE;
            case TokenType::OP_GE: advance(); return CompOp::GE;
            default:
                throw std::runtime_error("parse error: expected a comparison operator "
                                          "(=, !=, <, >, <=, >=) but found '" + peek().text + "'");
        }
    }

    // whereCondition := column OP (NUMBER | STRING)
    //
    // Per the supported grammar, the right-hand side of a WHERE condition is
    // always a literal value, never another column — cross-column
    // comparisons only happen in JOIN...ON (see parseJoinCondition below).
    Condition parseWhereCondition() {
        Condition cond;
        cond.left = parseColumnRef();
        cond.op = parseCompOp();

        if (peek().type == TokenType::NUMBER || peek().type == TokenType::STRING) {
            cond.rightLiteral = advance().text;
            cond.rightIsColumn = false;
        } else {
            throw std::runtime_error("parse error: expected a number or string literal "
                                      "in WHERE condition but found '" + peek().text + "'");
        }
        return cond;
    }

    // joinCondition := column '=' column   (e.g. orders.customer_id = customers.id)
    Condition parseJoinCondition() {
        Condition cond;
        cond.left = parseColumnRef();
        expect(TokenType::OP_EQ, "'=' in JOIN ... ON condition");
        cond.op = CompOp::EQ;
        cond.rightIsColumn = true;
        cond.rightColumn = parseColumnRef();
        return cond;
    }
};

} // namespace minisql
