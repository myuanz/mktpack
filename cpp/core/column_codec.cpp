#include "column_codec.hpp"
#include "dsl_backend.hpp"
#include <algorithm>
#include <bit>
#include <exception>
#include <list>
#include <numeric>

namespace mktpack::detail {
namespace {
using namespace dsl;
using Values = std::vector<int64_t>;
using Indices = std::vector<size_t>;

std::vector<InputColumn> input_columns(Json& descriptions, bool predictive_v1) {
    std::vector<InputColumn> inputs;
    inputs.reserve(descriptions.size());
    for (auto& d : descriptions) {
        // v1 盘口按原始整数匹配，价格和数量的各档尺度可以不同。
        ValueType type{ValueKind::Integer};
        if (predictive_v1) {
            if (!d.contains("scale")) d["scale"] = 0;
            check(d.at("scale").get<unsigned>() <= 18, "小数位数必须在0至18之间");
        } else {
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

// 每个工作线程内复用编译结果。数值计划模板不绑定块参数、共享预测和数据地址。
struct Compiled {
    ProgramIR ir;
    ColumnIds ids;
    struct Path {
        std::vector<Choice> choices;
        NumericPlan numeric;
    };
    std::vector<std::vector<Path>> paths;

    explicit Compiled(ProgramIR program) : ir(std::move(program)), paths(ir.columns.size()) {
        for (size_t i = 0; i < ir.columns.size(); ++i) ids.emplace(ir.columns[i].name, i);
    }

    NumericPlan numeric(size_t column, std::vector<Choice> choices) {
        auto& known = paths[column];
        for (const auto& path : known) if (path.choices == choices) return path.numeric;
        NumericPlan plan(ir, column, choices);
        // 覆盖 adaptive 的三种数值候选与三种物理排列。
        if (known.size() == 9) known.erase(known.begin());
        known.push_back({std::move(choices), plan});
        return plan;
    }
};

std::shared_ptr<Compiled> compiled(const std::string& source, const std::vector<InputColumn>& inputs) {
    struct Entry {
        std::string source;
        std::shared_ptr<Compiled> program;
    };
    thread_local std::list<Entry> cache;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->source != source || it->program->ir.columns != inputs) continue;
        cache.splice(cache.begin(), cache, it);
        return it->program;
    }
    auto program = std::make_shared<Compiled>(dsl::detail::compile_ir(parse(source), inputs));
    cache.push_front({source, program});
    if (cache.size() > 128) cache.pop_back();
    return program;
}

struct Route {
    Indices candidates, layouts;

    Indices& branches(const Node& n) {
        const auto kind = n.type.kind;
        return kind == ValueKind::Integer || kind == ValueKind::Real || kind == ValueKind::Timestamp
            ? candidates : layouts;
    }

    void store(Json& d) const {
        if (!candidates.empty()) Stream::field(d, "candidates") = candidates;
        if (!layouts.empty()) Stream::field(d, "layouts") = layouts;
    }
};

struct Plan {
    size_t slot = SIZE_MAX;
    bool sparse = false;
    int mode = -1;
    bool normalize = false;
    bool fused_zigzag = false;
    bool schema_target = false;
    std::optional<ColumnDependency> ratio;
    std::optional<NumericPlan> numeric;
    BlockParameters parameters;
    size_t offset = 0;

    size_t prefix(size_t rows) const {
        return numeric ? std::min(rows, numeric->path().lookback) : 0;
    }
};

// 沿路径先序访问，每个共享节点只记一次。试写时返回首个尚未指定的选择点。
const Node* plan_target(Plan& plan, Compiled& program, const TargetIR& target, Route& route,
                        const ColumnEncoding* options = nullptr, bool estimate = true) {
    Route used;
    std::vector<Choice> choices;
    std::vector<Operand> estimates;
    const auto& ir = program.ir;
    std::vector<bool> visited(ir.nodes.size());
    auto visit = [&](auto&& self, Operand ref) -> const Node* {
        if (visited[ref.node]) return nullptr;
        visited[ref.node] = true;
        const auto& n = ir.nodes[ref.node];
        switch (n.op) {
            case Op::Minimize: {
                const auto& list = route.branches(n);
                auto& path = used.branches(n);
                if (path.size() == list.size()) return &n;
                const auto index = list[path.size()];
                if (index >= n.args.size()) throw CompileError(ref.at, "候选编号无效");
                path.push_back(index);
                choices.push_back({ref.node, index});
                return self(self, n.args[index]);
            }
            case Op::Parameter:
                if (options && estimate && !n.args.empty() && !options->parameters.contains(n.parameter))
                    estimates.push_back(n.args.front());
                return nullptr;
            case Op::Sparse: plan.sparse = true; break;
            case Op::Gcd: plan.normalize = true; break;
            case Op::Bitplane: plan.mode = 0; break;
            case Op::Byteplane: plan.mode = 1; break;
            default: break;
        }
        for (auto arg : n.args) if (auto branch = self(self, arg)) return branch;
        return nullptr;
    };
    if (auto branch = visit(visit, target.result)) return branch;
    if (options) {
        // 估计式最后访问，与残差共用选择，单独出现的候选不写入文件。
        const auto count = used.candidates.size();
        for (size_t i = 0; i < estimates.size(); ++i)
            if (auto branch = visit(visit, estimates[i])) return branch;
        used.candidates.resize(count);
        route = std::move(used);
    } else check(used.candidates == route.candidates && used.layouts == route.layouts, "程序与布局选择不符");
    plan.numeric = program.numeric(target.column, std::move(choices));
    return nullptr;
}

void parameter_fields(Plan& plan, const ProgramIR& ir, Json* writing, const Json* parameters = nullptr) {
    std::map<std::string, size_t> counts;
    for (auto id : plan.numeric->path().parameters) {
        const auto& node = ir.nodes[id];
        auto name = node.parameter;
        if (auto n = ++counts[name]; n > 1) name += "#" + std::to_string(n);
        if (writing) {
            if (auto value = plan.parameters.find(id); value != plan.parameters.end())
                Stream::field(*writing, "parameters")[name] = value->second;
        } else if (parameters && parameters->contains(name)) {
            plan.parameters[id] = parameters->at(name);
        } else if (node.args.empty() || ir.nodes[node.args.front().node].op != Op::Literal) {
            throw CompileError(node.at, "缺少块参数 @" + name);
        }
    }
}

// 估计式可能用到只在写入时提供的参数。所有候选都缺输入时保留已有结果。
bool keep_binding(const ProgramIR& ir, NodeId id, const BlockParameters& values) {
    const auto& parameter = ir.nodes[id];
    if (parameter.args.empty() || ir.nodes[parameter.args.front().node].op == Op::Literal) return true;
    std::vector<bool> missing(id + 1);
    auto unavailable = [&](Operand arg) { return missing[arg.node]; };
    for (NodeId i = 0; i <= id; ++i) {
        const auto& n = ir.nodes[i];
        if (n.op == Op::Parameter && n.args.empty()) missing[i] = !values.contains(i);
        else if (n.op == Op::Minimize) missing[i] = std::ranges::all_of(n.args, unavailable);
        else missing[i] = std::ranges::any_of(n.args, unavailable);
    }
    return missing[id];
}

struct Trial {
    Plan plan;
    Route route;
    Json stream;
    Bytes payload;
    size_t description_size = 0;

    void finish_declaration(Json& column, bool schema_target) const {
        column.erase("factor");
        if (schema_target && Stream{stream}.find("parameters")) column.at("prediction").erase("multiplier");
    }
};

struct Search {
    Compiled& program;
    const TargetIR& target;
    const ColumnEncoding& options;
    std::span<const int64_t> values;
    Inputs input;
    Backend mode;
    const ColumnReader& read;
    SharedPredictions& predictions;
    const Json& description;
    bool constant;
    bool schema_target;

    // 并列的物理排列共享整数流。每种排列只试一次，平局按各自的首个编号决定。
    struct Layouts {
        size_t slot = SIZE_MAX;
        size_t sparse = SIZE_MAX, bit = SIZE_MAX, byte = SIZE_MAX;

        static Layouts fixed(const Plan& plan) {
            Layouts result;
            if (plan.sparse) result.sparse = 0;
            else {
                if (plan.mode != 1) result.bit = 0;
                if (plan.mode != 0) result.byte = 0;
            }
            return result;
        }
    };

    std::optional<Layouts> shared_layouts(const Node& branch, size_t slot) const {
        if (branch.type.kind != ValueKind::Bytes) return {};
        Layouts layouts{slot};
        const auto& ir = program.ir;
        const auto& first = ir.nodes[branch.args.front().node];
        for (size_t i = 0; i < branch.args.size(); ++i) {
            const auto& n = ir.nodes[branch.args[i].node];
            if (n.args[0].node != first.args[0].node) return {};
            switch (n.op) {
                case Op::Sparse: layouts.sparse = std::min(layouts.sparse, i); break;
                case Op::Bitplane: layouts.bit = std::min(layouts.bit, i); break;
                case Op::Byteplane: layouts.byte = std::min(layouts.byte, i); break;
                default: return {};
            }
        }
        return layouts;
    }

    U integer_stream(const Plan& plan, bool sample, size_t& nonzero, uint64_t& divisor) const {
        const auto prefix = plan.prefix(values.size());
        divisor = plan.normalize ? description.value("factor", uint64_t(0)) : 1;
        U stream;
        const size_t width = std::clamp<size_t>(values.size() / 8, 64, 256);
        stream.reserve(sample ? 4 * width : values.size() - prefix);
        auto append = [&](size_t begin, size_t end) {
            begin = std::max(prefix, begin);
            if (begin >= end) return;
            const auto start = stream.size();
            stream.resize(start + (end - begin));
            const Run run{*plan.numeric, plan.parameters, stream.data() + start};
            auto i = execute(mode, {&run, 1}, input, begin, end, false);
            for (; i < end; ++i)
                stream[start + (i - begin)] = uint64_t(plan.numeric->encode(values[i], i, read, plan.parameters));
            for (auto& bits : std::span(stream).subspan(start)) {
                const auto r = std::bit_cast<int64_t>(bits);
                nonzero += r != 0;
                if (divisor != 1 && r) {
                    const auto magnitude = r < 0 ? 0 - bits : bits;
                    if (magnitude != divisor) divisor = std::gcd(divisor, magnitude);
                }
                bits = zz(r);
            }
        };
        if (sample) {
            // 四段含块首尾，历史引用始终指向原列。
            for (size_t i = 0; i < 4; ++i) {
                const auto begin = (values.size() - width) * i / 3;
                append(begin, begin + width);
            }
        } else append(prefix, values.size());
        if (!divisor) divisor = 1;
        // d 整除 r，故 floor(zz(r) / d) == zz(r / d)，负数的低位 1 也保留。
        if (divisor != 1)
            for (auto& bits : stream) bits /= divisor;
        return stream;
    }

    enum class Pass { Constant, Sample, Full };

    Trial compress(Plan plan, Route route, std::optional<Layouts> layouts,
                   SearchBudget budget, Pass pass) const {
        const bool sample = pass == Pass::Sample;
        size_t nonzero = 0;
        uint64_t divisor = 1;
        U stream;
        if (pass != Pass::Constant) stream = integer_stream(plan, sample, nonzero, divisor);

        Packed packed{};
        if (!stream.empty()) {
            const auto choices = layouts.value_or(Layouts::fixed(plan));
            const bool sparse = choices.sparse != SIZE_MAX;
            const bool dense = choices.bit != SIZE_MAX || choices.byte != SIZE_MAX;
            // 公式已固定时，直接试压所有排列。多公式搜索才估价筛选稀疏流。
            const bool estimate = budget != SearchBudget::Exhaustive &&
                                  route.candidates.size() > options.candidates.size();
            Packing packing;
            if (dense && (!sparse || nonzero)) packing.add(stream, choices.bit, choices.byte);
            if (sparse) packing.add_sparse(stream, nonzero, choices.sparse, estimate);
            if (layouts) route.layouts[choices.slot] = packing.rank;
            plan.sparse = packing.rank == choices.sparse;
            packed = packing.finish(sample ? SearchBudget::Fast : budget);
        }
        Json d;
        if (!sample) {
            d = Stream::create(packed);
            Stream::field(d, "initial") = Values(values.begin(), values.begin() + plan.prefix(values.size()));
            Stream::field(d, "factor") = divisor;
            if (plan.sparse) Stream::field(d, "nonzero") = nonzero;
            parameter_fields(plan, program.ir, &d);
            route.store(d);
        }
        return Trial{std::move(plan), std::move(route), std::move(d), std::move(packed.payload)};
    }

    std::optional<Trial> select(Route route, SearchBudget budget, Pass pass,
                                std::optional<Layouts> layouts = {}) const {
        Plan plan;
        const bool probe = pass == Pass::Constant;
        const auto* branch = plan_target(plan, program, target, route, &options, !probe);
        if (!branch) {
            if (probe) {
                if (!plan.sparse || !plan.numeric->is_delta()) return {};
            } else {
                plan.parameters = plan.numeric->bind(values.size(), read, options.parameters);
                plan.numeric->share_predictions(predictions, plan.parameters, values.size());
            }
            return compress(std::move(plan), std::move(route), layouts, budget, pass);
        }
        auto& indices = route.branches(*branch);
        if (auto shared = shared_layouts(*branch, indices.size())) {
            if (probe && shared->sparse == SIZE_MAX) return {};
            indices.push_back(probe ? shared->sparse : 0);
            return select(std::move(route), budget, pass, shared);
        }

        const auto kind = branch->type.kind;
        const bool numeric = kind != ValueKind::Layout && kind != ValueKind::Bytes;
        if (probe && numeric && !plan.sparse) return {};
        const bool screen = numeric && budget == SearchBudget::Balanced && pass == Pass::Full &&
                            values.size() > 256 && branch->args.size() > 1;
        const auto next = screen ? Pass::Sample : pass;
        std::optional<Trial> best;
        // 只有全块候选真正需要比较时，才序列化列描述计价。
        auto cost = [&](Trial& trial) {
            if (next == Pass::Sample || kind == ValueKind::Bytes) return trial.payload.size();
            if (!trial.description_size) {
                Json d = description, stream = trial.stream;
                trial.finish_declaration(d, schema_target);
                expand_column(d, stream, values.size());
                trial.description_size = d.dump().size();
            }
            return trial.payload.size() + trial.description_size;
        };
        std::exception_ptr failure;
        indices.push_back(0);
        for (size_t i = 0; i < branch->args.size(); ++i) {
            indices.back() = i;
            try {
                auto trial = select(route, budget, next, layouts);
                if (!trial) continue;
                if (probe || (numeric && budget == SearchBudget::Fast)) return trial;
                if (!best || cost(*trial) < cost(*best)) best = std::move(trial);
                if (next == Pass::Sample && best->payload.empty()) break;
            } catch (const CandidateError&) {
                failure = std::current_exception();
            }
        }
        if (!best) {
            if (probe) return {};
            std::rethrow_exception(failure);
        }
        if (screen) {
            try {
                return compress(std::move(best->plan), std::move(best->route), layouts, budget, Pass::Full);
            } catch (const CandidateError& error) {
                if (error.issue != CandidateIssue::MathOverflow) throw;
                indices.pop_back();
                return select(route, SearchBudget::Exhaustive, Pass::Full, layouts);
            }
        }
        return best;
    }

    Trial run(SearchBudget budget) const {
        Route route{options.candidates, options.layouts};
        if (constant) {
            if (auto trial = select(route, budget, Pass::Constant)) return std::move(*trial);
        }
        return std::move(*select(route, budget, Pass::Full));
    }
};

struct Program {
    std::shared_ptr<Compiled> custom, defaults;
    std::vector<std::shared_ptr<Compiled>> translated;
    std::vector<Plan> plans;
    Indices order;
    Backend mode = backend();

    Program(Json& header, const Encoding* encoding, const ColumnViews* columns, std::vector<Bytes>* payload,
            const std::vector<std::string>* requested = nullptr) {
        auto& descriptions = header.at("columns");
        const bool predictive_v1 = header.value("column_version", 1) == 1;
        auto* streams = encoding || predictive_v1 ? nullptr : &header.at("streams");
        const size_t rows = header.at("rows");
        auto inputs = input_columns(descriptions, predictive_v1);
        // 两段程序的同行依赖在选定路径后统一检查。
        const auto& source = header.at("program");
        custom = compiled(source.at("source").get_ref<const std::string&>(), inputs);
        const auto count = descriptions.size();
        plans.resize(count);
        const auto& ids = custom->ids;
        std::vector<const TargetIR*> targets(count);
        for (const auto& target : custom->ir.targets) targets[target.column] = &target;
        std::vector<bool> constants(count);
        Encoding fallback;
        std::vector<const int64_t*> data;
        if (encoding) {
            for (const auto& [name, option] : encoding->columns)
                check(ids.contains(name) && targets[ids.at(name)], "固定选择需要指定编码目标");
            const std::vector<bool> specified(targets.begin(), targets.end());
            fallback = schema_encoding(*columns, descriptions, ids, specified, constants);
            header.at("program")["defaults"] = fallback.program;
            for (const auto& [name, values] : *columns) data.push_back(values.data());
        }
        const ColumnReader read = [&](size_t col, size_t row) { return data[col][row]; };
        for (size_t i = 0; i < count; ++i) inputs[i].name = "c" + std::to_string(i);
        if (!predictive_v1) {
            defaults = compiled(source.at("defaults").get_ref<const std::string&>(), inputs);
            for (const auto& target : defaults->ir.targets) {
                check(!targets[target.column], "重复的列编码目标");
                targets[target.column] = &target;
                plans[target.column].schema_target = true;
            }
        }

        // 先沿实际选择展开依赖。登记计划后再访问历史列，允许多列互相递推。
        SharedPredictions predictions;
        const ColumnEncoding empty;
        std::vector<std::span<const ColumnDependency>> dependencies(count);
        auto require = [&](auto&& self, size_t id) -> void {
            auto& plan = plans[id];
            if (plan.ratio || plan.numeric) return;
            auto& d = descriptions[id];
            const Stream stream{streams ? (*streams)[id] : d};
            const bool ratio = !predictive_v1 && d.contains("reference");
            if (streams) check(stream.data.is_array() && stream.data.size() <=
                (ratio ? Stream::ratio.size() : Stream::integer.size()), "流描述格式错误");
            const auto* target = targets[id];
            auto* code = (plan.schema_target ? defaults : custom).get();
            if (predictive_v1) {
                // 只翻译实际依赖的列，同列在其他块切换成常量不影响本列计划。
                auto text = std::string(Encoding::edition) + "\n" + predictive_target(descriptions, ids, id);
                code = translated.emplace_back(compiled(text, inputs)).get();
                target = &code->ir.targets.front();
            }
            if (ratio) {
                check(!target, "重复的列编码目标");
                plan.ratio = ColumnDependency{ids.at(d.at("reference")), 0, {}};
            } else {
                check(target, "列缺少编码目标");
                if (encoding) {
                    const auto& name = custom->ir.columns[id].name;
                    const auto& config = plan.schema_target ? fallback : *encoding;
                    const auto& options = config.columns.contains(name) ? config.columns.at(name) : empty;
                    Search search{*code, *target, options, {data[id], rows}, data, mode, read,
                                  predictions, d, constants[id], plan.schema_target};
                    auto chosen = search.run(encoding->budget);
                    chosen.finish_declaration(d, plan.schema_target);
                    plan = std::move(chosen.plan);
                    header.at("streams")[id] = std::move(chosen.stream);
                    (*payload)[id] = std::move(chosen.payload);
                } else {
                    Route route{stream.value("candidates", Indices{}), stream.value("layouts", Indices{})};
                    check(!plan_target(plan, *code, *target, route) &&
                          plan.sparse == bool(stream.find("nonzero")), "程序与布局选择不符");
                    if (plan.mode != -1 && stream.at("size") != 0) check(stream.at("mode") == plan.mode, "程序与物理排列不符");
                    parameter_fields(plan, code->ir, nullptr, stream.find("parameters"));
                    plan.numeric->share_predictions(predictions, plan.parameters, mode == Backend::Interpreter ? 0 : rows);
                }
            }
            // 纯初值列无需恢复预测。v1 稠密列首行也直接取 first。
            if (requested && (plan.prefix(rows) == rows || (predictive_v1 && rows == 1))) return;
            if (plan.ratio) dependencies[id] = {&*plan.ratio, 1};
            else dependencies[id] = plan.numeric->path().dependencies;
            for (const auto& dep : dependencies[id]) self(self, dep.column);
        };
        if (requested) {
            for (size_t slot = 0; slot < requested->size(); ++slot) {
                auto id = ids.at((*requested)[slot]);
                require(require, id);
                plans[id].slot = slot;
            }
        } else for (size_t i = 0; i < count; ++i) {
            require(require, i);
            plans[i].slot = i;
        }

        // 仅同行依赖决定行内恢复顺序。
        std::vector<int> state(count);
        auto visit = [&](auto&& self, size_t id) -> void {
            if (state[id] == 2) return;
            check(state[id] != 1, "同行依赖成环");
            state[id] = 1;
            for (const auto& dep : dependencies[id]) if (!dep.lookback) self(self, dep.column);
            state[id] = 2;
            order.push_back(id);
        };
        for (size_t i = 0; i < count; ++i) if (plans[i].numeric || plans[i].ratio) visit(visit, i);
    }
};

// 稀疏的一阶差分可逐段填充，其余残差留给逐行求逆。
bool decode_stream(Plan& plan, ByteSpan bytes, std::span<int64_t> values, Stream d, bool predictive_v1, Backend mode) {
    const size_t rows = values.size();
    // v1 的稠密流含首行占位，原值来自 first，连 direct 和 reference 也如此。
    const auto prefix = predictive_v1 && !plan.sparse ? 0 : plan.prefix(rows);
    if (!predictive_v1 && !plan.ratio) {
        const auto& initial = d.at("initial");
        check(initial.is_array() && initial.size() == prefix, "初值个数与路径不符");
        std::copy(initial.begin(), initial.end(), values.begin());
    }
    const size_t nonzero = plan.sparse ? d.at("nonzero").get<size_t>() : 0;
    check(nonzero <= rows - prefix && nonzero <= SIZE_MAX / 2, "非零项计数错误");
    const auto count = plan.sparse ? nonzero * 2 : rows - prefix;
    if (!predictive_v1) check((count == 0) == (d.at("size") == 0), "载荷长度与布局不符");
    __int128 divisor = 1;
    if (!plan.ratio) {
        divisor = predictive_v1 ? __int128(d.at("factor").get<int64_t>()) : d.at("factor").get<uint64_t>();
        if (!predictive_v1)
            check(divisor && divisor <= (uint64_t(1) << 63) && (plan.normalize || divisor == 1), "整数流因数错误");
        // 无需乘回因数的稠密流直接展开到目标列，在预测求逆时一并解 ZigZag。
        plan.fused_zigzag = divisor == 1 && !plan.sparse && !plan.numeric->is_direct() && mode != Backend::Interpreter;
    }
    auto* target = plan.fused_zigzag && count ? reinterpret_cast<uint64_t*>(values.data() + prefix) : nullptr;
    const auto* stream = count || d.at("size") != 0 ? unpack_stream(bytes, plan.offset, d, count, target) : nullptr;
    if (predictive_v1 && rows) values.front() = d.data.at("first");
    if (plan.ratio) {
        const bool centered = d.value("centered", false);
        for (size_t i = 0; i < rows; ++i) {
            check(stream[i] <= 1000, "比例量化值越界");
            values[i] = centered ? unzz(stream[i]) + 500 : int64_t(stream[i]);
        }
        return true;
    }
    if (!plan.sparse) {
        if (plan.fused_zigzag) return true;
        const size_t skip = predictive_v1 ? 1 : 0;
        if (skip < count)
            restore_residuals(mode, stream + skip, values.data() + prefix + skip, count - skip, divisor);
        return true;
    }

    const bool delta = plan.numeric->is_delta();
    if (!delta) std::fill(values.begin() + prefix, values.end(), 0);
    size_t next = prefix;
    for (size_t i = 0; i < count; i += 2) {
        const auto gap = stream[i];
        check(gap && gap <= rows - next, "稀疏行距错误");
        check(predictive_v1 || stream[i + 1], "稀疏项不能为零");
        const auto row = next + gap - 1;
        const auto residual = __int128(unzz(stream[i + 1])) * divisor;
        if (delta) {
            const auto previous = values[next - 1];
            std::fill(values.begin() + next, values.begin() + row, previous);
            values[row] = predictive_v1 ? checked(previous + residual)
                                       : std::bit_cast<int64_t>(uint64_t(previous) + uint64_t(checked(residual)));
        } else values[row] = checked(residual);
        next = row + 1;
    }
    if (delta && next < rows) std::fill(values.begin() + next, values.end(), values[next - 1]);
    return !delta;
}

// 对同行和历史依赖一起求强连通分量。组间整列恢复，组内保留原有同行拓扑序。
std::vector<Indices> groups(const Program& program, const Indices& restore) {
    if (program.mode == Backend::Interpreter) return {restore};
    const auto count = program.plans.size();
    Indices number(count), low(count), component(count), stack;
    std::vector<bool> active(count);
    for (auto id : restore) active[id] = true;
    size_t next = 0, group = 0;
    auto visit = [&](auto&& self, size_t id) -> void {
        number[id] = low[id] = ++next;
        stack.push_back(id);
        auto edge = [&](size_t other) {
            if (!active[other]) return;
            if (!number[other]) {
                self(self, other);
                low[id] = std::min(low[id], low[other]);
            } else low[id] = std::min(low[id], number[other]);
        };
        const auto& plan = program.plans[id];
        if (plan.ratio) edge(plan.ratio->column);
        else for (const auto& dep : plan.numeric->path().dependencies) edge(dep.column);
        if (low[id] != number[id]) return;
        for (;;) {
            const auto top = stack.back();
            stack.pop_back();
            component[top] = group;
            active[top] = false;
            if (top == id) break;
        }
        ++group;
    };
    for (auto id : restore) if (!number[id]) visit(visit, id);
    std::vector<Indices> result(group);
    for (auto id : restore) result[component[id]].push_back(id);
    return result;
}

void restore_columns(const Program& program, const Indices& restore, const std::vector<int64_t*>& data,
                     size_t first, size_t rows) {
    const ColumnReader read = [&](size_t col, size_t row) { return data[col][row]; };
    for (const auto& group : groups(program, restore)) {
        auto interpret = [&](size_t begin, size_t end) {
            for (auto row = begin; row < end; ++row) {
                for (auto id : group) {
                    const auto& plan = program.plans[id];
                    auto& value = data[id][row];
                    if (plan.ratio) value = checked(__int128(value) * read(plan.ratio->column, row));
                    else if (row >= plan.numeric->path().lookback) {
                        if (plan.fused_zigzag) value = unzz(uint64_t(value));
                        value = plan.numeric->decode(value, row, read, plan.parameters);
                    }
                }
            }
        };
        auto begin = first;
        for (auto id : group) begin = std::max(begin, program.plans[id].prefix(rows));
        std::vector<Run> runs;
        for (auto id : group) {
            const auto& plan = program.plans[id];
            if (plan.ratio) break;
            runs.push_back({*plan.numeric, plan.parameters, data[id] + begin, plan.fused_zigzag});
        }
        if (runs.size() != group.size()) {
            interpret(first, rows);
            continue;
        }
        // 同组各列可能有不同数量的初值。
        if (group.size() > 1) interpret(first, begin);
        interpret(execute(program.mode, runs, data, begin, rows, true), rows);
    }
}
}

void encode_columns(ColumnViews& columns, Columns& storage, Json schema, const Encoding& encoding, Json& header, std::vector<Bytes>& payload) {
    prepare_columns(columns, storage, schema, header, payload, encoding.budget);
    header["program"] = {{"source", encoding.program}};
    const Program program(header, &encoding, &columns, &payload);
}

Table decode_columns(ByteSpan bytes, Json& header, size_t offset, const std::vector<std::string>* requested,
                     std::span<ColumnBuffer> buffers) {
    const bool predictive_v1 = header.value("column_version", 1) == 1;
    if (predictive_v1) header["program"] = {{"source", Encoding::edition}};
    Program program(header, nullptr, nullptr, nullptr, requested);
    Table table;
    if (buffers.empty() && !predictive_v1) {
        auto& encoding = table.encoding.emplace();
        encoding.program = header.at("program").at("source");
        // 重写时重选路径，重新计算可估计的参数。
        const auto& ir = program.custom->ir;
        for (const auto& target : ir.targets) {
            const auto& parameters = program.plans[target.column].parameters;
            for (const auto& [id, value] : parameters) {
                if (keep_binding(ir, id, parameters))
                    encoding.columns[ir.columns[target.column].name].parameters[ir.nodes[id].parameter] = value;
            }
        }
    }
    auto& descriptions = header.at("columns");
    const auto& sizes = predictive_v1 ? descriptions : header.at("streams");
    for (size_t i = 0; i < descriptions.size(); ++i) {
        const size_t size = predictive_v1 ? sizes[i].at("size") : sizes[i].at(0);
        check(offset <= bytes.size() && size <= bytes.size() - offset, "载荷截断");
        program.plans[i].offset = offset;
        offset += size;
    }
    check(offset == bytes.size(), "文件尾有多余字节");
    const size_t rows = header.at("rows");
    std::vector<int64_t*> output(descriptions.size());
    // 投影以外的依赖列只活到本块恢复完毕，按工作线程复用。
    thread_local std::vector<Values> scratch;
    size_t temporary = 0;
    Indices restore;
    for (auto id : program.order) {
        auto& d = descriptions[id];
        auto& plan = program.plans[id];
        const auto& name = program.custom->ir.columns[id].name;
        std::span<int64_t> values;
        if (plan.slot == SIZE_MAX) {
            if (temporary == scratch.size()) scratch.emplace_back();
            scratch[temporary].resize(rows);
            values = scratch[temporary++];
        } else if (buffers.empty()) {
            auto& column = table.columns[name];
            column.resize(rows);
            values = column;
        } else {
            auto& dest = buffers[plan.slot];
            dest.scale = d.at("scale");
            values = dest.values;
        }
        output[id] = values.data();
        const Stream stream{sizes[id]};
        if (decode_stream(plan, bytes, values, stream, predictive_v1, program.mode) &&
            (!plan.numeric || !plan.numeric->is_direct()) && plan.prefix(rows) < rows &&
            (!predictive_v1 || rows > 1)) restore.push_back(id);
        if (plan.slot == SIZE_MAX || !buffers.empty()) continue;
        auto& spec = table.schema[name];
        spec = {{"type", decimal_as_real(d.at("type"))}, {"scale", d.at("scale")}};
        for (auto key : {"prediction", "scale_group"})
            if (auto it = d.find(key); it != d.end()) spec[key] = std::move(*it);
        if (!predictive_v1 && plan.schema_target && spec.contains("prediction") && spec.at("prediction").at("kind") == "trade_value") {
            if (auto* parameters = stream.find("parameters"); parameters && parameters->contains("multiplier"))
                spec["prediction"]["multiplier"] = parameters->at("multiplier");
        }
        if (plan.ratio) {
            spec["encoding"] = "ratio_1000";
            spec["reference"] = d.at("reference");
        }
    }
    if (!restore.empty()) restore_columns(program, restore, output, predictive_v1 ? 1 : 0, rows);
    return table;
}
}
