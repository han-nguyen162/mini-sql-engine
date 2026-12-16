// =============================================================================
// lexer.hpp — stage 1 of the pipeline: SQL text -> tokens
// =============================================================================
//
// WHAT:  The lexer walks the raw query string character by character and
//        groups characters into "tokens": identifiers/keywords, numbers,
//        quoted string literals, operators (=, !=, <>, <, >, <=, >=) and
//        punctuation (, * ( ) .).
//
// WHY:   Splitting "tokenizing" from "understanding grammar" (the parser's
//        job) is the standard compiler-pipeline design. It means the parser
//        never has to think about whitespace, quote characters, or where one
//        operator ends and another begins — it just asks "what's the next
//        token?" and reasons about SQL structure. This separation is what
//        makes both stages easy to read and test independently.
//
//        Note that the lexer does NOT decide which identifiers are keywords
//        (SELECT, FROM, WHERE, ...) — it just emits IDENTIFIER tokens for any
//        word. The parser is the one with grammar knowledge, so keyword
//        recognition happens there (see parser.hpp). The lexer only knows
//        about *shapes* of tokens, not their SQL meaning.
// =============================================================================

#pragma once

#include <string>
#include <vector>
#include <cctype>
#include <stdexcept>

namespace minisql {

enum class TokenType {
    IDENTIFIER,   // SELECT, FROM, WHERE, a column name, a table name, ...
    NUMBER,       // 42, 3.14
    STRING,       // 'quoted text'
    OP_EQ,        // =
    OP_NE,        // != or <>
    OP_LT,        // <
    OP_GT,        // >
    OP_LE,        // <=
    OP_GE,        // >=
    COMMA,        // ,
    STAR,         // *
    LPAREN,       // (
    RPAREN,       // )
    DOT,          // .   (used for table.column references)
    END_OF_INPUT  // marks the end of the token stream
};

struct Token {
    TokenType type;
    std::string text;   // the raw text of the token (for IDENTIFIER/NUMBER/STRING)
};

class Lexer {
public:
    // Takes the source BY VALUE (a copy) rather than by reference. A
    // reference here would be a lifetime trap: `Lexer(someString())` or
    // `Lexer("literal")` both construct a temporary std::string that would
    // be destroyed at the end of the constructor call, leaving src_ as a
    // dangling reference the moment tokenize() tried to read it. The query
    // strings we lex are short, so the extra copy is free in practice —
    // not worth risking undefined behavior to avoid it.
    explicit Lexer(std::string source) : src_(std::move(source)), pos_(0) {}

    // Tokenizes the whole input up front and returns the token list, ending
    // with a single END_OF_INPUT sentinel. Doing this eagerly (rather than
    // lazily token-by-token) keeps the parser simple: it can peek ahead
    // without re-entering the lexer's character-scanning state machine.
    std::vector<Token> tokenize() {
        std::vector<Token> tokens;
        for (;;) {
            Token tok = next();
            tokens.push_back(tok);
            if (tok.type == TokenType::END_OF_INPUT) break;
        }
        return tokens;
    }

private:
    std::string src_;
    size_t pos_;

    char peekChar() const { return pos_ < src_.size() ? src_[pos_] : '\0'; }
    char peekChar(size_t ahead) const {
        size_t i = pos_ + ahead;
        return i < src_.size() ? src_[i] : '\0';
    }
    char advanceChar() { return src_[pos_++]; }
    bool atEnd() const { return pos_ >= src_.size(); }

    void skipWhitespaceAndComments() {
        while (!atEnd()) {
            char c = peekChar();
            if (std::isspace(static_cast<unsigned char>(c))) {
                advanceChar();
            } else if (c == '-' && peekChar(1) == '-') {
                // "-- comment" runs to end of line, same as SQL standard.
                while (!atEnd() && peekChar() != '\n') advanceChar();
            } else {
                break;
            }
        }
    }

    Token next() {
        skipWhitespaceAndComments();
        if (atEnd()) return {TokenType::END_OF_INPUT, ""};

        char c = peekChar();

        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            return lexIdentifier();
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            return lexNumber();
        }
        if (c == '\'') {
            return lexString();
        }

        // Single- and double-character operators/punctuation.
        switch (c) {
            case '=': advanceChar(); return {TokenType::OP_EQ, "="};
            case ',': advanceChar(); return {TokenType::COMMA, ","};
            case '*': advanceChar(); return {TokenType::STAR, "*"};
            case '(': advanceChar(); return {TokenType::LPAREN, "("};
            case ')': advanceChar(); return {TokenType::RPAREN, ")"};
            case '.': advanceChar(); return {TokenType::DOT, "."};
            case ';': advanceChar(); return next(); // optional statement terminator, just skip it
            case '!':
                advanceChar();
                if (peekChar() == '=') { advanceChar(); return {TokenType::OP_NE, "!="}; }
                throw std::runtime_error("lexer error: expected '=' after '!'");
            case '<':
                advanceChar();
                if (peekChar() == '=') { advanceChar(); return {TokenType::OP_LE, "<="}; }
                if (peekChar() == '>') { advanceChar(); return {TokenType::OP_NE, "<>"}; }
                return {TokenType::OP_LT, "<"};
            case '>':
                advanceChar();
                if (peekChar() == '=') { advanceChar(); return {TokenType::OP_GE, ">="}; }
                return {TokenType::OP_GT, ">"};
            default:
                throw std::runtime_error(std::string("lexer error: unexpected character '") + c + "'");
        }
    }

    Token lexIdentifier() {
        size_t start = pos_;
        while (!atEnd() && (std::isalnum(static_cast<unsigned char>(peekChar())) || peekChar() == '_')) {
            advanceChar();
        }
        return {TokenType::IDENTIFIER, src_.substr(start, pos_ - start)};
    }

    Token lexNumber() {
        size_t start = pos_;
        while (!atEnd() && std::isdigit(static_cast<unsigned char>(peekChar()))) advanceChar();
        if (peekChar() == '.' && std::isdigit(static_cast<unsigned char>(peekChar(1)))) {
            advanceChar(); // consume '.'
            while (!atEnd() && std::isdigit(static_cast<unsigned char>(peekChar()))) advanceChar();
        }
        return {TokenType::NUMBER, src_.substr(start, pos_ - start)};
    }

    Token lexString() {
        advanceChar(); // consume opening quote
        std::string value;
        while (!atEnd() && peekChar() != '\'') {
            value += advanceChar();
        }
        if (atEnd()) throw std::runtime_error("lexer error: unterminated string literal");
        advanceChar(); // consume closing quote
        return {TokenType::STRING, value};
    }
};

} // namespace minisql
