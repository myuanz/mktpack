#pragma once
#include "dsl_ir.hpp"
#include <functional>

namespace mktpack::dsl {

enum class CandidateIssue { NotNumeric, NotInvertible, MathOverflow };

struct CandidateError : std::runtime_error {
    CandidateIssue issue;
    Position at;
    CandidateError(CandidateIssue issue, Position at, const std::string& message);
};

using ColumnReader = std::function<std::int64_t(ColumnId, std::size_t)>;
using BlockParameters = std::map<NodeId, std::int64_t>;

// 引用编译后的程序。调用方负责按 path().lookback 处理块首的字面初值。
class NumericPlan {
    enum class Adjustment { Add, Subtract, ReverseSubtract };
    struct Step {
        Adjustment op;
        Operand prediction;
    };

    const ProgramIR* program_;
    detail::PathChoices choices_;
    TargetPath path_;
    Operand residual_;
    std::vector<Step> steps_;

    NumericPlan(const ProgramIR& program, const TargetIR& target, std::span<const Choice> choices);
    std::int64_t run(std::int64_t input, std::size_t row, const ColumnReader& read,
                     const BlockParameters& parameters, bool inverse) const;

public:
    NumericPlan(const ProgramIR& program, ColumnId column, std::span<const Choice> choices = {});
    NumericPlan(const ProgramIR&&, ColumnId, std::span<const Choice> = {}) = delete;

    const TargetPath& path() const { return path_; }
    Operand residual() const { return residual_; }
    // 参数以当前目标的槽编号绑定。未绑定的常量参数使用其 DSL 定义。
    std::int64_t encode(std::int64_t value, std::size_t row, const ColumnReader& read,
                        const BlockParameters& parameters = {}) const;
    std::int64_t decode(std::int64_t residual, std::size_t row, const ColumnReader& read,
                        const BlockParameters& parameters = {}) const;
};

}
