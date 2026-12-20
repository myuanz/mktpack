#include "column_codec.hpp"
#include <algorithm>
#include <bit>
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
    t.metadata = {{"symbol", "TEST"}, {"source", "column_test"}};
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
            const auto* stream = detail::unpack_stream(bytes, offset, d, count);
            Values result;
            for (size_t i = 0; i < count; ++i)
                result.push_back(detail::checked(__int128(detail::unzz(stream[i])) * d.at("factor").get<uint64_t>()));
            return result;
        }
        offset += d.at("size").get<size_t>();
    }
    throw std::runtime_error("未找到整数流");
}

void paths() {
    const auto t = sample({10, 14, 24, 38, 58});
    Encoding options{R"(
        second(x) {
            v = x - x'
            r = smallest[v - v', @k - x, v, v]
            z = zigzag(gcd(r))
            return zstd(smallest[byteplane(z), bitplane(z)])
        }
        x { return second(x) }
    )"};
    options.columns["x"].parameters["k"] = 10;
    options.columns["x"].layouts = {0};
    const auto first = encode(t, options);
    const auto header = info(first);
    expect(header.at("version") == 1 && header.at("column_version") == 2, "外壳及列描述版本");
    expect(header.at("program").at("source") == options.program, "未保留正向源码");
    const auto& d = column(header);
    expect(d.at("initial") == Values{10, 14} && d.at("factor") == 2 && d.at("mode") == 1, "二阶初值、公因数、字节排列");
    expect(d.at("raw_size") == 24 && d.at("bits") == 3 && !d.contains("parameters"), "残差数量、位宽与未选参数");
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
    reject([&] { encode(t, {"x { return x - @missing }"}); });
    reject([&] { encode(t, {"x { return x * 2 }"}); });
    reject([&] { encode(t, {"x { return constant(x) }"}); });
    options = {"x { return adaptive(x, x - @missing) }"};
    options.columns["x"].candidates = {1};
    auto adaptive = encode(t, options);
    expect(residuals(adaptive) == Values{4, 10, 14, 20}, "数值编号受物理排列干扰");
    const auto layout = column(info(adaptive));
    expect(layout.at("mode") == detail::pack({4, 10, 14, 20}).second.at("mode") &&
           layout.at("layouts").at(0) == layout.at("mode"), "共享整数流的两种物理排列应取短者");
    expect(decode(adaptive).columns == t.columns, "物理排列选择未写回");
}

void boundaries() {
    for (Values values : {Values{}, Values{7}, Values{7, 8}}) {
        auto t = sample(values);
        auto bytes = encode(t, {"x { return x - x''' }"});
        const auto d = column(info(bytes));
        expect(d.at("initial") == values && d.at("size") == 0, "短块初值错误");
        expect(decode(bytes).columns == t.columns, "短块往返");
        t = sample(Values(values.size(), 7));
        bytes = encode(t, {"x { return adaptive(x, x - @unused) }"});
        const auto constant = column(info(bytes));
        expect(constant.at("layout") == "constant" && constant.at("size") == 0 &&
               constant.at("initial").size() == (values.empty() ? 0 : 1), "常量初值");
        expect(decode(bytes).columns == t.columns, "常量往返");
    }
    auto t = sample({INT64_MIN, 0, INT64_MIN, 0});
    auto bytes = encode(t, {"x { return gcd(x) }"});
    expect(column(info(bytes)).at("factor") == (uint64_t(1) << 63) && decode(bytes).columns == t.columns,
           "宽公因数");
    t = sample({INT64_MIN, INT64_MIN, INT64_MAX, INT64_MAX, 0, 0});
    bytes = encode(t, {"x { return changes(x) }"});
    const auto d = column(info(bytes));
    expect(d.at("initial") == Values{INT64_MIN} && d.at("changes") == 2, "稀疏变化布局");
    expect(decode(bytes).columns == t.columns, "稀疏变化模加减");
    t.columns["x ; return"] = t.columns.at("x");
    t.schema["x ; return"] = t.schema.at("x");
    expect(decode(encode(t)).columns == t.columns, "任意外部列名");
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
    const auto output = decode(encode(t));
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
    const auto bytes = encode(t);
    const auto d = column(info(bytes));
    expect(d.at("candidates") == Json::array({1}) && !d.contains("parameters") &&
           d.at("initial") == Values{3} && residuals(bytes) == Values{1, 1}, "默认预测溢出改写差分");
    const auto restored = decode(bytes);
    expect(restored.columns == t.columns && restored.schema.at("x") == t.schema.at("x"), "默认预测溢出往返");
    reject([&] { encode(t, {"x { return adaptive(x, x-x'-trunc(p*(v-v')*10,2)) }"}); });
}

void schema_cases() {
    Table t = sample({0, 3334000, 3334, 5000, 10000000});
    t.schema["x"] = {{"type", "real"}, {"scale", 7}, {"encoding", "ratio_1000"}, {"reference", "volume"}};
    t.columns["volume"] = {0, 1000, 1, 1000, 1000};
    t.schema["volume"] = {{"type", "real"}, {"scale", 3}};
    t.columns["y"] = {10, 10, 10, 10, 10};
    t.schema["y"] = {{"type", "real"}, {"scale", 6}};
    auto bytes = encode(t, {"y { return y - x }"});
    expect(residuals(bytes, "y") == Values{10, -332990, -323, -990, -999990}, "预测须使用实际量化值");
    const auto restored = decode(bytes);
    expect(restored.columns.at("x") == Values{0, 333000, 333, 1000, 1000000} &&
           restored.schema.at("x").at("scale") == 6 && restored.schema.at("x").at("reference") == "volume", "比例精度");
    expect(restored.metadata.at("lossy_columns").at("x") == Json{{"ratio_step", 0.001}, {"reference", "volume"}},
           "显式量化元数据");
    expect(decode(bytes, {"y"}).columns.at("y") == t.columns.at("y"), "量化列间接依赖");
    t = sample({1, 2, 3});
    for (auto name : {"high", "low", "open", "close"}) {
        t.columns[name] = {10, 20, 30};
        t.schema[name] = {{"type", "integer"}};
    }
    t.columns["low"].front() = 11;
    reject([&] { encode(t); });
    reject([&] { encode(t, {"low { return low }"}); });
    expect(decode(encode(t, {"high {return high} low {return low}"})).columns == t.columns, "显式上下界");
    t = sample({1, 2, 3});
    t.columns["amount"] = {0, 20, 50};
    t.schema["amount"] = {{"type", "integer"}, {"prediction", {
        {"kind", "trade_value"}, {"price", "x"}, {"volume", "x"}, {"multiplier", 10}}}};
    Encoding override{"amount { return amount - x * @multiplier }"};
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

Bytes plain_header(const Json& header, std::span<const uint8_t> payload) {
    const auto text = header.dump();
    Bytes bytes{'M','K','P','\r','\n',0x1a,'\n',0};
    bytes.reserve(12 + text.size() + payload.size());
    for (int b = 0; b < 4; ++b) bytes.push_back(text.size() >> (8 * b));
    bytes.insert(bytes.end(), text.begin(), text.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

void invalid_block() {
    auto bytes = encode(sample({10, 25, -50}), {"x { return adaptive(x, x-x') }"});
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
}

// 直接列出 v1 的归一化残差。整数流故意用非零占位，检验首行只取 first。
struct Legacy {
    Json header;
    Bytes payload;

    explicit Legacy(size_t rows) : header{{"version", 1}, {"codec", "predictive"}, {"rows", rows},
        {"metadata", {{"symbol", "TEST"}, {"source", "column_test"}}}, {"columns", Json::array()}} {}

    void add(Json d, Values stream = {}, int mode = 0) {
        const auto& transform = d.at("transform");
        const bool ratio = transform == "ratio_1000" && !d.at("centered").get<bool>();
        detail::U packed;
        for (size_t i = 0; i < stream.size(); ++i)
            packed.push_back(ratio || (transform == "changes" && i % 2 == 0) ? stream[i] : detail::zz(stream[i]));
        if (packed.empty()) d["size"] = 0;
        else {
            auto [frame, layout] = detail::pack(packed, mode);
            d.update(layout);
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
    expect(t.metadata == block.header.at("metadata") && t.columns == expected, "存量预测整数、重复时间或元数据错误");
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
    auto current = sample({1001, 1111, 1120});
    current.columns["time"] = {9, 10, 11};
    current.schema["x"] = {{"type", "real"}, {"scale", 2}};
    write("column-v1.mkp", plain_header(old.header, old.payload));
    write("column-v2.mkp", current);
    merge_files({"column-v1.mkp", "column-v2.mkp"}, "column-merged.mkp");
    auto result = read("column-merged.mkp");
    expect(info("column-merged.mkp").at("column_version") == 2 &&
           result.columns == Columns{{"time", {9, 10, 10, 10, 11, 12}}, {"x", {1001, 410, 300, 1111, 1120, -90}}} &&
           result.schema.at("x") == current.schema.at("x") && result.metadata == current.metadata,
           "混合文件合并应保留最高精度、同时间源顺序和元数据，写出列描述 v2");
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
        expect(restored.columns == expected.columns && restored.metadata == expected.metadata, "独立进程读取失败");
        std::filesystem::remove(path);
        return 0;
    }
    paths();
    boundaries();
    mixed_scales();
    prediction_overflow();
    schema_cases();
    invalid_block();
    predictive();
    legacy_ohlc();
    mixed_files();
    const auto t = file_sample();
    Encoding encoding{R"(
        x { @k = median(round(x / z)) return adaptive(x, x - z*@k) }
        z { return z - x' }
    )"};
    encoding.columns["x"].parameters["k"] = -3;
    write(path, t, encoding);
    expect(info(path) == info(encode(t, encoding)), "文件与内存列描述不一致");
}
