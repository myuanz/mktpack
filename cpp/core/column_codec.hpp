#pragma once
#include <mktpack/core.hpp>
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
const uint64_t* unpack_stream(ByteSpan bytes,size_t offset,const Json& descriptor,size_t rows,uint64_t* output=nullptr);
std::pair<Json,size_t> header(ByteSpan bytes);
Bytes assemble(const Json& header,const std::vector<Bytes>& payload);
void compact_columns(Json& header);
void expand_column(Json& column,Json& stream,size_t rows);
using ColumnViews=std::map<std::string,std::span<const int64_t>>;
void prepare_columns(ColumnViews& columns, Columns& storage,Json& schema,Json& header,std::vector<Bytes>& payload,SearchBudget budget);
Encoding schema_encoding(const ColumnViews& columns,Json& descriptions,const std::vector<bool>& specified,
                         std::vector<bool>& constants);
std::string predictive_program(Json& descriptions);
void encode_columns(ColumnViews& columns, Columns& storage,Json schema,const Encoding& encoding,Json& header,std::vector<Bytes>& payload);
Table decode_columns(ByteSpan bytes,Json& header,size_t offset,const std::vector<std::string>* requested);
}
