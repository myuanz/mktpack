#include "dsl_exec.hpp"
#include <algorithm>
#include <bit>
#include <set>
#include <type_traits>

namespace mktpack::dsl {

CandidateError::CandidateError(CandidateIssue reason, Position pos, const std::string& message)
    : std::runtime_error(std::to_string(pos.line) + ":" + std::to_string(pos.column) + " " + message),
      issue(reason), at(pos) {}

namespace {
using Wide = __int128;
using Bits = std::uint64_t;

[[noreturn]] void overflow(Position at) {
    throw CandidateError(CandidateIssue::MathOverflow, at, "超出定点表达式的数学计算范围");
}

template<class Number>
Number add(Number a, Number b, Position at) {
    if constexpr (std::is_same_v<Number, Bits>) {
        return a + b;
    } else {
        Number result;
        if (__builtin_add_overflow(a, b, &result)) overflow(at);
        return result;
    }
}

template<class Number>
Number subtract(Number a, Number b, Position at) {
    if constexpr (std::is_same_v<Number, Bits>) {
        return a - b;
    } else {
        Number result;
        if (__builtin_sub_overflow(a, b, &result)) overflow(at);
        return result;
    }
}

template<class Number>
Number multiply(Number a, Number b, Position at) {
    if constexpr (std::is_same_v<Number, Bits>) {
        return a * b;
    } else {
        Number result;
        if (__builtin_mul_overflow(a, b, &result)) overflow(at);
        return result;
    }
}

template<class Number>
Number upscale(Number value, std::size_t from, std::size_t to, Position at) {
    for (; from < to && value; ++from) value = multiply(value, Number(10), at);
    return value;
}

Wide downscale(Wide value, std::size_t from, std::size_t to) {
    for (; from > to && value; --from) value /= 10;
    return value;
}

const TargetIR& lookup_target(const ProgramIR& program, ColumnId column) {
    auto target = std::find_if(program.targets.begin(), program.targets.end(),
                               [column](const auto& item) { return item.column == column; });
    if (target == program.targets.end()) throw CompileError({}, "未知编码目标");
    return *target;
}

Operand peel(const ProgramIR& program, const detail::PathChoices& choices, Operand ref) {
    for (;;) {
        const auto& n = program.nodes[ref.node];
        switch (n.op) {
            case Op::Smallest:
                ref = choices.require(ref);
                break;
            case Op::Gcd:
            case Op::Zigzag:
            case Op::Sparse:
            case Op::Bitplane:
            case Op::Byteplane:
            case Op::Zstd:
                ref = n.args.front();
                break;
            default:
                return ref;
        }
    }
}

class CurrentTarget {
    const ProgramIR& program;
    const detail::PathChoices& choices;
    ColumnId column;
    std::vector<std::optional<bool>> memo;

public:
    CurrentTarget(const ProgramIR& ir, const detail::PathChoices& selected, ColumnId target)
        : program(ir), choices(selected), column(target), memo(ir.nodes.size()) {}

    bool contains(Operand ref) {
        auto& found = memo[ref.node];
        if (found) return *found;
        const auto& n = program.nodes[ref.node];
        switch (n.op) {
            case Op::Column:
                found = n.column == column;
                break;
            case Op::History:
            case Op::Parameter:
                found = false;
                break;
            case Op::Smallest:
                found = contains(choices.require(ref));
                break;
            default:
                found = std::any_of(n.args.begin(), n.args.end(), [&](auto arg) { return contains(arg); });
                break;
        }
        return *found;
    }
};

std::int64_t parameter_value(const ProgramIR& program, Operand ref, const BlockParameters& parameters) {
    if (auto it = parameters.find(ref.node); it != parameters.end()) return it->second;
    const auto& n = program.nodes[ref.node];
    if (!n.args.empty()) {
        const auto& definition = program.nodes[n.args.front().node];
        if (definition.op == Op::Literal) return definition.literal;
    }
    throw CompileError(ref.at, "缺少块参数 @" + n.parameter);
}

class Evaluator {
    const ProgramIR& program;
    const detail::PathChoices& choices;
    std::size_t row;
    const ColumnReader& read;
    const BlockParameters& parameters;

    const Node& node(Operand ref) const { return program.nodes[ref.node]; }
    std::size_t scale(Operand ref) const { return node(ref).type.scale; }

    Wide quotient(Operand ref, std::size_t result_scale, std::size_t history) const {
        const auto& n = node(ref);
        const auto numerator = n.args.front();
        const auto divisor = node(n.args[1]).literal;
        const auto value = eval<Wide>(numerator, history);
        const auto input_scale = scale(numerator);
        // 除数在类型检查时已确认为正整数。连续向零截断等于一次降尺度取商。
        if (result_scale <= input_scale) return downscale(value / divisor, input_scale, result_scale);
        return upscale(value, input_scale, result_scale, ref.at) / divisor;
    }

    template<class Number>
    Number eval(Operand ref, std::size_t history, std::size_t element = 0) const {
        const auto& n = node(ref);
        switch (n.op) {
            case Op::Literal:
                return static_cast<Number>(n.literal);
            case Op::Column:
                return static_cast<Number>(read(n.column, row - history));
            case Op::Parameter:
                return static_cast<Number>(parameter_value(program, ref, parameters));
            case Op::History:
                return eval<Number>(n.args.front(), history + 1, element);
            case Op::Vector:
                return eval<Number>(n.args[element], history);
            case Op::Negate:
                return subtract(Number(0), eval<Number>(n.args.front(), history), ref.at);
            case Op::Add:
            case Op::Subtract: {
                const auto a = aligned<Number>(n.args[0], n.type.scale, history);
                const auto b = aligned<Number>(n.args[1], n.type.scale, history);
                return n.op == Op::Add ? add(a, b, ref.at) : subtract(a, b, ref.at);
            }
            case Op::Multiply: {
                const auto a = eval<Number>(n.args[0], history);
                const auto b = eval<Number>(n.args[1], history);
                return multiply(a, b, ref.at);
            }
            case Op::Divide:
                return static_cast<Number>(quotient(ref, n.type.scale, history));
            case Op::Min:
            case Op::Max: {
                const auto a = aligned<Wide>(n.args[0], n.type.scale, history);
                const auto b = aligned<Wide>(n.args[1], n.type.scale, history);
                return static_cast<Number>(n.op == Op::Min ? std::min(a, b) : std::max(a, b));
            }
            case Op::Trunc: {
                auto arg = n.args.front();
                auto selected = arg;
                // 别名共享同一节点。已选分支也可以直接给出取商节点。
                while (node(selected).op == Op::Smallest) selected = choices.require(selected);
                if (node(selected).op == Op::Divide)
                    return static_cast<Number>(quotient(selected, n.type.scale, history));
                auto from = scale(arg);
                if (n.type.scale >= from) return aligned<Number>(arg, n.type.scale, history);
                return static_cast<Number>(downscale(eval<Wide>(arg, history), from, n.type.scale));
            }
            case Op::Find:
            case Op::FindNonzero: {
                const auto keys = n.args[0];
                const auto sought = n.args[1];
                const auto key = eval<Wide>(sought, history);
                if (n.op == Op::FindNonzero && !key) return static_cast<Number>(-1);
                const auto common = std::max(scale(keys), scale(sought));
                const auto wanted = upscale(key, scale(sought), common, sought.at);
                for (std::size_t i = 0; i < node(keys).type.extent; ++i)
                    if (aligned<Wide>(keys, common, history, i) == wanted) return static_cast<Number>(i);
                return static_cast<Number>(-1);
            }
            case Op::Get: {
                const auto values = n.args[0];
                const auto index = eval<Wide>(n.args[1], history);
                if (index < 0 || index >= Wide(node(values).type.extent))
                    return aligned<Number>(n.args[2], n.type.scale, history);
                return eval<Number>(values, history, static_cast<std::size_t>(index));
            }
            case Op::Round: {
                const auto arg = n.args.front();
                const auto value = eval<Wide>(arg, history);
                if (!scale(arg)) return static_cast<Number>(value);
                const auto digits = downscale(value, scale(arg), 1);
                const auto fraction = digits % 10;
                return static_cast<Number>(digits / 10 + (fraction >= 5) - (fraction <= -5));
            }
            case Op::Smallest:
                return aligned<Number>(choices.require(ref), n.type.scale, history);
            default:
                throw std::logic_error("数值计划含非行内操作");
        }
    }

public:
    Evaluator(const ProgramIR& ir, const detail::PathChoices& selected, std::size_t index,
              const ColumnReader& reader, const BlockParameters& bound)
        : program(ir), choices(selected), row(index), read(reader), parameters(bound) {}

    template<class Number>
    Number aligned(Operand ref, std::size_t result_scale, std::size_t history = 0, std::size_t element = 0) const {
        return upscale(eval<Number>(ref, history, element), scale(ref), result_scale, ref.at);
    }

    std::int64_t positive_ratio(Operand numerator, Operand denominator) const {
        const auto a = eval<Wide>(numerator, 0);
        const auto b = eval<Wide>(denominator, 0);
        if (a <= 0 || b <= 0) return 0;
        auto quotient = a / b;
        if (scale(numerator) > scale(denominator)) {
            const auto tenths = downscale(quotient, scale(numerator), scale(denominator) + 1);
            quotient = tenths / 10 + (tenths % 10 >= 5);
        } else {
            auto remainder = a % b;
            // 逐位取商，余数用无符号数累加，避免放大分子或余数时溢出。
            for (auto i = scale(numerator); i < scale(denominator); ++i) {
                if (quotient > INT64_MAX) return 0;
                quotient *= 10;
                unsigned __int128 next = 0;
                for (int j = 0; j < 10; ++j) {
                    next += remainder;
                    if (next >= static_cast<unsigned __int128>(b)) {
                        next -= b;
                        ++quotient;
                    }
                }
                remainder = next;
            }
            if (quotient > INT64_MAX) return 0;
            quotient += remainder >= b - remainder;
        }
        return quotient <= INT64_MAX ? std::int64_t(quotient) : 0;
    }
};
}

NumericPlan::NumericPlan(const ProgramIR& program, ColumnId column, std::span<const Choice> choices)
    : NumericPlan(program, lookup_target(program, column), choices) {}

NumericPlan::NumericPlan(const ProgramIR& program, const TargetIR& target, std::span<const Choice> choices)
    : program_(&program), choices_(program, target.at, choices),
      path_(detail::target_path(program, target, choices_)), residual_(peel(program, choices_, target.result)) {
    CurrentTarget current(program, choices_, target.column);
    if (!current.contains(residual_))
        throw CandidateError(CandidateIssue::NotInvertible, residual_.at, "残差缺少当前行目标");

    const auto scale = program.columns[target.column].type.scale;
    auto ref = residual_;
    for (;;) {
        const auto& n = program.nodes[ref.node];
        if (n.type.scale != scale)
            throw CandidateError(CandidateIssue::NotInvertible, ref.at, "当前行目标须保持列尺度");
        if (n.op == Op::Column) break;
        if (n.op == Op::Smallest) {
            ref = choices_.require(ref);
            continue;
        }
        if (n.op != Op::Add && n.op != Op::Subtract)
            throw CandidateError(CandidateIssue::NotInvertible, n.at, "当前行目标只能通过同尺度加减参与残差");

        const bool left = current.contains(n.args[0]);
        if (left && current.contains(n.args[1]))
            throw CandidateError(CandidateIssue::NotInvertible, n.args[1].at, "残差重复引用当前行目标");
        steps_.push_back({n.op == Op::Add ? Adjustment::Add :
                          left ? Adjustment::Subtract : Adjustment::ReverseSubtract, n.args[left ? 1 : 0]});
        ref = n.args[left ? 0 : 1];
    }
}

bool NumericPlan::is_delta() const {
    if (steps_.size() != 1 || steps_.front().op != Adjustment::Subtract) return false;
    const auto& prediction = program_->nodes[peel(*program_, choices_, steps_.front().prediction).node];
    if (prediction.op != Op::History) return false;
    const auto& input = program_->nodes[peel(*program_, choices_, prediction.args.front()).node];
    return input.op == Op::Column && input.column == path_.column;
}

bool NumericPlan::shares_prediction() const {
    return std::any_of(steps_.begin(), steps_.end(), [](const auto& step) { return bool(step.shared); });
}

std::int64_t NumericPlan::parameter(Operand ref, const BlockParameters& parameters) const {
    return parameter_value(*program_, ref, parameters);
}

BlockParameters NumericPlan::bind(std::size_t rows, const ColumnReader& read,
                                  const std::map<std::string, std::int64_t>& overrides) const {
    const auto& nodes = program_->nodes;
    BlockParameters values;
    auto resolve = [&](auto&& self, NodeId id) -> void {
        if (values.contains(id)) return;
        const auto& node = nodes[id];
        if (auto it = overrides.find(node.parameter); it != overrides.end()) {
            values[id] = it->second;
            return;
        }
        if (node.args.empty()) throw CandidateError(CandidateIssue::MissingParameter, node.at, "缺少块参数 @" + node.parameter);
        const auto definition = node.args.front();
        const auto& median = nodes[definition.node];
        if (median.op == Op::Literal) return;
        const auto& round = nodes[median.args.front().node];
        const auto& ratio = nodes[round.args.front().node];
        const auto path = detail::target_path(*program_, {path_.column, node.at, definition}, choices_);
        for (const auto parameter : path.parameters) self(self, parameter);
        std::vector<std::int64_t> samples;
        for (auto row = path.lookback; row < rows && samples.size() < 1024; ++row) {
            try {
                const Evaluator eval(*program_, choices_, row, read, values);
                const auto sample = eval.positive_ratio(ratio.args[0], ratio.args[1]);
                if (sample) samples.push_back(sample);
            } catch (const CandidateError& error) {
                if (error.issue != CandidateIssue::MathOverflow) throw;
            }
        }
        const auto mid = samples.begin() + samples.size() / 2;
        if (!samples.empty()) std::nth_element(samples.begin(), mid, samples.end());
        values[id] = samples.empty() ? 1 : *mid;
    };
    for (auto id : path_.parameters) resolve(resolve, id);
    return values;
}

void NumericPlan::share_predictions(SharedPredictions& cache, const BlockParameters& parameters,
                                    std::size_t write_rows) {
    const auto& nodes = program_->nodes;
    const auto scale = program_->columns[path_.column].type.scale;
    for (auto& step : steps_) {
        auto root = step.prediction;
        std::size_t history = 0;
        while (nodes[root.node].op == Op::History || nodes[root.node].op == Op::Smallest) {
            if (nodes[root.node].op == Op::History) {
                ++history;
                root = nodes[root.node].args.front();
            } else root = choices_.require(root);
        }
        if (!nodes[root.node].shared) continue;

        // 只比较预测内部选中的分支与参数。估计式、目标的其余步骤和物理排列均无关。
        std::vector<std::int64_t> bindings;
        std::set<NodeId> visited;
        auto collect = [&](auto&& self, Operand ref) -> void {
            if (!visited.insert(ref.node).second) return;
            const auto& n = nodes[ref.node];
            if (n.op == Op::Parameter) {
                bindings.push_back(parameter(ref, parameters));
            } else if (n.op == Op::Smallest) {
                const auto chosen = choices_.require(ref);
                bindings.push_back(chosen.node);
                self(self, chosen);
            } else for (auto arg : n.args) self(self, arg);
        };
        collect(collect, root);
        auto& entry = cache.entries[{program_, root.node, history, scale, std::move(bindings)}];
        step.shared = entry.lock();
        if (!step.shared) {
            step.shared = std::make_shared<SharedPredictions::Prediction>();
            step.shared->values.resize(write_rows);
            step.shared->valid.resize(write_rows);
            entry = step.shared;
        }
    }
}

std::int64_t NumericPlan::run(std::int64_t input, std::size_t row, const ColumnReader& read,
                              const BlockParameters& parameters, bool inverse) const {
    if (row < path_.lookback) throw std::invalid_argument("当前行需要块首初值");
    const auto scale = program_->columns[path_.column].type.scale;
    const Evaluator eval(*program_, choices_, row, read, parameters);
    auto value = static_cast<Bits>(input);
    auto predict = [&](const Step& step) {
        if (!step.shared) return eval.aligned<Bits>(step.prediction, scale);
        auto& cached = *step.shared;
        if (row >= cached.values.size()) {
            if (cached.row != row) {
                cached.value = eval.aligned<Bits>(step.prediction, scale);
                cached.row = row;
            }
            return cached.value;
        }
        if (!cached.valid[row]) {
            cached.values[row] = eval.aligned<Bits>(step.prediction, scale);
            cached.valid[row] = true;
        }
        return cached.values[row];
    };
    auto apply = [&](const Step& step) {
        const auto p = predict(step);
        switch (step.op) {
            case Adjustment::Add: value = inverse ? value - p : value + p; break;
            case Adjustment::Subtract: value = inverse ? value + p : value - p; break;
            case Adjustment::ReverseSubtract: value = p - value; break;
        }
    };
    if (inverse) {
        for (const auto& step : steps_) apply(step);
    } else {
        for (auto it = steps_.rbegin(); it != steps_.rend(); ++it) apply(*it);
    }
    return std::bit_cast<std::int64_t>(value);
}

std::int64_t NumericPlan::encode(std::int64_t value, std::size_t row, const ColumnReader& read,
                                  const BlockParameters& parameters) const {
    return run(value, row, read, parameters, false);
}

std::int64_t NumericPlan::decode(std::int64_t residual, std::size_t row, const ColumnReader& read,
                                  const BlockParameters& parameters) const {
    return run(residual, row, read, parameters, true);
}

}
