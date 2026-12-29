#include "dsl.hpp"

namespace {
using namespace mktpack::dsl;
using Kind = Expr::Kind;

void expect(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Scope parse_body(std::string_view body) {
    return parse("edition!(2026)\n" + std::string(body));
}

void turnover() {
    const auto program = parse_body(R"(
        col time: timestamp
        col last_price: real(2)
        col volume: integer
        col turnover: real(2)

        dv = volume - volume'
        da = turnover - turnover'

        turnover {
            @k = median(round(da / (last_price * dv)))
            predicted = trunc(last_price * dv * @k, 2)
            residual = da - predicted
            return adaptive(turnover, residual)
        }
    )");
    const auto& statements = program.statements;
    expect(statements.size() == 7, "累计成交额语句数");
    const auto& price = std::get<Column>(statements[1]);
    expect(price.name.text == "last_price" && price.type.text == "real" && price.scale.value().text == "2", "实数列");
    expect(std::get<Column>(statements[0]).type.text == "timestamp" &&
           !std::get<Column>(statements[2]).scale, "无尺度的列");
    const auto& body = std::get<Target>(statements[6]).body;
    const auto& k = body.definitions.at(0);
    expect(k.block_parameter && k.name.text == "k" && k.value.token.text == "median", "块参数定义");
    const auto& ratio = k.value.args.at(0).args.at(0);
    expect(ratio.kind == Kind::Divide && ratio.args.at(1).kind == Kind::Multiply, "分母括号");
    const auto& predicted = body.definitions.at(1);
    const auto& parameter = predicted.value.args.at(0).args.at(1);
    expect(!predicted.block_parameter && parameter.kind == Kind::Parameter && parameter.token.text == "k", "块参数引用");
    expect(body.result.kind == Kind::Call && body.result.args.at(1).token.text == "residual", "返回表达式");
}

void minute_bars() {
    const auto program = parse_body(R"(
        col close: real(2)
        col money: real(2)
        col volume: integer

        close  { return adaptive(close, close - close') }
        open   { return adaptive(open, open - close) }
        high   { return adaptive(high, high - close) }
        low    { return adaptive(low, low - close) }
        volume { return adaptive(volume, volume) }

        money {
            @k = median(round(money / (close * volume)))
            predicted = trunc(close * volume * @k, 2)
            return adaptive(money, money - predicted)
        }
    )");
    const auto& statements = program.statements;
    expect(statements.size() == 9 && std::get<Target>(statements[4]).name.text == "open", "省略列声明");
    expect(std::get<Target>(statements.back()).body.definitions.size() == 2, "分钟成交额局部定义");
}

void sharing() {
    const auto program = parse_body(R"(
        {
            last { return adaptive(last, last - mid) }
            mid = trunc((bid + ask) / 2, 2)
            average { return adaptive(average, average - mid) }
        }

        price {
            velocity = price - price'
            return adaptive(price, velocity - velocity')
        }
    )");
    const auto& shared = std::get<Scope>(program.statements.at(0)).statements;
    const auto& first = std::get<Target>(shared.at(0)).body.result;
    expect(first.args.at(1).args.at(1).token.text == "mid" &&
           std::get<Definition>(shared.at(1)).name.text == "mid", "前向引用");
    const auto& velocity = std::get<Target>(program.statements.at(1)).body.result.args.at(1);
    expect(velocity.kind == Kind::Subtract && velocity.args.at(1).kind == Kind::History, "局部表达式的历史");
}

void order_book() {
    const auto program = parse_body(R"(
        prices = [bp1, bp2, bp3, bp4, bp5]
        sizes = [bq1, bq2, bq3, bq4, bq5]
        pos = find_nonzero(prices', bp1)

        bq1 {
            predicted = get(sizes', pos, 0)
            return adaptive(bq1, bq1 - predicted)
        }
    )");
    const auto& prices = std::get<Definition>(program.statements.at(0)).value;
    expect(prices.kind == Kind::Vector && prices.args.size() == 5 && prices.args[4].token.text == "bp5", "向量顺序");
    const auto& find = std::get<Definition>(program.statements.at(2)).value;
    expect(find.token.text == "find_nonzero" && find.args.at(0).kind == Kind::History, "向量历史");
}

void strategies() {
    const auto program = parse_body(R"(
        adaptive(x, residual) {
            a = minimize!(residual, x - x', x)
            b = zigzag(gcd(a))
            c = minimize!(sparse(b), bitplane(b), byteplane(b))
            return zstd(c)
        }

        occasional(x) {
            d = zigzag(gcd(x - x'))
            return minimize!(sparse(d), bitplane(d), byteplane(d))
        }

        highest_price { return occasional(highest_price) }
    )");
    const auto& adaptive = std::get<Strategy>(program.statements.at(0));
    expect(adaptive.name.text == "adaptive" && adaptive.parameters.at(1).text == "residual", "策略形参");
    const auto& definitions = adaptive.body.definitions;
    const auto& candidates = definitions.at(0).value;
    expect(candidates.kind == Kind::Minimize && candidates.token.text == "minimize!" &&
           candidates.args.size() == 3 &&
           candidates.args[0].token.text == "residual" && candidates.args[1].kind == Kind::Subtract &&
           candidates.args[2].token.text == "x", "数值候选顺序");
    const auto& layout = definitions.at(2).value;
    expect(layout.args.at(0).token.text == "sparse" && layout.args.at(1).token.text == "bitplane" &&
           layout.args.at(2).token.text == "byteplane", "物理排列顺序");
    expect(std::get<Strategy>(program.statements.at(1)).body.result.kind == Kind::Minimize, "直接返回候选列表");

    const auto nested = parse_body("minimize = [x,y] a = minimize!(get(minimize,0,x), minimize!(x,y))");
    const auto& decision = std::get<Definition>(nested.statements.at(1)).value;
    expect(decision.kind == Kind::Minimize && decision.args.at(0).kind == Kind::Call &&
           decision.args.at(1).kind == Kind::Minimize, "区分普通调用与嵌套的编码决策");
}

void grouping() {
    const auto program = parse_body(std::string(R"(
        { { _v2 { return f() } f() { return -x'' / 2 * y - (a - b)' + -3 } } }
        v = [x, y]''
    )"));
    const auto& outer = std::get<Scope>(program.statements.at(0));
    const auto& inner = std::get<Scope>(outer.statements.at(0)).statements;
    const auto& call = std::get<Target>(inner.at(0)).body.result;
    const auto& strategy = std::get<Strategy>(inner.at(1));
    expect(call.kind == Kind::Call && call.args.empty() && strategy.parameters.empty(), "空形参和实参");
    const auto& sum = strategy.body.result;
    const auto& difference = sum.args.at(0);
    const auto& product = difference.args.at(0);
    const auto& quotient = product.args.at(0);
    expect(sum.kind == Kind::Add && difference.kind == Kind::Subtract &&
           product.kind == Kind::Multiply && quotient.kind == Kind::Divide, "二元运算优先级和左结合");
    const auto& negative = quotient.args.at(0);
    expect(negative.kind == Kind::Negate && negative.args.at(0).kind == Kind::History &&
           negative.args.at(0).args.at(0).kind == Kind::History, "撇号优先于负号");
    const auto& history = difference.args.at(1);
    expect(history.kind == Kind::History && history.args.at(0).kind == Kind::Subtract, "括号整体回看");
    expect(sum.args.at(1).kind == Kind::Negate && sum.args.at(1).args.at(0).token.text == "3", "负整数");
    const auto& vector = std::get<Definition>(program.statements.at(1)).value;
    expect(vector.kind == Kind::History && vector.args.at(0).kind == Kind::History &&
           vector.args.at(0).args.at(0).kind == Kind::Vector, "向量整体回看");
}

void comments_and_unicode() {
    const auto program = parse_body(
        "// 行首注释\r\n"
        "col 成交额: real(2) // 忽略 } 和 @\r"
        "折算(单价, δ2) { return 单价 / // 分母在下一行\n"
        "    δ2 }\n"
        "成交额 {\n"
        "    @倍率 = 2\n"
        "    return 折算(𐐀', @倍率)\n"
        "} // 文件末尾");
    const auto& column = std::get<Column>(program.statements.at(0));
    expect(column.name.text == "成交额" && column.name.at.line == 3 &&
           column.name.at.column == 5, "中文列名及位置");
    const auto& strategy = std::get<Strategy>(program.statements.at(1));
    const auto& ratio = strategy.body.result;
    expect(strategy.name.text == "折算" && strategy.parameters.at(1).text == "δ2" &&
           ratio.kind == Kind::Divide && ratio.args.at(1).token.text == "δ2" &&
           ratio.args.at(1).token.at.line == 5, "注释与除法");
    const auto& target = std::get<Target>(program.statements.at(2));
    const auto& arg = target.body.result.args.at(0);
    expect(arg.kind == Kind::History && arg.args.at(0).token.text == "𐐀" &&
           target.body.result.args.at(1).token.text == "倍率", "补充平面字符与块参数");
    expect(parse_body("// 只有注释").statements.empty(), "只有注释的程序");

    const auto names = parse_body("é = e\u0301");
    const auto& definition = std::get<Definition>(names.statements.at(0));
    expect(definition.name.text == "é" && definition.value.token.text == "e\u0301",
           "保留标识符的原始拼写");
}

void reject(std::string_view source, std::size_t line, std::size_t column) {
    try {
        parse_body(source);
    } catch (const ParseError& error) {
        if (error.at.line == line + 1 && error.at.column == column) return;
        throw;
    }
    throw std::runtime_error("未拒绝错误输入 " + std::string(source));
}
}

int main() {
    turnover();
    minute_bars();
    sharing();
    order_book();
    strategies();
    grouping();
    comments_and_unicode();
    const auto program = parse_body("a=minimize!(\n  _x, _x, 001, 9223372036854775808)");
    const auto& args = std::get<Definition>(program.statements.at(0)).value.args;
    expect(args.size() == 4 && args[0].token.text == "_x" && args[1].token.text == "_x", "重复候选");
    expect(args[0].token.at.line == 3 && args[0].token.at.column == 3, "引用源码位置");
    expect(args[2].token.text == "001" && args[3].token.text == "9223372036854775808", "保留整数原文");
    reject("a=1.5", 1, 4);
    reject("a=x’", 1, 4);
    reject("col p: real()", 1, 13);
    reject("col x real(2)", 1, 7);
    reject("s(x y) { return x }", 1, 5);
    reject("a=f(x y)", 1, 7);
    reject("a=[x y]", 1, 6);
    reject("a=smallest[x,y]", 1, 11);
    reject("a=minimize!(x,)", 1, 15);
    reject("a=minimize!()", 1, 13);
    reject("a=minimize![x,y]", 1, 12);
    reject("a=f!(x)", 1, 4);
    reject("a=(1+2]", 1, 7);
    reject("a=1b=2", 1, 4);
    reject("x {\r\n  return\r\n}", 3, 1);
    reject("x { a=1 }", 1, 9);
    reject("x { try constant(x) return x }", 1, 9);
    expect(parse_body("try { return try }").statements.size() == 1, "try 可作列名");
    reject("x { return 1 return 2 }", 1, 14);
    reject("{ x { return 1 }\n", 2, 1);
    reject("x { return 1 } }", 1, 16);
    reject("x { return 1 } ;", 1, 16);
    reject("量 = 价’", 1, 6);
    reject("\u0301x = 1", 1, 1);
    reject("a = 1量", 1, 6);
    reject("a\u200D = 1", 1, 2);
    reject("a\u200C = 1", 1, 2);
    reject("a = 😀", 1, 5);
    reject("a = \xE4\xB8", 1, 5);
    reject("a = \x80", 1, 5);
    reject("a = \xE2\x28\xA1", 1, 5);
    reject("a = \xE0\x80\xAF", 1, 5);
    reject("a = \xED\xA0\x80", 1, 5);
    reject("a = \xF4\x90\x80\x80", 1, 5);
    reject("// 量\xFF", 1, 5);
}
