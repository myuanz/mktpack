#pragma once
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mktpack::dsl {

struct Position {
    std::size_t line = 1, column = 1;
};

struct ParseError : std::runtime_error {
    Position at;
    ParseError(Position at, const std::string& message);
};

struct Token {
    std::string text;
    Position at;
};

struct Expr {
    enum class Kind {
        Integer, Name, Parameter, Call, Vector, Smallest,
        History, Negate, Multiply, Divide, Add, Subtract
    };
    Kind kind;
    Token token;
    std::vector<Expr> args;
};

struct Column {
    Token name, type;
    std::optional<Token> scale;
};

struct Definition {
    Token name;
    Expr value;
    bool block_parameter = false;
};

struct Try {
    Expr value;
};

struct Body {
    std::vector<std::variant<Definition, Try>> steps;
    Expr result;
};

struct Target {
    Token name;
    Body body;
};

struct Strategy {
    Token name;
    std::vector<Token> parameters;
    Body body;
};

struct Scope;
using Statement = std::variant<Column, Definition, Scope, Target, Strategy>;

struct Scope {
    std::vector<Statement> statements;
};

Scope parse(std::string_view source);
}
