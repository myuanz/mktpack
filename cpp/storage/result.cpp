#include "result.hpp"
#include "../core/column_codec.hpp"
#include <bit>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace mktpack {
namespace {
constexpr size_t kPoolMinBlock = 1ULL * 1024 * 1024;
constexpr size_t kPoolMaxBytes = 1536ULL * 1024 * 1024;

struct BufferPool {
    struct Block {
        uint8_t* ptr;
        size_t capacity;
    };
    std::mutex mu;
    std::vector<Block> free_list;
    size_t total_bytes = 0;

    ~BufferPool() {
        for (const auto& b : free_list) delete[] b.ptr;
    }

    uint8_t* acquire(size_t needed, size_t& granted) {
        if (needed >= kPoolMinBlock) {
            std::lock_guard lock(mu);
            // 寻找满足容量且不大于 2 倍需求的最佳适配块，避免频繁 mmap/munmap 与软缺页。
            size_t best = free_list.size();
            for (size_t i = 0; i < free_list.size(); ++i) {
                const size_t cap = free_list[i].capacity;
                if (cap == needed) {
                    best = i;
                    break;
                }
                if (cap >= needed && cap <= needed * 2) {
                    if (best == free_list.size() || cap < free_list[best].capacity) best = i;
                }
            }
            if (best != free_list.size()) {
                uint8_t* ptr = free_list[best].ptr;
                granted = free_list[best].capacity;
                total_bytes -= granted;
                free_list[best] = free_list.back();
                free_list.pop_back();
                return ptr;
            }
        }
        granted = needed;
        uint8_t* ptr = new uint8_t[needed];
#if defined(__linux__) && defined(MADV_HUGEPAGE)
        if (needed >= 2ULL * 1024 * 1024) {
            // madvise 要求起点页对齐，仅提示完全属于当前缓冲区的页。
            const size_t page = ::getpagesize();
            const size_t skip = -reinterpret_cast<uintptr_t>(ptr) % page;
            ::madvise(ptr + skip, (needed - skip) / page * page, MADV_HUGEPAGE);
        }
#endif
        return ptr;
    }

    void release(uint8_t* ptr, size_t capacity) noexcept {
        if (!ptr) return;
        if (capacity >= kPoolMinBlock && capacity <= kPoolMaxBytes / 2) {
            try {
                std::lock_guard lock(mu);
                while (total_bytes + capacity > kPoolMaxBytes) {
                    delete[] free_list.front().ptr;
                    total_bytes -= free_list.front().capacity;
                    free_list.erase(free_list.begin());
                }
                free_list.push_back({ptr, capacity});
                total_bytes += capacity;
                return;
            } catch (...) {}
        }
        delete[] ptr;
    }
};

BufferPool& buffer_pool() {
    static BufferPool pool;
    return pool;
}
} // namespace

uint8_t* EmptyBuffer::allocate_block(size_t needed, size_t& granted) {
    return buffer_pool().acquire(needed, granted);
}

void EmptyBuffer::release_block(uint8_t* ptr, size_t capacity) noexcept {
    buffer_pool().release(ptr, capacity);
}
} // namespace mktpack

namespace mktpack::storage {
namespace {
constexpr double kPow10[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

double scale_divisor(int scale) {
    if (scale >= 0 && scale <= 22) return kPow10[scale];
    return std::pow(10.0, scale);
}

template<class T> void append_value(EmptyBuffer& buffer, T value) {
    buffer.append(&value, sizeof(T));
}

std::string decimal_as_real(const std::string& schema_type) {
    return schema_type == "decimal" ? "real" : schema_type;
}

ResultColumn make_column(const std::string& type, size_t rows, bool preallocate_fixed) {
    const auto kind = decimal_as_real(type);
    ResultColumn out{kind, 0, rows, {}, {}};
    auto& buffers = out.buffers;
    if (kind == "null") {
        buffers.resize(1);
    } else if (kind == "dictionary") {
        buffers.resize(2);
        if (preallocate_fixed) buffers[1].resize_for_overwrite(rows * sizeof(int32_t));
        else buffers[1].reserve(rows * sizeof(int32_t));
        out.children.push_back(make_column("string", 0, false));
    } else if (kind == "any") {
        buffers.resize(3);
        buffers[1].reserve(rows);
        buffers[2].reserve(rows * sizeof(int32_t));
        for (auto name : {"null", "integer", "real", "string", "blob"})
            out.children.push_back(make_column(name, 0, false));
    } else if (kind == "string" || kind == "blob") {
        buffers.resize(3);
        buffers[1].reserve((rows + 1) * sizeof(int32_t));
        append_value(buffers[1], int32_t(0));
    } else {
        buffers.resize(2);
        if (preallocate_fixed) buffers[1].resize_for_overwrite(rows * 8);
        else buffers[1].reserve(rows * 8);
    }
    return out;
}

void append_string(ResultColumn& out, const void* data, size_t length) {
    auto& bytes = out.buffers[2];
    if (length > size_t(INT32_MAX) - bytes.size()) throw std::runtime_error("Arrow 字符串数据超过 2 GiB");
    if (length) bytes.append(data, length);
    append_value(out.buffers[1], static_cast<int32_t>(bytes.size()));
}

int union_child(const Json& value) {
    if (value.is_null()) return 0;
    if (value.is_number_integer() || value.is_number_unsigned()) return 1;
    if (value.is_number_float()) return 2;
    return value.is_binary() ? 4 : 3;
}

void append_sql_value(ResultColumn& out, size_t row, const Json& value, int scale = 0) {
    if (out.type == "any") {
        const auto code = union_child(value);
        auto& child = out.children[code];
        if (child.rows > INT32_MAX) throw std::runtime_error("Arrow union 子列偏移溢出");
        out.buffers[1].push_back(static_cast<uint8_t>(code));
        append_value(out.buffers[2], static_cast<int32_t>(child.rows));
        const auto pos = child.rows++;
        append_sql_value(child, pos, value);
        return;
    }
    if (out.type == "null") return;
    auto& validity = out.buffers[0];
    if (value.is_null()) {
        if (validity.empty()) validity.resize((out.rows + 7) / 8, 0xff);
        validity[row / 8] &= uint8_t(~(1u << (row % 8)));
    }
    if (out.type == "string") {
        if (value.is_null()) append_string(out, nullptr, 0);
        else {
            const auto& text = value.get_ref<const std::string&>();
            append_string(out, text.data(), text.size());
        }
    } else if (out.type == "blob") {
        if (value.is_null()) append_string(out, nullptr, 0);
        else {
            const auto& bytes = value.get_binary();
            append_string(out, bytes.data(), bytes.size());
        }
    } else if (out.type == "real") {
        double v = 0.0;
        if (!value.is_null()) {
            if (value.is_number_float()) v = value.get<double>();
            else {
                const auto raw = value.get<int64_t>();
                v = scale > 0 ? static_cast<double>(raw) / scale_divisor(scale)
                  : scale < 0 ? static_cast<double>(raw) * scale_divisor(-scale)
                  : static_cast<double>(raw);
            }
        }
        append_value(out.buffers[1], v);
    } else {
        append_value(out.buffers[1], value.is_null() ? int64_t(0) : value.get<int64_t>());
    }
}
}

MkpOutput init_mkp_output(const Json& schema, std::vector<std::string> names, size_t total_rows) {
    MkpOutput out{{total_rows, std::move(names), {}}, {}, {}, {}};
    out.result.columns.reserve(out.result.names.size());
    std::map<std::string, std::vector<size_t>> target_map;
    for (size_t c = 0; c < out.result.names.size(); ++c) {
        const auto& name = out.result.names[c];
        if (name == "symbol") {
            out.symbol_columns.push_back(c);
            out.result.columns.push_back(make_column("dictionary", total_rows, true));
            continue;
        }
        const auto kind = decimal_as_real(schema.at(name).at("type").get<std::string>());
        out.result.columns.push_back(make_column(kind, total_rows, true));
        target_map[name].push_back(c);
    }
    for (auto& [name, slots] : target_map) {
        out.fields.push_back(name);
        out.targets.push_back(std::move(slots));
    }
    return out;
}

void MkpOutput::set_symbols(std::span<const std::pair<std::string, size_t>> symbol_runs) {
    if (symbol_columns.empty() || !result.rows) return;
    auto& primary = result.columns[symbol_columns[0]];
    auto& dict = primary.children[0];
    auto* indices = reinterpret_cast<int32_t*>(primary.buffers[1].data());
    size_t offset = 0;
    for (const auto& [sym, count] : symbol_runs) {
        if (!count) continue;
        const auto code = static_cast<int32_t>(dict.rows++);
        append_string(dict, sym.data(), sym.size());
        std::fill_n(indices + offset, count, code);
        offset += count;
    }
    for (size_t k = 1; k < symbol_columns.size(); ++k) {
        auto& copy = result.columns[symbol_columns[k]];
        std::memcpy(copy.buffers[1].data(), primary.buffers[1].data(), primary.buffers[1].size());
        auto& dst_dict = copy.children[0];
        dst_dict.rows = dict.rows;
        dst_dict.buffers[1].resize_for_overwrite(dict.buffers[1].size());
        if (!dict.buffers[1].empty())
            std::memcpy(dst_dict.buffers[1].data(), dict.buffers[1].data(), dict.buffers[1].size());
        dst_dict.buffers[2].resize_for_overwrite(dict.buffers[2].size());
        if (!dict.buffers[2].empty())
            std::memcpy(dst_dict.buffers[2].data(), dict.buffers[2].data(), dict.buffers[2].size());
    }
}

std::span<int64_t> MkpOutput::destination(size_t column, size_t rows, size_t offset) {
    auto* data = result.columns[column].buffers[1].data();
    return std::span(reinterpret_cast<int64_t*>(data), result.rows).subspan(offset, rows);
}

void MkpOutput::write_column(size_t field, std::span<const int64_t> values, int scale, size_t offset) {
    const auto& slots = targets[field];
    auto dst = destination(slots.front(), values.size(), offset);
    if (result.columns[slots.front()].type == "real") {
        const double divisor = scale_divisor(scale);
        for (size_t r = 0; r < values.size(); ++r)
            dst[r] = std::bit_cast<int64_t>(static_cast<double>(values[r]) / divisor);
    } else if (scale) {
        for (size_t r = 0; r < values.size(); ++r) dst[r] = rescale(values[r], scale, 0);
    } else if (values.data() != dst.data()) {
        std::copy(values.begin(), values.end(), dst.begin());
    }
    for (size_t i = 1; i < slots.size(); ++i)
        std::copy(dst.begin(), dst.end(), destination(slots[i], dst.size(), offset).begin());
}

void MkpOutput::write_slice(const Table& table, size_t first, size_t rows, size_t offset) {
    if (!rows) return;
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto src = std::span(table.columns.at(fields[i])).subspan(first, rows);
        write_column(i, src, table.schema.at(fields[i]).value("scale", 0), offset);
    }
}

void MkpOutput::read_block(std::span<const uint8_t> bytes, Json* program, size_t rows, size_t offset) {
    std::vector<detail::ColumnBuffer> buffers;
    buffers.reserve(fields.size());
    for (const auto& slots : targets) buffers.push_back({destination(slots.front(), rows, offset)});
    if (program) {
        (*program)["rows"] = rows;
        const auto start = detail::unpack_block(*program, bytes);
        detail::decode_columns(bytes, *program, start, &fields, buffers);
    } else detail::decode_into(bytes, fields, buffers);
    // 预测依赖定点整数，整块恢复后才可原地转为浮点并复制重复投影。
    for (size_t i = 0; i < fields.size(); ++i)
        write_column(i, buffers[i].values, buffers[i].scale, offset);
}

QueryResult single_file_result(const Table& table, const Json& schema, std::vector<std::string> names) {
    const size_t rows = table.columns.at("time").size();
    auto out = init_mkp_output(schema, std::move(names), rows);
    if (rows) {
        const std::pair<std::string, size_t> run{table.symbol, rows};
        out.set_symbols(std::span(&run, 1));
        out.write_slice(table, 0, rows, 0);
    }
    return std::move(out.result);
}

QueryResult sql_result(SqlReader& reader, Database& index, const std::vector<std::string>& symbols,
                       int64_t start, int64_t end, std::vector<std::string> names) {
    const auto& group = reader.group;
    std::set<std::string> fields{group.time};
    const bool has_symbol_col = !group.symbol.empty();
    std::unordered_map<int64_t, std::string> symbol_names;
    if (has_symbol_col) {
        fields.insert(group.symbol);
        Statement q(index, "SELECT id,name FROM __symbols__");
        while (q.next()) symbol_names.emplace(q.integer(0), q.text(1));
    }
    for (const auto& name : names) {
        if (name == "symbol" && has_symbol_col) continue;
        const auto& spec = group.schema.at(name);
        fields.insert(spec.value("column", name));
        const auto scale_column = spec.value("scale_column", std::string{});
        if (!scale_column.empty()) fields.insert(scale_column);
    }
    auto batch = reader.read(start, end, symbols, {fields.begin(), fields.end()});
    std::map<std::string, size_t> positions;
    for (size_t i = 0; i < batch.columns.size(); ++i) positions[batch.columns[i]] = i;

    if (has_symbol_col && !batch.rows.empty()) {
        const size_t sym_pos = positions.at(group.symbol);
        const size_t time_pos = positions.at(group.time);
        std::stable_sort(batch.rows.begin(), batch.rows.end(),
                         [&](const std::vector<Json>& a, const std::vector<Json>& b) {
            const std::string empty;
            const auto& sa = a[sym_pos].is_null() ? empty : symbol_names.at(a[sym_pos].get<int64_t>());
            const auto& sb = b[sym_pos].is_null() ? empty : symbol_names.at(b[sym_pos].get<int64_t>());
            if (sa != sb) return sa < sb;
            return a[time_pos].get<int64_t>() < b[time_pos].get<int64_t>();
        });
    }

    QueryResult result{batch.rows.size(), std::move(names), {}};
    for (const auto& name : result.names) {
        const bool is_symbol = name == "symbol" && has_symbol_col;
        if (is_symbol) {
            auto out = make_column("dictionary", result.rows, true);
            auto& dict = out.children[0];
            auto& validity = out.buffers[0];
            auto* indices = reinterpret_cast<int32_t*>(out.buffers[1].data());
            const size_t pos = batch.rows.empty() ? 0 : positions.at(group.symbol);
            std::unordered_map<int64_t, int32_t> dict_codes;
            for (size_t i = 0; i < batch.rows.size(); ++i) {
                const auto& cell = batch.rows[i][pos];
                if (cell.is_null()) {
                    if (validity.empty()) validity.resize((result.rows + 7) / 8, 0xff);
                    validity[i / 8] &= uint8_t(~(1u << (i % 8)));
                    indices[i] = 0;
                    continue;
                }
                const int64_t sid = cell.get<int64_t>();
                auto [it, inserted] = dict_codes.try_emplace(sid, static_cast<int32_t>(dict.rows));
                if (inserted) {
                    const auto& text = symbol_names.at(sid);
                    ++dict.rows;
                    append_string(dict, text.data(), text.size());
                }
                indices[i] = it->second;
            }
            result.columns.push_back(std::move(out));
            continue;
        }
        const auto& spec = group.schema.at(name);
        const int fixed_scale = spec.value("scale", 0);
        const auto scale_column = spec.value("scale_column", std::string{});
        const size_t pos = batch.rows.empty() ? 0 : positions.at(spec.value("column", name));
        const size_t scale_pos = (batch.rows.empty() || scale_column.empty()) ? 0 : positions.at(scale_column);
        auto out = make_column(spec.at("type").get<std::string>(), result.rows, false);
        for (size_t i = 0; i < batch.rows.size(); ++i) {
            const auto& row = batch.rows[i];
            const int row_scale = (scale_column.empty() || row[pos].is_null()) ? fixed_scale : row[scale_pos].get<int>();
            append_sql_value(out, i, row[pos], row_scale);
        }
        result.columns.push_back(std::move(out));
    }
    return result;
}
}
