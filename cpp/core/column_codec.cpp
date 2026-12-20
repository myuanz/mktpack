#include "column_codec.hpp"
#include "dsl_exec.hpp"
#include <algorithm>
#include <bit>
#include <numeric>
#include <set>

namespace mktpack::detail {
namespace {
using namespace dsl;
using Values = std::vector<int64_t>;
using Indices = std::vector<size_t>;

std::vector<InputColumn> input_columns(const Json& descriptions, bool predictive_v1) {
    std::vector<InputColumn> inputs;
    for (const auto& d : descriptions) {
        // v1 盘口按原始整数匹配，价格和数量的各档尺度可以不同。
        ValueType type{ValueKind::Integer};
        if (!predictive_v1) {
            const auto tag = decimal_as_real(d.at("type"));
            if (tag == "timestamp") type.kind = ValueKind::Timestamp;
            else if (tag == "real") type.kind = ValueKind::Real;
            else check(tag == "integer", "未知数值列类型");
            type.scale = d.at("scale");
        }
        inputs.push_back({d.at("name"), type});
    }
    return inputs;
}

struct Plan {
    std::string layout = "integer";
    int mode = -1;
    std::optional<size_t> compare_layout;
    bool normalize = false;
    const TargetIR* schema_target = nullptr;
    std::optional<NumericPlan> numeric;
    BlockParameters parameters;
    std::vector<ColumnDependency> dependencies;
    size_t offset = 0;

    size_t prefix(size_t rows) const {
        return std::min(rows, numeric ? numeric->path().lookback : size_t(layout == "changes" || layout == "constant"));
    }
};

// 沿选中路径先序访问，每个共享节点只记一次。文件中的分支序号与 IR 节点编号无关。
void plan_target(Plan& plan, const ProgramIR& ir, const TargetIR& target, Json& d,
                 const ColumnEncoding* options, bool constant) {
    const bool writing = options != nullptr;
    Indices candidates, layouts, attempts;
    if (!writing) {
        candidates = d.value("candidates", Indices{});
        layouts = d.value("layouts", Indices{});
        attempts = d.value("attempts", Indices{});
    }
    size_t candidate = 0, layout = 0, attempt = 0;
    std::vector<Choice> choices;
    std::set<NodeId> visited;
    auto visit = [&](auto&& self, Operand ref) -> void {
        if (!visited.insert(ref.node).second) return;
        const auto& n = ir.nodes[ref.node];
        switch (n.op) {
            case Op::FirstPossible:
            case Op::Smallest: {
                size_t index = 0;
                if (n.op == Op::FirstPossible) {
                    if (writing) {
                        while (!constant && index + 1 < n.args.size() &&
                               ir.nodes[n.args[index].node].op == Op::Constant) ++index;
                        attempts.push_back(index);
                    }
                    index = attempts.at(attempt++);
                } else {
                    const auto kind = n.type.kind;
                    const bool number = kind == ValueKind::Integer || kind == ValueKind::Real || kind == ValueKind::Timestamp;
                    auto& list = number ? candidates : layouts;
                    auto& next = number ? candidate : layout;
                    if (writing) {
                        const auto& given = number ? options->candidates : options->layouts;
                        list.push_back(next < given.size() ? given[next] : 0);
                        // 两种排列共享同一整数流时，沿用 pack 的压缩比较，写回胜者的源码序号。
                        if (next >= given.size() && kind == ValueKind::Bytes && n.args.size() == 2) {
                            const auto& a = ir.nodes[n.args[0].node];
                            const auto& b = ir.nodes[n.args[1].node];
                            if (((a.op == Op::Bitplane && b.op == Op::Byteplane) ||
                                 (a.op == Op::Byteplane && b.op == Op::Bitplane)) &&
                                a.args[0].node == b.args[0].node) plan.compare_layout = next;
                        }
                    }
                    index = list.at(next++);
                }
                if (index >= n.args.size()) throw CompileError(ref.at, "候选编号无效");
                choices.push_back({ref.node, index});
                self(self, n.args[index]);
                return;
            }
            case Op::Parameter: return;
            case Op::Constant: plan.layout = "constant"; return;
            case Op::Changes: plan.layout = "changes"; return;
            case Op::Gcd: plan.normalize = true; break;
            case Op::Bitplane: plan.mode = 0; break;
            case Op::Byteplane: plan.mode = 1; break;
            default: break;
        }
        for (auto arg : n.args) self(self, arg);
    };
    visit(visit, target.result);
    if (writing) {
        check(plan.layout != "constant" || constant, "常量列包含不同的值");
        d["layout"] = plan.layout;
        if (!candidates.empty()) d["candidates"] = candidates;
        if (!layouts.empty()) d["layouts"] = layouts;
        if (!attempts.empty()) d["attempts"] = attempts;
    } else {
        check(d.at("layout") == plan.layout && candidates.size() == candidate && layouts.size() == layout &&
              attempts.size() == attempt, "程序与布局选择不符");
        if (plan.mode != -1 && d.at("size") != 0) check(d.at("mode") == plan.mode, "程序与物理排列不符");
    }
    if (plan.layout != "integer") return;
    plan.numeric.emplace(ir, target.column, choices);
    const auto& path = plan.numeric->path();
    plan.dependencies = path.dependencies;
    for (auto id : path.parameters) {
        const auto& node = ir.nodes[id];
        const auto& name = node.parameter;
        if (writing && options->parameters.contains(name))
            d["parameters"][name] = options->parameters.at(name);
        if (d.contains("parameters") && d.at("parameters").contains(name))
            plan.parameters[id] = d.at("parameters").at(name);
        else if (node.args.empty() || ir.nodes[node.args.front().node].op != Op::Literal)
            throw CompileError(node.at, "缺少块参数 @" + name);
    }
}

struct Program {
    ProgramIR explicit_ir, defaults;
    std::vector<Plan> plans;
    Indices order;

    Program(Json& header, const Encoding* encoding, const Columns* columns,
            const std::vector<std::string>* requested = nullptr) {
        auto& descriptions = header.at("columns");
        auto& source = header.at("program");
        if (encoding) source["source"] = encoding->program;
        auto inputs = input_columns(descriptions, header.value("column_version", 1) == 1);
        explicit_ir = compile(parse(source.at("source").get_ref<const std::string&>()), inputs);
        const auto count = descriptions.size();
        plans.resize(count);
        std::map<std::string, size_t> ids;
        for (size_t i = 0; i < count; ++i)
            ids.emplace(explicit_ir.columns[i].name, i);
        std::vector<bool> specified(count), constants(count);
        for (const auto& target : explicit_ir.targets) specified[target.column] = true;
        Encoding fallback;
        if (encoding) {
            for (const auto& [name, option] : encoding->columns)
                check(ids.contains(name) && specified[ids.at(name)], "固定选择需要指定编码目标");
            fallback = schema_encoding(*columns, descriptions, specified, constants);
            source["defaults"] = fallback.program;
        }
        for (size_t i = 0; i < count; ++i) inputs[i].name = "c" + std::to_string(i);
        defaults = compile(parse(source.at("defaults").get_ref<const std::string&>()), inputs);
        const ColumnEncoding empty;
        for (const auto* ir : {&explicit_ir, &defaults}) {
            const auto* config = ir == &defaults ? &fallback : encoding;
            for (const auto& target : ir->targets) {
                const auto id = target.column;
                const auto& name = explicit_ir.columns[id].name;
                auto& d = descriptions[id];
                check((ir == &explicit_ir) == specified[id] && d.value("layout", "") != "ratio_1000",
                      "重复的列编码目标");
                const ColumnEncoding* options = nullptr;
                if (encoding) options = config->columns.contains(name) ? &config->columns.at(name) : &empty;
                if (ir == &defaults) plans[id].schema_target = &target;
                plan_target(plans[id], *ir, target, d, options, constants[id]);
            }
        }
        for (size_t i = 0; i < count; ++i) {
            auto& plan = plans[i];
            const auto& d = descriptions[i];
            if (d.at("layout") == "ratio_1000") {
                plan.layout = "ratio_1000";
                plan.dependencies.push_back({ids.at(d.at("reference")), 0, {}});
            } else check(plan.layout != "integer" || plan.numeric.has_value(), "列缺少编码目标");
        }

        // 跨行引用只影响列集合，同行引用决定每一行的恢复顺序。
        std::vector<bool> needed(count);
        auto require = [&](auto&& self, size_t id) -> void {
            if (needed[id]) return;
            needed[id] = true;
            for (const auto& dep : plans[id].dependencies) self(self, dep.column);
        };
        if (requested) for (const auto& name : *requested) require(require, ids.at(name));
        else std::fill(needed.begin(), needed.end(), true);
        std::vector<int> state(count);
        auto visit = [&](auto&& self, size_t id) -> void {
            if (state[id] == 2) return;
            check(state[id] != 1, "同行依赖成环");
            state[id] = 1;
            for (const auto& dep : plans[id].dependencies) if (!dep.lookback) self(self, dep.column);
            state[id] = 2;
            order.push_back(id);
        };
        for (size_t i = 0; i < count; ++i) if (needed[i]) visit(visit, i);
    }
};

void encode_stream(const Plan& plan, const Values& values, const ColumnReader& read, Json& d, Bytes& payload) {
    if (plan.layout == "ratio_1000") return;
    const auto prefix = plan.prefix(values.size());
    d["initial"] = Values(values.begin(), values.begin() + prefix);
    if (plan.layout == "constant") return;
    U stream;
    if (plan.layout == "changes") {
        size_t previous = 0;
        for (size_t i = 1; i < values.size(); ++i) if (values[i] != values[previous]) {
            stream.push_back(i - previous);
            stream.push_back(zz(std::bit_cast<int64_t>(uint64_t(values[i]) - uint64_t(values[previous]))));
            previous = i;
        }
        d["changes"] = stream.size() / 2;
    } else {
        uint64_t divisor = plan.normalize ? d.value("factor", uint64_t(0)) : 1;
        stream.reserve(values.size() - prefix);
        for (size_t i = prefix; i < values.size(); ++i) {
            const auto r = plan.numeric->encode(values[i], i, read, plan.parameters);
            stream.push_back(uint64_t(r));
            if (divisor != 1) divisor = std::gcd(divisor, r < 0 ? 0 - uint64_t(r) : uint64_t(r));
        }
        if (!divisor) divisor = 1;
        d["factor"] = divisor;
        for (auto& bits : stream) bits = zz(int64_t(__int128(std::bit_cast<int64_t>(bits)) / divisor));
    }
    if (!stream.empty()) {
        auto [bytes, packing] = plan.compare_layout ? pack(stream, -1, plan.mode) : pack(stream, plan.mode);
        if (plan.compare_layout && packing.at("mode") != plan.mode) d["layouts"][*plan.compare_layout] = 1;
        d.update(packing);
        payload = std::move(bytes);
    }
}

void decode_stream(const Plan& plan, ByteSpan bytes, Values& values, const Json& d, bool predictive_v1) {
    const size_t rows = values.size();
    // v1 预测块的整数流始终包含首行占位，原值来自 first，连 direct 和 reference 也如此。
    const auto prefix = predictive_v1 ? 0 : plan.prefix(rows);
    if (predictive_v1) {
        if (rows) values.front() = d.at("first");
    } else if (plan.layout != "ratio_1000") {
        const auto& initial = d.at("initial");
        check(initial.is_array() && initial.size() == prefix, "初值个数与路径不符");
        std::copy(initial.begin(), initial.end(), values.begin());
    }
    const bool sparse = plan.layout == "changes";
    const size_t changes = sparse ? d.at("changes").get<size_t>() : 0;
    check(!changes || (changes < rows && changes <= SIZE_MAX / 2), "变更计数错误");
    const auto count = sparse ? changes * 2 : plan.layout == "constant" ? 0 : rows - prefix;
    if (!predictive_v1) check((count == 0) == (d.at("size") == 0), "载荷长度与布局不符");
    const auto* stream = count || d.at("size") != 0 ? unpack_stream(bytes, plan.offset, d, count) : nullptr;
    if (plan.layout == "constant" || sparse) {
        if (!rows) return;
        auto value = values.front();
        const int64_t factor = predictive_v1 && sparse ? d.at("factor").get<int64_t>() : 1;
        size_t previous = 0;
        for (size_t i = 0; i < count; i += 2) {
            const auto gap = stream[i];
            check(gap && gap < rows - previous, "变更位置错误");
            std::fill_n(values.begin() + previous, gap, value);
            previous += gap;
            const auto delta = unzz(stream[i + 1]);
            value = predictive_v1 ? checked(__int128(value) + __int128(delta) * factor)
                                  : std::bit_cast<int64_t>(uint64_t(value) + uint64_t(delta));
        }
        std::fill(values.begin() + previous, values.end(), value);
    } else if (plan.layout == "ratio_1000") {
        const bool centered = d.value("centered", false);
        for (size_t i = 0; i < rows; ++i) {
            check(stream[i] <= 1000, "比例量化值越界");
            values[i] = centered ? unzz(stream[i]) + 500 : int64_t(stream[i]);
        }
    } else {
        const __int128 divisor = predictive_v1 ? __int128(d.at("factor").get<int64_t>()) : d.at("factor").get<uint64_t>();
        if (!predictive_v1)
            check(divisor && divisor <= (uint64_t(1) << 63) && (plan.normalize || divisor == 1), "整数流因数错误");
        for (size_t i = predictive_v1 ? 1 : 0; i < count; ++i)
            values[prefix + i] = checked(__int128(unzz(stream[i])) * divisor);
    }
}
}

void encode_columns(Columns columns, Json schema, const Encoding& encoding, Json& header, std::vector<Bytes>& payload) {
    prepare_columns(columns, schema, header, payload);
    header["program"] = Json::object();
    const Program program(header, &encoding, &columns);
    std::vector<const Values*> input;
    for (const auto& [name, values] : columns) input.push_back(&values);
    const ColumnReader read = [&](size_t col, size_t row) { return (*input[col])[row]; };
    for (size_t i = 0; i < input.size(); ++i) {
        const auto& plan = program.plans[i];
        auto& d = header["columns"][i];
        try {
            encode_stream(plan, *input[i], read, d, payload[i]);
        } catch (const dsl::CandidateError& error) {
            if (!plan.schema_target || error.issue != dsl::CandidateIssue::MathOverflow) throw;
            // 默认累计额预测超出数学范围时，改用 adaptive 的一阶差分。
            if (d.contains("parameters")) {
                d["prediction"]["multiplier"] = d.at("parameters").at("multiplier");
                d.erase("parameters");
            }
            Plan delta;
            const ColumnEncoding choice{{1}};
            plan_target(delta, program.defaults, *plan.schema_target, d, &choice, false);
            encode_stream(delta, *input[i], read, d, payload[i]);
        }
    }
}

Table decode_columns(ByteSpan bytes, Json& header, size_t offset, const std::vector<std::string>* requested) {
    const bool predictive_v1 = header.value("column_version", 1) == 1;
    if (predictive_v1)
        header["program"] = {{"source", ""}, {"defaults", predictive_program(header.at("columns"))}};
    Program program(header, nullptr, nullptr, requested);
    const auto& descriptions = header.at("columns");
    for (size_t i = 0; i < descriptions.size(); ++i) {
        const size_t size = descriptions[i].at("size");
        check(offset <= bytes.size() && size <= bytes.size() - offset, "载荷截断");
        program.plans[i].offset = offset;
        offset += size;
    }
    check(offset == bytes.size(), "文件尾有多余字节");
    Table table;
    table.metadata = header.at("metadata");
    const size_t rows = header.at("rows");
    std::vector<Values*> output(descriptions.size());
    for (auto id : program.order) {
        const auto& d = descriptions[id];
        const auto& plan = program.plans[id];
        const auto& name = program.explicit_ir.columns[id].name;
        auto& spec = table.schema[name];
        spec = {{"type", decimal_as_real(d.at("type"))}, {"scale", d.at("scale")}};
        for (auto key : {"prediction", "scale_group"}) if (d.contains(key)) spec[key] = d.at(key);
        if (!predictive_v1 && plan.schema_target && spec.contains("prediction") && spec.at("prediction").at("kind") == "trade_value" &&
            d.contains("parameters") && d.at("parameters").contains("multiplier"))
            spec["prediction"]["multiplier"] = d.at("parameters").at("multiplier");
        if (plan.layout == "ratio_1000") {
            spec["encoding"] = plan.layout;
            spec["reference"] = d.at("reference");
        }
        auto& values = table.columns[name];
        values.resize(rows);
        output[id] = &values;
        decode_stream(plan, bytes, values, d, predictive_v1);
    }
    const ColumnReader read = [&](size_t col, size_t row) { return (*output[col])[row]; };
    for (size_t row = predictive_v1 ? 1 : 0; row < rows; ++row) {
        for (auto id : program.order) {
            const auto& plan = program.plans[id];
            auto& value = (*output[id])[row];
            if (plan.numeric && row >= plan.numeric->path().lookback)
                value = plan.numeric->decode(value, row, read, plan.parameters);
            else if (plan.layout == "ratio_1000")
                value = checked(__int128(value) * read(plan.dependencies.front().column, row));
        }
    }
    if (requested) for (auto id : program.order) {
        const auto& name = program.explicit_ir.columns[id].name;
        if (std::find(requested->begin(), requested->end(), name) != requested->end()) continue;
        table.columns.erase(name);
        table.schema.erase(name);
    }
    return table;
}
}
