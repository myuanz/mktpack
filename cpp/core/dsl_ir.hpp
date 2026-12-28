#pragma once
#include "dsl.hpp"
#include <cstdint>
#include <map>
#include <span>

namespace mktpack::dsl {

struct CompileError : std::runtime_error {
    Position at;
    CompileError(Position at, const std::string& message);
};

using NodeId = std::size_t;
using ColumnId = std::size_t;

enum class ValueKind {
    Integer, Real, Timestamp, Quotient, SignedStream, Unsigned, Bytes, Layout
};

struct ValueType {
    ValueKind kind;
    std::size_t scale = 0;
    std::size_t extent = 0; // 标量的长度为 0
    bool operator==(const ValueType&) const = default;
};

struct InputColumn {
    std::string name;
    ValueType type;
    bool operator==(const InputColumn&) const = default;
};

enum class Op {
    Literal, Column, Parameter, History, Vector,
    Negate, Add, Subtract, Multiply, Divide, Min, Max, Trunc,
    Find, FindNonzero, Get, Round, Median,
    Minimize, Gcd, Zigzag, Sparse, Bitplane, Byteplane, Zstd
};

struct Operand {
    NodeId node;
    Position at;
};

struct Node {
    Op op;
    ValueType type;
    Position at;
    std::vector<Operand> args; // 参数节点无操作数时由外部提供
    std::int64_t literal = 0;
    ColumnId column = 0;
    std::string parameter{};
    bool shared = false; // 多个目标引用的公共表达式
};

struct TargetIR {
    ColumnId column;
    Position at;
    Operand result;
};

struct ProgramIR {
    std::vector<InputColumn> columns;
    std::vector<Node> nodes;
    std::vector<TargetIR> targets;
};

struct Choice {
    NodeId node;
    std::size_t index;
    bool operator==(const Choice&) const = default;
};

struct TargetSelection {
    ColumnId column;
    std::vector<Choice> choices;
};

struct ColumnDependency {
    ColumnId column;
    std::size_t lookback;
    Position at;
};

struct TargetPath {
    ColumnId column;
    std::vector<ColumnDependency> dependencies{};
    std::size_t lookback = 0;
    bool uses_current_target = false; // 残差中的待恢复值
    // 参数槽由目标列和节点编号共同标识，在不同数据块内分别绑定。
    std::vector<NodeId> parameters{};
};

namespace detail {
ProgramIR compile_ir(const Scope& syntax, std::span<const InputColumn> columns);

class PathChoices {
    const ProgramIR* program;
    std::map<NodeId, std::size_t> choices;

public:
    PathChoices(const ProgramIR& ir, Position at, std::span<const Choice> selected);
    std::optional<std::size_t> find(Operand ref) const;
    Operand require(Operand ref) const;
};

TargetPath target_path(const ProgramIR& program, const TargetIR& target, const PathChoices& choices);
}

ProgramIR compile(const Scope& syntax, std::span<const InputColumn> columns);

// 只需指定选中路径上的多分支节点。校验各目标所选路径的同行依赖。
std::vector<TargetPath> select_paths(const ProgramIR& program,
                                     std::span<const TargetSelection> selections = {});

}
