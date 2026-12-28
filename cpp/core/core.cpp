#include "column_codec.hpp"
#include "dsl_backend.hpp"
#include "header_dict.hpp"
#include <zstd.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <memory>
#include <numeric>
#include <set>
#include <utility>
#ifdef MKTPACK_X86_JIT
#include <immintrin.h>
#endif
namespace mktpack {
namespace detail {
void check(bool b,const char* m) { if(!b) throw std::runtime_error(m); }
int64_t checked(__int128 v) { check(v>=INT64_MIN&&v<=INT64_MAX,"整数溢出"); return static_cast<int64_t>(v); }
int64_t unzz(uint64_t x) { return std::bit_cast<int64_t>((x>>1)^(uint64_t(0)-(x&1))); }
std::string decimal_as_real(const std::string& type) { return type=="decimal"?"real":type; }
template<int Level,bool Optimal=false>
Bytes compress(const auto& input) {
    thread_local auto context=[] {
        std::unique_ptr<ZSTD_CCtx,decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(),ZSTD_freeCCtx);
        check(bool(ctx),"无法创建压缩上下文");
        auto set=[&](ZSTD_cParameter key,int value) {
            check(!ZSTD_isError(ZSTD_CCtx_setParameter(ctx.get(),key,value)),"压缩参数错误");
        };
        set(ZSTD_c_compressionLevel,Level);
        if constexpr (Optimal) {
            set(ZSTD_c_strategy,ZSTD_btopt);
            set(ZSTD_c_targetLength,16);
        }
        return ctx;
    }();
    Bytes output(ZSTD_compressBound(input.size()));
    const auto size=ZSTD_compress2(context.get(),output.data(),output.size(),input.data(),input.size());
    check(!ZSTD_isError(size),"压缩失败");
    output.resize(size);
    return output;
}

// 8 行 × 8 位矩阵逐级交换宽度为 1、2、4 的子块，转置自身也是逆变换。
uint64_t transpose8(uint64_t x) {
    auto swap=[&](unsigned shift,uint64_t mask) {
        const uint64_t t=(x^(x>>shift))&mask;
        x^=t^(t<<shift);
    };
    swap(7,0x00aa00aa00aa00aaULL);
    swap(14,0x0000cccc0000ccccULL);
    swap(28,0x00000000f0f0f0f0ULL);
    return x;
}

uint64_t load_le(const uint8_t* data,size_t count) {
    uint64_t value=0;
    if constexpr (std::endian::native==std::endian::little) std::memcpy(&value,data,count);
    else for (size_t i=0;i<count;++i) value|=uint64_t(data[i])<<(8*i);
    return value;
}

#ifdef MKTPACK_X86_JIT
// 一条 movemask 收集 32 行的同一位，从本字节的最高有效位开始。
__attribute__((target("avx2")))
static size_t pack_bits_avx2(const uint8_t* bytes,uint8_t* bits,size_t rows,int width) {
    const size_t plane=(rows+7)/8;
    size_t i=0;
    for (;i+32<=rows;i+=32) {
        auto v=_mm256_loadu_si256(reinterpret_cast<const __m256i*>(bytes+i));
        v=_mm256_slli_epi16(v,8-width);
        for (int k=width;k-- > 0;) {
            const auto mask=_mm256_movemask_epi8(v);
            std::memcpy(bits+k*plane+i/8,&mask,sizeof(mask));
            v=_mm256_add_epi8(v,v);
        }
    }
    return i;
}
#endif

void Packing::add(const U& values,size_t bit_rank,size_t byte_rank) {
    uint64_t maximum=0;
    for (auto value:values) maximum|=value;
    const int bits=std::max(1,int(std::bit_width(maximum)));
    const size_t plane=(values.size()+7)/8;
    Bytes bit(bit_rank==SIZE_MAX?0:plane*bits),byte(values.size()*((bits+7)/8));
#ifdef MKTPACK_X86_JIT
    const bool wide=bit_rank!=SIZE_MAX && values.size()>=32 && dsl::backend()==dsl::Backend::Avx2;
#endif
    for (int j=0;j<(bits+7)/8;++j) {
        auto base=size_t(j)*values.size();
        for (size_t i=0;i<values.size();++i) byte[base+i]=values[i]>>(8*j);
        if (bit_rank==SIZE_MAX) continue;
        const int width=std::min(8,bits-j*8);
        size_t i=0;
#ifdef MKTPACK_X86_JIT
        if (wide) i=pack_bits_avx2(byte.data()+base,bit.data()+j*8*plane,values.size(),width);
#endif
        for (;i<values.size();i+=8) {
            auto transposed=transpose8(load_le(byte.data()+base+i,std::min<size_t>(8,values.size()-i)));
            for (int k=0;k<width;++k) bit[(8*j+k)*plane+i/8]=transposed>>(8*k);
        }
    }
    auto consider=[&](Bytes& data,int mode,size_t index) {
        if (index==SIZE_MAX) return;
        auto frame=compress<1>(data);
        if (rank!=SIZE_MAX && std::pair(frame.size(),index)>=std::pair(best.payload.size(),rank)) return;
        rank=index;
        best={std::move(frame),mode,bits,data.size()};
        raw=std::move(data);
    };
    consider(bit,0,bit_rank);
    consider(byte,1,byte_rank);
}

void Packing::add_sparse(const U& values,size_t nonzero,size_t index,bool estimate) {
    if (!nonzero) {
        rank=index;
        return;
    }
    // 搜索数值公式时，按残差位宽估算行距和值的打包长度。
    if (estimate && rank!=SIZE_MAX) {
        const auto n=2*nonzero;
        if (std::min(stream_size(n,0,best.bits),stream_size(n,1,best.bits))>=best.payload.size()) return;
    }
    U pairs;
    pairs.reserve(2*nonzero);
    size_t previous=0;
    for (size_t i=0;i<values.size();++i) if (values[i]) {
        pairs.push_back(i+1-previous);
        pairs.push_back(values[i]);
        previous=i+1;
    }
    add(pairs,index,index);
}

Packed Packing::finish(SearchBudget budget) {
    if (budget!=SearchBudget::Fast && raw.size()>=256) {
        auto next=compress<1,true>(raw);
        if (next.size()<best.payload.size()) best.payload=std::move(next);
    }
    return std::move(best);
}

Packed pack(const U& values,int mode,SearchBudget budget) {
    Packing packing;
    packing.add(values,mode==1?SIZE_MAX:0,mode==0?SIZE_MAX:0);
    return packing.finish(budget);
}

size_t stream_size(size_t count,int mode,int bits) {
    check(bits>=1 && bits<=64 && (mode==0 || mode==1),"排列参数错误");
    return mode==0 ? ((count+7)/8)*bits : count*((bits+7)/8);
}

#ifdef MKTPACK_X86_JIT
// 一次展开 32 行。把每个字节复制八份，逐位比较得到 0 或 -1，从高位到低位累积。
__attribute__((target("avx2")))
static size_t unpack_bits_avx2(const uint8_t* raw, uint64_t* out, size_t rows, int bits) {
    const size_t plane = (rows + 7) / 8;
    const auto repeat = _mm256_set_epi64x(0x0303030303030303, 0x0202020202020202, 0x0101010101010101, 0);
    const auto mask = _mm256_set1_epi64x(0x8040201008040201ULL);
    size_t i = 0;
    for (; i + 32 <= rows; i += 32) {
        for (int b = (bits - 1) & ~7; b >= 0; b -= 8) {
            auto bytes = _mm256_setzero_si256();
            for (int k = std::min(bits, b + 8); k-- > b;) {
                const auto p = _mm256_broadcastd_epi32(_mm_loadu_si32(raw + k * plane + i / 8));
                const auto v = _mm256_shuffle_epi8(p, repeat);
                const auto bit = _mm256_cmpeq_epi8(_mm256_and_si256(v, mask), mask);
                bytes = _mm256_sub_epi8(_mm256_add_epi8(bytes, bytes), bit);
            }
            auto* dst = reinterpret_cast<__m256i*>(out + i);
            for (auto part : {_mm256_castsi256_si128(bytes), _mm256_extracti128_si256(bytes, 1)}) {
                for (int j = 0; j < 4; ++j) {
                    auto value = _mm256_cvtepu8_epi64(part);
                    if (b + 8 < bits)
                        value = _mm256_or_si256(value, _mm256_slli_epi64(_mm256_loadu_si256(dst), 8));
                    _mm256_storeu_si256(dst++, value);
                    part = _mm_srli_si128(part, 4);
                }
            }
        }
    }
    return i;
}

// 从最高有效字节向低位叠加。四个独立的向量各处理四行。
__attribute__((target("avx2")))
static size_t unpack_bytes_avx2(const uint8_t* raw, uint64_t* out, size_t rows, int active) {
    size_t i=0;
    for (;i+16<=rows;i+=16) {
        __m256i value[4];
        for (int j=0;j<4;++j)
            value[j]=_mm256_cvtepu8_epi64(_mm_loadu_si32(raw+(active-1)*rows+i+j*4));
        for (int b=active-1;b-- > 0;) {
            const auto* src=raw+b*rows+i;
            for (int j=0;j<4;++j) {
                auto bytes=_mm256_cvtepu8_epi64(_mm_loadu_si32(src+j*4));
                value[j]=_mm256_or_si256(_mm256_slli_epi64(value[j],8),bytes);
            }
        }
        for (int j=0;j<4;++j)
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out+i+j*4),value[j]);
    }
    return i;
}
#endif

const uint64_t* unpack_stream(ByteSpan bytes, size_t offset, Stream descriptor, size_t rows, uint64_t* output) {
    const size_t size=descriptor.at("size");
    const int bits=descriptor.at("bits"),mode=descriptor.at("mode");
    check(offset<=bytes.size() && size<=bytes.size()-offset,"载荷截断");
    // v1 的字节排列补足 8 个平面，v2 只写有效字节。
    auto raw_size=stream_size(rows,mode,bits);
    if (descriptor.data.is_object()) {
        if (mode==1 && descriptor.data.contains("transform")) raw_size=rows*8;
        check(descriptor.data.at("raw_size")==raw_size,"原始长度错误");
    }

    struct Scratch {
        struct FreeDCtx { void operator()(ZSTD_DCtx* ctx) const { ZSTD_freeDCtx(ctx); } };
        std::unique_ptr<ZSTD_DCtx,FreeDCtx> dctx{ZSTD_createDCtx()};
        std::unique_ptr<uint8_t[]> raw;
        size_t raw_cap=0;
        std::unique_ptr<uint64_t[]> out;
        size_t out_cap=0;

        uint8_t* ensure_raw(size_t n) {
            if (n>raw_cap) { raw.reset(new uint8_t[n]); raw_cap=n; }
            return raw.get();
        }
        uint64_t* ensure_out(size_t n) {
            if (n>out_cap) { out.reset(new uint64_t[n]); out_cap=n; }
            return out.get();
        }
    };
    thread_local Scratch scratch;
    check(bool(scratch.dctx),"无法创建解压上下文");
    uint8_t* raw=scratch.ensure_raw(std::max<size_t>(1,raw_size));
    const auto size_read=ZSTD_decompressDCtx(scratch.dctx.get(),raw,raw_size,bytes.data()+offset,size);
    check(!ZSTD_isError(size_read) && size_read==raw_size,"解压失败");
    if (!output) output=scratch.ensure_out(std::max<size_t>(1,rows));
    if (!rows) return output;
    if (mode==0) {
        const size_t plane=(rows+7)/8;
        size_t i=0;
#ifdef MKTPACK_X86_JIT
        if (rows>=32 && dsl::backend()==dsl::Backend::Avx2) i=unpack_bits_avx2(raw,output,rows,bits);
#endif
        for (;i<rows;i+=8) {
            uint64_t acc[8]={};
            for (int b=0;b<bits;b+=8) {
                uint64_t matrix=0;
                const int width=std::min(8,bits-b);
                for (int k=0;k<width;++k) matrix|=uint64_t(raw[(b+k)*plane+i/8])<<(8*k);
                const auto transposed=transpose8(matrix);
                for (size_t j=0;j<8;++j) acc[j]|=((transposed>>(8*j))&255)<<b;
            }
            std::memcpy(output+i,acc,std::min<size_t>(8,rows-i)*sizeof(uint64_t));
        }
    } else {
        const int active=(bits+7)/8;
        size_t first=0;
#ifdef MKTPACK_X86_JIT
        if (rows>=16 && dsl::backend()==dsl::Backend::Avx2) first=unpack_bytes_avx2(raw,output,rows,active);
#endif
        for (size_t i=first;i<rows;++i) output[i]=raw[i];
        for (int b=1;b<active;++b) {
            const uint8_t* p=raw+size_t(b)*rows;
            for (size_t i=first;i<rows;++i) output[i]|=uint64_t(p[i])<<(8*b);
        }
    }
    return output;
}

Bytes load(const std::filesystem::path& path) {
    std::ifstream input(path,std::ios::binary|std::ios::ate);
    if (!input) throw std::runtime_error("无法读取："+path.string());
    const auto size=input.tellg();
    Bytes bytes(size);
    input.seekg(0);
    input.read((char*)bytes.data(),size);
    check(bool(input),"读取失败");
    return bytes;
}

const std::string magic("MKP\r\n\x1a\n\0",8);

bool is_zstd_frame(ByteSpan region) {
    return region.size()>=4 && region[0]==0x28 && region[1]==0xB5 && region[2]==0x2F && region[3]==0xFD;
}

const ZSTD_DDict* header_ddict(unsigned dict_id) {
    if (dict_id==0 || dict_id>=kHeaderDicts.size() || kHeaderDicts[dict_id].empty())
        throw std::runtime_error("不支持的 MKP 头部字典 ID："+std::to_string(dict_id)+"，请升级 mktpack");
    struct FreeDDict { void operator()(ZSTD_DDict* d) const { ZSTD_freeDDict(d); } };
    using Table=std::array<std::unique_ptr<ZSTD_DDict,FreeDDict>,kHeaderDicts.size()>;
    static const Table ddicts=[] {
        Table table;
        for (size_t i=1;i<kHeaderDicts.size();++i) {
            if (!kHeaderDicts[i].empty())
                table[i].reset(ZSTD_createDDict(kHeaderDicts[i].data(),kHeaderDicts[i].size()));
        }
        return table;
    }();
    check(bool(ddicts[dict_id]),"无法初始化 MKP 头部解压字典");
    return ddicts[dict_id].get();
}

Bytes compress_header(ByteSpan bytes) {
    return compress<3>(bytes);
}

ByteSpan decompress_header(ByteSpan region) {
    const auto raw_size=ZSTD_getFrameContentSize(region.data(),region.size());
    check(raw_size!=ZSTD_CONTENTSIZE_ERROR && raw_size!=ZSTD_CONTENTSIZE_UNKNOWN && raw_size<=64ULL*1024*1024,
          "MKP 压缩头部长度无效");
    const unsigned dict_id=ZSTD_getDictID_fromFrame(region.data(),region.size());
    struct FreeDCtx { void operator()(ZSTD_DCtx* d) const { ZSTD_freeDCtx(d); } };
    thread_local std::unique_ptr<ZSTD_DCtx,FreeDCtx> dctx(ZSTD_createDCtx());
    check(bool(dctx),"无法创建解压上下文");
    thread_local std::string text;
    text.resize(static_cast<size_t>(raw_size));
    const size_t actual=dict_id==0
        ? ZSTD_decompressDCtx(dctx.get(),text.data(),text.size(),region.data(),region.size())
        : ZSTD_decompress_usingDDict(dctx.get(),text.data(),text.size(),region.data(),region.size(),header_ddict(dict_id));
    check(!ZSTD_isError(actual) && actual==text.size(),"头部解压失败");
    return {reinterpret_cast<const uint8_t*>(text.data()),text.size()};
}

std::pair<Json,size_t> header(ByteSpan bytes) {
    check(bytes.size()>=12 && std::equal(magic.begin(),magic.end(),bytes.begin()),"文件标识错误");
    uint32_t size=0;
    for (int i=0;i<4;++i) size|=uint32_t(bytes[8+i])<<(8*i);
    check(size<=bytes.size()-12,"头部截断");
    auto region=bytes.subspan(12,size);
    if (is_zstd_frame(region)) region=decompress_header(region);
    auto description=parse_header_json({reinterpret_cast<const char*>(region.data()),region.size()});
    check(description.at("version")==1,"格式版本错误");
    check(!description.contains("column_version") || description.at("column_version")==1 ||
          description.at("column_version")==2,"列描述版本错误");
    if (description.value("column_version",1)==2) {
        const auto& streams=description.at("streams");
        check(streams.is_array() && streams.size()==description.at("columns").size(),"列与流数量不一致");
    }
    return {std::move(description),12+size};
}
Bytes assemble(const Json& header,const std::vector<Bytes>& payload) {
    const std::string text=header.dump();
    auto encoded_header=compress<3>(text);
    if (encoded_header.size()>=text.size()) encoded_header.assign(text.begin(),text.end());
    size_t total=12+encoded_header.size();
    for (const auto& bytes:payload) total+=bytes.size();
    Bytes output;
    output.reserve(total);
    output.insert(output.end(),magic.begin(),magic.end());
    const uint32_t length=static_cast<uint32_t>(encoded_header.size());
    for (int i=0;i<4;++i) output.push_back(length>>(i*8));
    output.insert(output.end(),encoded_header.begin(),encoded_header.end());
    for (const auto& bytes:payload) output.insert(output.end(),bytes.begin(),bytes.end());
    return output;
}
}
using namespace detail;
int64_t rescale(__int128 value,int from,int to) {
    if (!value) return 0;
    while (from>to) {
        if (value%10) throw std::invalid_argument("指定精度不足");
        value/=10;
        --from;
    }
    while (from<to) {
        value=__int128(checked(value))*10;
        ++from;
    }
    return checked(value);
}

void set_taker_encoding(Json& schema,bool enabled) {
    auto& column=schema.at("taker_buy_volume");
    if (enabled) {
        column["encoding"]="ratio_1000";
        column["reference"]="volume";
    } else {
        column.erase("encoding");
        column.erase("reference");
    }
}

static Bytes encode_impl(const Table& table,Json schema,Columns& storage,const Encoding& encoding) {
    ColumnViews columns;
    check(table.columns.contains("time"),"缺少 time");
    const auto& time=table.columns.at("time");
    const size_t rows=time.size();
    check(std::is_sorted(time.begin(),time.end()),"时间未排序");
    for (const auto& [name,values]:table.columns) {
        check(values.size()==rows,"列长度不一致");
        columns.emplace_hint(columns.end(),name,values);
        const auto& spec=schema.at(name);
        const int scale=spec.value("scale",0);
        check(scale>=0 && scale<=18,"小数位数必须在0至18之间");
        const auto type=spec.at("type").get<std::string>();
        check(type=="timestamp" || type=="integer" || type=="real" || type=="decimal","不支持的数值列类型");
    }
    Json header={{"version",1},{"rows",rows},{"time_column","time"},
                 {"symbol",table.symbol},{"columns",Json::array()},
                 {"first_time",rows?Json(time.front()):Json(nullptr)},
                 {"last_time",rows?Json(time.back()):Json(nullptr)}};
    if (!table.metadata.empty()) header["metadata"]=table.metadata;
    std::vector<Bytes> payload;
    header["column_version"]=2;
    encode_columns(columns,storage,std::move(schema),encoding,header,payload);
    return assemble(header,payload);
}

static const Encoding& inherited(const Table& table) {
    static const Encoding defaults;
    return table.encoding ? *table.encoding : defaults;
}
Bytes encode(const Table& table) { return encode(table,inherited(table)); }
Bytes encode(Table&& table) { return encode(std::move(table),inherited(table)); }

Bytes encode(const Table& table,const Encoding& encoding) {
    Columns storage;
    return encode_impl(table,table.schema,storage,encoding);
}
Bytes encode(Table&& table,const Encoding& encoding) {
    return encode_impl(table,std::move(table.schema),table.columns,encoding);
}
static Table decode_selected(ByteSpan bytes,const std::vector<std::string>* requested,
                             std::span<ColumnBuffer> output={}) {
    auto [description,offset]=header(bytes);
    return decode_body(bytes,description,offset,requested,output);
}

static Table decode_legacy(ByteSpan bytes,const Json& description,size_t offset,
                           const std::vector<std::string>* requested,std::span<ColumnBuffer> output) {
    const size_t rows=description.at("rows");
    Table table;
    std::map<std::string,Json> descriptors;
    std::set<std::string> selected;
    if (requested) {
        std::map<std::string,const Json*> available;
        for (const auto& d:description.at("columns")) available.emplace(d.at("name").get<std::string>(),&d);
        auto require=[&](auto&& self,const std::string& name)->void {
            if (!selected.insert(name).second) return;
            const auto& d=*available.at(name);
            const auto& transform=d.at("transform");
            if (transform=="open" || transform=="high" || transform=="low") self(self,"close");
            if (transform=="high" || transform=="low") self(self,"open");
            if (transform=="ratio_1000") self(self,d.at("reference"));
        };
        for (const auto& name:*requested) require(require,name);
    }
    for (const auto& descriptor:description.at("columns")) {
        const std::string name=descriptor.at("name");
        if (requested && !selected.contains(name)) {
            const size_t size=descriptor.at("size");
            check(offset<=bytes.size() && size<=bytes.size()-offset,"载荷截断");
            offset+=size;
            continue;
        }
        const auto* stream=unpack_stream(bytes,offset,{descriptor},rows);
        offset+=size_t(descriptor.at("size"));
        auto& values=table.columns[name];
        values.resize(rows);
        const bool ratio=descriptor.at("transform")=="ratio_1000";
        const bool centered=ratio && descriptor.at("centered").get<bool>();
        if (ratio && !centered) {
            for (size_t i=0;i<rows;++i) values[i]=static_cast<int64_t>(stream[i]);
        } else if (centered) {
            for (size_t i=0;i<rows;++i) values[i]=unzz(stream[i])+500;
        } else {
            dsl::restore_residuals(dsl::backend(),stream,values.data(),rows,1);
        }
        if (descriptor.at("transform")=="delta" && rows) {
            values.front()=descriptor.at("first");
            for (size_t i=1;i<rows;++i) values[i]=checked(__int128(values[i])+values[i-1]);
        }
        descriptors[name]=descriptor;
        table.schema[name]={{"type",decimal_as_real(descriptor.at("type").get<std::string>())},{"scale",descriptor.value("scale",0)}};
        if (ratio) {
            table.schema[name]["encoding"]="ratio_1000";
            table.schema[name]["reference"]=descriptor.at("reference");
        }
    }
    check(offset==bytes.size(),"文件尾有多余字节");
    for (auto name:{"open","high","low"}) {
        if (!descriptors.contains(name) || descriptors.at(name).at("transform")!=name) continue;
        auto& values=table.columns.at(name);
        const auto& close=table.columns.at("close");
        const auto& open=table.columns.at("open");
        for (size_t i=0;i<rows;++i) {
            const __int128 value=name==std::string("open") ? __int128(values[i])+close[i?i-1:0]
                : name==std::string("high") ? __int128(values[i])+std::max(open[i],close[i])
                : __int128(std::min(open[i],close[i]))-values[i];
            values[i]=checked(value);
        }
    }
    for (auto& [name,values]:table.columns) {
        const int64_t factor=descriptors.at(name).at("factor");
        if (factor!=1) {
            for (auto& value:values) value=checked(__int128(value)*factor);
        }
    }
    for (const auto& [name,descriptor]:descriptors) {
        if (descriptor.at("transform")!="ratio_1000") continue;
        const auto& volume=table.columns.at(descriptor.at("reference").get<std::string>());
        auto& values=table.columns.at(name);
        for (size_t i=0;i<rows;++i) values[i]=checked(__int128(volume[i])*values[i]);
    }
    if (requested) for (const auto& name:selected) {
        if (std::find(requested->begin(),requested->end(),name)!=requested->end()) continue;
        table.columns.erase(name);
        table.schema.erase(name);
    }
    for (size_t i=0;i<output.size();++i) {
        const auto& name=(*requested)[i];
        const auto& values=table.columns.at(name);
        std::copy(values.begin(),values.end(),output[i].values.begin());
        output[i].scale=table.schema.at(name).at("scale");
    }
    return table;
}

Table detail::decode_body(ByteSpan bytes,Json& description,size_t offset,const std::vector<std::string>* requested,
                          std::span<ColumnBuffer> output) {
    const size_t rows=description.at("rows");
    for (const auto& dest:output)
        check(dest.values.size()==rows,"索引行数与载荷不一致");
    const bool legacy=description.value("column_version",1)==1;
    auto table=!legacy || description.value("codec","")=="predictive"
        ? decode_columns(bytes,description,offset,requested,output)
        : decode_legacy(bytes,description,offset,requested,output);
    if (output.empty()) {
        if (legacy) table.encoding.emplace();
        table.symbol=description.value("symbol","");
        if (auto it=description.find("metadata"); it!=description.end()) {
            table.metadata=std::move(*it);
            // v1 自动附加的字段不随裁剪、合并带入新文件。
            if (legacy) for (auto key:{"symbol","group","exchange","lossy_columns"}) table.metadata.erase(key);
        }
    }
    return table;
}

void detail::decode_into(ByteSpan bytes,const std::vector<std::string>& requested,std::span<ColumnBuffer> output) {
    check(requested.size()==output.size(),"投影与输出列数量不一致");
    decode_selected(bytes,&requested,output);
}
Table decode(std::span<const uint8_t> bytes) { return decode_selected(bytes,nullptr); }
Table decode(std::span<const uint8_t> bytes,const std::vector<std::string>& requested) {
    return decode_selected(bytes,&requested);
}
Table decode(const Bytes& bytes) { return decode_selected(bytes,nullptr); }
Table decode(const Bytes& bytes,const std::vector<std::string>& requested) {
    return decode_selected(bytes,&requested);
}
Json info(const std::vector<uint8_t>& bytes) {
    auto description=header(bytes).first;
    if (description.value("column_version",1)==2) {
        auto& columns=description.at("columns");
        auto& streams=description.at("streams");
        const size_t rows=description.at("rows");
        for (size_t i=0;i<columns.size();++i) expand_column(columns[i],streams[i],rows);
        description.erase("streams");
    }
    return description;
}
Json info(const std::filesystem::path& path) {
    std::ifstream input(path,std::ios::binary);
    Bytes bytes(12);
    input.read((char*)bytes.data(),12);
    check(input.gcount()==12,"头部截断");
    uint32_t size=0;
    for (int i=0;i<4;++i) size|=uint32_t(bytes[8+i])<<(8*i);
    bytes.resize(12+size);
    input.read((char*)bytes.data()+12,size);
    check(size_t(input.gcount())==size,"头部截断");
    return info(bytes);
}

Table read(const std::filesystem::path& path) { return decode(load(path)); }

void write(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
    auto temporary=path;
    temporary+=".tmp";
    {
        std::ofstream output(temporary,std::ios::binary);
        output.write((char*)bytes.data(),bytes.size());
        check(bool(output),"写入失败");
    }
    std::filesystem::remove(path);
    std::filesystem::rename(temporary,path);
}

void write(const std::filesystem::path& path,const Table& table) {
    write(path,encode(table));
}
void write(const std::filesystem::path& path,const Table& table,const Encoding& encoding) {
    write(path,encode(table,encoding));
}

std::optional<Table> merge_if_same_program(const std::vector<Table>& inputs) {
    Table output;
    if (inputs.empty()) return output;
    for (const auto& table:inputs) {
        if (!table.encoding) continue;
        if (!output.encoding) {
            output.encoding=table.encoding;
            continue;
        }
        if (output.encoding->program!=table.encoding->program) return std::nullopt;
        // 各块可能选了不同分支。补齐外部参数，同名值沿用首次出现的绑定。
        for (const auto& [name,options]:table.encoding->columns) {
            auto& parameters=output.encoding->columns[name].parameters;
            parameters.insert(options.parameters.begin(),options.parameters.end());
        }
    }
    output.symbol=inputs.front().symbol;
    output.metadata=inputs.front().metadata;
    output.schema=inputs.front().schema;
    for (const auto& table:inputs) {
        check(table.schema.size()==output.schema.size(),"合并列不一致");
        for (auto& [name,schema]:output.schema.items()) {
            schema["type"]=decimal_as_real(schema.at("type").get<std::string>());
            if (decimal_as_real(table.schema.at(name).at("type").get<std::string>())=="real") schema["type"]="real";
            schema["scale"]=std::max(schema.value("scale",0),table.schema.at(name).value("scale",0));
            if (table.schema.at(name).value("encoding","")=="ratio_1000") {
                schema["encoding"]="ratio_1000";
                schema["reference"]=table.schema.at(name).at("reference");
            }
        }
    }
    for (const auto& table:inputs) {
        for (const auto& [name,values]:table.columns) {
            auto& destination=output.columns[name];
            for (auto value:values) destination.push_back(rescale(value,table.schema.at(name).value("scale",0),output.schema.at(name).value("scale",0)));
        }
    }
    const auto& time=output.columns.at("time");
    std::vector<size_t> order(time.size());
    std::iota(order.begin(),order.end(),0);
    std::stable_sort(order.begin(),order.end(),[&](size_t a,size_t b) { return time[a]<time[b]; });
    for (auto& [name,values]:output.columns) {
        const auto copy=values;
        for (size_t i=0;i<values.size();++i) values[i]=copy[order[i]];
    }
    return output;
}

Table merge(const std::vector<Table>& inputs) {
    auto result=merge_if_same_program(inputs);
    check(result.has_value(),"不同 DSL 的数据不能合并为一个块");
    return std::move(*result);
}

void merge_files(const std::vector<std::filesystem::path>& paths,const std::filesystem::path& destination) {
    check(!paths.empty(),"缺少合并输入文件");
    std::vector<Table> tables;
    tables.reserve(paths.size());
    for (const auto& path:paths) tables.push_back(read(path));
    write(destination,merge(tables));
}
}
