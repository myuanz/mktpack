#include "column_codec.hpp"
#include "dsl_backend.hpp"
#include <bit>
#include <cstdlib>
#include <iostream>

namespace {
using namespace mktpack;
using dsl::Backend;
using dsl::execution_stats;

void expect(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

Backend select_backend(const char* name) {
#ifdef _WIN32
    _putenv_s("MKTPACK_BACKEND", name);
#else
    setenv("MKTPACK_BACKEND", name, 1);
#endif
    execution_stats = {};
    return dsl::backend();
}

Table sample(size_t n, int64_t initial) {
    Table table;
    table.symbol = "TEST";
    for (auto name : {"time", "a", "b", "c", "d", "p", "v", "x", "amount", "wide", "deep", "q1", "q2", "p1", "p2"}) {
        auto& values = table.columns[name];
        table.schema[name] = {{"type", "integer"}};
        uint64_t seed = uint64_t(initial) + table.columns.size();
        for (size_t i = 0; i < n; ++i) {
            seed = seed * 6364136223846793005ULL + 1;
            values.push_back(std::bit_cast<int64_t>(seed));
        }
    }
    table.schema["time"] = {{"type", "timestamp"}};
    table.schema["p"] = {{"type", "real"}, {"scale", 3}};
    table.schema["amount"] = {{"type", "real"}, {"scale", 2}};
    for (size_t i = 0; i < n; ++i) {
        table.columns["time"][i] = initial + int64_t(i / 2);
        table.columns["p"][i] = i == 9 ? INT64_MIN : 12345 - int64_t(i) * 17;
        table.columns["v"][i] = i * 3;
        table.columns["wide"][i] = i % 2 ? 0 : INT64_MIN;
        table.columns["p1"][i] = i % 4;
        table.columns["p2"][i] = (i + 1) % 5;
    }
    return table;
}

Encoding options(int64_t k) {
    Encoding encoding{R"(edition!(2026)
        time {return time - time'}
        a {return a - a'}
        b {return b - 2*b' + b''}
        c {return c - d' - a}
        d {return d - c - a''}
        p {return p}
        v {return v - a'}
        x {return @k - (x - min(a,b)*max(c,d)) + (-v)}
        amount {return amount - amount' - trunc(p*(v-v')*@k,2)}
        wide {return gcd(wide)}
        p1 {return p1}
        p2 {return p2}
        prices = [p1,p2]
        sizes = [q1,q2]
        q1 {return q1 - get(sizes',find_nonzero(prices',p1),0)}
        q2 {return q2 - get(sizes',find(prices',p2),0)}
    )"};
    std::string expr = "@k";
    for (int i = 0; i < 40; ++i) expr = "a-a*(" + expr + ")";
    encoding.program += "deep {return deep - (" + expr + ")}";
    for (auto name : {"x", "deep", "amount"}) encoding.columns[name].parameters["k"] = k;
    return encoding;
}

void check_runs(Backend backend, size_t rows, bool reading) {
    const auto& s = execution_stats;
    if (backend == Backend::Interpreter) {
        expect(!(s.scalar_rows || s.vector_rows || s.residual_rows || s.compilations), "解释器应独立运行");
        return;
    }
    if (!rows) return;
    if (rows >= 4) {
        expect(s.scalar_rows, "未运行标量 JIT");
        expect(s.match_rows == (rows - 1) * (reading ? 1 : 2), "盘口换档未进入 JIT");
    }
    if (backend == Backend::Avx2 && rows >= 4) {
        expect(s.vector_rows, "未运行向量循环");
        if (reading) expect(s.residual_rows, "未运行向量残差恢复");
    } else expect(!s.vector_rows && !s.residual_rows, "标量路径未隔离");
}

void differential(size_t rows, int64_t k, bool reuse = false) {
    auto table = sample(rows, k);
    auto encoding = options(k);
    expect(select_backend("interpreter") == Backend::Interpreter, "无法强制解释器");
    const auto bytes = encode(table, encoding);
    const auto reference = decode(bytes);
    expect(reference.columns == table.columns, "解释器往返失败");
    check_runs(Backend::Interpreter, rows, true);
    for (auto name : {"jit", "auto"}) {
        const auto mode = select_backend(name);
#ifdef MKTPACK_X86_JIT
        const bool avx = std::string_view(name) == "auto" && __builtin_cpu_supports("avx2");
        expect(mode == (avx ? Backend::Avx2 : Backend::Jit), "未选中请求的后端");
#else
        expect(mode == Backend::Interpreter, "解释器独立构建选择了 JIT");
#endif
        expect(encode(table, encoding) == bytes, "编码字节不同");
        check_runs(mode, rows, false);
        if (reuse) expect(!execution_stats.compilations, "更换参数与输入后编码未复用");
        execution_stats = {};
        const auto output = decode(bytes);
        expect(output.columns == table.columns && output.schema == reference.schema &&
               output.symbol == reference.symbol && output.metadata == reference.metadata, "整表恢复不同");
        check_runs(mode, rows, true);
        if (reuse) expect(!execution_stats.compilations, "更换参数与输入后解码未复用");
        execution_stats = {};
        expect(decode(bytes, {"q2"}).columns == Columns{{"q2", table.columns.at("q2")}}, "盘口投影不同");
        if (mode != Backend::Interpreter && rows)
            expect(execution_stats.match_rows == rows - 1, "单列投影未运行盘口循环");
        for (std::string column : {"x", "deep", "amount", "c", "wide"}) {
            execution_stats = {};
            expect(decode(bytes, {column}).columns == Columns{{column, table.columns.at(column)}}, "单列投影不同");
            if (column == "deep" && mode != Backend::Interpreter && rows > 2) {
                // 投影只恢复 a 的一阶差分和这个 40 层表达式。
                const auto wide = mode == Backend::Avx2 ? (rows / 4 + (rows - 1) / 4) * 4 : 0;
                expect(execution_stats.vector_rows == wide && execution_stats.scalar_rows == 2 * rows - 1 - wide,
                       "深表达式与向量尾部未进入预期后端");
            }
        }
    }
}

void book_defaults() {
    const std::vector<int64_t> keys{0, 11, 0, -7, 22, INT64_MAX, INT64_MIN, 42, 11, 0, -7, 22, -7, 0, 11, INT64_MAX};
    const auto count = keys.size() - 1;
    for (auto scale : {4, 18}) {
        Table t;
        t.schema["time"] = {{"type", "timestamp"}};
        for (auto name : {"a", "b", "c", "d", "p", "x", "y"})
            t.schema[name] = {{"type", "real"}, {"scale", scale}};
        t.columns["p"] = keys;
        for (int64_t i = 0; i < int64_t(keys.size()); ++i) {
            t.columns["time"].push_back(i);
            t.columns["a"].push_back(11);
            t.columns["b"].push_back(0);
            t.columns["c"].push_back(-7);
            t.columns["d"].push_back(22);
            t.columns["x"].push_back(i % 2 ? INT64_MIN + i : INT64_MAX - i);
            t.columns["y"].push_back(scale + i);
        }
        const std::string prefix = R"(edition!(2026)
            time {return time} a {return a} b {return b} c {return c} d {return d} p {return p}
            keys = [a,b,a,c,d]
            nexts = [y,c,d,p]
            tick = trunc(1 / 10000, scaleof(p))
        )";
        auto verify = [&](const std::string& body, bool recursive) {
            Encoding e{prefix + body};
            select_backend("interpreter");
            const auto bytes = encode(t, e);
            for (auto name : {"jit", "auto"}) {
                const auto mode = select_backend(name);
                expect(encode(t, e) == bytes, "换档缺省值编码与解释器不一致");
                if (mode != Backend::Interpreter)
                    expect(execution_stats.match_rows == count * (recursive ? 2 : 1), "换档编码未进入 JIT");
                if (scale == 18) expect(!execution_stats.compilations, "换尺度后未复用编码循环");
                execution_stats = {};
                expect(decode(bytes).columns == t.columns, "换档缺省值整表恢复错误");
                if (scale == 18) expect(!execution_stats.compilations, "换尺度后未复用解码循环");
                execution_stats = {};
                expect(decode(bytes, {"x"}).columns == Columns{{"x", t.columns.at("x")}}, "换档投影错误");
                if (mode == Backend::Interpreter) continue;
                const auto wide = mode == Backend::Avx2 && !recursive ? count / 4 * 4 : 0;
                expect(execution_stats.match_rows == count && execution_stats.vector_rows == wide &&
                       execution_stats.scalar_rows == count - wide, "换档递推、向量或尾部未进入预期循环");
            }
        };
        // 11 重复，0 区分两种查找，22 的匹配下标超过值向量长度。
        for (std::string prediction : {
                 "get(nexts',find_nonzero(keys',p),p+tick)",
                 "get(nexts',find(keys',p),p')",
                 "get(nexts',find_nonzero(keys',p),a)",
                 "get(nexts',find(keys',p),-2)",
                 "p+(a-(b+get(nexts',find(keys',p),p+trunc(-7/30000,scaleof(p)))))",
                 "get(nexts',find_nonzero(keys',p),p-trunc(9223372036854775807/9223372036854775806,scaleof(p)))"})
            verify("y {return y} x {return x-(" + prediction + ")}", false);
        verify(R"(
            x {return x-get(nexts',find_nonzero(keys',p),p+tick)}
            y {return y-get([x,y]',find_nonzero([a,c]',x),x-tick)}
        )", true);
    }
}

void arithmetic() {
    auto table = sample(1031, 17);
    table.columns["a"][0] = INT64_MAX;
    table.columns["a"][1] = INT64_MIN;
    Encoding encoding{R"(edition!(2026)
        a {return a}
        b {return b - max(a+a,1)}
        c {return c - (a*3)/3}
        x {return adaptive(x,x-2*x'+x'')}
        d {return d - a' - round(p)}
        amount {return amount - trunc(p/2,2) - v}
        deep {return deep - b' - a}
        q1 {return q1 - min(get([v],find_nonzero([p1],p1),a+1),a)}
        q2 {return q2 - get([v],find([a],a),(a*a*a)/3)}
        p {return p - min(trunc(9223372036854775807/3,3),0)}
    )"};
    for (auto budget : {SearchBudget::Fast, SearchBudget::Balanced, SearchBudget::Exhaustive}) {
        encoding.budget = budget;
        select_backend("interpreter");
        auto bytes = encode(table, encoding);
        for (auto name : {"jit", "auto"}) {
            select_backend(name);
            expect(encode(table, encoding) == bytes && decode(bytes).columns == table.columns,
                   "数学值、回退或分段抽样不一致");
        }
    }
}

void shared_mid() {
    auto table = sample(1031, 17);
    // 加法溢出后，中间价仍能用 int128 计算。后续消费者须读到完整结果。
    table.columns["p1"][397] = table.columns["p2"][397] = INT64_MAX;
    for (auto body : {"a {return a-mid} b {return b-mid}",
                      "a {return a-mid-b'} b {return b-mid-a'}",
                      "a {return a-mid-a''} b {return b-mid}"}) {
        Encoding e{std::string("edition!(2026)\np1 {return p1} p2 {return p2} mid=trunc((p1+p2)/2,0) ") + body};
        select_backend("interpreter");
        const auto bytes = encode(table, e);
        for (auto name : {"jit", "auto"}) {
            const auto mode = select_backend(name);
            expect(encode(table, e) == bytes, "共享预测的编码与解释器不一致");
            for (auto fields : {std::vector<std::string>{"a", "b"}, {"b", "a"}, {"a"}}) {
                execution_stats = {};
                const auto decoded = decode(bytes, fields);
                for (auto& field : fields)
                    expect(decoded.columns.at(field) == table.columns.at(field), "共享预测的投影或溢出回退错误");
                if (mode != Backend::Interpreter && fields.size() == 2)
                    expect(execution_stats.scalar_rows >= 395, "共享预测未使用 JIT");
                if (mode == Backend::Avx2 && fields.size() == 2 && std::string_view(body).find('\'') == std::string_view::npos)
                    expect(execution_stats.vector_rows == 1028, "第二列应跳过除法并向量化读取共享预测");
            }
        }
    }
}

void predicted_delta() {
    for (size_t n : {4, 5, 8, 9, 32, 35}) {
        Table t;
        for (auto name : {"time", "x", "price", "volume"}) t.schema[name] = {{"type", "integer"}};
        for (size_t i = 0; i < n; ++i) {
            t.columns["time"].push_back(i);
            t.columns["x"].push_back(i % 2 ? INT64_MAX - int64_t(i) : INT64_MIN + int64_t(i));
            t.columns["price"].push_back(i == 3 ? INT64_MAX : int64_t(i) - 17);
            t.columns["volume"].push_back(i * i);
        }
        for (auto prediction : {"price * (volume-volume') * 17", "x' * price", "(price * 17) / 3"}) {
            Encoding e{"edition!(2026)\nprice {return price} volume {return volume} x {return x-x'-" + std::string(prediction) + "}"};
            select_backend("interpreter");
            auto bytes = encode(t, e);
            for (auto name : {"jit", "auto"}) {
                const auto mode = select_backend(name);
                expect(decode(bytes, {"x"}).columns.at("x") == t.columns.at("x"), "预测差分的前缀和或尾部错误");
                if (mode == Backend::Avx2) {
                    auto wide = std::string_view(prediction).starts_with("price") ? (n - 1) / 4 * 4 : 0;
                    expect(execution_stats.vector_rows == wide, "预测中有历史递推或溢出检查时不可向量化");
                }
            }
        }
    }
}

void integer_planes() {
    uint64_t seed = 42;
    for (int bits = 1; bits <= 64; ++bits) {
        const auto mask = UINT64_MAX >> (64 - bits);
        for (size_t rows : {7, 31, 32, 33, 64, 95}) {
            detail::U values(rows);
            for (auto& value : values) {
                seed = seed * 6364136223846793005ULL + 1;
                value = (seed >> (64 - bits)) & mask;
            }
            values.front() = mask;
            for (int mode : {0, 1}) {
                select_backend("auto");
                const auto packed = detail::pack(values, mode);
                select_backend("interpreter");
                expect(detail::pack(values, mode).payload == packed.payload, "标量与 SIMD 排列的编码字节不一致");
                Json descriptor;
                packed.describe(descriptor);
                if (mode == 1) expect(descriptor.at("raw_size") == rows * ((bits + 7) / 8), "字节平面数量错误");
                for (auto backend : {"interpreter", "auto"}) {
                    select_backend(backend);
                    const auto* data = detail::unpack_stream(packed.payload, 0, {descriptor}, rows);
                    expect(std::equal(values.begin(), values.end(), data), "整数排列还原错误");
                }
            }
        }
    }
}

void legacy() {
    Json header{{"version", 1}, {"rows", 7}, {"codec", "predictive"}, {"metadata", Json::object()}};
    std::vector<detail::Bytes> streams;
    for (auto name : {"base", "x"}) {
        const bool base = std::string_view(name) == "base";
        Json d{{"name", name}, {"type", "integer"}, {"scale", 0}, {"first", base ? 10 : 77},
               {"factor", base ? INT64_MIN : (int64_t(1) << 42) + 3}, {"transform", base ? "direct" : "reference"}};
        if (!base) d["prediction"] = {{"column", "base"}};
        auto packed = detail::pack({5, 0, 2, 2, 0, 0, 2}, 0);
        packed.describe(d);
        streams.emplace_back(std::move(packed.payload));
        header["columns"].push_back(std::move(d));
    }
    const auto bytes = detail::assemble(header, streams);
    select_backend("interpreter");
    const auto expected = decode(bytes);
    for (auto name : {"jit", "auto"}) {
        const auto mode = select_backend(name);
        expect(decode(bytes).columns == expected.columns, "v1 整表不一致");
        execution_stats = {};
        expect(decode(bytes, {"x"}).columns == Columns{{"x", expected.columns.at("x")}}, "v1 投影不一致");
        if (mode == Backend::Avx2)
            expect(execution_stats.vector_rows && execution_stats.residual_rows == 8, "v1 SIMD 未执行");
        if (mode == Backend::Jit) expect(execution_stats.scalar_rows, "v1 JIT 未执行");
    }
    for (__int128 k : {__int128(INT64_MIN), __int128(1) << 63, __int128(-1), __int128(1) << 48}) {
        const uint64_t values[] = {0, 0, detail::zz(INT64_MIN), 0, 0};
        int64_t out[5];
        bool failed = false;
        try {
            dsl::restore_residuals(dsl::backend(), values, out, 5, k);
        } catch (const std::runtime_error&) {
            failed = true;
        }
        expect(failed, "残差乘以因数溢出未报错");
    }
}
}

int main() {
    book_defaults();
    differential(31, 7);
    differential(29, -13, true);
    for (size_t i = 0; i <= 12; ++i) differential(i, 1);
    arithmetic();
    shared_mid();
    predicted_delta();
    integer_planes();
    legacy();
    const auto mode = select_backend("auto");
    std::cout << "后端 " << (mode == Backend::Avx2 ? "AVX2" : mode == Backend::Jit ? "JIT" : "解释器") << '\n';
}
