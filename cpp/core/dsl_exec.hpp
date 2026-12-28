#pragma once
#include "dsl_ir.hpp"
#include <functional>
#include <memory>
#include <tuple>

namespace mktpack::dsl {

enum class CandidateIssue { NotInvertible, MathOverflow, MissingParameter };

struct CandidateError : std::runtime_error {
    CandidateIssue issue;
    Position at;
    CandidateError(CandidateIssue issue, Position at, const std::string& message);
};

using ColumnReader = std::function<std::int64_t(ColumnId, std::size_t)>;
using BlockParameters = std::map<NodeId, std::int64_t>;

// 逐行执行只留当前行，整列执行和分段试压按行记录已算出的预测。
class SharedPredictions {
    friend class NumericPlan;
    friend class Lowering;
    using Key = std::tuple<const ProgramIR*, NodeId, std::size_t, std::size_t, std::vector<std::int64_t>>;
    struct Prediction {
        std::size_t row = SIZE_MAX;
        std::uint64_t value = 0;
        std::vector<std::uint64_t> values;
        std::vector<bool> valid;
    };
    std::map<Key, std::weak_ptr<Prediction>> entries;
};

// 引用编译后的程序。调用方负责按 path().lookback 处理块首的字面初值。
class NumericPlan {
    friend class Lowering;
    enum class Adjustment { Add, Subtract, ReverseSubtract };
    struct Step {
        Adjustment op;
        Operand prediction;
        std::shared_ptr<SharedPredictions::Prediction> shared{};
    };

    const ProgramIR* program_;
    detail::PathChoices choices_;
    TargetPath path_;
    Operand residual_;
    std::vector<Step> steps_;

    NumericPlan(const ProgramIR& program, const TargetIR& target, std::span<const Choice> choices);
    bool ends_with_delta() const;
    std::int64_t parameter(Operand ref, const BlockParameters& parameters) const;
    std::int64_t run(std::int64_t input, std::size_t row, const ColumnReader& read,
                     const BlockParameters& parameters, bool inverse) const;

public:
    NumericPlan(const ProgramIR& program, ColumnId column, std::span<const Choice> choices = {});
    NumericPlan(const ProgramIR&&, ColumnId, std::span<const Choice> = {}) = delete;

    const TargetPath& path() const { return path_; }
    Operand residual() const { return residual_; }
    bool is_direct() const { return steps_.empty(); }
    bool is_delta() const { return steps_.size() == 1 && ends_with_delta(); }
    BlockParameters bind(std::size_t rows, const ColumnReader& read,
                         const std::map<std::string, std::int64_t>& overrides) const;
    void share_predictions(SharedPredictions& cache, const BlockParameters& parameters, std::size_t rows = 0);
    // 参数以当前目标的槽编号绑定。未绑定的常量参数使用其 DSL 定义。
    std::int64_t encode(std::int64_t value, std::size_t row, const ColumnReader& read,
                        const BlockParameters& parameters = {}) const;
    std::int64_t decode(std::int64_t residual, std::size_t row, const ColumnReader& read,
                        const BlockParameters& parameters = {}) const;
};

}
