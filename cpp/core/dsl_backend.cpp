#include "dsl_backend.hpp"
#include "column_codec.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>

#ifdef MKTPACK_X86_JIT
#include <immintrin.h>
#include <xbyak/xbyak.h>
#endif

namespace mktpack::dsl {
thread_local ExecutionStats execution_stats;

Backend backend() {
#ifdef MKTPACK_X86_JIT
    const char* name = std::getenv("MKTPACK_BACKEND");
    if (name && std::string_view(name) == "interpreter") return Backend::Interpreter;
    if (name && std::string_view(name) == "jit") return Backend::Jit;
    return __builtin_cpu_supports("avx2") ? Backend::Avx2 : Backend::Jit;
#else
    return Backend::Interpreter;
#endif
}

#ifdef MKTPACK_X86_JIT
namespace {
// 只把操作及档位数作为代码缓存键。列、历史起点、字面量和参数均在调用时绑定。
enum class Code {
    Load, Constant, Add, Sub, ReverseSub, Mul, CheckedAdd, CheckedSub, CheckedMul,
    Divide, Min, Max, Match, MatchNonzero, Unzigzag, Scan, Save, Store
};

struct Instruction {
    Code code;
    bool has_fallback = false;
    std::size_t levels = 0;
    auto operator<=>(const Instruction&) const = default;
};

struct Unsupported {};

std::int64_t power10(std::size_t digits) {
    if (digits > 18) throw Unsupported{};
    std::int64_t value = 1;
    while (digits--) value *= 10;
    return value;
}
}

class Lowering {
    Inputs columns;
    std::size_t begin;
    const Run& run;
    const NumericPlan& plan;
    const ProgramIR& ir;

    const Node& node(Operand ref) const { return ir.nodes[ref.node]; }
    std::size_t scale(Operand ref) const { return node(ref).type.scale; }
    std::uintptr_t column(ColumnId id, std::size_t history) {
        if (history && id == plan.path().column) recurs = true;
        return reinterpret_cast<std::uintptr_t>(columns[id] + (begin - history));
    }

    void emit(Code code) {
        // 控制缓存中单个循环的展开量，包括盘口的逐档比较。
        if (instructions.size() + args.size() >= 2048) throw Unsupported{};
        instructions.push_back({code});
    }

    void constant(std::int64_t value) {
        emit(Code::Constant);
        args.push_back(value);
    }

    void arithmetic(Code code, bool exact) {
        if (exact) {
            // 数学值消费者可先试算 int64。溢出从该行切回解释器的 128 位运算。
            checked = true;
            if (code == Code::Add) code = Code::CheckedAdd;
            else if (code == Code::Sub) code = Code::CheckedSub;
            else code = Code::CheckedMul;
        }
        emit(code);
    }

    void align(std::size_t from, std::size_t to, bool exact) {
        if (from == to) return;
        if (from > to) {
            emit(Code::Divide);
            args.push_back(power10(from - to));
            vectorize = false;
        } else {
            constant(power10(to - from));
            arithmetic(Code::Mul, exact);
        }
    }

    void quotient(const Node& divide, std::size_t history, std::size_t result_scale, bool exact) {
        const auto numerator = divide.args.front();
        const auto divisor = node(divide.args[1]).literal;
        if (node(numerator).op == Op::Literal) {
            // 在本块尺度上直接取商，价位常量不需要逐行乘除和溢出检查。
            const auto value = __int128(node(numerator).literal) * power10(result_scale) / divisor;
            if (exact && (value < INT64_MIN || value > INT64_MAX)) throw Unsupported{};
            constant(static_cast<std::int64_t>(value));
            return;
        }
        const auto input_scale = scale(numerator);
        expression(numerator, history, true);
        if (result_scale > input_scale) align(input_scale, result_scale, true);
        emit(Code::Divide);
        args.push_back(divisor);
        vectorize = false;
        if (result_scale < input_scale) align(input_scale, result_scale, true);
    }

    void match(const Node& get, std::size_t history, bool exact) {
        const auto& index = node(get.args[1]);
        const auto& fallback = node(get.args[2]);
        if ((index.op != Op::Find && index.op != Op::FindNonzero) ||
            scale(index.args[0]) != scale(index.args[1])) throw Unsupported{};

        auto vector = [&](Operand ref, std::size_t& lag) -> const std::vector<Operand>& {
            while (node(ref).op == Op::History) {
                ++lag;
                ref = node(ref).args.front();
            }
            if (node(ref).op != Op::Vector) throw Unsupported{};
            return node(ref).args;
        };
        auto key_lag = history, value_lag = history;
        const auto& keys = vector(index.args[0], key_lag);
        const auto& values = vector(get.args[0], value_lag);
        const bool has_fallback = fallback.op != Op::Literal || fallback.literal != 0;
        if (has_fallback) {
            expression(get.args[2], history, exact);
            align(fallback.type.scale, get.type.scale, exact);
        }
        expression(index.args[1], history, true);
        emit(index.op == Op::Find ? Code::Match : Code::MatchNonzero);
        instructions.back().has_fallback = has_fallback;
        // 键向量多出的档位即使命中也越界，按缺省值处理。
        instructions.back().levels = std::min(keys.size(), values.size());
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto& k = node(keys[i]);
            if (k.op != Op::Column) throw Unsupported{};
            if (i >= values.size()) continue;
            const auto& v = node(values[i]);
            if (v.op != Op::Column) throw Unsupported{};
            if (args.size() >= 2048) throw Unsupported{};
            args.push_back(column(k.column, key_lag));
            args.push_back(column(v.column, value_lag));
        }
        matches = true;
    }

    void expression(Operand ref, std::size_t history, bool exact) {
        const auto& n = node(ref);
        auto operand = [&](Operand child, bool math) {
            expression(child, history, math);
            align(scale(child), n.type.scale, math);
        };
        switch (n.op) {
            case Op::Literal: constant(n.literal); break;
            case Op::Parameter: constant(plan.parameter(ref, run.parameters)); break;
            case Op::Column:
                emit(Code::Load);
                args.push_back(column(n.column, history));
                break;
            case Op::History: expression(n.args.front(), history + 1, exact); break;
            case Op::Minimize: operand(plan.choices_.require(ref), exact); break;
            case Op::Negate:
                constant(0);
                expression(n.args.front(), history, exact);
                arithmetic(Code::Sub, exact);
                break;
            case Op::Add:
            case Op::Subtract:
                operand(n.args[0], exact);
                operand(n.args[1], exact);
                arithmetic(n.op == Op::Add ? Code::Add : Code::Sub, exact);
                break;
            case Op::Multiply:
                expression(n.args[0], history, exact);
                expression(n.args[1], history, exact);
                arithmetic(Code::Mul, exact);
                break;
            case Op::Divide: quotient(n, history, n.type.scale, exact); break;
            case Op::Min:
            case Op::Max:
                operand(n.args[0], true);
                operand(n.args[1], true);
                emit(n.op == Op::Min ? Code::Min : Code::Max);
                break;
            case Op::Trunc: {
                auto child = n.args.front();
                auto chosen = child;
                while (node(chosen).op == Op::Minimize) chosen = plan.choices_.require(chosen);
                if (node(chosen).op == Op::Divide) quotient(node(chosen), history, n.type.scale, exact);
                else operand(child, exact || scale(child) > n.type.scale);
                break;
            }
            case Op::Get: match(n, history, exact); break;
            default: throw Unsupported{};
        }
    }

public:
    using Predictions = std::vector<SharedPredictions::Prediction*>;
    std::vector<Instruction>& instructions;
    std::vector<std::uintptr_t>& args;
    bool checked = false;
    bool vectorize = true;
    bool matches = false;
    bool recurs = false;

    Lowering(const Run& execution, Inputs inputs, std::size_t first,
             std::vector<Instruction>& code, std::vector<std::uintptr_t>& bindings)
        : columns(inputs), begin(first), run(execution), plan(run.plan), ir(*plan.program_),
          instructions(code), args(bindings) {}

    void lower(bool inverse, bool single, std::size_t end, Predictions& produced) {
        const auto id = plan.path().column;
        emit(Code::Load);
        args.push_back(column(id, 0));
        if (run.fused_zigzag) emit(Code::Unzigzag);
        auto apply = [&](const NumericPlan::Step& step) {
            auto* cached = step.shared.get();
            if (inverse && step.shared.use_count() == 1) cached = nullptr;
            if (cached && cached->values.empty()) throw Unsupported{};
            // 同组的前一列已逐行写入，其他组或之前试压的结果须覆盖整段才可直接读。
            if (cached && (std::find(produced.begin(), produced.end(), cached) != produced.end() ||
                           std::all_of(cached->valid.begin() + begin, cached->valid.begin() + end,
                                       [](bool valid) { return valid; }))) {
                emit(Code::Load);
                args.push_back(reinterpret_cast<std::uintptr_t>(cached->values.data() + begin));
            } else {
                expression(step.prediction, 0, false);
                align(scale(step.prediction), ir.columns[id].type.scale, false);
                if (cached) {
                    emit(Code::Save);
                    args.push_back(reinterpret_cast<std::uintptr_t>(cached->values.data() + begin));
                    produced.push_back(cached);
                }
            }
            switch (step.op) {
                case NumericPlan::Adjustment::Add: emit(inverse ? Code::Sub : Code::Add); break;
                case NumericPlan::Adjustment::Subtract: emit(inverse ? Code::Add : Code::Sub); break;
                case NumericPlan::Adjustment::ReverseSubtract: emit(Code::ReverseSub); break;
            }
        };
        if (inverse) {
            // x - x' - p 先恢复本行增量，再做前缀和。p 自身依赖历史 x 时仍须逐行恢复。
            const bool scan = single && plan.ends_with_delta();
            for (size_t i = 0; i < plan.steps_.size() - scan; ++i) apply(plan.steps_[i]);
            vectorize &= !recurs;
            if (scan) {
                emit(Code::Scan);
                args.push_back(column(id, 1));
            }
        } else {
            for (auto it = plan.steps_.rbegin(); it != plan.steps_.rend(); ++it) apply(*it);
        }
        emit(Code::Store);
        args.push_back(reinterpret_cast<std::uintptr_t>(run.output));
    }
};

namespace {
#ifdef _WIN32
// 独占代码页，改保护属性时不涉及堆上的其他对象。
struct CodePages : Xbyak::Allocator {
    std::uint8_t* alloc(std::size_t bytes) override {
        return static_cast<std::uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    }
    void free(std::uint8_t* p) override { VirtualFree(p, 0, MEM_RELEASE); }
};
CodePages pages;
#endif

// rcx 指向绑定数组，r8 为行数，r9 为行号。表达式栈轮换使用寄存器，溢出部分留在绑定数组尾部。
class Kernel : public Xbyak::CodeGenerator {
    Xbyak::Label done;

    Xbyak::Address binding(std::size_t index) { return qword[rcx + 8 * index]; }
    Xbyak::Address input(std::size_t index) {
        mov(rax, binding(index));
        return ptr[rax + r9 * 8];
    }

    void match(const Xbyak::Reg64& dst, const Xbyak::Reg64& key, std::size_t arg, const Instruction& op) {
        Xbyak::Label miss, end;
        if (op.code == Code::MatchNonzero) {
            test(key, key);
            jz(miss);
        }
        for (std::size_t i = 0; i < op.levels; ++i) {
            Xbyak::Label next;
            cmp(key, input(arg + 2 * i));
            jne(next);
            mov(dst, input(arg + 2 * i + 1));
            jmp(end);
            L(next);
        }
        L(miss);
        if (!op.has_fallback) xor_(dst, dst);
        L(end);
    }

    void match(const Xbyak::Ymm& dst, const Xbyak::Ymm& key, std::size_t arg, const Instruction& op) {
        // 倒序覆盖，重复价格最终取第一档。
        if (op.has_fallback) vmovdqa(ymm2, dst);
        else vpxor(ymm2, ymm2, ymm2);
        for (std::size_t i = op.levels; i-- > 0;) {
            vpcmpeqq(ymm3, key, input(arg + 2 * i));
            vpblendvb(ymm2, ymm2, input(arg + 2 * i + 1), ymm3);
        }
        if (op.code == Code::MatchNonzero) {
            vpxor(ymm3, ymm3, ymm3);
            vpcmpeqq(ymm3, key, ymm3);
            if (op.has_fallback) vpblendvb(dst, ymm2, dst, ymm3);
            else vpandn(dst, ymm3, ymm2);
        } else vmovdqa(dst, ymm2);
    }

    void binary(Code code, const Xbyak::Reg64& a, const Xbyak::Reg64& b) {
        switch (code) {
            case Code::Add: add(a, b); break;
            case Code::Sub: sub(a, b); break;
            case Code::ReverseSub: sub(b, a); mov(a, b); break;
            case Code::Mul: imul(a, b); break;
            case Code::CheckedAdd: add(a, b); jo(done); break;
            case Code::CheckedSub: sub(a, b); jo(done); break;
            case Code::CheckedMul: imul(a, b); jo(done); break;
            case Code::Min: cmp(a, b); cmovg(a, b); break;
            case Code::Max: cmp(a, b); cmovl(a, b); break;
            default: throw Unsupported{};
        }
    }

    void binary(Code code, const Xbyak::Ymm& a, const Xbyak::Ymm& b) {
        switch (code) {
            case Code::Add: vpaddq(a, a, b); break;
            case Code::Sub: vpsubq(a, a, b); break;
            case Code::ReverseSub: vpsubq(a, b, a); break;
            case Code::Mul:
                // AVX2 的 32 × 32 → 64 乘法保留低位积及两个交叉项。
                vpsrlq(ymm2, a, 32);
                vpsrlq(ymm3, b, 32);
                vpmuludq(ymm2, ymm2, b);
                vpmuludq(ymm3, ymm3, a);
                vpmuludq(a, a, b);
                vpaddq(ymm2, ymm2, ymm3);
                vpsllq(ymm2, ymm2, 32);
                vpaddq(a, a, ymm2);
                break;
            case Code::Min:
            case Code::Max:
                vpcmpgtq(ymm2, a, b);
                if (code == Code::Min) vpblendvb(a, a, b, ymm2);
                else vpblendvb(a, b, a, ymm2);
                break;
            default: throw Unsupported{};
        }
    }

    template<bool Vector>
    void loop(std::span<const Instruction> ops, std::size_t bindings) {
        const bool scan = ops[ops.size() - 2].code == Code::Scan;
        const size_t slots = Vector && scan ? 3 : 4;
        auto reg = [&](std::size_t i) {
            if constexpr (Vector) return std::array{ymm0, ymm1, ymm5, ymm4}[i % slots];
            else return std::array{r10, r11, rsi, rbx}[i % slots];
        };
        auto spill = [&](std::size_t depth) {
            extra = std::max(extra, (depth - slots + 1) * 4);
            return ptr[rcx + bindings * 8 + (depth - slots) * 32];
        };
        if (scan) {
            if constexpr (Vector) vpbroadcastq(ymm4, input(bindings - 2));
            else mov(rdi, input(bindings - 2));
        }
        Xbyak::Label again;
        L(again);
        std::size_t arg = 0, depth = 0;
        auto pop_operand = [&] {
            --depth;
            if (depth >= slots) {
                if constexpr (Vector) vmovdqu(reg(depth), spill(depth));
                else mov(reg(depth), spill(depth));
            }
        };
        for (auto op : ops) {
            if (op.code == Code::Load || op.code == Code::Constant) {
                const auto dst = reg(depth);
                if (depth >= slots) {
                    if constexpr (Vector) vmovdqu(spill(depth), dst);
                    else mov(spill(depth), dst);
                }
                if constexpr (Vector) {
                    if (op.code == Code::Load) vmovdqu(dst, input(arg));
                    else vpbroadcastq(dst, binding(arg));
                } else mov(dst, op.code == Code::Load ? input(arg) : binding(arg));
                ++arg;
                ++depth;
                continue;
            }
            const auto top = reg(depth - 1);
            switch (op.code) {
                case Code::Match:
                case Code::MatchNonzero:
                    match(op.has_fallback ? reg(depth - 2) : top, top, arg, op);
                    arg += 2 * op.levels;
                    if (op.has_fallback) pop_operand();
                    break;
                case Code::Divide:
                    if constexpr (!Vector) {
                        mov(rax, top);
                        cqo();
                        idiv(binding(arg++));
                        mov(top, rax);
                    } else throw Unsupported{};
                    break;
                case Code::Unzigzag:
                    if constexpr (Vector) {
                        vpxor(ymm2, ymm2, ymm2);
                        vpsllq(ymm3, top, 63);
                        vpcmpgtq(ymm3, ymm2, ymm3);
                        vpsrlq(top, top, 1);
                        vpxor(top, top, ymm3);
                    } else {
                        shr(top, 1);
                        sbb(rax, rax);
                        xor_(top, rax);
                    }
                    break;
                case Code::Scan:
                    if constexpr (Vector) {
                        // 两个 128 位半段分别求前缀和，再把低半段的和传到高半段。
                        vpslldq(ymm2, top, 8);
                        vpaddq(top, top, ymm2);
                        vpermq(ymm3, top, 0x55);
                        vpxor(ymm2, ymm2, ymm2);
                        vpblendd(ymm3, ymm2, ymm3, 0xf0);
                        vpaddq(top, top, ymm3);
                        vpaddq(top, top, ymm4);
                        vpermq(ymm4, top, 0xff);
                    } else {
                        add(top, rdi);
                        mov(rdi, top);
                    }
                    ++arg;
                    break;
                case Code::Save:
                case Code::Store:
                    if constexpr (Vector) vmovdqu(input(arg++), top);
                    else mov(input(arg++), top);
                    if (op.code == Code::Store) --depth;
                    break;
                default:
                    binary(op.code, reg(depth - 2), top);
                    pop_operand();
                    break;
            }
        }
        add(r9, Vector ? 4 : 1);
        cmp(r9, r8);
        jb(again);
    }

public:
    std::size_t extra = 0;
    using Function = std::size_t(*)(std::uintptr_t*, std::size_t);

#ifdef __clang__
    // JIT 入口前没有 Clang UBSan 为静态函数生成的类型签名。
    __attribute__((no_sanitize("function")))
#endif
    std::size_t run(std::uintptr_t* args, std::size_t rows) const {
        return getCode<Function>()(args, rows);
    }

    Kernel(std::span<const Instruction> ops, std::size_t bindings, bool vectorize)
#ifdef _WIN32
        : CodeGenerator(4096, Xbyak::AutoGrow, &pages) {
#else
        : CodeGenerator(4096, Xbyak::AutoGrow) {
#endif
        setDefaultJmpNEAR(true);
        endbr64();
        push(rbx);
#ifdef _WIN32
        push(rdi);
        push(rsi);
        mov(r8, rdx);
#else
        mov(rcx, rdi);
        mov(r8, rsi);
#endif
        xor_(r9, r9);
        if (vectorize) {
            Xbyak::Label tail;
            mov(rdx, r8);
            and_(r8, -4);
            jz(tail);
            loop<true>(ops, bindings);
            vzeroupper();
            L(tail);
            mov(r8, rdx);
            cmp(r9, r8);
            je(done);
        }
        loop<false>(ops, bindings);
        L(done);
#ifdef _WIN32
        pop(rsi);
        pop(rdi);
#endif
        pop(rbx);
        mov(rax, r9);
        ret();
        readyRE();
#ifdef _WIN32
        if (!FlushInstructionCache(GetCurrentProcess(), getCode(), getSize())) throw Unsupported{};
#endif
    }
};

std::size_t invoke(std::span<const Run> runs, Inputs columns, std::size_t begin, std::size_t end,
                   bool inverse, bool vectorize) {
    using Shape = std::pair<bool, std::vector<Instruction>>;
    Shape shape;
    std::vector<std::uintptr_t> args;
    Lowering::Predictions produced;
    bool matches = false;
    vectorize &= runs.size() == 1;
    for (const auto& run : runs) {
        Lowering operation(run, columns, begin, shape.second, args);
        operation.lower(inverse, runs.size() == 1, end, produced);
        // 组内不能在写过部分列后重试当前行。
        if (operation.checked && &run != runs.data()) return begin;
        vectorize &= operation.vectorize && !operation.checked;
        matches |= operation.matches;
    }
    shape.first = vectorize;
    thread_local std::map<Shape, std::unique_ptr<Kernel>> cache;
    auto found = cache.find(shape);
    if (found == cache.end()) {
        if (cache.size() == 64) cache.clear();
        auto code = std::make_unique<Kernel>(shape.second, args.size(), vectorize);
        found = cache.emplace(std::move(shape), std::move(code)).first;
        ++execution_stats.compilations;
    }
    const auto& kernel = *found->second;
    args.resize(args.size() + kernel.extra);
    const auto count = kernel.run(args.data(), end - begin);
    // 溢出回退时，当前行可能只写了部分中间值。
    for (auto* p : produced) std::fill_n(p->valid.begin() + begin, count, true);
    const auto wide = vectorize ? count / 4 * 4 : 0;
    execution_stats.scalar_rows += count - wide;
    execution_stats.vector_rows += wide;
    if (matches) execution_stats.match_rows += count;
    return begin + count;
}
}
#endif

std::size_t execute(Backend mode, std::span<const Run> runs, Inputs columns,
                    std::size_t begin, std::size_t end, bool inverse) {
#ifdef MKTPACK_X86_JIT
    if (mode != Backend::Interpreter && begin < end) {
        try {
            return invoke(runs, columns, begin, end, inverse, mode == Backend::Avx2);
        } catch (const Unsupported&) {
        } catch (const Xbyak::Error&) {
            // 系统可能禁止创建可执行页。
        }
    }
#endif
    return begin;
}

#ifdef MKTPACK_X86_JIT
namespace {
__attribute__((target("avx2")))
std::size_t restore_avx2(const std::uint64_t* stream, std::int64_t* output, std::size_t count, __int128 factor) {
    const auto zero = _mm256_setzero_si256();
    const auto one = _mm256_set1_epi64x(1);
    auto invalid = zero;
    // 先推回归一化整数的合法范围，兼容 v1 的有符号因数和 v2 的 2^63。
    const auto lower = factor > 0 ? INT64_MIN / factor : factor ? INT64_MAX / factor : INT64_MIN;
    const auto upper = factor > 0 ? INT64_MAX / factor : factor ? INT64_MIN / factor : INT64_MAX;
    const auto lo = _mm256_set1_epi64x(lower);
    const auto hi = _mm256_set1_epi64x(std::min<__int128>(INT64_MAX, upper));
    const auto k = _mm256_set1_epi64x(factor);
    const auto high = _mm256_srli_epi64(k, 32);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const auto bits = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(stream + i));
        auto value = _mm256_xor_si256(_mm256_srli_epi64(bits, 1), _mm256_sub_epi64(zero, _mm256_and_si256(bits, one)));
        if (factor != 1) {
            const auto outside = _mm256_or_si256(_mm256_cmpgt_epi64(lo, value), _mm256_cmpgt_epi64(value, hi));
            invalid = _mm256_or_si256(invalid, outside);
            const auto cross = _mm256_add_epi64(_mm256_mul_epu32(high, value),
                                                _mm256_mul_epu32(_mm256_srli_epi64(value, 32), k));
            value = _mm256_add_epi64(_mm256_mul_epu32(value, k), _mm256_slli_epi64(cross, 32));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + i), value);
    }
    mktpack::detail::check(_mm256_testz_si256(invalid, invalid), "整数溢出");
    return i;
}
}
#endif

void restore_residuals(Backend mode, const std::uint64_t* stream, std::int64_t* output,
                       std::size_t count, __int128 factor) {
    std::size_t i = 0;
#ifdef MKTPACK_X86_JIT
    if (mode == Backend::Avx2 && count >= 4) {
        i = restore_avx2(stream, output, count, factor);
        execution_stats.residual_rows += i;
    }
#endif
    for (; i < count; ++i)
        output[i] = mktpack::detail::checked(__int128(mktpack::detail::unzz(stream[i])) * factor);
}
}
