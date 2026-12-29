#include "dsl_exec.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <limits>

namespace {
using namespace mktpack::dsl;
using Values = std::vector<std::int64_t>;
using Columns = std::vector<Values>;
using Bits = std::uint64_t;
using Wide = __int128;

constexpr ValueType integer{ValueKind::Integer};
constexpr ValueType real2{ValueKind::Real, 2};
constexpr ValueType real3{ValueKind::Real, 3};
constexpr ValueType real18{ValueKind::Real, 18};
constexpr ValueType timestamp{ValueKind::Timestamp};
constexpr auto low = std::numeric_limits<std::int64_t>::min();
constexpr auto high = std::numeric_limits<std::int64_t>::max();

std::int64_t signed_bits(Bits bits) { return std::bit_cast<std::int64_t>(bits); }

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

ProgramIR program(std::string_view source, std::initializer_list<InputColumn> columns) {
    return compile(parse("edition!(2026)\n" + std::string(source)), columns);
}

void round_trip(const NumericPlan& plan, const Columns& source, const Values& expected,
                const BlockParameters& parameters = {}) {
    const auto target = plan.path().column;
    const auto& input = source.at(target);
    const auto prefix = std::min(plan.path().lookback, input.size());
    expect(expected.size() == input.size() - prefix, "候选残差数量");
    Values recovered(input.begin(), input.begin() + prefix);
    for (auto row = prefix; row < input.size(); ++row) {
        const auto stored = plan.encode(input[row], row, [&](ColumnId col, auto index) {
            expect(col != target || index < row, "写入预测读取当前行目标");
            return source.at(col).at(index);
        }, parameters);
        expect(stored == expected[row - prefix], "正向公式与预期残差一致");
        const auto original = plan.decode(stored, row, [&](ColumnId col, auto index) {
            if (col == target) return recovered.at(index);
            return source.at(col).at(index);
        }, parameters);
        recovered.push_back(original);
    }
    expect(recovered == input, "恢复结果逐行与原值一致");
}

void exact_inverses() {
    const Columns x_and_p{{low, high, 0}, {high, low, -1}};
    auto forward = program("x { return x - p }", {{"x", integer}, {"p", integer}});
    auto reverse = program("x { return p - x }", {{"x", integer}, {"p", integer}});
    auto add = program("x { return p + x }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(forward, 0), x_and_p, {1, -1, 1});
    round_trip(NumericPlan(reverse, 0), x_and_p, {-1, 1, -1});
    round_trip(NumericPlan(add, 0), x_and_p, {-1, -1, -1});

    auto nested = program("x { return 5 - ((x - x') - p) + 2 }", {{"x", integer}, {"p", integer}});
    const NumericPlan nested_plan(nested, 0);
    expect(nested_plan.path().lookback == 1, "目标参照上一行");
    round_trip(nested_plan, x_and_p, {low + 8, signed_bits(Bits(high) + 6)});
    round_trip(nested_plan, {{}, {}}, {});
    round_trip(nested_plan, {{low}, {high}}, {});

    auto time = program("time { return time - time' }", {{"time", timestamp}});
    round_trip(NumericPlan(time, 0), {{low, high, high, 0}}, {-1, 0, -high});

    auto velocity = program("x { v = x - x' return v - v' }", {{"x", integer}});
    auto forecast = program("x { return x - (2*x' - x'') }", {{"x", integer}});
    const Columns values{{low, high, 7, low, 0, high, low}};
    Values expected;
    for (std::size_t i = 2; i < values[0].size(); ++i)
        expected.push_back(signed_bits(Bits(values[0][i]) - 2 * Bits(values[0][i - 1]) + Bits(values[0][i - 2])));
    const NumericPlan velocity_plan(velocity, 0);
    expect(velocity_plan.path().lookback == 2, "历史作用于差分表达式");
    round_trip(velocity_plan, values, expected);
    round_trip(NumericPlan(forecast, 0), values, expected);
}

void fixed_point() {
    auto direct = program("x { return x - trunc(3/2,2) - trunc(-3/2,2) }", {{"x", real2}});
    round_trip(NumericPlan(direct, 0), {{low, -200, high}}, {low, -200, high});
    auto quotient = program("q = -3/2 x { return x - trunc(q,2) }", {{"x", real2}});
    round_trip(NumericPlan(quotient, 0), {{0, 800}}, {150, 950});
    auto embedded = program("x { return x - trunc(-3/2 + -3/2,2) }", {{"x", real2}});
    round_trip(NumericPlan(embedded, 0), {{0}}, {200});
    auto price = program("x { return x - trunc(p,2) - 1 }", {{"x", real2}, {"p", real3}});
    round_trip(NumericPlan(price, 0), {{0, 100, 2}, {-1299, -9, 719}}, {29, 0, -169});
    auto default_scale = program("x { return x - p/2 - trunc(p/2,1) }", {{"x", real2}, {"p", real2}});
    round_trip(NumericPlan(default_scale, 0), {{0, 0}, {-125, 119}}, {122, -109});
    auto amount = program("x { return x - trunc(p*p,18) }", {{"x", real18}, {"p", real18}});
    const auto wide_product = Wide(low) * low / 1000000000000000000LL;
    round_trip(NumericPlan(amount, 0), {{0}, {low}}, {signed_bits(Bits(0) - Bits(wide_product))});
    auto rounding = program("x { return x - round(p) }", {{"x", integer}, {"p", real2}});
    round_trip(NumericPlan(rounding, 0), {{0, 0, 0, 0}, {-150, 150, -149, 149}}, {2, -2, 1, -1});
    auto zero_scale = program("x { return x - trunc(trunc(0,1000000000000),0) }", {{"x", integer}});
    round_trip(NumericPlan(zero_scale, 0), {{low}}, {low});
    auto huge_scale = program("x { return x - trunc(trunc(1,1000000000000),0) }", {{"x", integer}});
    try {
        NumericPlan(huge_scale, 0).encode(0, 0, {});
        throw std::runtime_error("数学升尺度应报告溢出");
    } catch (const CandidateError& error) {
        expect(error.issue == CandidateIssue::MathOverflow, "极大尺度超出数学范围");
    }
}

void mathematical_consumers() {
    auto largest = program("x { return x - max(p+p,1) }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(largest, 0), {{0, 0}, {high, low}}, {2, -1});
    auto least = program("x { return x - min(p+p,-1) }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(least, 0), {{0, 0}, {high, low}}, {1, 0});
    auto extreme_quotient = program("x { return x - trunc((p*3)/3,0) }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(extreme_quotient, 0), {{0, 0}, {high, low}}, {-high, low});
    auto signed_limit = program("x { return x - ((p*p)*-2)/3 }", {{"x", integer}, {"p", integer}});
    const auto limit = Wide(low) * low * -2;
    round_trip(NumericPlan(signed_limit, 0), {{0}, {low}}, {signed_bits(Bits(0) - Bits(limit / 3))});
    auto modular = program("x { return x - p*p*p }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(modular, 0), {{0, 0}, {high, low}}, {signed_bits(Bits(0) - Bits(high) * Bits(high) * Bits(high)), 0});
    for (const auto* source : {"x { return x - (p*p*-2 + -1)/3 }",
                              "x { return x - (0 - p*p*-2)/3 }"}) {
        auto invalid = program(source, {{"x", integer}, {"p", integer}});
        try {
            NumericPlan(invalid, 0).encode(0, 0, [](auto, auto) { return low; });
            throw std::runtime_error("数学加减超出 128 位范围");
        } catch (const CandidateError& error) {
            expect(error.issue == CandidateIssue::MathOverflow, "报告数学加减溢出");
        }
    }
    auto indices = program("x { return x - get([9], p+p+k, 3) }",
                           {{"x", integer}, {"p", integer}, {"k", integer}});
    round_trip(NumericPlan(indices, 0), {{0, 0, 0, 0}, {high, low, 0, 0}, {2, 0, -1, 0}}, {-3, -3, -3, -9});
    auto positions = program("x { return x - find([p+p,-2,-2],-2) }", {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(positions, 0), {{0, 0}, {high, -1}}, {-1, 0});
    auto selected_value = program("x { return x - min(get([p+p],0,0),-1) }",
                                  {{"x", integer}, {"p", integer}});
    round_trip(NumericPlan(selected_value, 0), {{0}, {high}}, {1});
    auto nonzero = program("x { return x - find_nonzero([p+p+k,0],p+p+k) }",
                           {{"x", integer}, {"p", integer}, {"k", integer}});
    round_trip(NumericPlan(nonzero, 0), {{0, 0}, {high, 0}, {2, 0}}, {0, 1});
}

void vectors_and_parameters() {
    auto vector = program(R"(
        keys = [a,b]
        values = [x,y]
        x { return x - get(values',find_nonzero(keys',k),-1) }
    )", {{"x", real2}, {"y", real2}, {"a", real2}, {"b", real2}, {"k", real3}});
    round_trip(NumericPlan(vector, 0), {{100, 200, 300, 400, 500, 600},
        {900, 800, 700, 600, 500, 400}, {1, 0, 5, 4, 1, 1}, {1, 0, 6, 4, 9, 7},
        {0, 10, 0, 60, 11, 11}}, {100, 400, -300, 600, 700});

    auto lazy = program("x { return x - get([p,bad],find([p,bad],p),bad) }",
                        {{"x", integer}, {"p", integer}, {"bad", integer}});
    const NumericPlan lazy_plan(lazy, 0);
    expect(lazy_plan.encode(10, 0, [](auto col, auto) {
        expect(col == 1, "只读取首次匹配的键与对应的值");
        return 7;
    }) == 3, "延后读取其他向量元素与默认值");

    auto parameters = program(R"(
        dv = volume - volume'
        da = x - x'
        x {
            @fixed = -3
            @k = median(round(da/(price*dv)))
            return da - trunc(price*dv*(@k + @fixed'' + @external''),2)
        }
    )", {{"x", real2}, {"price", real2}, {"volume", integer}});
    const NumericPlan plan(parameters, 0);
    expect(plan.path().lookback == 1 && plan.path().parameters.size() == 3, "块参数不增加历史且不读取估计式");
    BlockParameters bound;
    for (auto slot : plan.path().parameters) {
        const auto& name = parameters.nodes[slot].parameter;
        if (name == "k") bound.emplace(slot, 5);
        if (name == "external") bound.emplace(slot, 1);
    }
    const Columns input{{110, 325, 500}, {120, 110, 127}, {0, 2, 3}};
    round_trip(plan, input, {-445, -206}, bound);
    auto invariants = program("x { @k=3 return x - @k'' - 5''' }", {{"x", integer}});
    const NumericPlan literal(invariants, 0);
    expect(literal.path().lookback == 0, "字面量和块参数在历史节点下保持不变");
    round_trip(literal, {{0, 10}}, {-8, 2});
    try {
        plan.encode(0, 1, [&](auto c, auto r) { return input.at(c).at(r); });
        throw std::runtime_error("缺少参数应报错");
    } catch (const CompileError& error) {
        expect(std::string_view(error.what()).find("缺少块参数") != std::string_view::npos, "区分缺参错误");
    }
}

void shared_predictions() {
    auto ir = program(R"(
        mid = minimize!(p,p') * @k + 1
        x { return x - mid }
        y { return mid - y }
        lag { return lag - mid' }
        scaled { return scaled - mid }
        {
            mid = p * @k + 4
            a { return a - mid }
            b { return b - mid }
        }
    )", {{"x", integer}, {"y", integer}, {"lag", integer}, {"scaled", real2},
         {"a", integer}, {"b", integer}, {"p", integer}});
    const auto choice = std::find_if(ir.nodes.begin(), ir.nodes.end(),
                                     [](const Node& n) { return n.op == Op::Minimize; }) - ir.nodes.begin();
    const std::array current{Choice{NodeId(choice), 0}}, previous{Choice{NodeId(choice), 1}};
    int reads = 0;
    const ColumnReader read = [&](ColumnId col, std::size_t row) {
        expect(col == 6, "共享预测只读 p");
        ++reads;
        return std::int64_t(row + 2);
    };
    for (auto rows : {0, 6}) {
        SharedPredictions cache;
        NumericPlan x(ir, 0, current), y(ir, 1, current), lag(ir, 2, current), scaled(ir, 3, current);
        NumericPlan other_branch(ir, 1, previous), other_value(ir, 1, current), a(ir, 4), b(ir, 5);
        const auto slot = x.path().parameters.front();
        const BlockParameters k{{slot, 2}}, three{{slot, 3}};
        for (auto plan : {&x, &y, &lag, &scaled, &other_branch, &a, &b}) plan->share_predictions(cache, k, rows);
        other_value.share_predictions(cache, three, rows);
        reads = 0;
        if (!rows) {
            expect(x.decode(11, 2, read, k) == 20 && y.decode(-11, 2, read, k) == 20 && reads == 1,
                   "同行逆运算共用一次预测");
            expect(y.decode(-9, 3, read, k) == 20 && x.decode(9, 3, read, k) == 20 && reads == 2,
                   "换行后重新计算，目标顺序任意");
        } else {
            for (auto row : {2, 5}) x.encode(20, row, read, k);
            for (int row = 0; row < rows; ++row)
                expect(y.encode(20, row, read, k) == row * 2 - 15, "写入复用按原行号定位");
            expect(reads == rows, "抽样和全块只读各行一次");
        }
        expect(x.encode(20, 2, read, k) == 11 && y.encode(20, 2, read, k) == -11, "正反方向的预测符号");
        const auto before = reads;
        expect(lag.encode(20, 2, read, k) == 13 && scaled.encode(20, 2, read, k) == -880, "历史和目标尺度隔离");
        expect(other_branch.encode(20, 2, read, k) == -13 && other_value.encode(20, 2, read, three) == -7,
               "预测内部候选和实际参数隔离");
        expect(a.encode(20, 2, read, k) == 8 && b.encode(20, 2, read, k) == 8 && reads == before + 5,
               "同名预测只在各自作用域内复用");
    }
}

void selections_and_diagnostics() {
    auto ir = program(R"(
        x { return adaptive(x, x - (p*p*p)/3) }
        y { return minimize!(y, y') }
    )", {{"x", integer}, {"p", integer}, {"y", integer}});
    auto zstd = ir.targets[0].result.node;
    auto arrangement = ir.nodes[zstd].args[0].node;
    auto sparse = ir.nodes[arrangement].args[0].node;
    auto zigzag = ir.nodes[sparse].args[0].node;
    auto gcd = ir.nodes[zigzag].args[0].node;
    auto numbers = ir.nodes[gcd].args[0].node;

    std::array choices{Choice{arrangement, 0}, Choice{numbers, 1}};
    const NumericPlan delta(ir, 0, choices);
    expect(delta.is_delta() && delta.path().lookback == 1, "差分稀疏排列沿用数值计划");
    choices[1].index = 0;
    const NumericPlan overflowing(ir, 0, choices);
    try {
        overflowing.encode(42, 0, [](auto, auto) { return high; });
        throw std::runtime_error("应报告 checked 乘法溢出");
    } catch (const CandidateError& error) {
        expect(error.issue == CandidateIssue::MathOverflow && error.at.line == 3, "溢出候选的算式位置");
    }
    choices[1].index = 2;
    const NumericPlan bare(ir, 0, choices);
    expect(bare.path().dependencies.empty(), "数值直选无预测依赖");
    expect(bare.encode(low, 0, {}) == low && bare.decode(high, 0, {}) == high, "直接候选跳过其他分支");
    choices[1].index = 3;
    try {
        NumericPlan(ir, 0, choices);
        throw std::runtime_error("无效编号应报错");
    } catch (const CompileError& error) {
        expect(error.at.line == 3, "选择错误保留候选位置");
    }

    auto choose = program(R"(
        h = minimize!(3/2, p)
        x { return x - trunc(h,2) }
    )", {{"x", real2}, {"p", real3}});
    const auto trunc = choose.nodes[choose.targets[0].result.node].args[1].node;
    const auto h = choose.nodes[trunc].args[0].node;
    const std::array first{Choice{h, 0}};
    round_trip(NumericPlan(choose, 0, first), {{0}, {}}, {-150});
    auto align_branch = program("x { return x - minimize!(1,p) }", {{"x", real2}, {"p", real2}});
    const auto branch = align_branch.nodes[align_branch.targets[0].result.node].args[1].node;
    const std::array smaller_scale{Choice{branch, 0}};
    round_trip(NumericPlan(align_branch, 0, smaller_scale), {{0}, {}}, {-100});

    auto shared = program("t=minimize!(x*x,x) x { return t }", {{"x", integer}});
    const auto target = shared.targets[0].result.node;
    std::array alternative{Choice{target, 0}};
    try {
        NumericPlan(shared, 0, alternative);
        throw std::runtime_error("选中的自乘候选不可逆");
    } catch (const CandidateError& error) {
        expect(error.issue == CandidateIssue::NotInvertible && error.at.column == 14, "自乘操作的位置");
    }
    alternative[0].index = 1;
    round_trip(NumericPlan(shared, 0, alternative), {{low, high}}, {low, high});

    for (const auto* source : {"v = x - 1 x { return v + v }", "x { return x' }",
                              "x { return trunc(x,0) }", "x { return x/2 }",
                              "x { return get([x],0,1) }", "x { return -x }"}) {
        auto invalid = program(source, {{"x", integer}});
        try {
            NumericPlan(invalid, 0);
            throw std::runtime_error("公式应判为不可逆");
        } catch (const CandidateError& error) {
            expect(error.issue == CandidateIssue::NotInvertible, "报告结构性不可逆");
        }
    }
}
}

int main() {
    exact_inverses();
    fixed_point();
    mathematical_consumers();
    vectors_and_parameters();
    shared_predictions();
    selections_and_diagnostics();
}
