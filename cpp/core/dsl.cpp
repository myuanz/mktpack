#include "dsl.hpp"
#include <mktpack/core.hpp>
#include "dsl_xid.hpp"
#include <algorithm>
#include <utility>

namespace mktpack::dsl {

ParseError::ParseError(Position pos, const std::string& message)
    : std::runtime_error(std::to_string(pos.line) + ":" + std::to_string(pos.column) + " " + message), at(pos) {}

namespace {
using Kind = Expr::Kind;

bool ascii_start(char32_t c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

bool digit(char32_t c) {
    return '0' <= c && c <= '9';
}

template<std::size_t N>
bool in_ranges(char32_t c, const char32_t (&edges)[N]) {
    return (std::upper_bound(edges, edges + N, c) - edges) % 2 != 0;
}

bool identifier_start(char32_t c) {
    return c < 0x80 ? ascii_start(c) : in_ranges(c, detail::xid_start);
}

bool identifier_continue(char32_t c) {
    return c < 0x80 ? ascii_start(c) || digit(c) : in_ranges(c, detail::xid_continue);
}

struct Character {
    char32_t value;
    std::size_t bytes;
};

Character character(std::string_view text, Position at) {
    auto lead = static_cast<unsigned char>(text.front());
    if (lead < 0x80) return {lead, 1};
    std::size_t bytes = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (lead < 0xC2 || lead > 0xF4 || text.size() < bytes)
        throw ParseError(at, "无效的 UTF-8");
    char32_t value = lead & (0x7F >> bytes);
    for (std::size_t i = 1; i < bytes; ++i) {
        auto tail = static_cast<unsigned char>(text[i]);
        if ((tail & 0xC0) != 0x80) throw ParseError(at, "无效的 UTF-8");
        value = (value << 6) | (tail & 0x3F);
    }
    constexpr char32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < minimum[bytes] || value > 0x10FFFF || (0xD800 <= value && value <= 0xDFFF))
        throw ParseError(at, "无效的 UTF-8");
    return {value, bytes};
}

class Parser {
    static constexpr std::string_view minimize = "minimize!";
    std::string_view rest;
    Position position;
    Token current;

    Token scan() {
        while (!rest.empty()) {
            if (rest.starts_with("//")) {
                rest.remove_prefix(2);
                position.column += 2;
                while (!rest.empty() && rest.front() != '\n' && rest.front() != '\r') {
                    rest.remove_prefix(character(rest, position).bytes);
                    ++position.column;
                }
            } else if (rest.front() == '\n' || rest.front() == '\r') {
                if (rest.starts_with("\r\n")) rest.remove_prefix(1);
                rest.remove_prefix(1);
                ++position.line;
                position.column = 1;
            } else if (std::string_view(" \t\v\f").find(rest.front()) != rest.npos) {
                rest.remove_prefix(1);
                ++position.column;
            } else break;
        }
        if (rest.empty()) return {"", position};
        auto first = character(rest, position);
        std::size_t n = first.bytes, width = 1;
        auto next = [&] { return character(rest.substr(n), {position.line, position.column + width}); };
        if (rest.starts_with(minimize)) {
            n = width = minimize.size();
        } else if (identifier_start(first.value)) {
            while (n < rest.size()) {
                auto c = next();
                if (!identifier_continue(c.value)) break;
                n += c.bytes;
                ++width;
            }
        } else if (digit(rest.front())) {
            while (n < rest.size() && digit(rest[n])) ++n;
            width = n;
            if (n < rest.size() && identifier_continue(next().value)) {
                throw ParseError({position.line, position.column + n}, "整数和标识符之间缺少分隔");
            }
        } else if (first.bytes != 1 || std::string_view(":=@{}()[],+-*/'").find(rest.front()) == rest.npos) {
            throw ParseError(position, "无法识别的字符");
        }
        Token token{std::string(rest.substr(0, n)), position};
        position.column += width;
        rest.remove_prefix(n);
        return token;
    }

    Token take() {
        return std::exchange(current, scan());
    }

    bool accept(std::string_view text) {
        if (current.text != text) return false;
        take();
        return true;
    }

    [[noreturn]] void fail(const std::string& message) const {
        throw ParseError(current.at, message + (current.text.empty() ? "，已到末尾" : "，遇到 " + current.text));
    }

    void expect(std::string_view text) {
        if (!accept(text)) fail("缺少 " + std::string(text));
    }

    bool is_name() const {
        const auto& s = current.text;
        if (s.empty()) return false;
        auto lead = static_cast<unsigned char>(s.front());
        // 词法扫描已经验证了非 ASCII 词元的起始字符。
        return (lead >= 0x80 || ascii_start(lead)) &&
            s != "col" && s != "return" && s != minimize;
    }

    Token name() {
        if (!is_name()) fail("需要标识符");
        return take();
    }

    std::vector<Expr> arguments(std::string_view end) {
        std::vector<Expr> args;
        do {
            args.push_back(expression());
        } while (accept(","));
        if (!accept(end)) fail("需要逗号或 " + std::string(end));
        return args;
    }

    Expr primary() {
        if (accept("(")) {
            auto value = expression();
            expect(")");
            return value;
        }
        if (current.text == "[") return {Kind::Vector, take(), arguments("]")};
        if (current.text == minimize) {
            auto token = take();
            expect("(");
            return {Kind::Minimize, std::move(token), arguments(")")};
        }
        if (accept("@")) return {Kind::Parameter, name(), {}};
        if (!current.text.empty() && digit(current.text.front())) return {Kind::Integer, take(), {}};
        if (!is_name()) fail("需要表达式");
        auto token = take();
        if (!accept("(")) return {Kind::Name, std::move(token), {}};
        if (accept(")")) return {Kind::Call, std::move(token), {}};
        return {Kind::Call, std::move(token), arguments(")")};
    }

    Expr unary() {
        if (current.text == "-") {
            Expr negated{Kind::Negate, take(), {}};
            negated.args.push_back(unary());
            return negated;
        }
        auto value = primary();
        while (current.text == "'") {
            Expr previous{Kind::History, take(), {}};
            previous.args.push_back(std::move(value));
            value = std::move(previous);
        }
        return value;
    }

    Expr product() {
        auto left = unary();
        while (current.text == "*" || current.text == "/") {
            Expr op{current.text == "*" ? Kind::Multiply : Kind::Divide, take(), {}};
            op.args.push_back(std::move(left));
            op.args.push_back(unary());
            left = std::move(op);
        }
        return left;
    }

    Expr expression() {
        auto left = product();
        while (current.text == "+" || current.text == "-") {
            Expr op{current.text == "+" ? Kind::Add : Kind::Subtract, take(), {}};
            op.args.push_back(std::move(left));
            op.args.push_back(product());
            left = std::move(op);
        }
        return left;
    }

    Body body() {
        expect("{");
        Body body;
        while (!accept("return")) {
            if (current.text.empty() || current.text == "}") fail("缺少 return");
            bool parameter = accept("@");
            auto key = name();
            expect("=");
            body.definitions.push_back({std::move(key), expression(), parameter});
        }
        body.result = expression();
        expect("}");
        return body;
    }

    Statement statement() {
        if (accept("{")) return scope(true);
        if (accept("col")) {
            auto key = name();
            expect(":");
            Column column{std::move(key), name(), {}};
            if (accept("(")) {
                if (current.text.empty() || !digit(current.text.front())) fail("需要整数尺度");
                column.scale = take();
                expect(")");
            }
            return column;
        }

        auto key = name();
        if (accept("=")) return Definition{std::move(key), expression()};
        if (current.text == "{") return Target{std::move(key), body()};
        if (!accept("(")) fail("需要 =、{ 或 (");
        std::vector<Token> parameters;
        if (!accept(")")) {
            do {
                parameters.push_back(name());
            } while (accept(","));
            if (!accept(")")) fail("需要逗号或 )");
        }
        return Strategy{std::move(key), std::move(parameters), body()};
    }

public:
    explicit Parser(std::string_view source) : rest(source), current(scan()) {}

    Scope scope(bool nested = false) {
        Scope scope;
        while (!current.text.empty() && current.text != "}") {
            scope.statements.push_back(statement());
        }
        if (nested) expect("}");
        else if (!current.text.empty()) fail("多余的右大括号");
        return scope;
    }
};
}

Scope parse(std::string_view source) {
    const auto first = source.substr(0, source.find_first_of("\r\n"));
    if (first == Encoding::edition) return Parser(source.substr(first.size())).scope();
    if (first.starts_with("edition!(") && first.ends_with(')'))
        throw ParseError({}, "不支持的 DSL 版本 " + std::string(first) + "，请升级 mktpack");
    throw ParseError({}, std::string("DSL 第一行必须是 ") + Encoding::edition);
}
}
