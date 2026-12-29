#include "column_codec.hpp"
#include "../cpp/storage/result.hpp"
#include "../cpp/storage/store.hpp"
#include <zstd.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace {
using namespace mktpack;
using detail::Bytes;
using Values = std::vector<int64_t>;

void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class Action>
void reject(Action action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("未拒绝无效列描述");
}

Table sample(Values x) {
    Table t;
    auto& time = t.columns["time"];
    for (size_t i = 0; i < x.size(); ++i) time.push_back(i / 2);
    t.columns["x"] = std::move(x);
    t.schema = {{"time", {{"type", "timestamp"}}}, {"x", {{"type", "integer"}}}};
    t.symbol = "TEST";
    return t;
}

const Json& column(const Json& header, const std::string& name = "x") {
    for (const auto& d : header.at("columns")) if (d.at("name") == name) return d;
    throw std::runtime_error("缺少列描述");
}

Values residuals(const Bytes& bytes, const std::string& name = "x") {
    const auto h = info(bytes);
    size_t offset = 12;
    for (int i = 0; i < 4; ++i) offset += size_t(bytes[8 + i]) << (i * 8);
    for (const auto& d : h.at("columns")) {
        if (d.at("name") == name) {
            const auto count = h.at("rows").get<size_t>() - d.at("initial").size();
            Values result(count);
            const bool sparse = d.contains("nonzero");
            const auto n = sparse ? 2 * d.at("nonzero").get<size_t>() : count;
            if (!n) return result;
            const auto* stream = detail::unpack_stream(bytes, offset, {d}, n);
            const auto factor = d.at("factor").get<uint64_t>();
            for (size_t i = 0, row = 0; i < n;) {
                row += sparse ? stream[i++] : 1;
                result.at(row - 1) = detail::checked(__int128(detail::unzz(stream[i++])) * factor);
            }
            return result;
        }
        offset += d.at("size").get<size_t>();
    }
    throw std::runtime_error("未找到整数流");
}

void paths() {
    const auto t = sample({10, 14, 24, 38, 58});
    Encoding options{R"(edition!(2026)
        second(x) {
            v = x - x'
            r = minimize!(v - v', @k - x, v, v)
            z = zigzag(gcd(r))
            return zstd(minimize!(byteplane(z), bitplane(z)))
        }
        x { return second(x) }
    )"};
    options.columns["x"].parameters["k"] = 10;
    options.columns["x"].candidates = {0};
    options.columns["x"].layouts = {0};
    const auto first = encode(t, options);
    const auto header = info(first);
    expect(header.at("version") == 1 && header.at("column_version") == 2, "外壳及列描述版本");
    expect(header.at("program").at("source") == options.program, "未保留正向源码");
    const auto& d = column(header);
    expect(d.at("initial") == Values{10, 14} && d.at("factor") == 2 && d.at("mode") == 1, "二阶初值、公因数、字节排列");
    expect(d.at("raw_size") == 3 && d.at("bits") == 3 && !d.contains("parameters"), "残差数量、位宽与未选参数");
    expect(residuals(first) == Values{6, 4, 6} && decode(first).columns == t.columns, "二阶残差");
    options.columns["x"].candidates = {1};
    options.columns["x"].layouts = {1};
    auto second = encode(t, options);
    auto other = info(second);
    const auto& reverse = column(other);
    expect(reverse.at("initial").empty() && reverse.at("mode") == 0 &&
           reverse.at("parameters").at("k") == 10 && reverse.at("candidates") == Json::array({1}), "固定反向减法");
    expect(header.at("program") == other.at("program"), "修改选择不应改写程序");
    expect(residuals(second) == Values{0, -4, -14, -28, -48} && decode(second).columns == t.columns, "反向减法残差");
    options.columns["x"].candidates = {3};
    auto duplicate = encode(t, options);
    expect(column(info(duplicate)).at("candidates") == Json::array({3}), "重复候选编号丢失");
    expect(residuals(duplicate) == Values{4, 10, 14, 20}, "一阶差分残差");
    options.columns["x"].candidates = {4};
    reject([&] { encode(t, options); });
    reject([&] { encode(t, {"edition!(2026)\nx { return x - @missing }"}); });
    reject([&] { encode(t, {"edition!(2026)\nx { return x * 2 }"}); });
    reject([&] { encode(t, {"edition!(2026)\nx { return constant(x) }"}); });
    options = {"edition!(2026)\nx { return adaptive(x, x - @missing) }"};
    options.columns["x"].candidates = {1};
    auto adaptive = encode(t, options);
    expect(residuals(adaptive) == Values{4, 10, 14, 20}, "数值编号受物理排列干扰");
    const auto layout = column(info(adaptive));
    expect(layout.at("mode") == detail::pack({4, 10, 14, 20}).mode &&
           layout.at("layouts").at(0) == layout.at("mode").get<int>() + 1, "共享整数流的两种物理排列应取短者");
    expect(decode(adaptive).columns == t.columns, "物理排列选择未写回");
}

void program_bindings() {
    auto t = sample({15, 33, -50});
    t.schema["x"] = {{"type", "real"}, {"scale", 2}};
    t.columns["p"] = {2, -5, 9};
    t.schema["p"] = {{"type", "real"}, {"scale", 1}};
    Encoding options{"edition!(2026)\nx { return x - p * @k }"};
    auto check = [&](int scale, int k, Values expected) {
        t.schema["p"]["scale"] = scale;
        options.columns["x"].parameters["k"] = k;
        auto bytes = encode(t, options);
        expect(residuals(bytes) == expected && decode(bytes, {"x"}).columns.at("x") == t.columns.at("x"),
               "同一程序应按列尺度和本块参数绑定");
        return bytes;
    };
    auto first = check(1, 2, {-25, 133, -230});
    check(2, 3, {9, 48, -77});
    check(1, -1, {35, -17, 40});
    t.schema["p"]["scale"] = 3;
    reject([&] { encode(t, options); });
    t.schema["p"] = {{"type", "timestamp"}};
    reject([&] { encode(t, options); });
    t.columns.erase("p");
    t.schema.erase("p");
    t.columns["q"] = {2, -5, 9};
    t.schema["q"] = {{"type", "real"}, {"scale", 1}};
    reject([&] { encode(t, options); });
    expect(decode(first).columns.at("x") == t.columns.at("x"), "失败的绑定不得影响前一数据块");

    auto prices = sample({3, 10, 25, 44});
    Encoding choices{"edition!(2026)\nx {return minimize!(x,x-1,x-2,x-3,x-4,x-5,x-6,x-7,x-8,x-9,x-10)}"};
    for (size_t branch = 0; branch < 11; ++branch) {
        choices.columns["x"].candidates = {branch};
        const auto encoded = encode(prices, choices);
        expect(residuals(encoded)[0] == 3 - int64_t(branch) && decode(encoded).columns == prices.columns,
               "路径切换后应按当前候选计算");
    }
}

void boundaries() {
    for (Values values : {Values{}, Values{7}, Values{7, 8}}) {
        auto t = sample(values);
        auto bytes = encode(t, {"edition!(2026)\nx { return x - x''' }"});
        const auto d = column(info(bytes));
        expect(d.at("initial") == values && d.at("size") == 0, "短块初值错误");
        expect(decode(bytes).columns == t.columns, "短块往返");
        t = sample(Values(values.size(), 7));
        bytes = encode(t, {"edition!(2026)\nx { return adaptive(x, x - @unused) }"});
        const auto constant = column(info(bytes));
        expect(constant.at("layout") == "integer" && constant.at("nonzero") == 0 && constant.at("size") == 0 &&
               !constant.contains("mode") && constant.at("initial").size() == (values.empty() ? 0 : 1), "常量初值");
        expect(decode(bytes).columns == t.columns, "常量往返");
    }
    auto t = sample({INT64_MIN, 0, INT64_MIN, 0});
    auto bytes = encode(t, {"edition!(2026)\nx { return gcd(x) }"});
    expect(column(info(bytes)).at("factor") == (uint64_t(1) << 63) && decode(bytes).columns == t.columns,
           "宽公因数");
    t = sample({INT64_MIN, INT64_MIN, INT64_MAX, INT64_MAX, 0, 0});
    bytes = encode(t, {"edition!(2026)\nx { return sparse(zigzag(x-x')) }"});
    const auto d = column(info(bytes));
    expect(d.at("initial") == Values{INT64_MIN} && d.at("nonzero") == 2, "稀疏变化布局");
    expect(decode(bytes).columns == t.columns, "稀疏变化模加减");
    t.columns["x ; return"] = t.columns.at("x");
    t.schema["x ; return"] = t.schema.at("x");
    expect(decode(encode(t)).columns == t.columns, "任意外部列名");
}

void estimates() {
    auto estimate = [](const Table& t, const std::string& ratio, int64_t expected) {
        Encoding e{"edition!(2026)\nx { @k=median(round(" + ratio + ")) return x-@k }"};
        auto bytes = encode(t, e);
        auto d = column(info(bytes));
        if (d.at("parameters") != Json{{"k", expected}} || !d.at("initial").empty())
            throw std::runtime_error("参数估计或估计式回看错误 " + ratio + " " + d.dump());
        expect(decode(bytes).columns == t.columns, "按参数恢复失败");
    };
    auto t = sample({-99, -50, 0, 1, 3, 5, 100});
    t.schema["y"] = {{"type", "integer"}};
    t.columns["y"] = {-1, -1, 2, 3, 2, 2, 0};
    estimate(t, "x/y", 3); // 正整数只有 2 和 3
    estimate(t, "x/2", 3);
    estimate(t, "-1/y", 1);
    estimate(t, "0/y", 1);
    t = sample({INT64_MIN, INT64_MAX, 6, 13, 21});
    estimate(t, "(x-x')/1", 8);
    t = sample({49, 150, 151});
    t.schema["x"] = {{"type", "real"}, {"scale", 2}};
    estimate(t, "x/1", 2);

    constexpr int64_t unit = 1'000'000'000'000'000'000;
    t = sample({8 * unit, 8 * unit + 1});
    t.columns["p"] = {2 * unit, 2 * unit};
    t.schema["p"] = {{"type", "real"}, {"scale", 18}};
    estimate(t, "x/(p*p)", 2 * unit);
    t = sample({INT64_MAX - 1, INT64_MAX});
    estimate(t, "(x*2-1)/2", INT64_MAX);
    estimate(t, "(x*2+1)/2", INT64_MAX);

    t = sample(Values(5000));
    t.columns["p"] = Values(5000, 100);
    t.columns["v"] = Values(5000);
    t.schema["p"] = {{"type", "real"}, {"scale", 2}};
    t.schema["v"] = {{"type", "integer"}};
    t.schema["x"]["prediction"] = {{"kind", "trade_value"}, {"price", "p"}, {"volume", "v"}};
    for (size_t i = 2000; i < 5000; ++i) {
        t.columns["v"][i] = i - 1999;
        t.columns["x"][i] = t.columns["x"][i - 1] + (i < 3024 ? 7 : 23);
    }
    estimate(t, "(x-x')/(p*(v-v'))", 7);
    Encoding fast;
    fast.budget = SearchBudget::Fast;
    auto d = column(info(encode(t, fast)));
    expect(d.at("parameters") == Json{{"multiplier", 7}}, "默认乘数应取前 1024 个有效比值");
    t.schema["x"]["prediction"]["multiplier"] = 9;
    auto bytes = encode(t, fast);
    d = column(info(bytes));
    expect(d.at("parameters") == Json{{"multiplier", 9}} && !d.at("prediction").contains("multiplier") &&
           decode(bytes).schema.at("x").at("prediction").at("multiplier") == 9, "显式乘数优先且仅保存一次");

    t = sample({2, 3, 4});
    Encoding nested{R"(edition!(2026)
        f(a) { @k=median(round(a/@base)) return @k }
        x { @j=median(round(x/1)) return x-f(@j)-f(12) }
    )"};
    nested.columns["x"].parameters["base"] = 2;
    bytes = encode(t, nested);
    expect(column(info(bytes)).at("parameters") == Json{{"k", 2}, {"k#2", 6}} &&
           residuals(bytes) == Values{-6, -5, -4} && decode(bytes).columns == t.columns,
           "同名参数独立估计，仅保存恢复所需的值");
    nested.program = R"(edition!(2026)
        first() { @k=2 return @k }
        second() { @k=median(round(x/1)) return @k }
        x { b=second() return x-first()-b }
    )";
    bytes = encode(t, nested);
    expect(column(info(bytes)).at("parameters") == Json{{"k#2", 3}} && decode(bytes).columns == t.columns,
           "同名参数依据所选路径编号，默认常量占位");
    nested.program = "edition!(2026)\nx { @k=median(round(x/minimize!(@missing,1))) return x-@k }";
    bytes = encode(t, nested);
    d = column(info(bytes));
    expect(d.at("parameters") == Json{{"k", 3}} && !d.contains("candidates") && decode(bytes).columns == t.columns,
           "估计式内部的候选仅影响参数值");
    expect(decode(bytes).encoding->columns.empty(), "存在可用的估计分支时不要固定结果");
    nested.program = "edition!(2026)\nx { @k=median(round(x/@absent)) @l=7 return x-@k-@l }";
    nested.columns["x"].parameters = {{"k", -5}, {"l", 3}};
    bytes = encode(t, nested);
    expect(residuals(bytes) == Values{4, 5, 6} && decode(bytes).columns == t.columns, "显式参数优先，跳过估计式");
    expect(encode(decode(bytes)) == bytes, "重写时保留缺少估计输入的绑定和常量覆盖值");
    nested.columns.clear();
    nested.program = "edition!(2026)\nx { @k=median(round(x/@absent)) return adaptive(x,x-@k) }";
    bytes = encode(sample({3, 3}), nested);
    d = column(info(bytes));
    expect(d.at("candidates") == Json::array({1}) && d.at("layouts") == Json::array({0}) &&
           d.at("nonzero") == 0 && !d.contains("parameters"),
           "常量未跳过参数估计");
}

void selection() {
    auto t = sample({5, 9, 1, 7});
    Encoding e{"edition!(2026)\nx { return minimize!(x*x,x-@missing,x,x-x') }"};
    e.budget = SearchBudget::Fast;
    auto bytes = encode(t, e);
    expect(column(info(bytes)).at("candidates") == Json::array({2}) && decode(bytes).columns == t.columns,
           "fast 应采用首个可行分支");
    e.program = "edition!(2026)\nx { return minimize!(x*x,x-@missing,x,x) }";
    for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
        e.budget = budget;
        bytes = encode(t, e);
        expect(column(info(bytes)).at("candidates") == Json::array({2}) && decode(bytes).columns == t.columns,
               "跳过不可行候选，同价保留源码在前者");
    }
    e.program = "edition!(2026)\nx { z=zigzag(x) return zstd(minimize!(byteplane(z),byteplane(z),bitplane(z))) }";
    e.budget = SearchBudget::Fast;
    bytes = encode(t, e);
    auto bit = detail::pack({10, 18, 2, 14}, 0, SearchBudget::Fast);
    auto byte = detail::pack({10, 18, 2, 14}, 1, SearchBudget::Fast);
    expect(column(info(bytes)).at("layouts") == Json::array({byte.payload.size() <= bit.payload.size() ? 0 : 2}) &&
           decode(bytes).columns == t.columns, "物理排列按压缩体积选择，保留重复编号");

    e = {"edition!(2026)\nx { return minimize!(x-@offset,x) }"};
    e.columns["x"].parameters["offset"] = 10000;
    for (auto& value : t.columns["x"]) value += 10000;
    auto fixed = [&](size_t index) {
        auto choice = e;
        choice.columns["x"].candidates = {index};
        return column(info(encode(t, choice)));
    };
    const auto a = fixed(0), b = fixed(1);
    auto cost = [](const Json& d) { return d.at("size").get<size_t>() + d.dump().size(); };
    expect(a.at("size") < b.at("size") && cost(a) > cost(b), "构造载荷和完整描述体积排序相反的样本");
    expect(column(info(encode(t, e))) == b, "短块选择应计入参数和初值等描述开销");
    e.budget = SearchBudget::Fast;
    expect(column(info(encode(t, e))) == a, "fast 未取首个可行候选");
}

void packing_budgets() {
    detail::U stream(4097);
    for (size_t i = 0; i < stream.size(); ++i) stream[i] = (i % 57) * (i % 7);
    for (int mode : {-1, 0, 1}) {
        size_t previous = SIZE_MAX;
        for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
            auto packed = detail::pack(stream, mode, budget);
            const auto& bytes = packed.payload;
            Json spec;
            packed.describe(spec);
            expect(bytes.size() <= previous, "同一整数流追加试压不应增大载荷");
            expect(mode < 0 || spec.at("mode") == mode, "试压改变了指定的物理排列");
            const auto* decoded = detail::unpack_stream(bytes, 0, {spec}, stream.size());
            expect(std::equal(stream.begin(), stream.end(), decoded), "不同压缩预算未还原同一整数流");
            previous = bytes.size();
        }
    }
}

void shared_layouts() {
    Encoding e{"edition!(2026)\nx { b=zigzag(x) return zstd(minimize!(byteplane(b),sparse(b),bitplane(b),sparse(b))) }"};
    for (size_t step : {1, 3, 4, 37}) {
        auto t = sample(Values(257));
        auto& x = t.columns["x"];
        for (size_t i = 0; i < x.size(); i += step)
            x[i] = (i * 77 + i % 23) % (step == 1 ? 512 : 2) + 1;
        auto fixed = [&](SearchBudget budget, size_t layout) {
            auto choice = e;
            choice.budget = budget;
            choice.columns["x"].layouts = {layout};
            return column(info(encode(t, choice)));
        };
        // 各档都以 1 级试压选择排列，再按预算精压胜者。
        size_t winner = 0;
        auto best = fixed(SearchBudget::Fast, 0);
        for (size_t i = 1; i < 4; ++i) {
            auto candidate = fixed(SearchBudget::Fast, i);
            if (candidate.at("size") < best.at("size")) {
                winner = i;
                best = std::move(candidate);
            }
        }
        for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
            e.budget = budget;
            const auto bytes = encode(t, e);
            expect(column(info(bytes)) == fixed(budget, winner), "共享排列应按预算试压并记录获胜分支");
            expect(residuals(bytes) == x && decode(bytes).columns == t.columns, "共享排列残差和原值往返");
        }
        if (step == 3) {
            Encoding search{"edition!(2026)\nx { b=zigzag(minimize!(x,x)) return minimize!(byteplane(b),sparse(b),bitplane(b)) }"};
            auto layout = [&] { return column(info(encode(t, search))).at("layouts").at(0).get<size_t>(); };
            expect(layout() != 1, "多公式搜索按打包长度估价跳过稀疏流");
            search.columns["x"].candidates = {0};
            expect(winner == 1 && layout() == winner, "显式固定数值公式后应试压所有排列");
            search.columns.clear();
            search.budget = SearchBudget::Exhaustive;
            expect(layout() == winner, "穷举预算应试压所有排列");
        }
    }
}

void long_blocks() {
    for (size_t rows : {256, 257, 511, 512, 1025, 2047, 2048, 2049}) {
        auto t = sample(Values(rows));
        auto& x = t.columns["x"];
        for (size_t i = 0; i < rows; ++i) x[i] = i * 7 + 1;
        auto bytes = encode(t, {"edition!(2026)\nx {return adaptive(x, x-x''-14)}"});
        expect(decode(bytes).columns == t.columns, "分段样本跨过块首初值或段宽边界");
    }
    constexpr size_t rows = 4096;
    auto t = sample(Values(rows));
    for (auto name : {"p", "q", "w"}) {
        t.schema[name] = {{"type", "integer"}};
        t.columns[name].resize(rows);
    }
    auto& x = t.columns["x"];
    auto& p = t.columns["p"];
    auto& q = t.columns["q"];
    uint32_t seed = 0;
    for (size_t i = 1; i < rows; ++i) {
        seed = seed * 1664525u + 1013904223u;
        x[i] = seed;
        // p 在四段内精确，段外留 1 至 8 的稠密残差。q 只在后三段的首行失配。
        p[i - 1] = x[i] - (i % 1280 < 256 ? 0 : 1 + (seed >> 29));
        q[i - 1] = i % 1280 ? x[i] : 0;
    }
    Encoding e{"edition!(2026)\nx { return minimize!(x-q',x-p',x) }"};
    auto verify = [&](size_t index) {
        const auto bytes = encode(t, e);
        expect(column(info(bytes)).at("candidates") == Json::array({index}), "长块候选错误");
        expect(decode(bytes).columns == t.columns, "长块整数往返");
    };
    verify(1);
    e.budget = SearchBudget::Exhaustive;
    verify(0);
    e.budget = SearchBudget::Fast;
    verify(0);
    e = {"edition!(2026)\nx { return adaptive(x,x-p'-(w*w*w)/3) }"};
    const auto full = encode(t, e);
    const auto desc = column(info(full));
    expect(desc.at("candidates") == Json::array({0}) && !desc.contains("nonzero") &&
           decode(full).columns == t.columns, "全零样本选中预测后，全块须重新决定物理排列");
    const auto residual = residuals(full);
    for (size_t i = 1; i < rows; ++i)
        expect(residual[i - 1] == x[i] - p[i - 1], "样本残差全零时，全块须重新计算残差");
    e.program = "edition!(2026)\nx { return minimize!(x,x-p'-(w*w*w)/3,x-q') }";
    verify(1);
    t.columns["w"][512] = INT64_MAX;
    verify(2);

    // x 用四段抽样选出预测，再与无初值的 y 共用全块结果。w 选择另一分支和乘数。
    t.schema["y"] = {{"type", "integer"}};
    auto& y = t.columns["y"];
    for (size_t i = 0; i < rows; ++i) {
        y.push_back(2 * p[i] + 1);
        if (i >= 2) x[i] = x[i - 2] + y[i];
        t.columns["w"][i] = 7 * q[i] + 1;
    }
    e = {R"(edition!(2026)
        predicted = @k * minimize!(p,q) + 1
        x { return minimize!(x-x''-predicted, x) }
        y { return y-predicted }
        w { return w-predicted }
    )"};
    e.columns["x"].parameters["k"] = 2;
    e.columns["y"] = {{0}, {}, {{"k", 2}}};
    e.columns["w"] = {{1}, {}, {{"k", 7}}};
    const auto shared = encode(t, e);
    expect(column(info(shared)).at("candidates") == Json::array({0, 0}) && decode(shared).columns == t.columns,
           "抽样胜出后扩展到全块");
    for (auto name : {"x", "y", "w"}) {
        const size_t prefix = std::string_view(name) == "x" ? 2 : 0;
        expect(residuals(shared, name) == Values(rows - prefix), "全块预测须正确处理不同初值长度及参数");
    }
}

void sparse_layouts() {
    auto t = sample(Values(2049));
    auto& x = t.columns["x"];
    for (size_t i = 0; i < x.size(); ++i) x[i] = 1000003 * (i / 32); // 差分 2048 项中恰好 64 项非零
    Encoding e{"edition!(2026)\nx { return minimize!(zstd(sparse(zigzag(x-x'))),zstd(bitplane(zigzag(x)))) }"};
    auto verify = [&](SearchBudget budget, size_t layout) {
        e.budget = budget;
        auto bytes = encode(t, e);
        expect(column(info(bytes)).at("layouts") == Json::array({layout}) && decode(bytes).columns == t.columns,
               "物理排列选择或往返错误");
    };
    verify(SearchBudget::Fast, 0);
    verify(SearchBudget::Balanced, 0);
    x.front() = 7;
    verify(SearchBudget::Fast, 0);
    verify(SearchBudget::Balanced, 0);
    verify(SearchBudget::Exhaustive, 0);

    // 稀疏分支有更短的载荷，但密集分支连同描述更短。
    t = sample(Values(33, 10000));
    t.columns["x"].back() = 10001;
    e.program = "edition!(2026)\nx { return minimize!(zstd(sparse(zigzag(x-x'))),zstd(bitplane(zigzag(x-10000)))) }";
    auto forced = [&](size_t index) {
        auto choice = e;
        choice.columns["x"].layouts = {index};
        return column(info(encode(t, choice)));
    };
    const auto changes = forced(0), dense = forced(1);
    expect(changes.at("size") < dense.at("size") &&
           changes.dump().size() + changes.at("size").get<size_t>() >
           dense.dump().size() + dense.at("size").get<size_t>(), "稀疏描述成本样本错误");
    verify(SearchBudget::Fast, 1);
    verify(SearchBudget::Balanced, 1);
    verify(SearchBudget::Exhaustive, 1);
    e.program = "edition!(2026)\nx { return minimize!(byteplane(zigzag(x-@missing)),sparse(zigzag(x-x'))) }";
    t = sample({1, 2, 3});
    verify(SearchBudget::Fast, 1);
    verify(SearchBudget::Balanced, 1);
    verify(SearchBudget::Exhaustive, 1);
    e.program = "edition!(2026)\nx { return minimize!(sparse(zigzag(x-x')),sparse(zigzag(x-x'))) }";
    t = sample({3, 3});
    verify(SearchBudget::Exhaustive, 0);

    e.program = "edition!(2026)\nx { return sparse(zigzag(x-x')) }";
    t = sample(Values(1500));
    for (size_t i = 0; i < 1500; ++i) t.columns["x"][i] = i;
    for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
        e.budget = budget;
        const auto bytes = encode(t, e);
        const auto d = column(info(bytes));
        expect(!d.contains("layouts") && d.at("nonzero") == 1499 && decode(bytes).columns == t.columns,
               "唯一稀疏排列不受密度和预算影响");
    }
    t = sample({2, 4});
    e.program = "edition!(2026)\nx { b=zigzag(x-x'') return minimize!(byteplane(b),sparse(b)) }";
    verify(SearchBudget::Balanced, 0);
}

void sparse_residuals() {
    auto t = sample({INT64_MIN, 0, 0, INT64_MIN});
    const auto direct = encode(t, {"edition!(2026)\nx { return sparse(zigzag(gcd(x))) }"});
    const auto d = column(info(direct));
    expect(d.at("initial").empty() && d.at("nonzero") == 2 && d.at("factor") == (uint64_t(1) << 63) &&
           decode(direct).columns == t.columns, "首尾残差非零和宽公因数");
    const auto packed = detail::pack({1, 1, 3, 1}).payload;
    expect(d.at("size") == packed.size() && std::equal(packed.rbegin(), packed.rend(), direct.rbegin()),
           "首项行距为一，公因数只作用于残差");

    t = sample({9, 13, 18, 23, 28, 34});
    const auto second = encode(t, {"edition!(2026)\nx { v=x-x' return zstd(sparse(zigzag(v-v'))) }"});
    const auto diff = column(info(second));
    expect(diff.at("initial") == Values{9, 13} && diff.at("nonzero") == 2 &&
           decode(second).columns == t.columns, "二阶差分在初值后从一计数");

    t = sample(Values(2048));
    t.schema["p"] = {{"type", "integer"}};
    auto& x = t.columns["x"];
    auto& p = t.columns["p"];
    for (size_t i = 0; i < x.size(); ++i) p.push_back(x[i] = i * 11);
    Encoding e{"edition!(2026)\nx { b=zigzag(x-p) return zstd(minimize!(byteplane(b),sparse(b),bitplane(b),sparse(b))) }"};
    auto check_prediction = [&](size_t count) {
        const auto bytes = encode(t, e);
        const auto desc = column(info(bytes));
        expect(desc.at("layouts") == Json::array({1}) && desc.at("nonzero") == count &&
               (desc.at("size") == 0) == (count == 0), "按预测残差选择排列，同价保留源码首项");
        expect(decode(bytes, {"x"}).columns == Columns{{"x", x}}, "稀疏预测依赖恢复");
    };
    check_prediction(0);
    x.front() -= 8;
    x.back() += 203;
    check_prediction(2);
    e.program = "edition!(2026)\nx { return adaptive(x,x-p) }";
    for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
        e.budget = budget;
        const auto bytes = encode(t, e);
        const auto desc = column(info(bytes));
        expect(desc.at("candidates") == Json::array({0}) && desc.at("layouts") == Json::array({0}) &&
               desc.at("nonzero") == 2 && decode(bytes).columns == t.columns, "三档预算的稀疏预测");
    }
    e.columns["x"].layouts = {0};
    e.columns["x"].candidates = {2};
    const auto fixed = encode(t, e);
    expect(column(info(fixed)).at("nonzero") == x.size() && decode(fixed).columns == t.columns,
           "固定直接候选和稀疏排列不受筛选影响");
}

void sparse_constants() {
    auto t = sample(Values(1500, 9));
    t.columns["p"] = t.columns["time"];
    t.schema["p"] = {{"type", "integer"}};
    Encoding e{R"(edition!(2026)
        x {
            @k=median(round(x/@absent))
            b=zigzag(gcd(minimize!(x-p*@k,x-p,x-x',x-x')))
            return zstd(minimize!(byteplane(b),sparse(b),sparse(b)))
        }
    )"};
    for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
        e.budget = budget;
        auto bytes = encode(t, e);
        const auto d = column(info(bytes));
        expect(d.at("layout") == "integer" && d.at("initial") == Values{9} && d.at("size") == 0 &&
               d.at("nonzero") == 0 && !d.contains("parameters") && d.at("layouts") == Json::array({1}) &&
               d.at("candidates") == Json::array({2}), "常量优先取首条可行的稀疏差分路径");
        size_t offset = 12;
        for (size_t i = 0; i < 4; ++i) offset += size_t(bytes[8 + i]) << (i * 8);
        bytes[offset] = 0; // p 的压缩帧
        reject([&] { decode(bytes, {"p"}); });
        expect(decode(bytes, {"x"}).columns == Columns{{"x", t.columns["x"]}}, "常量不读取预测列");
    }
    auto& fixed = e.columns["x"];
    fixed.candidates = {0};
    reject([&] { encode(t, e); });
    fixed.candidates = {1};
    fixed.layouts = {2};
    auto bytes = encode(t, e);
    auto d = column(info(bytes));
    expect(d.at("layouts") == Json::array({2}) && d.at("candidates") == Json::array({1}) &&
           d.at("nonzero") > 0 && decode(bytes).columns == t.columns, "常量不得改写固定预测和重复排列编号");
    fixed.candidates = {3};
    fixed.layouts = {0};
    bytes = encode(t, e);
    d = column(info(bytes));
    expect(d.at("layouts") == Json::array({0}) && d.at("candidates") == Json::array({3}) &&
           !d.contains("nonzero") && d.at("mode") == 1 && decode(bytes).columns == t.columns,
           "常量显式指定字节排列");
    e.program = "edition!(2026)\nx { @k=median(round(x/minimize!(@absent,3))) return adaptive(x,x-@k) }";
    fixed.candidates = {0, 1};
    fixed.layouts = {0};
    bytes = encode(t, e);
    d = column(info(bytes));
    expect(d.at("candidates") == Json::array({0}) && d.at("parameters") == Json{{"k", 3}} &&
           decode(bytes).columns == t.columns, "常量固定预测及估计式中的候选");
}

void mixed_scales() {
    auto t = sample({3, -7});
    t.columns["open"] = {1, 2};
    t.columns["close"] = {2, 3};
    t.columns["low"] = {0, 1};
    t.columns["high"] = {25, 35};
    for (auto name : {"open", "close", "low"}) t.schema[name] = {{"type", "integer"}};
    t.schema["high"] = {{"type", "real"}, {"scale", 1}};
    t.schema["x"]["scale_group"] = "prices";
    t.columns["y"] = {320, -690};
    t.schema["y"] = {{"type", "decimal"}, {"scale", 2}, {"scale_group", "prices"}};
    const auto bytes = encode(t);
    expect(bytes == encode(Table(t)), "只读输入和可改写输入的对齐结果不同");
    const auto output = decode(bytes);
    for (auto name : {"open", "close", "high", "low", "x", "y"}) {
        const auto scale = t.schema.at(name).contains("scale_group") ? 2 : 1;
        expect(output.schema.at(name).at("type") == "real" && output.schema.at(name).at("scale") == scale,
               "混合整数与定点数需提升到共同尺度和 real 类型");
        auto expected = t.columns.at(name);
        for (auto& v : expected) v = rescale(v, t.schema.at(name).value("scale", 0), scale);
        expect(output.columns.at(name) == expected, "混合精度原值");
    }
    auto rewritten = decode(encode(output));
    expect(rewritten.columns == output.columns && rewritten.schema == output.schema, "混合精度重编码");
}

void prediction_overflow() {
    auto t = sample({3, 4, 5});
    t.columns["p"] = {0, INT64_MAX, 13};
    t.columns["v"] = {0, INT64_MAX, 1};
    t.schema["p"] = {{"type", "real"}, {"scale", 12}};
    t.schema["v"] = {{"type", "integer"}};
    t.schema["x"] = {{"type", "real"}, {"scale", 2}, {"prediction", {
        {"kind", "trade_value"}, {"price", "p"}, {"volume", "v"}, {"multiplier", 10}}}};
    Encoding fast;
    fast.budget = SearchBudget::Fast;
    const auto bytes = encode(t, fast);
    const auto d = column(info(bytes));
    expect(d.at("candidates") == Json::array({1}) && !d.contains("parameters") &&
           d.at("initial") == Values{3} && residuals(bytes) == Values{1, 1}, "默认预测溢出改写差分");
    const auto restored = decode(bytes);
    expect(restored.columns == t.columns && restored.schema.at("x") == t.schema.at("x"), "默认预测溢出往返");
    fast.program = "edition!(2026)\nx { return adaptive(x, x-x'-trunc(p*(v-v')*10,2)) }";
    const auto custom = encode(t, fast);
    expect(column(info(custom)).at("candidates") == Json::array({1}) && decode(custom).columns == t.columns,
           "显式策略预测溢出改写差分");
    fast.columns["x"].candidates = {0};
    reject([&] { encode(t, fast); });
}

void schema_cases() {
    Table t = sample({0, 3334000, 3334, 5000, 10000000});
    t.schema["x"] = {{"type", "real"}, {"scale", 7}, {"encoding", "ratio_1000"}, {"reference", "volume"}};
    t.columns["volume"] = {0, 1000, 1, 1000, 1000};
    t.schema["volume"] = {{"type", "real"}, {"scale", 3}};
    t.columns["y"] = {10, 10, 10, 10, 10};
    t.schema["y"] = {{"type", "real"}, {"scale", 6}};
    auto bytes = encode(t, {"edition!(2026)\ny { return y - x }"});
    expect(t.columns.at("x")[1] == 3334000 && bytes == encode(Table(t), {"edition!(2026)\ny { return y - x }"}),
           "只读输入被量化或与可改写输入不一致");
    expect(residuals(bytes, "y") == Values{10, -332990, -323, -990, -999990}, "预测须使用实际量化值");
    const auto restored = decode(bytes);
    expect(restored.columns.at("x") == Values{0, 333000, 333, 1000, 1000000} &&
           restored.schema.at("x").at("scale") == 6 && restored.schema.at("x").at("reference") == "volume", "比例精度");
    expect(restored.schema.at("x").at("encoding") == "ratio_1000" && !info(bytes).contains("metadata"),
           "量化由列声明记录");
    expect(decode(bytes, {"y"}).columns.at("y") == t.columns.at("y"), "量化列间接依赖");
    t = sample({1, 2, 3});
    for (auto name : {"high", "low", "open", "close"}) {
        t.columns[name] = {10, 20, 30};
        t.schema[name] = {{"type", "integer"}};
    }
    t.columns["low"].front() = 11;
    reject([&] { encode(t); });
    reject([&] { encode(t, {"edition!(2026)\nlow { return low }"}); });
    expect(decode(encode(t, {"edition!(2026)\nhigh {return high} low {return low}"})).columns == t.columns, "显式上下界");
    t = sample({1, 2, 3});
    t.columns["amount"] = {0, 20, 50};
    t.schema["amount"] = {{"type", "integer"}, {"prediction", {
        {"kind", "trade_value"}, {"price", "x"}, {"volume", "x"}, {"multiplier", 10}}}};
    Encoding override{"edition!(2026)\namount { return amount - x * @multiplier }"};
    override.columns["amount"].parameters["multiplier"] = 9;
    const auto block = encode(t, override);
    expect(residuals(block, "amount") == Values{-9, 2, 23} &&
           decode(block).schema.at("amount").at("prediction").at("multiplier") == 10,
           "显式 DSL 参数不应改写同名 schema 乘数");
    for (int i = 0; i < 2; ++i) {
        auto output = decode(encode(t));
        expect(output.columns == t.columns && output.schema.at("amount").at("prediction").at("multiplier") == 10,
               "原 schema 显式乘数");
        t.columns["amount"] = {2, 2, 2};
    }
}

Bytes with_header(std::span<const uint8_t> region, std::span<const uint8_t> payload) {
    Bytes bytes{'M','K','P','\r','\n',0x1a,'\n',0};
    bytes.reserve(12 + region.size() + payload.size());
    for (int b = 0; b < 4; ++b) bytes.push_back(region.size() >> (8 * b));
    bytes.insert(bytes.end(), region.begin(), region.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

void compact_columns(Json& header) {
    auto& streams = header["streams"] = Json::array();
    for (auto& column : header.at("columns")) {
        Json stream = Json::array();
        for (auto key : detail::Stream::fields(column)) {
            auto it = column.find(key);
            if (it == column.end()) stream.push_back(nullptr);
            else {
                stream.push_back(std::move(*it));
                column.erase(it);
            }
        }
        while (stream.back().is_null()) stream.erase(stream.end() - 1);
        column.erase("layout");
        column.erase("raw_size");
        streams.push_back(std::move(stream));
    }
}

Bytes plain_header(Json header, std::span<const uint8_t> payload) {
    if (header.value("column_version", 1) == 2) compact_columns(header);
    const auto text = header.dump();
    return with_header({reinterpret_cast<const uint8_t*>(text.data()), text.size()}, payload);
}

void rewrite_programs() {
    Encoding estimate{"edition!(2026)\nx { @k=median(round(x/1)) return x-@k }"};
    auto a = decode(encode(sample({2, 2}), estimate));
    auto b = decode(encode(sample({7, 8, 9}), estimate));
    auto bytes = encode(merge({a, b}));
    auto header = info(bytes);
    expect(header.at("program").at("source") == estimate.program &&
           column(header).at("parameters").at("k") == 7, "合并后应按整块重估参数");
    expect(decode(bytes).columns.at("x") == Values{2, 2, 7, 8, 9}, "重复时间应保留原顺序");

    Encoding fixed{"edition!(2026)\nx { return minimize!(x-@offset,x) }"};
    fixed.columns["x"].candidates = {1};
    auto first = decode(encode(sample({10, 10}), fixed));
    fixed.columns["x"].candidates = {0};
    fixed.columns["x"].parameters["offset"] = 20;
    auto second = decode(encode(sample({20, 20}), fixed));
    fixed.columns["x"].parameters["offset"] = 30;
    auto third = decode(encode(sample({30}), fixed));
    auto combined = merge({first, second, third});
    const auto& binding = combined.encoding->columns.at("x");
    expect(binding.parameters.at("offset") == 20 && binding.candidates.empty() && binding.layouts.empty(),
           "同一程序的不同路径应合并外部绑定，不固定旧路径");
    expect(decode(encode(combined)).columns == combined.columns, "外部参数不同的块仍应精确恢复");
    expect(merge({sample({1}), second}).encoding->program == fixed.program, "原始数据沿用已有程序");
    auto decimal = sample({1234});
    decimal.schema["x"] = {{"type", "real"}, {"scale", 2}};
    const auto scaled = decode(encode(merge({first, decode(encode(decimal, fixed))})));
    expect(scaled.encoding->program == fixed.program && scaled.schema.at("x").at("scale") == 2 &&
           scaled.columns.at("x") == Values{1000, 1000, 1234}, "同 DSL 不同尺度按最高精度合并");
    auto defaults = decode(encode(sample({1})));
    reject([&] { merge({defaults, second}); });
    reject([&] { merge({second, defaults}); });
    reject([&] { merge({a, second}); });

    auto t = sample({4, 5});
    t.columns["open"] = t.columns["close"] = t.columns["high"] = {10, 20};
    t.columns["low"] = {11, 21};
    for (auto name : {"open", "close", "high", "low"}) t.schema[name] = {{"type", "integer"}};
    Encoding raw{"edition!(2026)\nhigh {return high} low {return low}"};
    const auto restored = decode(encode(t, raw));
    expect(decode(encode(restored)).columns == t.columns, "重写应保留越界行情");
    expect(decode(encode(merge({restored, restored}))).columns.at("low") == Values{11, 21, 11, 21},
           "合并后应能用原程序写回越界行情");
}

void shared_programs() {
    namespace fs = std::filesystem;
    using namespace storage;
    const auto root = fs::temp_directory_path() /
        ("mktpack-share-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto create = [&](const std::string& name, bool packed) {
        fs::create_directories(root / name);
        Database db(root / name, SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE);
        create_index(db);
        if (packed) db.exec("PRAGMA application_id=0x4d4b5450");
    };
    auto append = [&](const std::string& name, int period, Table t, const Encoding& encoding) {
        Database db(root / name, SQLITE_OPEN_READWRITE);
        merge_group_schema(db, "tick", t.schema);
        const auto& time = t.columns.at("time");
        auto bytes = encode(t, encoding);
        PayloadStore(db).write_blob(group_id(db, "tick"), "tick", symbol_id(db, "TEST"), "TEST",
                                    period, time.front(), time.back(), time.size(), bytes);
        return bytes;
    };
    auto count = [&](const std::string& name) {
        Database db(root / name);
        Statement q(db, "SELECT count(*) FROM __mkp_program__");
        q.next();
        return q.integer(0);
    };
    create("base", true);
    create("delta", true);
    create("files", false);
    Encoding a{"edition!(2026)\nx { return adaptive(x,x-1) }"};
    auto first = sample({5, 5, 5, 5});
    first.metadata = {{"note", "源文件已修订"}};
    auto second = sample({4, 1, 6, 8});
    second.columns["time"] = {2, 2, 3, 3};
    const auto x = append("base", 1, first, a);
    const auto y = append("base", 2, second, a);
    expect(count("base") == 1, "常量和变化列应共用程序");
    auto third = sample({-2, 4, 6, 8, 10, 11, 23, 55});
    third.columns["time"] = {4, 4, 5, 5, 6, 6, 7, 7};
    third.metadata = {{"other", {{"symbols", {"X", "Y"}}}}};
    Encoding b{"edition!(2026)\nx { return x-x'''-@bias }"};
    b.columns["x"].parameters["bias"] = -7;
    const auto z = append("delta", 3, third, b);
    // 两库的程序和元数据编号均从 1 起，内容不同。
    merge_dataset(root / "base", root / "delta");
    merge_dataset(root / "base", root / "delta");
    expect(count("base") == 2, "跨库程序编号应按内容重映射且重复合并不增加副本");
    auto result = query(root / "base", "tick", {}, 1, 7, std::vector<std::string>{"x"});
    const Values expected{5, 5, 4, 1, 6, 8, -2, 4, 6, 8, 10, 11};
    expect(result.rows == expected.size() &&
           !std::memcmp(result.columns[0].buffers[1].data(), expected.data(), expected.size() * 8),
           "跨程序切片应保留同时间行顺序");
    expect(symbols(root / "base", "tick", 5, 6) == std::vector<std::string>{"TEST"}, "边界块时间投影");
    merge_dataset(root / "files", root / "base");
    auto file = [&](int period) { return root / "files/tick/TEST" / (std::to_string(period) + ".mkp"); };
    expect(read_file_bytes(file(1)) == x && read_file_bytes(file(2)) == y && read_file_bytes(file(3)) == z,
           "导出独立文件应还原原始头和列帧");
    package(root / "base", root / "slice", {.start=5, .end=7});
    expect(count("slice") == 1, "裁剪后应只保留用到的程序");
    merge_dataset(root / "files", root / "slice");
    expect(info(file(3)).at("program").at("source") == b.program && read(file(3)).metadata == third.metadata &&
           read(file(3)).columns.at("x") == Values{6, 8, 10, 11}, "裁剪保留作者程序并重选初值");
    fs::remove_all(root);
}

void shared_parameters() {
    using namespace storage;
    Database db(":memory:", SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE);
    create_index(db);
    Programs programs{db};
    const auto group = group_id(db, "tick");
    for (int scale : {0, 2, 4}) for (int multiplier : {0, 10, 100}) for (bool constant : {false, true}) {
        Table t;
        t.symbol = "TEST";
        t.schema = {{"time", {{"type", "timestamp"}}}, {"price", {{"type", "real"}, {"scale", 2}}},
                    {"vol", {{"type", "integer"}}}, {"amount", {{"type", "real"}, {"scale", scale},
                    {"prediction", {{"kind", "trade_value"}, {"price", "price"}, {"volume", "vol"}}}}}};
        if (multiplier) t.schema["amount"]["prediction"]["multiplier"] = multiplier;
        for (int i = 0; i < 300; ++i) {
            t.columns["time"].push_back(i);
            t.columns["price"].push_back(12300);
            t.columns["vol"].push_back(i);
            const auto amount = constant ? 0 : 123LL * i * (multiplier ? multiplier : 5);
            t.columns["amount"].push_back(rescale(amount, 0, scale));
        }
        const auto original = encode(t);
        auto bytes = original;
        const auto ids = share_block(db, group, bytes);
        expect(!ids.metadata, "普通块无需元数据编号");
        expect(ids.program == 1, "尺度、常量、估计与指定乘数不应产生不同程序");
        expect(programs.standalone(bytes, ids, "TEST", 300, 0, 299) == original, "块参数应完整还原");
        expect(read_block(bytes, programs.get(ids.program), 300).columns == t.columns, "成交额按块恢复");
    }
}

void compact_header() {
    expect(detail::parse_header_json(R"({"a":[1],"a":false})").at("a") == false, "重复键取最后一项");
    std::string nested(1024, '[');
    nested += "0" + std::string(1024, ']');
    expect(detail::parse_header_json(nested).dump() == nested, "深层数组解析失败");
    // 基线写出的 v1 预测列，直接固定旧字典帧，避免用待测字典重建。
    Bytes old{
        0x28,0xb5,0x2f,0xfd,0x21,0x01,0x99,0x3d,0x01,0x00,0x50,0x2d,0x31,0x33,0x78,0x64,
        0x65,0x63,0x69,0x6d,0x32,0x09,0xfc,0x81,0xf8,0xab,0x58,0xb7,0x0c,0x37,0x8b,0x2a,
        0xe3,0xb4,0xef,0x4b,0x16,0x5b,0xfb,0xf6,0x92,0x3c,0x20,0x0e,0xe8,0xe5,0x4c,0x35,
        0x0b,
    };
    const auto legacy = with_header(old, {});
    expect(column(info(legacy)).at("type") == "decimal" && decode(legacy).columns.at("x") == Values{-13, -13},
           "字典 1 存量块");
    old[5] = 255;
    reject([&] { info(with_header(old, {})); });

    const auto t = sample({-6, 9, 2, 0});
    const auto bytes = encode(t, {"edition!(2026)\nx {return x-x'}"});
    auto [compact, offset] = detail::header(bytes);
    const auto named = info(bytes);
    const auto& d = column(named);
    const auto& stream = compact.at("streams").at(1);
    expect(!named.contains("streams") && !column(compact).contains("size") &&
           stream == Json::array({d.at("size"), d.at("mode"), d.at("bits"), 1, Values{-6}}),
           "声明与流参数分开存储，info 还原具名字段");
    const auto raw = compact.dump();
    expect(raw.size() < named.dump().size(), "紧凑头应小于具名描述");
    Bytes frame(ZSTD_compressBound(raw.size()));
    const auto length = ZSTD_compress(frame.data(), frame.size(), raw.data(), raw.size(), 3);
    expect(!ZSTD_isError(length) && length == offset - 12 &&
           std::memcmp(bytes.data() + 12, frame.data(), length) == 0, "新写头部应使用无字典 Zstd 3");
    for (auto key : {"source", "defaults"}) {
        auto invalid = named;
        invalid["program"][key] = "x {return x}";
        reject([&] { decode(plain_header(invalid, std::span(bytes).subspan(offset))); });
    }
    auto plain = plain_header(named, std::span(bytes).subspan(offset));
    expect(info(plain) == named && decode(plain).columns == t.columns, "明文 JSON 头部");
    auto decimal = named;
    decimal.at("columns").at(1)["type"] = "decimal";
    plain = plain_header(decimal, std::span(bytes).subspan(offset));
    expect(info(plain) == decimal && decode(plain).columns == t.columns &&
           decode(plain).schema.at("x").at("type") == "real", "明文头的存量 decimal 标签");

    compact.at("streams").at(1) = Json::array({d.at("size")});
    const auto broken = detail::assemble(compact, {Bytes(bytes.begin() + offset, bytes.end())});
    reject([&] { decode(broken); });
    expect(decode(broken, {"time"}).columns.at("time") == t.columns.at("time"), "投影仅取无关流的长度");
    compact.at("streams").erase(1);
    reject([&] { info(detail::assemble(compact, {})); });
}

void projection() {
    auto t = sample({12, 15, 20, 26, 13, 17, 19, 11});
    t.columns["a"] = {3, 7, 9, 17, 5, -2, 6, 7};
    t.columns["p1"] = {10, 11, 10, 11, 11, 12, 11, 0};
    t.columns["p2"] = {11, 10, 11, 0, 12, 11, 12, 0};
    t.columns["q1"] = {8, 19, 7, 20, 21, 33, 22, 0};
    t.columns["q2"] = {19, 7, 20, 0, 32, 22, 33, 0};
    t.columns["z"] = {1, 2, 1, 2, 1, 2, 1, 2};
    for (auto name : {"a", "p1", "p2", "q1", "q2", "z"}) t.schema[name] = {{"type", "integer"}};
    Encoding options{R"(edition!(2026)
        prices = [p1, p2]
        sizes = [q1, q2]
        mid = trunc((p1+p2)/2, 0)
        a { return minimize!(a - z, a - x - mid) }
        x { return x - q1 - mid }
        q1 {
            @k = median(round(z/1))
            return q1 - get(sizes', find_nonzero(prices', p1), 0) - @k
        }
        q2 { return sparse(zigzag(q2 - get(sizes', find_nonzero(prices', p2), 0))) }
        p1 { return p1 - p2 }
        z { return minimize!(z, z-a) }
    )"};
    options.columns["a"].candidates = {1};
    options.columns["z"].candidates = {0};
    auto bytes = encode(t, options);
    const auto all = decode(bytes);
    expect(all.columns == t.columns && all.metadata == t.metadata, "盘口跨档递推与同行逆序依赖");
    for (const auto& [name, values] : t.columns) {
        const auto projected = decode(bytes, {name});
        expect(projected.columns == Columns{{name, values}} && projected.schema == Json{{name, all.schema.at(name)}},
               "单列投影只返回目标列");
    }
    options.columns["a"].candidates = {0};
    options.columns["z"].candidates = {1};
    reject([&] { encode(t, options); });

    // z 只用于未选分支和写入估计。损坏它的候选编号或载荷都不妨碍恢复 a。
    auto header = info(bytes);
    size_t offset = 12;
    for (int i = 0; i < 4; ++i) offset += size_t(bytes[8 + i]) << (i * 8);
    header["columns"].back()["candidates"] = {9};
    const auto invalid = plain_header(header, std::span(bytes).subspan(offset));
    reject([&] { decode(invalid); });
    expect(decode(invalid, {"a"}).columns == Columns{{"a", t.columns.at("a")}}, "无关列无需构造数值计划");
    bytes[bytes.size() - column(header, "z").at("size").get<size_t>()] ^= 0xff;
    reject([&] { decode(bytes); });

    const auto root = std::filesystem::temp_directory_path() /
        ("mktpack-projection-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(root);
    {
        storage::Database db(root, SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE);
        storage::create_index(db);
        auto group = storage::group_id(db, "tick");
        storage::merge_group_schema(db, "tick", all.schema);
        storage::PayloadStore(db).write_blob(group, "tick", storage::symbol_id(db, "TEST"), "TEST",
                                             20260101, 0, 3, 8, bytes);
    }
    for (std::vector<std::string> names : {std::vector<std::string>{"a"}, {"a", "q2", "x"}, {"x", "q2", "a"}}) {
        const auto slice = query(root, "tick", {}, 1, 3, names);
        expect(slice.names == names && slice.rows == 4, "投影列顺序与左闭右开切片");
        for (size_t i = 0; i < names.size(); ++i)
            expect(!std::memcmp(slice.columns[i].buffers[1].data(), t.columns.at(names[i]).data() + 2,
                                4 * sizeof(int64_t)), "切片首行继承历史，重复时间保持源顺序");
    }
    std::filesystem::remove_all(root);

    auto short_block = sample({11, 12});
    short_block.columns["z"] = {1, 2};
    short_block.schema["z"] = {{"type", "integer"}};
    bytes = encode(short_block, {"edition!(2026)\nx {return x - z - z''} z {return z}"});
    bytes[bytes.size() - column(info(bytes), "z").at("size").get<size_t>()] ^= 0xff;
    reject([&] { decode(bytes); });
    expect(decode(bytes, {"x"}).columns == Columns{{"x", {11, 12}}}, "纯初值列不需要同行和历史依赖");
}

void projection_scratch() {
    auto t = sample({11, 12, 13, 14, 15, 16});
    t.schema["p"] = {{"type", "integer"}};
    for (auto p : {Values{8, 7, 6, 5, 4, 3}, Values{2, 3, 2, 3, 4, 3}}) {
        t.columns["p"] = p;
        const auto bytes = encode(t, {"edition!(2026)\nx {return x-p} p {return sparse(zigzag(p-p''))}"});
        expect(decode(bytes, {"x"}).columns.at("x") == t.columns.at("x"), "稀疏依赖残留上一块的值");
    }
}

void output_buffers() {
    auto t = sample({100, 203, -510, 45});
    t.schema["p"] = t.schema["x"] = {{"type", "real"}, {"scale", 2}};
    auto out = storage::init_mkp_output(t.schema, {"x", "time", "p", "x"}, 6);
    for (auto p : {Values{33, 99, 31, 90}, t.columns.at("x")}) {
        t.columns["p"] = p;
        const auto bytes = encode(t, {"edition!(2026)\nx {return sparse(zigzag(x-p))}"});
        reject([&] { out.read_block(bytes, nullptr, 3, 1); });
        out.read_block(bytes, nullptr, 4, 1);
        for (size_t i = 0; i < out.result.names.size(); ++i) {
            const auto& name = out.result.names[i];
            const auto* data = out.result.columns[i].buffers[1].data() + 8;
            for (size_t j = 0; j < 4; ++j) {
                const auto x = t.columns.at(name)[j];
                const auto expected = name == "time" ? x : std::bit_cast<int64_t>(double(x) / 100);
                expect(!std::memcmp(data + j * 8, &expected, 8), "原地恢复、尺度转换或重复投影错误");
            }
        }
    }
}

void invalid_block() {
    Encoding encoding{"edition!(2026)\nx { return adaptive(x, x-x') }"};
    encoding.columns["x"].candidates = {0};
    auto bytes = encode(sample({10, 25, -50}), encoding);
    const auto header = info(bytes);
    size_t offset = 12;
    for (int i = 0; i < 4; ++i) offset += size_t(bytes[8 + i]) << (i * 8);
    const auto payload = std::span<const uint8_t>(bytes).subspan(offset);
    auto invalid = [&](std::string key, const Json& value) {
        auto copy = header;
        copy.at("columns").at(1)[key] = value;
        reject([&] { decode(plain_header(copy, payload)); });
    };
    invalid("factor", 0);
    invalid("initial", Json::array());
    invalid("candidates", Json::array({3}));
    invalid("mode", 1 - column(header).at("mode").get<int>());
    auto unsupported = header;
    unsupported["column_version"] = 3;
    reject([&] { decode(plain_header(unsupported, payload)); });
    bytes.pop_back();
    reject([&] { decode(bytes); });

    auto t = sample({2, 2, 3});
    t.columns["time"] = {0, 0, 0};
    auto sparse = info(encode(t, {"edition!(2026)\nx { return sparse(zigzag(x-x')) }"}));
    auto& desc = sparse["columns"][1];
    for (auto pairs : {detail::U{0, 2}, detail::U{3, 2}, detail::U{2, 0}}) {
        auto packed = detail::pack(pairs);
        packed.describe(desc);
        reject([&] { decode(plain_header(sparse, packed.payload)); });
    }
    desc["nonzero"] = 3;
    desc["size"] = 0;
    reject([&] { decode(plain_header(sparse, {})); });
    desc.erase("nonzero");
    reject([&] { decode(plain_header(sparse, {})); });
}

// 直接列出 v1 的归一化残差。整数流故意用非零占位，检验首行只取 first。
struct Legacy {
    Json header;
    Bytes payload;

    explicit Legacy(size_t rows) : header{{"version", 1}, {"codec", "predictive"}, {"rows", rows},
        {"symbol", "TEST"}, {"metadata", {{"symbol", "TEST"}, {"group", "tick"}, {"source", "column_test"}}},
        {"columns", Json::array()}} {}

    void add(Json d, Values stream = {}, int mode = 0) {
        const auto& transform = d.at("transform");
        const bool ratio = transform == "ratio_1000" && !d.at("centered").get<bool>();
        detail::U packed;
        for (size_t i = 0; i < stream.size(); ++i)
            packed.push_back(ratio || (transform == "changes" && i % 2 == 0) ? stream[i] : detail::zz(stream[i]));
        if (packed.empty()) d["size"] = 0;
        else if (mode == 1) {
            Bytes planes(packed.size() * 8);
            uint64_t bits = 0;
            for (size_t i = 0; i < packed.size(); ++i) {
                bits |= packed[i];
                for (int j = 0; j < 8; ++j) planes[j * packed.size() + i] = packed[i] >> (8 * j);
            }
            Bytes frame(ZSTD_compressBound(planes.size()));
            frame.resize(ZSTD_compress(frame.data(), frame.size(), planes.data(), planes.size(), 9));
            d.update({{"size", frame.size()}, {"raw_size", planes.size()}, {"mode", 1},
                      {"bits", std::max(1, int(std::bit_width(bits)))}});
            payload.insert(payload.end(), frame.begin(), frame.end());
        }
        else {
            auto compressed = detail::pack(packed, mode);
            compressed.describe(d);
            const auto& frame = compressed.payload;
            payload.insert(payload.end(), frame.begin(), frame.end());
        }
        header["columns"].push_back(std::move(d));
    }
};

void predictive() {
    Legacy block(6);
    const auto levels = [](const char* price) -> Json {
        return {{"kind", "level_quantity"}, {"price", price}, {"prices", {"p1", "p2"}}, {"quantities", {"q1", "q2"}}};
    };
    const Json trade = {{"kind", "trade_value"}, {"price", "last price"}, {"volume", "v"}};
    auto scaled = trade;
    scaled["multiplier"] = 7;
    block.add({{"name", "amount"}, {"type", "decimal"}, {"scale", 1}, {"prediction", scaled},
               {"transform", "trade_value"}, {"first", 1000}, {"factor", 3}}, {5, 1, -1, 0, 2, -1}, 1);
    block.add({{"name", "wide"}, {"type", "real"}, {"scale", 4}, {"prediction", trade},
               {"transform", "trade_value"}, {"first", 1}, {"factor", 1}}, {7, 0, 0, 0, 0, 0});
    block.add({{"name", "flat"}, {"type", "real"}, {"first", -7}, {"transform", "constant"},
               {"prediction", {{"kind", "trade_value"}, {"price", "absent"}, {"volume", "absent"}}}});
    block.add({{"name", "time"}, {"type", "timestamp"}, {"transform", "delta"}, {"first", 10},
               {"factor", 5}}, {99, 0, 1, 1, 0, 1}, 1);
    block.add({{"name", "v"}, {"type", "integer"}, {"scale", 1}, {"scale_group", "mixed"}, {"transform", "changes"},
               {"changes", 2}, {"first", 11}, {"factor", 2}}, {2, 3, 2, -4});
    block.add({{"name", "q1"}, {"type", "integer"}, {"prediction", levels("p1")},
               {"transform", "level_quantity"}, {"first", 11}, {"factor", 1}}, {1, 4, 9, 20, 5, -1});
    block.add({{"name", "q2"}, {"type", "real"}, {"scale", 1}, {"prediction", levels("p2")},
               {"transform", "level_quantity"}, {"first", 19}, {"factor", 1}}, {2, -2, 17, 21, 3, 8}, 1);
    block.add({{"name", "p1"}, {"type", "real"}, {"scale", 2}, {"scale_group", "quotes"},
               {"prediction", {{"kind", "reference"}, {"column", "last price"}}},
               {"transform", "reference"}, {"first", 1000}, {"factor", 5}}, {99, -4, -225, -230, -37, 202}, 1);
    block.add({{"name", "p2"}, {"type", "real"}, {"scale", 1}, {"scale_group", "mixed"},
               {"prediction", {{"kind", "reference"}, {"column", "p1"}}},
               {"transform", "delta"}, {"first", 990}, {"factor", 10}}, {6, 1, -100, 101, 0, -101});
    block.add({{"name", "last price"}, {"type", "decimal"}, {"scale", 2}, {"scale_group", "quotes"},
               {"transform", "direct"}, {"first", 1234}, {"factor", 5}}, {123, 202, 225, 230, 239, 0}, 1);

    const Columns expected{{"time", {10, 10, 15, 20, 20, 25}}, {"v", {11, 11, 17, 17, 9, 9}},
        {"last price", {1234, 1010, 1125, 1150, 1195, 0}}, {"p1", {1000, 990, 0, 0, 1010, 1010}},
        {"p2", {990, 1000, 0, 1010, 1010, 0}}, {"q1", {11, 23, 9, 20, 26, 25}}, {"q2", {19, 9, 17, 21, 24, 8}},
        {"amount", {1000, 1003, 1472, 1472, 809, 806}}, {"wide", {1, 1, 67501, 67501, -28099, -28099}},
        {"flat", Values(6, -7)}};
    const auto bytes = detail::assemble(block.header, {block.payload});
    expect(bytes[12] == 0x28 && info(bytes) == block.header, "存量压缩头应保留原列描述");
    const auto t = decode(bytes);
    expect(t.symbol == "TEST" && t.metadata == Json{{"source", "column_test"}} && t.columns == expected,
           "存量预测整数、重复时间或元数据错误");
    for (const auto& d : block.header.at("columns")) {
        const std::string name = d.at("name");
        Json spec{{"type", d.at("type") == "decimal" ? Json("real") : d.at("type")}, {"scale", d.value("scale", 0)}};
        for (auto key : {"prediction", "scale_group"}) if (d.contains(key)) spec[key] = d.at(key);
        const auto projection = decode(bytes, {name});
        expect(t.schema.at(name) == spec && projection.schema == Json{{name, spec}} &&
               projection.columns == Columns{{name, expected.at(name)}} && projection.metadata == t.metadata,
               "存量列类型、尺度、预测声明或单列投影错误");
    }
    block.header["column_version"] = 1;
    expect(decode(plain_header(block.header, block.payload)).columns == expected, "显式列描述 v1");
    block.payload[block.payload.size() - column(block.header, "last price").at("size").get<size_t>()] = 0;
    const auto broken = plain_header(block.header, block.payload);
    reject([&] { decode(broken, {"q1"}); });
    expect(decode(broken, {"p2", "flat"}).columns == Columns{{"p2", expected.at("p2")}, {"flat", expected.at("flat")}},
           "常量和回退到差分的列不应依赖声明的预测");
    expect(decode(broken, {}).columns.empty(), "存量空投影");

    Legacy single(1);
    single.add({{"name", "x"}, {"type", "integer"}, {"transform", "reference"}, {"first", 77},
                {"prediction", {{"column", "z"}}}, {"factor", 1}}, {0});
    single.add({{"name", "z"}, {"type", "integer"}, {"transform", "direct"}, {"first", 88}, {"factor", 1}}, {0});
    single.payload[column(single.header).at("size").get<size_t>()] ^= 0xff;
    const auto one = plain_header(single.header, single.payload);
    reject([&] { decode(one); });
    expect(decode(one, {"x"}).columns == Columns{{"x", {77}}}, "存量单行参照列只需 first");
    single.header["columns"][0]["prediction"]["column"] = "不存在";
    const auto missing = plain_header(single.header, single.payload);
    expect(decode(missing, {}).columns.empty(), "空投影无需翻译未选公式");
    reject([&] { decode(missing, {"x"}); });

    Legacy wide(3);
    constexpr int64_t unit = 1'000'000'000'000'000'000;
    wide.add({{"name", "v"}, {"type", "real"}, {"scale", 18}, {"transform", "direct"}, {"first", -9 * unit},
              {"factor", unit}}, {0, 9, -9}, 1);
    wide.add({{"name", "last price"}, {"type", "real"}, {"scale", 18}, {"transform", "constant"}, {"first", 2 * unit}});
    wide.add({{"name", "amount"}, {"type", "integer"}, {"prediction", trade}, {"transform", "trade_value"},
              {"first", 1}, {"factor", 1}}, {0, 1, -2});
    wide.add({{"name", "x"}, {"type", "integer"}, {"transform", "direct"}, {"first", 1},
              {"factor", INT64_MIN}}, {2, 1, 0});
    const auto restored = decode(plain_header(wide.header, wide.payload));
    expect(restored.columns.at("amount") == Values{1, 38, 0},
           "存量成交量差超出 int64，价格与量合计 36 位小数");
    expect(restored.columns.at("x") == Values{1, INT64_MIN, 0}, "存量有符号因数及首行占位");
}

void legacy_ohlc() {
    Legacy block(3);
    block.header.erase("codec");
    block.add({{"name", "close"}, {"type", "decimal"}, {"scale", 2}, {"transform", "delta"},
               {"factor", 5}, {"first", 10}}, {1, 2, -3});
    for (auto [name, stream] : Columns{{"open", {-1, 1, 0}}, {"high", {0, 1, 1}}, {"low", {1, 0, 1}}})
        block.add({{"name", name}, {"type", "decimal"}, {"scale", 2}, {"transform", name}, {"factor", 5}}, stream);
    block.add({{"name", "v"}, {"type", "real"}, {"scale", 1}, {"transform", "direct"}, {"factor", 2}}, {4, 0, 2});
    for (bool centered : {false, true})
        block.add({{"name", centered ? "buy" : "sell"}, {"type", "decimal"}, {"scale", 4},
                   {"transform", "ratio_1000"}, {"factor", 1}, {"centered", centered}, {"reference", "v"}},
                  centered ? Values{-250, -500, 500} : Values{250, 0, 1000});
    const auto bytes = plain_header(block.header, block.payload);
    const Columns expected{{"open", {45, 55, 60}}, {"high", {50, 65, 65}}, {"low", {40, 55, 40}},
        {"close", {50, 60, 45}}, {"v", {8, 0, 4}}, {"buy", {2000, 0, 4000}}, {"sell", {2000, 0, 4000}}};
    expect(decode(bytes).columns == expected, "存量 OHLC 和千分比");
    for (const auto& [name, values] : expected)
        expect(decode(bytes, {name}).columns == Columns{{name, values}}, "存量 OHLC 和千分比投影");
}

void mixed_files() {
    Legacy old(3);
    old.add({{"name", "time"}, {"type", "timestamp"}, {"transform", "delta"}, {"first", 10}, {"factor", 1}}, {1, 0, 2});
    old.add({{"name", "x"}, {"type", "decimal"}, {"scale", 1}, {"transform", "direct"},
             {"first", 41}, {"factor", 3}}, {1, 10, -3});
    old.header["metadata"].erase("source");
    auto current = sample({1001, 1111, 1120});
    current.columns["time"] = {9, 10, 11};
    current.schema["x"] = {{"type", "real"}, {"scale", 2}};
    write("column-v1.mkp", plain_header(old.header, old.payload));
    write("column-v2.mkp", current);
    merge_files({"column-v1.mkp", "column-v2.mkp"}, "column-merged.mkp");
    auto result = read("column-merged.mkp");
    const auto header = info("column-merged.mkp");
    expect(header.at("column_version") == 2 && !header.contains("metadata") &&
           result.columns == Columns{{"time", {9, 10, 10, 10, 11, 12}}, {"x", {1001, 410, 300, 1111, 1120, -90}}} &&
           result.schema.at("x") == current.schema.at("x") && result.symbol == current.symbol,
           "混合文件合并应保留最高精度、同时间源顺序和品种，省去旧版自动元数据");
    for (auto file : {"column-v1.mkp", "column-v2.mkp", "column-merged.mkp"}) std::filesystem::remove(file);
}

const auto path = "column-test.mkp";
Table file_sample() {
    auto t = sample({17, 12, 13, -10, INT64_MIN, INT64_MAX});
    t.columns["z"] = {4, 5, 6, -1, 0, 7};
    t.schema["z"] = {{"type", "integer"}};
    return t;
}
}

int main(int argc, char**) {
    if (argc > 1) {
        const auto restored = mktpack::read(path);
        const auto expected = file_sample();
        expect(restored.columns == expected.columns && restored.symbol == expected.symbol && restored.metadata == expected.metadata, "独立进程读取失败");
        std::filesystem::remove(path);
        return 0;
    }
    paths();
    program_bindings();
    boundaries();
    estimates();
    selection();
    packing_budgets();
    shared_layouts();
    long_blocks();
    sparse_layouts();
    sparse_residuals();
    sparse_constants();
    mixed_scales();
    prediction_overflow();
    schema_cases();
    compact_header();
    shared_parameters();
    rewrite_programs();
    shared_programs();
    projection();
    projection_scratch();
    output_buffers();
    invalid_block();
    predictive();
    legacy_ohlc();
    mixed_files();
    const auto t = file_sample();
    Encoding encoding{R"(edition!(2026)
        x { @k = median(round(x / z)) return adaptive(x, x - z*@k) }
        z { return z - x' }
    )"};
    encoding.columns["x"].parameters["k"] = -3;
    write(path, t, encoding);
    expect(info(path) == info(encode(t, encoding)), "文件与内存列描述不一致");
}
