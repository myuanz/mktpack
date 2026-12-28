#pragma once
#include <mktpack/core.hpp>
#include <span>

namespace mktpack::detail {
using Bytes=std::vector<uint8_t>;
using ByteSpan=std::span<const uint8_t>;
using U=std::vector<uint64_t>;

void check(bool condition,const char* message);
int64_t checked(__int128 value);
uint64_t zz(int64_t value);
int64_t unzz(uint64_t value);
std::string decimal_as_real(const std::string& type);
std::pair<Bytes,Json> pack(const U& values,int mode=-1,int preferred=0);
size_t stream_size(size_t count,int mode,int bits);
const uint64_t* unpack_stream(ByteSpan bytes,size_t offset,const Json& descriptor,size_t rows,uint64_t* output=nullptr);
std::pair<Json,size_t> header(ByteSpan bytes);
Bytes assemble(const Json& header,const std::vector<Bytes>& payload);
void compact_columns(Json& header);
void expand_column(Json& column,Json& stream,size_t rows);
void prepare_columns(Columns& columns,Json& schema,Json& header,std::vector<Bytes>& payload);
Encoding schema_encoding(const Columns& columns,Json& descriptions,const std::vector<bool>& specified,
                         std::vector<bool>& constants);
std::string predictive_program(Json& descriptions);
void encode_columns(Columns columns,Json schema,const Encoding& encoding,Json& header,std::vector<Bytes>& payload);
Table decode_columns(ByteSpan bytes,Json& header,size_t offset,const std::vector<std::string>* requested);
}
