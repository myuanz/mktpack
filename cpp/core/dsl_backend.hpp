#pragma once
#include "dsl_exec.hpp"

namespace mktpack::dsl {

enum class Backend { Interpreter, Jit, Avx2 };
Backend backend();

struct ExecutionStats {
    std::size_t compilations = 0;
    std::size_t scalar_rows = 0;
    std::size_t vector_rows = 0;
    std::size_t match_rows = 0;
    std::size_t residual_rows = 0;
};
extern thread_local ExecutionStats execution_stats;

using Inputs = std::span<const std::int64_t* const>;

struct Run {
    const NumericPlan& plan;
    const BlockParameters& parameters;
    void* output; // 本段首个结果，编码为 uint64 位型，解码原地写入 int64
    bool fused_zigzag = false;
};

// 返回首个仍需解释器处理的行号。递推组按同行拓扑序传入。
std::size_t execute(Backend mode, std::span<const Run> runs, Inputs columns,
                    std::size_t begin, std::size_t end, bool inverse);

void restore_residuals(Backend mode, const std::uint64_t* stream, std::int64_t* output,
                       std::size_t count, __int128 factor);
}
