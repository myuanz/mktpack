#include "column_codec.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>

namespace mktpack::detail {
namespace {
using Values = std::vector<int64_t>;
using Wide = __int128;

void encode_ratio(Values& values, const Values& volume, int volume_scale, Json& d, Bytes& payload) {
    const int scale = d.at("scale");
    const auto common = std::max(scale, volume_scale);
    check(volume_scale + 3 <= 18, "比例恢复精度超出18位");
    U stream(values.size());
    for (size_t i = 0; i < values.size(); ++i) {
        const auto v = rescale(volume[i], volume_scale, common);
        const auto b = rescale(values[i], scale, common);
        check(v >= 0 && b >= 0 && b <= v, "比例列必须位于0与参照列之间");
        stream[i] = v ? (Wide(b) * 2000 + v) / (Wide(v) * 2) : 0;
        // 其他公式引用比例列时，写入与读取必须看到相同的量化值。
        values[i] = checked(Wide(volume[i]) * stream[i]);
    }
    d["layout"] = "ratio_1000";
    d["type"] = "real";
    d["scale"] = volume_scale + 3;
    if (!stream.empty()) {
        auto [bytes, packing] = pack(stream);
        for (auto& q : stream) q = zz(int64_t(q) - 500);
        auto [centered, layout] = pack(stream);
        if (centered.size() < bytes.size()) {
            d["centered"] = true;
            bytes = std::move(centered);
            packing = std::move(layout);
        }
        d.update(packing);
        payload = std::move(bytes);
    }
}

// 继续使用原 trade_value schema 的乘数估计，DSL 块参数由写入者提供。
int64_t estimate_multiplier(const Values& amount, const Values& price, const Values& volume, int scale) {
    const auto unit = std::pow(10.L, scale);
    Values samples;
    for (size_t i = 1; i < amount.size() && samples.size() < 1024; ++i) {
        const auto dv = Wide(volume[i]) - volume[i - 1];
        const auto da = Wide(amount[i]) - amount[i - 1];
        if (dv <= 0 || da <= 0 || price[i] <= 0) continue;
        const auto rounded = std::round(da * unit / (static_cast<long double>(dv) * price[i]));
        if (rounded >= 1 && rounded < std::ldexp(1.L, 63)) samples.push_back(static_cast<int64_t>(rounded));
    }
    if (samples.empty()) return 1;
    const auto mid = samples.begin() + samples.size() / 2;
    std::nth_element(samples.begin(), mid, samples.end());
    return *mid;
}

bool has_ohlc(const Columns& columns) {
    return columns.contains("open") && columns.contains("close") &&
           columns.contains("high") && columns.contains("low");
}
}

void prepare_columns(Columns& columns, Json& schema, Json& header, std::vector<Bytes>& payload) {
    std::map<std::string, int> scales;
    for (const auto& [name, values] : columns) {
        auto& spec = schema.at(name);
        if (spec.contains("scale_group")) {
            auto& scale = scales[spec.at("scale_group").get<std::string>()];
            scale = std::max(scale, spec.value("scale", 0));
        }
    }
    auto align = [&](const std::string& name, int scale) {
        auto& spec = schema.at(name);
        int from = spec.value("scale", 0);
        if (scale != from)
            for (auto& value : columns.at(name)) value = rescale(value, from, scale);
        spec["scale"] = scale;
        if (scale && spec.at("type") == "integer") spec["type"] = "real";
    };
    for (const auto& [name, values] : columns) {
        const auto& spec = schema.at(name);
        if (spec.contains("scale_group")) align(name, scales.at(spec.at("scale_group")));
    }
    if (has_ohlc(columns)) {
        int scale = 0;
        for (auto name : {"open", "close", "high", "low"})
            scale = std::max(scale, schema.at(name).value("scale", 0));
        for (auto name : {"open", "close", "high", "low"}) align(name, scale);
    }
    for (auto& [name, values] : columns) {
        const auto& spec = schema.at(name);
        Json d{{"name", name}, {"type", decimal_as_real(spec.at("type"))},
               {"scale", spec.value("scale", 0)}, {"size", 0}};
        for (auto key : {"scale_group", "prediction"}) if (spec.contains(key)) d[key] = spec.at(key);
        payload.emplace_back();
        if (spec.value("encoding", "") == "ratio_1000") {
            const std::string reference = spec.at("reference");
            const auto& ref = schema.at(reference);
            check(ref.value("encoding", "") != "ratio_1000", "比例列需要无损参照列");
            d["reference"] = reference;
            encode_ratio(values, columns.at(reference), ref.value("scale", 0), d, payload.back());
            header["metadata"]["lossy_columns"][name] = {{"reference", reference}, {"ratio_step", 0.001}};
        }
        header["columns"].push_back(std::move(d));
    }
}

// 默认程序在独立作用域下按列序号引用输入，外部列名无需符合 DSL 标识符规则。
Encoding schema_encoding(const Columns& columns, Json& descriptions, const std::vector<bool>& specified,
                         std::vector<bool>& constants) {
    Encoding result;
    std::map<std::string, size_t> ids;
    for (size_t i = 0; i < descriptions.size(); ++i) ids.emplace(descriptions[i].at("name"), i);
    auto ref = [&](const std::string& name) { return "c" + std::to_string(ids.at(name)); };
    auto vector = [&](const Json& names) {
        std::string code = "[";
        for (const auto& name : names) {
            if (code.size() > 1) code += ",";
            code += ref(name);
        }
        return code + "]";
    };
    const bool ohlc = has_ohlc(columns);
    if (ohlc && !(specified[ids.at("high")] && specified[ids.at("low")])) {
        const auto& open = columns.at("open");
        const auto& close = columns.at("close");
        const auto& high = columns.at("high");
        const auto& low = columns.at("low");
        for (size_t i = 0; i < open.size(); ++i)
            check(high[i] >= std::max(open[i], close[i]) && low[i] <= std::min(open[i], close[i]), "OHLC 关系错误");
    }
    std::map<std::string, uint64_t> factors;
    for (const auto& d : descriptions) if (d.contains("scale_group")) {
        auto& gcd = factors[d.at("scale_group").get<std::string>()];
        for (auto value : columns.at(d.at("name"))) {
            gcd = std::gcd(gcd, value < 0 ? 0 - uint64_t(value) : uint64_t(value));
            if (gcd == 1) break;
        }
    }
    for (size_t i = 0; i < descriptions.size(); ++i) {
        auto& d = descriptions[i];
        if (d.contains("layout")) continue;
        const std::string name = d.at("name");
        const auto& values = columns.at(name);
        const auto first = std::adjacent_find(values.begin(), values.end(), std::not_equal_to<>());
        constants[i] = first == values.end();
        if (specified[i]) continue;
        if (d.contains("scale_group") && !constants[i]) d["factor"] = factors.at(d.at("scale_group"));
        auto& options = result.columns[name];
        const auto x = ref(name);
        std::string residual = x + "-" + x + "'";
        if (d.contains("prediction")) {
            auto& p = d.at("prediction");
            const auto& kind = p.at("kind");
            if (kind == "reference") {
                residual = x + "-" + ref(p.at("column"));
            } else if (kind == "level_quantity") {
                check(p.at("prices").size() == p.at("quantities").size(), "预测档位数量不一致");
                residual = x + "-get(" + vector(p.at("quantities")) + "',find_nonzero(" +
                           vector(p.at("prices")) + "'," + ref(p.at("price")) + "),0)";
            } else if (kind == "trade_value") {
                const std::string price = p.at("price"), volume = p.at("volume");
                const int scale = d.at("scale");
                const int diff = descriptions[ids.at(price)].at("scale").get<int>() +
                                 descriptions[ids.at(volume)].at("scale").get<int>() - scale;
                if (!constants[i]) {
                    options.parameters["multiplier"] = p.contains("multiplier") ? p.at("multiplier").get<int64_t>() :
                        estimate_multiplier(values, columns.at(price), columns.at(volume), diff);
                    p.erase("multiplier");
                }
                residual += "-trunc(" + ref(price) + "*(" + ref(volume) + "-" + ref(volume) +
                            "')*@multiplier," + std::to_string(scale) + ")";
            } else if (kind == "direct") residual = x;
            else check(kind == "delta", "未知列预测");
        } else if (ohlc && name == "open") residual = x + "-" + ref("close") + "'";
        else if (ohlc && name == "high") residual = x + "-max(" + ref("open") + "," + ref("close") + ")";
        else if (ohlc && name == "low") residual = "min(" + ref("open") + "," + ref("close") + ")-" + x;

        auto expression = "adaptive(" + x + "," + residual + ")";
        if (residual == x + "-" + x + "'") {
            const auto limit = values.size() / 32;
            size_t changes = 0;
            for (auto it = first; it != values.end() && changes <= limit; ++it)
                if (it + 1 != values.end() && *it != it[1]) ++changes;
            options.layouts = {changes && changes <= limit ? 0u : 1u};
            expression = "smallest[changes(" + x + ")," + expression + "]";
        }
        result.program += x + "{return " + expression + "}\n";
    }
    return result;
}
}
