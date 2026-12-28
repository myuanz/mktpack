#pragma once
#include <mktpack/core.hpp>
#include <array>
#include <span>

namespace mktpack::detail {
using Bytes=std::vector<uint8_t>;
using ByteSpan=std::span<const uint8_t>;
using U=std::vector<uint64_t>;

void check(bool condition,const char* message);
int64_t checked(__int128 value);
inline uint64_t zz(int64_t value) { return (uint64_t(value)<<1)^(value<0?UINT64_MAX:0); }
int64_t unzz(uint64_t value);
std::string decimal_as_real(const std::string& type);
struct Packed {
    Bytes payload;
    int mode, bits;
    size_t raw_size;
    void describe(Json& d) const {
        d["size"] = payload.size();
        d["mode"] = mode;
        d["bits"] = bits;
        d["raw_size"] = raw_size;
    }
};

// 同一残差流只保留一个胜者。位、字节平面共用编号时优先位平面。
struct Packing {
    size_t rank = SIZE_MAX;

    void add(const U& values, size_t bit_rank, size_t byte_rank);
    void add_sparse(const U& values, size_t nonzero, size_t index, bool estimate);
    Packed finish(SearchBudget budget);

private:
    Packed best{};
    Bytes raw;
};
Packed pack(const U& values,int mode=-1,SearchBudget budget=SearchBudget::Balanced);
size_t stream_size(size_t count,int mode,int bits);

// v2 读紧凑数组，v1 和 info 用具名字段。数组下标在编译时从字段表确定。
struct Stream {
    const Json& data;
    static constexpr std::array integer{"size", "mode", "bits", "factor", "initial", "nonzero",
                                        "candidates", "layouts", "parameters"};
    static constexpr std::array ratio{"size", "mode", "bits", "centered"};

    static std::span<const char* const> fields(const Json& column) {
        if (column.contains("reference")) return ratio;
        return integer;
    }

    struct Key {
        const char* name;
        size_t index = 0;
        consteval Key(const char* key) : name(key) {
            const std::string_view field(key);
            for (size_t i = 0; i < ratio.size(); ++i) {
                if (ratio[i] == field) { index = i; return; }
            }
            while (integer.at(index) != field) ++index;
        }
    };

    static Json& field(Json& stream, Key key) { return stream[key.index]; }
    static Json create(const Packed& packed) {
        Json d = Json::array();
        d.get_ref<Json::array_t&>().reserve(integer.size());
        field(d, "size") = packed.payload.size();
        if (!packed.payload.empty()) {
            field(d, "mode") = packed.mode;
            field(d, "bits") = packed.bits;
        }
        return d;
    }

    const Json& at(Key key) const { return data.is_array() ? data.at(key.index) : data.at(key.name); }
    const Json* find(Key key) const {
        if (data.is_array())
            return key.index < data.size() && !data[key.index].is_null() ? &data[key.index] : nullptr;
        const auto it = data.find(key.name);
        return it == data.end() ? nullptr : &*it;
    }
    template<class T>
    T value(Key key, T fallback) const {
        const auto* item = find(key);
        return item ? item->get<T>() : std::move(fallback);
    }
};

const uint64_t* unpack_stream(ByteSpan bytes,size_t offset,Stream descriptor,size_t rows,uint64_t* output=nullptr);
Json parse_header_json(std::string_view text);
Bytes compress_header(ByteSpan bytes);
ByteSpan decompress_header(ByteSpan bytes);
// SQLite 只保存块参数和列帧，声明和程序由索引提供。
Bytes pack_block(Json& columns, const Json& streams, ByteSpan payload);
size_t unpack_block(Json& header, ByteSpan bytes);
std::pair<Json,size_t> header(ByteSpan bytes);
Bytes assemble(const Json& header,const std::vector<Bytes>& payload);
void expand_column(Json& column,Json& stream,size_t rows);
using ColumnViews=std::map<std::string,std::span<const int64_t>>;
void prepare_columns(ColumnViews& columns, Columns& storage,Json& schema,Json& header,std::vector<Bytes>& payload,SearchBudget budget);
using ColumnIds=std::map<std::string,size_t>;
Encoding schema_encoding(const ColumnViews& columns,Json& descriptions,const ColumnIds& ids,const std::vector<bool>& specified,
                         std::vector<bool>& constants);
std::string predictive_target(Json& descriptions,const ColumnIds& ids,size_t column);
void encode_columns(ColumnViews& columns, Columns& storage,Json schema,const Encoding& encoding,Json& header,std::vector<Bytes>& payload);
// 批量读取按投影顺序提供完整块的目标空间，返回各列实际尺度。
struct ColumnBuffer {
    std::span<int64_t> values;
    int scale = 0;
};
Table decode_body(ByteSpan bytes, Json& header, size_t offset, const std::vector<std::string>* requested = nullptr,
                  std::span<ColumnBuffer> output = {}, Encoding* rewrite = nullptr);
void decode_into(ByteSpan bytes,const std::vector<std::string>& requested,std::span<ColumnBuffer> output);
Table decode_columns(ByteSpan bytes,Json& header,size_t offset,const std::vector<std::string>* requested,
                     std::span<ColumnBuffer> output, Encoding* rewrite = nullptr);
}
