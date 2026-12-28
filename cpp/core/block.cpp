#include "column_codec.hpp"

namespace mktpack::detail {
namespace {
void put(Bytes& out, uint64_t value) {
    while (value >= 128) {
        out.push_back(uint8_t(value) | 128);
        value >>= 7;
    }
    out.push_back(uint8_t(value));
}

enum Flag : uint8_t {
    Initial = 3, Factor = 4, Nonzero = 8, Candidates = 16, Layouts = 32, Parameters = 64, Multiplier = 128
};

void write_stream(Bytes& out, Json& column, Stream stream) {
    out.push_back(column.at("scale").get<uint8_t>());
    column.erase("scale");
    const size_t size = stream.at("size");
    put(out, size);
    if (size) {
        out.push_back(stream.at("mode").get<uint8_t>());
        out.push_back(stream.at("bits").get<uint8_t>());
    }
    if (column.contains("reference")) {
        out.push_back(stream.value("centered", false));
        return;
    }
    const auto& initial = stream.at("initial");
    uint8_t flags = std::min<size_t>(initial.size(), Initial);
    if (stream.at("factor") != 1) flags |= Factor;
    if (stream.find("nonzero")) flags |= Nonzero;
    if (stream.find("candidates")) flags |= Candidates;
    if (stream.find("layouts")) flags |= Layouts;
    if (stream.find("parameters")) flags |= Parameters;
    // 成交额未走预测分支时，显式乘数仍在原声明里。
    if (column.contains("prediction") && column.at("prediction").contains("multiplier")) flags |= Multiplier;
    out.push_back(flags);
    if (flags & Factor) put(out, stream.at("factor"));
    if (initial.size() >= Initial) put(out, initial.size());
    for (const auto& value : initial) put(out, zz(value));
    if (flags & Nonzero) put(out, stream.at("nonzero"));
    for (auto key : {Stream::Key("candidates"), Stream::Key("layouts")}) {
        if (auto list = stream.find(key)) {
            put(out, list->size());
            for (const auto& value : *list) put(out, value);
        }
    }
    if (flags & Parameters) {
        const auto text = stream.at("parameters").dump();
        put(out, text.size());
        out.insert(out.end(), text.begin(), text.end());
    }
    if (flags & Multiplier) {
        auto& prediction = column.at("prediction");
        put(out, zz(prediction.at("multiplier")));
        prediction.erase("multiplier");
    }
}

struct Reader {
    ByteSpan data;

    uint8_t byte() {
        check(!data.empty(), "块参数截断");
        const auto value = data.front();
        data = data.subspan(1);
        return value;
    }
    uint64_t number() {
        uint64_t value = 0;
        for (unsigned shift = 0;; shift += 7) {
            const auto b = byte();
            check(shift != 63 || b <= 1, "块参数整数溢出");
            value |= uint64_t(b & 127) << shift;
            if (b < 128) return value;
        }
    }
    ByteSpan take(uint64_t n) {
        check(n <= data.size(), "块参数截断");
        auto part = data.first(n);
        data = data.subspan(n);
        return part;
    }
    Json list(uint64_t count, bool signed_values = false) {
        Json::array_t values;
        for (uint64_t i = 0; i < count; ++i) {
            const auto x = number();
            if (signed_values) values.emplace_back(unzz(x));
            else values.emplace_back(x);
        }
        return values;
    }
    Json stream(Json& column) {
        column["scale"] = byte();
        auto out = Json::array();
        out.get_ref<Json::array_t&>().reserve(Stream::integer.size());
        const auto size = number();
        Stream::field(out, "size") = size;
        if (size) {
            Stream::field(out, "mode") = byte();
            Stream::field(out, "bits") = byte();
        }
        const auto flags = byte();
        if (column.contains("reference")) {
            check(flags <= 1, "比例流参数错误");
            if (flags) Stream::field(out, "centered") = true;
            return out;
        }
        Stream::field(out, "factor") = flags & Factor ? number() : 1;
        const auto count = flags & Initial;
        Stream::field(out, "initial") = list(count == Initial ? number() : count, true);
        if (flags & Nonzero) Stream::field(out, "nonzero") = number();
        if (flags & Candidates) Stream::field(out, "candidates") = list(number());
        if (flags & Layouts) Stream::field(out, "layouts") = list(number());
        if (flags & Parameters) {
            const auto text = take(number());
            Stream::field(out, "parameters") = parse_header_json({reinterpret_cast<const char*>(text.data()), text.size()});
        }
        if (flags & Multiplier) column.at("prediction")["multiplier"] = unzz(number());
        else if (auto it = column.find("prediction"); it != column.end()) it->erase("multiplier");
        return out;
    }
};
}

Bytes pack_block(Json& columns, const Json& streams, ByteSpan payload) {
    Bytes parameters;
    for (size_t i = 0; i < columns.size(); ++i) write_stream(parameters, columns[i], {streams.at(i)});
    auto compressed = compress_header(parameters);
    const bool smaller = compressed.size() < parameters.size();
    const auto& data = smaller ? compressed : parameters;
    Bytes block;
    block.reserve(10 + data.size() + payload.size());
    put(block, data.size() * 2 + smaller);
    block.insert(block.end(), data.begin(), data.end());
    block.insert(block.end(), payload.begin(), payload.end());
    return block;
}

size_t unpack_block(Json& header, ByteSpan bytes) {
    Reader block{bytes};
    const auto length = block.number();
    auto data = block.take(length >> 1);
    Reader parameters{length & 1 ? decompress_header(data) : data};
    auto& columns = header.at("columns");
    Json::array_t streams;
    streams.reserve(columns.size());
    for (auto& column : columns) streams.push_back(parameters.stream(column));
    check(parameters.data.empty(), "块参数尾有多余字节");
    header["streams"] = std::move(streams);
    return bytes.size() - block.data.size();
}
}
