#include "column_codec.hpp"
#include <array>

namespace mktpack::detail {
namespace {
// 列声明保留在 columns，随块变化的字段按同一列序写入 streams。
std::span<const char* const> fields(const Json& column) {
    static constexpr std::array integer{"size", "mode", "bits", "factor", "initial", "nonzero",
                                        "candidates", "layouts", "parameters"};
    static constexpr std::array ratio{"size", "mode", "bits", "centered"};
    if (column.contains("reference")) return ratio;
    return integer;
}
}

void compact_columns(Json& header) {
    auto& streams = header["streams"] = Json::array();
    for (auto& column : header.at("columns")) {
        Json stream = Json::array();
        for (auto key : fields(column)) {
            auto it = column.find(key);
            if (it == column.end()) stream.push_back(nullptr);
            else {
                stream.push_back(std::move(*it));
                column.erase(it);
            }
        }
        while (stream.back().is_null()) stream.erase(stream.end() - 1);
        column.erase("layout");
        column.erase("raw_size");
        streams.push_back(std::move(stream));
    }
}

void expand_column(Json& column, Json& stream, size_t rows) {
    const auto keys = fields(column);
    check(stream.is_array() && stream.size() <= keys.size(), "流描述格式错误");
    // 投影计算载荷偏移还要访问所有流的首项。
    column["size"] = stream.at(0);
    for (size_t i = 1; i < stream.size(); ++i)
        if (!stream[i].is_null()) column[keys[i]] = std::move(stream[i]);
    const bool ratio = column.contains("reference");
    column["layout"] = ratio ? "ratio_1000" : "integer";
    if (column.at("size") == 0) return;
    const auto prefix = ratio ? 0 : column.at("initial").size();
    const auto count = column.contains("nonzero") ? 2 * column.at("nonzero").get<size_t>() : rows - prefix;
    column["raw_size"] = stream_size(count, column.at("mode"), column.at("bits"));
}
}
