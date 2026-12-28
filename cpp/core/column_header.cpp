#include "column_codec.hpp"
#include <memory>
#include <yyjson.h>

namespace mktpack::detail {

Json parse_header_json(std::string_view text) {
    std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
        yyjson_read(text.data(), text.size(), 0), yyjson_doc_free);
    if (!doc) return Json::parse(text);

    // 元数据可任意嵌套。先确定容器长度，子节点的地址在整个转换期间保持稳定。
    Json result;
    std::vector<std::pair<yyjson_val*, Json*>> pending;
    auto assign = [&](yyjson_val* v, Json& out) {
        if (yyjson_is_str(v)) out = std::string(yyjson_get_str(v), yyjson_get_len(v));
        else if (yyjson_is_uint(v)) out = yyjson_get_uint(v);
        else if (yyjson_is_sint(v)) out = yyjson_get_sint(v);
        else if (yyjson_is_real(v)) out = yyjson_get_real(v);
        else if (yyjson_is_bool(v)) out = yyjson_get_bool(v);
        else if (!yyjson_is_null(v)) pending.emplace_back(v, &out);
    };
    assign(yyjson_doc_get_root(doc.get()), result);
    while (!pending.empty()) {
        auto [v, dest] = pending.back();
        pending.pop_back();
        size_t i, n;
        yyjson_val *key, *value;
        if (yyjson_is_arr(v)) {
            *dest = Json::array();
            auto& array = dest->get_ref<Json::array_t&>();
            array.resize(yyjson_get_len(v));
            yyjson_arr_foreach(v, i, n, value) assign(value, array[i]);
        } else {
            *dest = Json::object();
            auto& object = dest->get_ref<Json::object_t&>();
            yyjson_obj_foreach(v, i, n, key, value) {
                std::string name(yyjson_get_str(key), yyjson_get_len(key));
                auto it = object.try_emplace(object.end(), std::move(name));
                if (object.size() != i + 1) return Json::parse(text); // 重复键沿用原解析规则
                assign(value, it->second);
            }
        }
    }
    return result;
}

void expand_column(Json& column, Json& stream, size_t rows) {
    const auto keys = Stream::fields(column);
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
