#include "dsl_ir.hpp"
#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace mktpack::dsl {

CompileError::CompileError(Position pos, const std::string& message)
    : std::runtime_error(std::to_string(pos.line) + ":" + std::to_string(pos.column) + " " + message), at(pos) {}

detail::PathChoices::PathChoices(const ProgramIR& ir, Position at, std::span<const Choice> selected)
    : program(&ir) {
    for (auto [id, index] : selected) {
        if (id >= ir.nodes.size()) throw CompileError(at, "未知候选节点");
        const auto& n = ir.nodes[id];
        if ((n.op != Op::Smallest && n.op != Op::FirstPossible) || index >= n.args.size())
            throw CompileError(n.at, "候选编号无效");
        if (!choices.emplace(id, index).second) throw CompileError(n.at, "重复的候选选择");
    }
}

std::optional<std::size_t> detail::PathChoices::find(Operand ref) const {
    auto found = choices.find(ref.node);
    if (found != choices.end()) return found->second;
    if (program->nodes[ref.node].args.size() == 1) return 0;
    return {};
}

Operand detail::PathChoices::require(Operand ref) const {
    auto index = find(ref);
    if (!index) throw CompileError(ref.at, "缺少候选选择");
    return program->nodes[ref.node].args[*index];
}

namespace {
using Kind = ValueKind;
using Names = std::map<std::string, std::size_t, std::less<>>;

constexpr std::pair<std::string_view, Op> builtins[] = {
    {"min", Op::Min}, {"max", Op::Max}, {"trunc", Op::Trunc},
    {"find", Op::Find}, {"find_nonzero", Op::FindNonzero}, {"get", Op::Get},
    {"round", Op::Round}, {"median", Op::Median},
    {"constant", Op::Constant}, {"changes", Op::Changes}, {"gcd", Op::Gcd},
    {"zigzag", Op::Zigzag}, {"bitplane", Op::Bitplane}, {"byteplane", Op::Byteplane}, {"zstd", Op::Zstd}
};

std::optional<Op> builtin(std::string_view name) {
    for (const auto& [key, op] : builtins) if (key == name) return op;
    return {};
}

std::size_t arity(Op op) {
    switch (op) {
        case Op::Get: return 3;
        case Op::Trunc:
        case Op::Min:
        case Op::Max:
        case Op::Find:
        case Op::FindNonzero: return 2;
        default: return 1;
    }
}

[[noreturn]] void fail(const Token& token, const std::string& message) {
    throw CompileError(token.at, message + " " + token.text);
}

std::int64_t literal(const Token& token, bool negative = false) {
    std::uint64_t value = 0;
    auto end = token.text.data() + token.text.size();
    auto [ptr, error] = std::from_chars(token.text.data(), end, value);
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    if (error != std::errc{} || ptr != end || value > std::uint64_t(max) + negative)
        fail(token, "整数超出有符号 64 位范围");
    if (negative && value > max) return std::numeric_limits<std::int64_t>::min();
    return negative ? -static_cast<std::int64_t>(value) : static_cast<std::int64_t>(value);
}

bool numeric(Kind kind) {
    return kind == Kind::Integer || kind == Kind::Real;
}

bool scalar(ValueType type) {
    return !type.extent && (numeric(type.kind) || type.kind == Kind::Timestamp);
}

ValueType promote(ValueType a, ValueType b) {
    return {a.kind == Kind::Real || b.kind == Kind::Real ? Kind::Real : Kind::Integer,
            std::max(a.scale, b.scale), a.extent};
}

struct Environment {
    const Environment* parent = nullptr;
    Names names{};

    std::optional<std::size_t> lookup(std::string_view name) const {
        for (auto scope = this; scope; scope = scope->parent) {
            auto found = scope->names.find(name);
            if (found != scope->names.end()) return found->second;
        }
        return {};
    }

    void add(const Token& token, std::size_t id, bool parameter = false) {
        if (!names.emplace(parameter ? "@" + token.text : token.text, id).second)
            fail(token, "同一作用域内重复定义");
    }
};

enum class BindingKind { Column, Definition, Formal, Strategy };

struct Binding {
    BindingKind kind;
    const Token* token;
    const Definition* definition = nullptr;
    bool global = false;
    std::size_t arity = 0;
    std::vector<std::pair<std::size_t, Position>> dependencies{};
};

struct BoundBody {
    const Body* syntax;
    std::vector<std::size_t> formals{};
    std::vector<std::size_t> definitions{};
};

class Binder {
    const Names& schema;
    std::span<const InputColumn> columns;
    std::vector<Binding> bindings;
    std::map<const Expr*, std::size_t> references;
    std::map<std::size_t, BoundBody> strategies;
    std::vector<std::pair<const Target*, BoundBody>> targets;
    std::vector<std::size_t> global_definitions;
    std::set<ColumnId> target_columns;
    std::size_t adaptive_id;
    friend class Compiler;

    std::size_t add(Binding binding) {
        auto id = bindings.size();
        bindings.push_back(std::move(binding));
        return id;
    }

    ColumnId input_column(const Token& token) const {
        auto found = schema.find(token.text);
        if (found == schema.end()) fail(token, "未知输入列");
        return found->second;
    }

    ColumnId check_column(const Column& col) const {
        auto scale = col.scale ? literal(*col.scale) : 0;
        auto& type = col.type.text;
        ValueKind kind;
        if (type == "integer" && !col.scale) kind = Kind::Integer;
        else if (type == "timestamp" && !col.scale) kind = Kind::Timestamp;
        else if (type == "real" && col.scale && scale <= 18) kind = Kind::Real;
        else fail(col.type, "无效的列类型或尺度");
        auto id = input_column(col.name);
        if (columns[id].type != ValueType{kind, static_cast<std::size_t>(scale)})
            fail(col.name, "列声明与输入 schema 的类型或尺度冲突");
        return id;
    }

    void bind_expression(const Expr& expr, const Environment& env, std::optional<std::size_t> owner) {
        using E = Expr::Kind;
        const auto& token = expr.token;
        std::optional<std::size_t> id;
        if (expr.kind == E::Name) {
            id = env.lookup(token.text);
            if (!id) fail(token, "未知引用");
            if (bindings[*id].kind == BindingKind::Strategy) fail(token, "策略需要通过调用引用");
        } else if (expr.kind == E::Parameter) {
            id = env.lookup("@" + token.text);
        } else if (expr.kind == E::Call) {
            id = env.lookup(token.text);
            if (id && bindings[*id].kind == BindingKind::Column) id.reset();
            if (id && bindings[*id].kind != BindingKind::Strategy) fail(token, "该名称不可调用");
            if (!id && token.text == "adaptive") id = adaptive_id;
            if (id) {
                if (expr.args.size() != bindings[*id].arity) fail(token, "策略参数个数错误");
            } else if (const auto op = builtin(token.text)) {
                if (expr.args.size() != arity(*op)) fail(token, "函数参数个数错误");
            } else {
                fail(token, "未知函数或策略");
            }
        }
        if (id) {
            references.emplace(&expr, *id);
            auto kind = bindings[*id].kind;
            if (owner && (kind == BindingKind::Definition || kind == BindingKind::Strategy))
                bindings[*owner].dependencies.emplace_back(*id, token.at);
        }
        for (const auto& arg : expr.args) bind_expression(arg, env, owner);
    }

    BoundBody bind_body(const Body& body, const Environment& parent, std::span<const Token> parameters,
                        std::optional<std::size_t> owner) {
        Environment env{&parent};
        BoundBody bound{&body};
        for (const auto& arg : parameters) {
            auto id = add({BindingKind::Formal, &arg});
            env.add(arg, id);
            bound.formals.push_back(id);
        }
        for (const auto& step : body.steps) {
            if (auto def = std::get_if<Definition>(&step)) {
                auto id = add({BindingKind::Definition, &def->name, def});
                env.add(def->name, id, def->block_parameter);
                bound.definitions.push_back(id);
                if (owner) bindings[*owner].dependencies.emplace_back(id, def->name.at);
            }
        }
        for (const auto& step : body.steps) {
            if (auto def = std::get_if<Definition>(&step)) {
                auto key = def->block_parameter ? "@" + def->name.text : def->name.text;
                bind_expression(def->value, env, env.names.at(key));
            } else {
                bind_expression(std::get<Try>(step).value, env, owner);
            }
        }
        bind_expression(body.result, env, owner);
        return bound;
    }

    void bind_scope(const Scope& scope, const Environment& parent) {
        Environment env{&parent};
        for (const auto& stmt : scope.statements) {
            if (auto def = std::get_if<Definition>(&stmt)) {
                auto id = add({BindingKind::Definition, &def->name, def, true});
                env.add(def->name, id);
                global_definitions.push_back(id);
            } else if (auto strategy = std::get_if<Strategy>(&stmt)) {
                const auto size = strategy->parameters.size();
                env.add(strategy->name, add({BindingKind::Strategy, &strategy->name, nullptr, false, size}));
            } else if (auto col = std::get_if<Column>(&stmt)) {
                env.add(col->name, check_column(*col));
            }
        }
        for (const auto& stmt : scope.statements) {
            if (auto def = std::get_if<Definition>(&stmt)) {
                bind_expression(def->value, env, env.names.at(def->name.text));
            } else if (auto strategy = std::get_if<Strategy>(&stmt)) {
                auto id = env.names.at(strategy->name.text);
                strategies.emplace(id, bind_body(strategy->body, env, strategy->parameters, id));
            } else if (auto target = std::get_if<Target>(&stmt)) {
                auto col = input_column(target->name);
                if (!target_columns.insert(col).second) fail(target->name, "重复的编码目标");
                targets.emplace_back(target, bind_body(target->body, env, {}, {}));
            } else if (auto child = std::get_if<Scope>(&stmt)) {
                bind_scope(*child, env);
            }
        }
    }

    void visit_binding(std::size_t id, std::vector<unsigned char>& color) const {
        color[id] = 1;
        for (auto [next, at] : bindings[id].dependencies) {
            if (color[next] == 1) throw CompileError(at, "循环定义 " + bindings[next].token->text);
            if (color[next] == 0) visit_binding(next, color);
        }
        color[id] = 2;
    }

public:
    Binder(const Scope& scope, const Names& names, std::span<const InputColumn> inputs)
        : schema(names), columns(inputs) {
        Environment implicit;
        for (const auto& col : columns)
            implicit.names.emplace(col.name, add({BindingKind::Column, nullptr}));
        // 库策略单独绑定，调用者的局部定义不会改变其实现。
        static const auto adaptive = parse(R"(
            adaptive(x, residual) {
                try constant(x)
                a = smallest[residual, x - x', x]
                b = zigzag(gcd(a))
                c = smallest[bitplane(b), byteplane(b)]
                return zstd(c)
            }
        )");
        const auto& strategy = std::get<Strategy>(adaptive.statements.front());
        adaptive_id = add({BindingKind::Strategy, &strategy.name, nullptr, false, strategy.parameters.size()});
        Environment library;
        strategies.emplace(adaptive_id, bind_body(strategy.body, library, strategy.parameters, adaptive_id));
        bind_scope(scope, implicit);
        std::vector<unsigned char> color(bindings.size());
        for (std::size_t i = 0; i < bindings.size(); ++i) if (color[i] == 0) visit_binding(i, color);
    }
};

using Values = std::map<std::size_t, Operand>;

class Compiler {
    ProgramIR program;
    Names schema;
    Values globals;
    std::map<ColumnId, NodeId> input_nodes;
    Names external_parameters;
    std::optional<Position> library_call;

    [[noreturn]] void fail(const Token& token, const std::string& message) const {
        throw CompileError(library_call.value_or(token.at), message + " " + token.text);
    }

    Operand emit(Op op, ValueType type, Position at, std::vector<Operand> args = {}) {
        auto id = program.nodes.size();
        at = library_call.value_or(at);
        program.nodes.push_back({op, type, at, std::move(args)});
        return {id, at};
    }

    const Node& node(Operand ref) const { return program.nodes[ref.node]; }

    Operand integer(const Token& token, bool negative = false) {
        auto result = emit(Op::Literal, {Kind::Integer}, token.at);
        program.nodes[result.node].literal = literal(token, negative);
        return result;
    }

    bool comparable(ValueType a, ValueType b) {
        return scalar(a) && scalar(b) &&
            ((numeric(a.kind) && numeric(b.kind)) || a.kind == b.kind);
    }

    Operand builtin_call(Op op, const Token& token, std::vector<Operand> args) {
        auto a = node(args[0]).type;
        auto out = a;
        switch (op) {
            case Op::Min:
            case Op::Max: {
                auto b = node(args[1]).type;
                if (!comparable(a, b)) fail(token, "操作数类型无法比较");
                if (numeric(a.kind)) out = promote(a, b);
                break;
            }
            case Op::Trunc: {
                const auto& digits = node(args[1]);
                if (!scalar(a) || !numeric(a.kind)) fail(token, "trunc 需要整数或定点数");
                if (digits.op != Op::Literal || digits.literal < 0) fail(token, "trunc 需要非负整数常量尺度");
                out.scale = static_cast<std::size_t>(digits.literal);
                if (out.scale) out.kind = Kind::Real;
                break;
            }
            case Op::Find:
            case Op::FindNonzero: {
                auto key_type = a;
                key_type.extent = 0;
                if (!a.extent || !comparable(key_type, node(args[1]).type))
                    fail(token, "查找需要元素可比较的向量和键");
                out = {Kind::Integer};
                break;
            }
            case Op::Get: {
                auto fallback = node(args[2]).type;
                out.extent = 0;
                if (!a.extent || node(args[1]).type != ValueType{Kind::Integer} || !comparable(out, fallback))
                    fail(token, "get 需要向量、整数下标和同类默认值");
                if (fallback.scale > out.scale) fail(token, "get 默认值尺度高于向量元素");
                break;
            }
            case Op::Round:
                if (!(scalar(a) && numeric(a.kind)) && a.kind != Kind::Quotient)
                    fail(token, "round 需要数值或商");
                out = {Kind::Integer};
                break;
            case Op::Median:
                if (!scalar(a) || !numeric(a.kind)) fail(token, "median 需要数值");
                break;
            case Op::Constant:
            case Op::Changes:
                if (!scalar(a)) fail(token, "列布局需要数值列");
                out = {Kind::Layout};
                break;
            case Op::Gcd:
            case Op::Zigzag:
                if (!scalar(a) && !(op == Op::Zigzag && a.kind == Kind::SignedStream))
                    fail(token, "整数流变换需要数值");
                out = {op == Op::Gcd ? Kind::SignedStream : Kind::Unsigned};
                break;
            case Op::Bitplane:
            case Op::Byteplane:
                if (a.kind != Kind::Unsigned) fail(token, "物理排列需要无符号整数流");
                out = {Kind::Bytes};
                break;
            case Op::Zstd:
                if (a.kind != Kind::Bytes) fail(token, "zstd 需要字节流");
                out = {Kind::Layout};
                break;
            default: throw std::logic_error("未处理的 DSL 操作");
        }
        return emit(op, out, token.at, std::move(args));
    }

    Operand arithmetic(const Expr& expr, std::vector<Operand> args) {
        using E = Expr::Kind;
        const auto& token = expr.token;
        auto a = node(args[0]).type;
        if (!scalar(a)) fail(token, "算术需要标量数值");
        if (expr.kind == E::Negate) {
            if (!numeric(a.kind)) fail(token, "时间戳不能取负");
            return emit(Op::Negate, a, token.at, std::move(args));
        }
        auto b = node(args[1]).type;
        if (!scalar(b)) fail(token, "算术需要标量数值");
        auto out = promote(a, b);
        auto op = Op::Add;
        switch (expr.kind) {
            case E::Add:
            case E::Subtract:
                op = expr.kind == E::Add ? Op::Add : Op::Subtract;
                if (a.kind == Kind::Timestamp || b.kind == Kind::Timestamp) {
                    if ((a.kind == Kind::Timestamp && b.kind == Kind::Integer) ||
                        (a.kind == Kind::Integer && b.kind == Kind::Timestamp && op == Op::Add)) {
                        out = {Kind::Timestamp};
                    } else if (!(op == Op::Subtract && a.kind == b.kind)) {
                        fail(token, "时间戳只能与整数毫秒相加减，或与另一时间戳相减");
                    }
                }
                break;
            case E::Multiply:
                op = Op::Multiply;
                if (!numeric(a.kind) || !numeric(b.kind)) fail(token, "乘法需要整数或定点数");
                if (a.scale > std::numeric_limits<std::size_t>::max() - b.scale) fail(token, "乘积尺度溢出");
                out.scale = a.scale + b.scale;
                break;
            case E::Divide:
                op = Op::Divide;
                if (!numeric(a.kind) || !numeric(b.kind)) fail(token, "除法需要整数或定点数");
                if (auto& divisor = node(args[1]); divisor.op == Op::Literal) {
                    if (divisor.literal <= 0) fail(token, "常量除数必须为正整数");
                    // 保留分子和分母，trunc 可直接指定商的尺度。
                    out = a;
                } else {
                    out = {Kind::Quotient};
                }
                break;
            default: throw std::logic_error("未处理的 DSL 操作");
        }
        return emit(op, out, token.at, std::move(args));
    }

    Operand compile_definition(const Binder& bound, std::size_t id, Values& locals) {
        const auto& binding = bound.bindings[id];
        auto& cache = binding.global ? globals : locals;
        if (auto found = cache.find(id); found != cache.end()) return found->second;
        const auto& def = *binding.definition;
        auto value = expression(bound, def.value, cache);
        if (def.block_parameter) {
            const auto& root = node(value);
            if (root.op != Op::Literal) {
                if (!(root.op == Op::Median && node(root.args[0]).op == Op::Round &&
                      node(node(root.args[0]).args[0]).op == Op::Divide))
                    fail(def.name, "块参数定义需要整数常量或 median(round(a / b))");
                const auto& divide = node(node(root.args[0]).args[0]);
                std::set<std::pair<NodeId, bool>> seen;
                for (auto arg : divide.args) check_expression(arg, {}, seen);
            }
            value = emit(Op::Parameter, {Kind::Integer}, def.name.at, {value});
            program.nodes[value.node].parameter = def.name.text;
        }
        cache.emplace(id, value);
        return value;
    }

    Operand body(const Binder& bound, const BoundBody& body, std::span<const Operand> args, Position at) {
        Values locals;
        for (std::size_t i = 0; i < args.size(); ++i) locals.emplace(body.formals[i], args[i]);
        for (auto id : body.definitions) compile_definition(bound, id, locals);
        std::vector<Operand> branches;
        for (const auto& step : body.syntax->steps) {
            if (const auto* attempt = std::get_if<Try>(&step)) {
                auto value = expression(bound, attempt->value, locals);
                if (node(value).type.kind != Kind::Layout) fail(attempt->value.token, "try 需要列布局");
                branches.push_back(value);
            }
        }
        auto result = expression(bound, body.syntax->result, locals);
        if (branches.empty()) return result;
        if (node(result).type.kind != Kind::Layout) fail(body.syntax->result.token, "含 try 的策略或目标需要返回列布局");
        branches.push_back(result);
        return emit(Op::FirstPossible, {Kind::Layout}, at, std::move(branches));
    }

    Operand expression(const Binder& bound, const Expr& expr, Values& locals) {
        using E = Expr::Kind;
        const auto& token = expr.token;
        auto ref = bound.references.find(&expr);
        switch (expr.kind) {
            case E::Name:
            case E::Parameter: {
                if (ref == bound.references.end()) {
                    auto [it, fresh] = external_parameters.try_emplace(token.text, program.nodes.size());
                    if (fresh) {
                        auto value = emit(Op::Parameter, {Kind::Integer}, token.at);
                        program.nodes[value.node].parameter = token.text;
                    }
                    return {it->second, token.at};
                }
                auto id = ref->second;
                const auto& binding = bound.bindings[id];
                if (binding.kind == BindingKind::Column) {
                    auto [it, fresh] = input_nodes.try_emplace(id, program.nodes.size());
                    if (fresh) {
                        auto value = emit(Op::Column, program.columns[id].type, token.at);
                        program.nodes[value.node].column = id;
                    }
                    return {it->second, token.at};
                }
                auto value = binding.kind == BindingKind::Formal ? locals.at(id) : compile_definition(bound, id, locals);
                if (library_call && binding.kind == BindingKind::Formal) return value;
                return {value.node, library_call.value_or(token.at)};
            }
            case E::Integer: return integer(token);
            case E::Negate:
                if (expr.args[0].kind == E::Integer) {
                    auto value = integer(expr.args[0].token, true);
                    program.nodes[value.node].at = token.at;
                    return {value.node, token.at};
                }
                break;
            default: break;
        }
        std::vector<Operand> args;
        args.reserve(expr.args.size());
        for (const auto& arg : expr.args) args.push_back(expression(bound, arg, locals));
        if (expr.kind == E::Call) {
            if (ref == bound.references.end()) return builtin_call(*builtin(token.text), token, std::move(args));
            const auto& callee = bound.strategies.at(ref->second);
            if (ref->second == bound.adaptive_id) library_call = token.at;
            auto result = body(bound, callee, args, token.at);
            library_call.reset();
            return {result.node, token.at};
        }

        auto type = node(args[0]).type;
        switch (expr.kind) {
            case E::History:
                if (!numeric(type.kind) && type.kind != Kind::Timestamp)
                    fail(token, "历史引用需要数值或数值向量");
                return emit(Op::History, type, token.at, std::move(args));
            case E::Vector:
                for (auto arg : args) {
                    auto next = node(arg).type;
                    if (!comparable(type, next) || type.scale != next.scale)
                        throw CompileError(arg.at, "向量元素的类型或尺度冲突");
                    if (numeric(type.kind)) type = promote(type, next);
                }
                type.extent = args.size();
                return emit(Op::Vector, type, token.at, std::move(args));
            case E::Smallest:
                for (auto arg : args) {
                    auto next = node(arg).type;
                    if (type == next && !type.extent && type.kind != Kind::Quotient) continue;
                    if (scalar(type) && scalar(next)) {
                        if (numeric(type.kind) && numeric(next.kind)) {
                            type = promote(type, next);
                            continue;
                        }
                        if ((type.kind == Kind::Timestamp && next.kind == Kind::Integer) ||
                            (type.kind == Kind::Integer && next.kind == Kind::Timestamp)) {
                            type = {Kind::Timestamp};
                            continue;
                        }
                    }
                    throw CompileError(arg.at, "smallest 候选类型冲突");
                }
                return emit(Op::Smallest, type, token.at, std::move(args));
            default: return arithmetic(expr, std::move(args));
        }
    }

    void check_expression(Operand ref, std::optional<ColumnId> candidate,
                          std::set<std::pair<NodeId, bool>>& seen) const {
        if (!seen.emplace(ref.node, candidate.has_value()).second) return;
        const auto& n = node(ref);
        if (n.op == Op::Median || n.type.kind == Kind::Quotient)
            throw CompileError(ref.at, "估计表达式只能用于块参数，预测的除数须为正整数常量");
        if (n.op == Op::Constant || n.op == Op::Changes) {
            const auto& input = node(n.args.front());
            if (!candidate || input.op != Op::Column || input.column != *candidate)
                throw CompileError(n.args.front().at, "constant 和 changes 需要当前目标列");
            return;
        }
        if (candidate && n.op != Op::Smallest && n.op != Op::FirstPossible && n.op != Op::Gcd &&
            n.op != Op::Zigzag && n.op != Op::Bitplane && n.op != Op::Byteplane && n.op != Op::Zstd) {
            const auto target = program.columns[*candidate].type;
            if (!scalar(n.type) || (n.type.kind == Kind::Timestamp && target.kind != Kind::Timestamp))
                throw CompileError(ref.at, "编码候选与目标列类型冲突");
            if (n.type.scale > target.scale)
                throw CompileError(ref.at, "候选尺度高于目标列，需显式截断预测值");
            candidate.reset();
        }
        if (n.op != Op::Parameter)
            for (auto arg : n.args) check_expression(arg, candidate, seen);
    }

public:
    explicit Compiler(std::span<const InputColumn> columns) {
        program.columns.assign(columns.begin(), columns.end());
        for (ColumnId i = 0; i < columns.size(); ++i) {
            const auto& col = columns[i];
            if (!scalar(col.type) || col.type.scale > 18 || (col.type.kind != Kind::Real && col.type.scale))
                throw CompileError({}, "无效的输入列类型或尺度 " + col.name);
            if (!schema.emplace(col.name, i).second) throw CompileError({}, "输入 schema 的列名重复 " + col.name);
        }
    }

    ProgramIR run(const Scope& syntax) {
        Binder bound(syntax, schema, program.columns);
        for (auto id : bound.global_definitions) compile_definition(bound, id, globals);
        for (const auto& [target, typed_body] : bound.targets) {
            auto col = schema.at(target->name.text);
            auto result = body(bound, typed_body, {}, target->name.at);
            std::set<std::pair<NodeId, bool>> seen;
            check_expression(result, col, seen);
            program.targets.push_back({col, target->name.at, result});
        }
        return std::move(program);
    }
};

class PathWalker {
    const ProgramIR& program;
    const TargetIR& target;
    const detail::PathChoices& choices;
    std::set<std::pair<NodeId, std::size_t>> seen;
    std::map<std::pair<ColumnId, std::size_t>, Position> dependencies;
    std::set<NodeId> parameters;
    TargetPath result{target.column};
    bool fixed_only;

    bool walk(Operand ref, std::size_t lookback = 0) {
        if (!seen.emplace(ref.node, lookback).second) return true;
        const auto& n = program.nodes[ref.node];
        switch (n.op) {
            case Op::Column:
                result.lookback = std::max(result.lookback, lookback);
                if (n.column == target.column && lookback == 0) result.uses_current_target = true;
                else dependencies.try_emplace({n.column, lookback}, ref.at);
                return true;
            case Op::Parameter:
                parameters.insert(ref.node);
                return true;
            case Op::Constant:
            case Op::Changes:
                return true;
            case Op::History:
                ++lookback;
                break;
            case Op::Smallest:
            case Op::FirstPossible: {
                if (fixed_only && !choices.find(ref)) return false;
                return walk(choices.require(ref), lookback);
            }
            default: break;
        }
        for (auto child : n.args) if (!walk(child, lookback)) return false;
        return true;
    }

public:
    PathWalker(const ProgramIR& ir, const TargetIR& root, const detail::PathChoices& selected, bool require_fixed)
        : program(ir), target(root), choices(selected), fixed_only(require_fixed) {}

    std::optional<TargetPath> run() {
        if (!walk(target.result)) return {};
        for (const auto& [key, at] : dependencies) result.dependencies.push_back({key.first, key.second, at});
        result.parameters.assign(parameters.begin(), parameters.end());
        return std::move(result);
    }
};

void check_cycles(const ProgramIR& program, std::span<const TargetPath> paths) {
    std::vector<const TargetPath*> by_column(program.columns.size());
    for (const auto& path : paths) by_column[path.column] = &path;
    std::vector<unsigned char> color(by_column.size());
    std::vector<ColumnId> chain;
    auto visit = [&](auto&& self, const TargetPath& path) -> void {
        color[path.column] = 1;
        chain.push_back(path.column);
        for (const auto& dep : path.dependencies) {
            if (dep.lookback || !by_column[dep.column]) continue;
            if (color[dep.column] == 1) {
                std::string message = "同行依赖成环 ";
                for (auto it = std::find(chain.begin(), chain.end(), dep.column); it != chain.end(); ++it)
                    message += program.columns[*it].name + " → ";
                throw CompileError(dep.at, message + program.columns[dep.column].name);
            }
            if (color[dep.column] == 0) self(self, *by_column[dep.column]);
        }
        color[path.column] = 2;
        chain.pop_back();
    };
    for (const auto& path : paths) if (!color[path.column]) visit(visit, path);
}
}

TargetPath detail::target_path(const ProgramIR& program, const TargetIR& target, const PathChoices& choices) {
    return *PathWalker(program, target, choices, false).run();
}

ProgramIR compile(const Scope& syntax, std::span<const InputColumn> columns) {
    auto program = Compiler(columns).run(syntax);
    std::vector<TargetPath> fixed;
    const detail::PathChoices choices(program, {}, {});
    for (const auto& target : program.targets)
        if (auto path = PathWalker(program, target, choices, true).run()) fixed.push_back(std::move(*path));
    check_cycles(program, fixed);
    return program;
}

std::vector<TargetPath> select_paths(const ProgramIR& program,
                                     std::span<const TargetSelection> selections) {
    std::map<ColumnId, std::span<const Choice>> selected;
    for (const auto& entry : selections) {
        auto target = std::find_if(program.targets.begin(), program.targets.end(),
                                   [&](const auto& root) { return root.column == entry.column; });
        if (target == program.targets.end()) throw CompileError({}, "未知编码目标");
        if (!selected.emplace(entry.column, entry.choices).second) throw CompileError(target->at, "编码目标选择重复");
    }
    std::vector<TargetPath> paths;
    for (const auto& target : program.targets) {
        auto found = selected.find(target.column);
        auto choices = found == selected.end() ? std::span<const Choice>{} : found->second;
        paths.push_back(detail::target_path(program, target, detail::PathChoices(program, target.at, choices)));
    }
    check_cycles(program, paths);
    return paths;
}

}
