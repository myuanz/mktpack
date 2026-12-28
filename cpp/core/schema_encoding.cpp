#include "column_codec.hpp"
#include <algorithm>
#include <numeric>

namespace mktpack::detail {
namespace {
using Values = std::vector<int64_t>;
using Wide = __int128;

void encode_ratio(Values& values, std::span<const int64_t> volume, int volume_scale, Json& d, Bytes& payload, SearchBudget budget) {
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
        auto best = pack(stream, -1, budget);
        for (auto& q : stream) q = zz(int64_t(q) - 500);
        auto centered = pack(stream, -1, budget);
        if (centered.payload.size() < best.payload.size()) {
            d["centered"] = true;
            best = std::move(centered);
        }
        best.describe(d);
        payload = std::move(best.payload);
    }
}

bool has_ohlc(const ColumnViews& columns) {
    return columns.contains("open") && columns.contains("close") &&
           columns.contains("high") && columns.contains("low");
}

// 存量预测与新块的默认策略共用正向公式。按列序号绑定，外部列名无需是 DSL 标识符。
struct Predictions {
    const Json& columns;
    std::map<std::string, size_t> ids;

    explicit Predictions(const Json& descriptions) : columns(descriptions) {
        for (size_t i = 0; i < descriptions.size(); ++i) ids.emplace(descriptions[i].at("name"), i);
    }

    std::string ref(const std::string& name) const { return "c" + std::to_string(ids.at(name)); }

    int scale(const std::string& name) const { return columns[ids.at(name)].value("scale", 0); }

    int trade_scale_diff(const Json& d) const {
        const auto& p = d.at("prediction");
        return scale(p.at("price")) + scale(p.at("volume")) - d.at("scale").get<int>();
    }

    std::string trade_value(const Json& p) const {
        const auto volume = ref(p.at("volume"));
        return ref(p.at("price")) + "*(" + volume + "-" + volume + "')";
    }

    std::string vector(const Json& names) const {
        std::string code = "[";
        for (const auto& name : names) {
            if (code.size() > 1) code += ",";
            code += ref(name);
        }
        return code + "]";
    }

    std::string residual(const std::string& x, const Json& d, const std::string& kind, bool predictive_v1) const {
        if (kind == "direct") return x;
        if (kind == "delta") return x + "-" + x + "'";
        const auto& p = d.at("prediction");
        if (kind == "reference") return x + "-" + ref(p.at("column"));
        if (kind == "level_quantity") {
            check(p.at("prices").size() == p.at("quantities").size(), "预测档位数量不一致");
            return x + "-get(" + vector(p.at("quantities")) + "',find_nonzero(" +
                   vector(p.at("prices")) + "'," + ref(p.at("price")) + "),0)";
        }
        if (kind == "trade_value") {
            auto amount = trade_value(p) + "*@multiplier";
            if (predictive_v1) {
                // v1 只有成交额需要换算尺度。按最多 18 位拆分除数，连续向零取商与一次取商相同。
                const int diff = trade_scale_diff(d);
                if (diff < 0) amount += "*1" + std::string(-diff, '0');
                for (int n = diff; n > 0; n -= 18) amount += "/1" + std::string(std::min(18, n), '0');
            } else amount = "trunc(" + amount + "," + std::to_string(d.at("scale").get<int>()) + ")";
            return x + "-" + x + "'-" + amount;
        }
        throw std::runtime_error("未知列预测：" + kind);
    }
};
}

void prepare_columns(ColumnViews& columns, Columns& storage, Json& schema, Json& header, std::vector<Bytes>& payload, SearchBudget budget) {
    std::map<std::string, int> scales;
    for (const auto& [name, values] : columns) {
        auto& spec = schema.at(name);
        if (spec.contains("scale_group")) {
            auto& scale = scales[spec.at("scale_group").get<std::string>()];
            scale = std::max(scale, spec.value("scale", 0));
        }
    }
    // 右值可直接改写原列。只读输入仅为需要对齐或量化的列建立副本。
    auto edit = [&](const std::string& name) -> Values& {
        auto& view = columns.at(name);
        auto& values = storage.try_emplace(name, view.begin(), view.end()).first->second;
        view = values;
        return values;
    };
    auto align = [&](const std::string& name, int scale) {
        auto& spec = schema.at(name);
        int from = spec.value("scale", 0);
        if (scale != from)
            for (auto& value : edit(name)) value = rescale(value, from, scale);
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
            encode_ratio(edit(name), columns.at(reference), ref.value("scale", 0), d, payload.back(), budget);
            header["metadata"]["lossy_columns"][name] = {{"reference", reference}, {"ratio_step", 0.001}};
        }
        header["columns"].push_back(std::move(d));
    }
}

std::string predictive_program(Json& descriptions) {
    for (auto& d : descriptions) {
        if (!d.contains("scale")) d["scale"] = 0;
        check(d.at("scale").get<unsigned>() <= 18, "小数位数必须在0至18之间");
    }
    const Predictions predictions(descriptions);
    std::string program;
    for (auto& d : descriptions) {
        const auto x = predictions.ref(d.at("name"));
        const std::string kind = d.at("transform");
        d["layout"] = "integer";
        if (kind == "constant" || kind == "changes") {
            d["nonzero"] = kind == "constant" ? 0 : d.at("changes").get<size_t>();
            if (kind == "constant") d["factor"] = 1;
            program += x + "{return sparse(zigzag(gcd(" + x + "-" + x + "')))}\n";
            continue;
        }
        if (kind == "reference") {
            check(predictions.scale(d.at("prediction").at("column")) == d.at("scale"), "参照列小数尺度不一致");
        }
        if (kind == "trade_value")
            d["parameters"]["multiplier"] = d.at("prediction").value("multiplier", int64_t(1));
        program += x + "{return gcd(" + predictions.residual(x, d, kind, true) + ")}\n";
    }
    return program;
}

Encoding schema_encoding(const ColumnViews& columns, Json& descriptions, const std::vector<bool>& specified,
                         std::vector<bool>& constants) {
    Encoding result;
    const Predictions predictions(descriptions);
    const auto& ids = predictions.ids;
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
        if (gcd == 1) continue;
        int64_t previous = 0;
        for (auto value : columns.at(d.at("name"))) {
            if (value == previous) continue;
            previous = value;
            gcd = std::gcd(gcd, value < 0 ? 0 - uint64_t(value) : uint64_t(value));
            if (gcd == 1) break;
        }
    }
    bool uses_delta = false;
    for (size_t i = 0; i < descriptions.size(); ++i) {
        auto& d = descriptions[i];
        if (d.contains("layout")) continue;
        const std::string name = d.at("name");
        const auto& values = columns.at(name);
        constants[i] = std::adjacent_find(values.begin(), values.end(), std::not_equal_to<>()) == values.end();
        if (specified[i]) continue;
        const auto x = predictions.ref(name);
        const auto delta = x + "-" + x + "'";
        if (constants[i]) {
            result.program += x + "{return sparse(zigzag(" + delta + "))}\n";
            continue;
        }
        if (d.contains("scale_group")) d["factor"] = factors.at(d.at("scale_group"));
        std::string parameters;
        std::string residual = delta;
        if (d.contains("prediction")) {
            const auto& p = d.at("prediction");
            const std::string kind = p.at("kind");
            residual = predictions.residual(x, d, kind, false);
            if (kind == "trade_value") {
                if (p.contains("multiplier")) result.columns[name].parameters["multiplier"] = p.at("multiplier");
                else parameters = "@multiplier=median(round((" + delta + ")/(" + predictions.trade_value(p) + "))) ";
            }
        } else if (ohlc && name == "open") residual = x + "-" + predictions.ref("close") + "'";
        else if (ohlc && name == "high") residual = x + "-max(" + predictions.ref("open") + "," + predictions.ref("close") + ")";
        else if (ohlc && name == "low") residual = "min(" + predictions.ref("open") + "," + predictions.ref("close") + ")-" + x;

        if (residual == delta) {
            uses_delta = true;
            result.program += x + "{return d(" + x + ")}\n";
        } else result.program += x + "{" + parameters + "return adaptive(" + x + "," + residual + ")}\n";
    }
    // 没有额外预测的目标只试一遍差分。
    if (uses_delta) result.program += "d(x){b=zigzag(gcd(minimize!(x-x',x))) return zstd(minimize!(sparse(b),bitplane(b),byteplane(b)))}\n";
    return result;
}
}
