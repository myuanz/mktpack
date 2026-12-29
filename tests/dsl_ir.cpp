#include "dsl_ir.hpp"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>

namespace {
using namespace mktpack::dsl;
using Kind = ValueKind;

constexpr ValueType integer{Kind::Integer};
constexpr ValueType real2{Kind::Real, 2};
constexpr ValueType timestamp{Kind::Timestamp};

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

ProgramIR program(std::string_view source, std::initializer_list<InputColumn> columns) {
    return compile(parse("edition!(2026)\n" + std::string(source)), columns);
}

void dependencies(const TargetPath& path, std::initializer_list<std::pair<ColumnId, std::size_t>> expected) {
    expect(path.dependencies.size() == expected.size(), "依赖数量");
    auto it = path.dependencies.begin();
    for (auto [col, lookback] : expected) {
        expect(it->column == col && it->lookback == lookback, "依赖列和历史偏移");
        ++it;
    }
}

const Node& node(const ProgramIR& ir, Operand ref) { return ir.nodes.at(ref.node); }

void reject(std::string_view source, std::initializer_list<InputColumn> columns, std::string_view message,
            std::size_t line = 0, std::size_t column = 0) {
    try {
        program(source, columns);
    } catch (const CompileError& error) {
        if (std::string_view(error.what()).find(message) != std::string_view::npos &&
            (!line || error.at.line == line + 1) && (!column || error.at.column == column)) return;
        throw;
    }
    throw std::runtime_error("未拒绝错误程序 " + std::string(source));
}

void sharing_and_order() {
    constexpr auto body = R"(
{
    last { return last - mid }
    mid = trunc((bid + ask) / half, 2)
    other { return other - mid }
    half = 2
}
)";
    auto ir = program(body, {{"last", real2}, {"other", real2}, {"bid", integer}, {"ask", integer}});
    const auto& last = node(ir, ir.targets.at(0).result);
    const auto& other = node(ir, ir.targets.at(1).result);
    auto mid = last.args.at(1);
    expect(mid.node == other.args.at(1).node, "共享具名定义");
    expect(mid.at.line == 4 && other.args[1].at.line == 6, "独立保留引用位置");
    expect(node(ir, mid).op == Op::Trunc && node(ir, mid).type == real2 &&
           node(ir, mid).at.line == 5, "前向定义的位置和类型");
    const auto& divide = node(ir, node(ir, mid).args.at(0));
    expect(divide.op == Op::Divide && divide.args.size() == 2 && divide.type == integer,
           "显式截断可指定更高的商尺度，除法保留原操作数");
    auto paths = select_paths(ir);
    expect(paths[0].uses_current_target && paths[1].uses_current_target, "仅标记当前目标");
    dependencies(paths[0], {{2, 0}, {3, 0}});
    dependencies(paths[1], {{2, 0}, {3, 0}});
    auto reordered = program(R"(
        {
            half = 2
            mid = trunc((bid + ask) / half, 2)
            other { return other - mid }
            last { return last - mid }
        }
    )", {{"last", real2}, {"other", real2}, {"bid", integer}, {"ask", integer}});
    const auto reverse = select_paths(reordered);
    expect(reverse[0].column == paths[1].column && reverse[1].column == paths[0].column, "目标保留源码顺序");
    dependencies(reverse[0], {{2, 0}, {3, 0}});
    dependencies(reverse[1], {{2, 0}, {3, 0}});
    auto rebound = program(body, {{"ask", integer}, {"bid", integer}, {"other", real2}, {"last", real2}});
    const auto rebound_paths = select_paths(rebound);
    expect(rebound_paths[0].column == 3 && rebound_paths[1].column == 2, "重新绑定采用当前 schema 的列编号");
    dependencies(rebound_paths[0], {{0, 0}, {1, 0}});
    dependencies(rebound_paths[1], {{0, 0}, {1, 0}});
}

void lexical_strategies_and_history() {
    auto ir = program(R"(
        shift(price) { return max(price', base) }
        base = ref
        price {
            base = distractor
            ref = distractor
            velocity = price - price'
            return velocity - velocity' - shift(price')
        }
        next { return next - price }
    )", {{"price", integer}, {"next", integer}, {"ref", integer}, {"distractor", integer}});
    auto paths = select_paths(ir);
    expect(paths[0].lookback == 2 && paths[0].uses_current_target, "目标差分、形参历史叠加");
    dependencies(paths[0], {{0, 1}, {0, 2}, {2, 0}});
    dependencies(paths[1], {{0, 0}});
    const auto& result = node(ir, ir.targets[0].result);
    const auto& diff = node(ir, result.args.at(0));
    auto history = node(ir, diff.args.at(1));
    expect(history.op == Op::History && diff.args.at(0).node == history.args.at(0).node,
           "历史共享复合表达式");
    auto scoped = program(R"(
        base = outside
        strategy(param) { return param - base }
        {
            base = inside
            x { return strategy(x) }
        }
        y { return y - x' }
    )", {{"x", integer}, {"y", integer}, {"outside", integer}, {"inside", integer}});
    auto scoped_paths = select_paths(scoped);
    dependencies(scoped_paths[0], {{2, 0}});
    dependencies(scoped_paths[1], {{0, 1}});
    auto invariant = program("x { @k = 1 return x - @k'' + 2' }", {{"x", integer}});
    const auto invariant_path = select_paths(invariant).front();
    expect(invariant_path.lookback == 0 && invariant_path.parameters.size() == 1,
           "历史引用字面量和块参数不增加回看深度");
}

void timestamps_and_scale() {
    auto ir = program(R"(
        col time: timestamp
        col value: real(18)
        col count: integer
        time { return adaptive(time, time - time') }
        value {
            product = value' * value''
            forecast = trunc(product, 18)
            return value - forecast
        }
        count { return count - -9223372036854775808 }
    )", {{"time", timestamp}, {"value", {Kind::Real, 18}}, {"count", integer}});
    const auto& value = node(ir, ir.targets[1].result);
    expect(value.type == ValueType{Kind::Real, 18}, "候选列尺度");
    const auto& trunc = node(ir, value.args.at(1));
    expect(node(ir, trunc.args.at(0)).type == ValueType{Kind::Real, 36}, "中间乘积保留完整尺度");
    expect(node(ir, node(ir, ir.targets[2].result).args.at(1)).literal ==
           std::numeric_limits<std::int64_t>::min(), "有符号整数下界");
    const auto layout = node(ir, ir.targets[0].result).args.at(0);
    const auto zigzag = node(ir, node(ir, layout).args.at(0)).args.at(0);
    const auto numeric = node(ir, node(ir, zigzag).args.at(0)).args.at(0);
    std::array selected{TargetSelection{0, {{layout.node, 0}, {numeric.node, 1}}}};
    auto paths = select_paths(ir, selected);
    dependencies(paths[0], {{0, 1}});
    expect(paths[0].lookback == 1, "时间戳稀疏差分只需一个初值");
    dependencies(paths[1], {{1, 1}, {1, 2}});
}

void block_parameters_and_adaptive() {
    auto ir = program(R"(
        vol = volume - volume'
        amount_delta = amount - amount'
        amount {
            @k = median(round(amount_delta / (price * vol)))
            forecast = trunc(price * vol * @k, 2)
            return adaptive(amount, amount_delta - forecast)
        }
        other {
            @k = 3
            return other - max(other', @k + @external)
        }
        extra { return extra - @external }
    )", {{"amount", real2}, {"other", integer}, {"extra", integer}, {"price", real2}, {"volume", integer}});
    const auto root = ir.targets[0].result;
    const auto& zstd = node(ir, root);
    expect(zstd.op == Op::Zstd, "库策略返回压缩布局");
    const auto layout = zstd.args.at(0);
    const auto& layouts = node(ir, layout);
    expect(node(ir, layouts.args.at(0)).op == Op::Sparse && node(ir, layouts.args.at(1)).op == Op::Bitplane &&
           node(ir, layouts.args.at(2)).op == Op::Byteplane, "物理候选保持顺序");
    auto zigzag = node(ir, layouts.args.at(0)).args.at(0);
    expect(zigzag.node == node(ir, layouts.args.at(1)).args.at(0).node &&
           zigzag.node == node(ir, layouts.args.at(2)).args.at(0).node, "物理候选共享同一数值流");
    auto gcd = node(ir, zigzag).args.at(0);
    auto numeric = node(ir, gcd).args.at(0);
    const auto& numbers = node(ir, numeric);
    expect(numbers.op == Op::Minimize && numbers.args.size() == 3, "数值候选保持顺序");
    std::array selected{TargetSelection{0, {{layout.node, 0}, {numeric.node, 0}}}};
    auto paths = select_paths(ir, selected);
    dependencies(paths[0], {{0, 1}, {3, 0}, {4, 0}, {4, 1}});
    dependencies(paths[1], {{1, 1}});
    dependencies(paths[2], {});
    expect(paths[0].parameters.size() == 1 && paths[1].parameters.size() == 2 &&
           paths[2].parameters.size() == 1, "按实际路径登记块参数");
    auto first = paths[0].parameters.at(0);
    auto other = paths[1].parameters.at(0);
    auto external = paths[2].parameters.at(0);
    expect(ir.nodes[first].parameter == "k" && ir.nodes[other].parameter == "k" &&
           first != other && ir.nodes[external].args.empty(), "显式、估计及外供块参数槽");
    const auto& median = node(ir, ir.nodes[first].args.at(0));
    const auto& round = node(ir, median.args.at(0));
    const auto& ratio = node(ir, round.args.at(0));
    expect(median.op == Op::Median && round.op == Op::Round &&
           ratio.op == Op::Divide && ratio.type.kind == Kind::Quotient &&
           node(ir, ratio.args.at(0)).type == real2 && node(ir, ratio.args.at(1)).type == real2,
           "估计保留分子分母的原尺度");

    selected[0].choices[1].index = 2;
    paths = select_paths(ir, selected);
    expect(paths[0].dependencies.empty() && paths[0].parameters.empty() && paths[0].uses_current_target,
           "直选路径跳过估计和其他候选");
    selected[0].choices[1].index = 1;
    paths = select_paths(ir, selected);
    dependencies(paths[0], {{0, 1}});
    expect(paths[0].parameters.empty() && paths[0].uses_current_target, "稀疏一阶差分无需估计");
    auto separate = program("a { @k = median(round(b / count)) return a - @k }",
                            {{"a", integer}, {"b", integer}, {"count", integer}});
    const auto estimation_path = select_paths(separate).front();
    dependencies(estimation_path, {});
    expect(estimation_path.parameters.size() == 1, "估计只留下参数槽");
    auto local_override = program("x { return adaptive(x, x - y) } adaptive(x, residual) { return minimize!(residual, residual) }",
                                  {{"x", integer}, {"y", integer}});
    auto list = local_override.targets[0].result.node;
    expect(local_override.nodes[list].op == Op::Minimize &&
           local_override.nodes[list].args.at(0).node == local_override.nodes[list].args.at(1).node,
           "自定义策略覆盖库策略并保留重复候选");
    std::array override_choice{TargetSelection{0, {{list, 1}}}};
    dependencies(select_paths(local_override, override_choice)[0], {{1, 0}});
    auto named_column = program("\nadaptive { return adaptive(adaptive, adaptive-adaptive') }", {{"adaptive", integer}});
    const auto layout_root = named_column.targets.at(0).result;
    expect(node(named_column, layout_root).op == Op::Zstd &&
           node(named_column, layout_root).at.line == 3, "库策略和输入列同名，生成的节点保留调用位置");
    const auto planes = node(named_column, layout_root).args.at(0);
    const auto stream = node(named_column, node(named_column, planes).args.at(0)).args.at(0);
    const auto residuals = node(named_column, node(named_column, stream).args.at(0)).args.at(0);
    std::array direct{TargetSelection{0, {{planes.node, 0}, {residuals.node, 2}}}};
    dependencies(select_paths(named_column, direct)[0], {});
}

void vectors() {
    auto ir = program(R"(
        keys = [bid, ask]
        values = [size, other]
        slot = find_nonzero(keys', key)
        size { return size - get(values', slot, 0) }
        other { return other - get(values'', find(keys, bid), 0) }
    )", {{"size", real2}, {"other", real2}, {"bid", real2}, {"ask", real2}, {"key", {Kind::Real, 3}}});
    const auto paths = select_paths(ir);
    dependencies(paths[0], {{0, 1}, {1, 1}, {2, 1}, {3, 1}, {4, 0}});
    dependencies(paths[1], {{0, 2}, {1, 2}, {2, 0}, {3, 0}});
    expect(paths[0].lookback == 1 && paths[1].lookback == 2, "向量历史深度");
    const auto& get = node(ir, node(ir, ir.targets[0].result).args.at(1));
    expect(get.op == Op::Get && get.type == real2 && node(ir, get.args.at(0)).type == ValueType{Kind::Real, 2, 2},
           "向量长度、结果类型及默认值升尺度");
    const auto& find = node(ir, get.args.at(1));
    expect(find.op == Op::FindNonzero && find.type == integer && node(ir, find.args.at(1)).type.scale == 3,
           "查找键与向量元素可比较且保留原尺度");
}

void candidate_cycles() {
    auto ir = program(R"(
        shared = minimize!(a, b)
        a { return a - shared }
        b { return b - shared }
    )", {{"a", integer}, {"b", integer}});
    auto shared = node(ir, ir.targets[0].result).args.at(1).node;
    expect(shared == node(ir, ir.targets[1].result).args.at(1).node, "多个目标可共享候选表达式");
    std::array selected{TargetSelection{0, {{shared, 0}}}, TargetSelection{1, {{shared, 1}}}};
    auto paths = select_paths(ir, selected);
    dependencies(paths[0], {});
    dependencies(paths[1], {});
    selected[1].choices[0].index = 0;
    paths = select_paths(ir, selected);
    dependencies(paths[0], {});
    dependencies(paths[1], {{0, 0}});
    selected[0].choices[0].index = 1;
    try {
        select_paths(ir, selected);
        throw std::runtime_error("未拒绝联合候选成环");
    } catch (const CompileError& error) {
        expect(std::string_view(error.what()).find("a → b → a") != std::string_view::npos, "报告联合候选循环");
    }
    reject("a { return a - b } b { return b - a }", {{"a", integer}, {"b", integer}}, "同行依赖成环");
    auto history = program("a { return a-b } b { return b-a' }", {{"a", integer}, {"b", integer}});
    paths = select_paths(history);
    dependencies(paths[0], {{1, 0}});
    dependencies(paths[1], {{0, 1}});
    auto sparse = program("a { return sparse(zigzag(a)) } b { return b-a }", {{"a", integer}, {"b", integer}});
    paths = select_paths(sparse);
    dependencies(paths[0], {});
    dependencies(paths[1], {{0, 0}});
}

void diagnostics() {
    reject("col x: real(19)", {{"x", real2}}, "无效的列类型或尺度");
    reject("col x: real(3)", {{"x", real2}}, "与输入 schema");
    reject("col x: integer(0)", {{"x", integer}}, "无效的列类型或尺度");
    reject("col x: integer", {}, "未知输入列");
    reject("b { return b }", {{"a", integer}}, "未知输入列");
    reject("a { return a } { a { return a } }", {{"a", integer}}, "重复的编码目标");
    reject("量 = 未知", {}, "未知引用", 1, 5);
    reject("f(p) { return missing }", {}, "未知引用");
    reject("col a: integer a=1", {{"a", integer}}, "重复定义");
    reject("f(x, x) { return x }", {}, "重复定义");
    reject("f() { return max(1) }", {}, "参数个数错误");
    reject("a { @k=b return a - @k }", {{"a", integer}, {"b", integer}}, "块参数定义需要");
    reject("a { @k=median(b) return a - @k }", {{"a", integer}, {"b", integer}}, "块参数定义需要");
    reject("a { @k=median(round(median(b)/a)) return a - @k }",
           {{"a", integer}, {"b", integer}}, "估计表达式只能用于块参数");
    reject("a { @k=1 @k=2 return a }", {{"a", integer}}, "重复定义");
    reject("a=b' b=a", {}, "循环定义");
    reject("f(x) { return g(x) } g(y) { return f(y) }", {}, "循环定义");
    reject("a { return f(a) } f() { return 1 }", {{"a", integer}}, "参数个数错误");
    reject("a { return 9223372036854775808 }", {{"a", integer}}, "超出有符号 64 位");
    reject("a { return a - b }", {{"a", real2}, {"b", {Kind::Real, 3}}}, "候选尺度高于");
    reject("a { return a - a/0 }", {{"a", integer}}, "常量除数必须为正整数");
    reject("a { return a - round(a / b) }", {{"a", integer}, {"b", integer}}, "只能用于块参数");
    reject("v=[a,b]", {{"a", integer}, {"b", real2}}, "向量元素的类型或尺度冲突");
    reject("p=find([a,b],[a])", {{"a", integer}, {"b", integer}}, "查找需要");
    reject("a { return get([a], 0, b) }", {{"a", integer}, {"b", real2}}, "默认值尺度高于");
    reject("a { return minimize!(a, sparse(zigzag(a))) }", {{"a", integer}}, "候选类型冲突");
    reject("\n\na { return adaptive([a], 0) }", {{"a", integer}}, "算术需要标量数值", 3, 12);
    reject("a { return constant(a) }", {{"a", integer}}, "未知函数或策略");
    reject("a { return changes(a) }", {{"a", integer}}, "未知函数或策略");
    reject("a { return sparse(a) }", {{"a", integer}}, "物理排列需要无符号整数流");
    reject("a { return sparse(gcd(a)) }", {{"a", integer}}, "物理排列需要无符号整数流");
}
}

int main() {
    sharing_and_order();
    lexical_strategies_and_history();
    timestamps_and_scale();
    block_parameters_and_adaptive();
    vectors();
    candidate_cycles();
    diagnostics();
}
