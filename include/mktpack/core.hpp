#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace mktpack {
inline std::string utf8_string(const std::filesystem::path& path) {
    const auto u8=path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()),u8.size());
}
inline std::filesystem::path utf8_path(std::string_view text) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()),text.size()));
}
using Json=nlohmann::json;
using Columns=std::map<std::string,std::vector<int64_t>>;
// 选中路径按从外到内、从左到右的顺序指定分支，编号从 0 起，共享节点只填一次。
// 指定的前缀固定，余下分支按预算选择。
struct ColumnEncoding {
    std::vector<std::size_t> candidates; // 数值 minimize!
    std::vector<std::size_t> layouts;    // 物理排列和布局 minimize!
    std::map<std::string,int64_t> parameters; // 参数名省略 @，优先于程序中的默认值和估计式
};
enum class SearchBudget { Fast, Balanced, Exhaustive };
struct Encoding {
    static constexpr char edition[] = "edition!(2026)";
    std::string program = edition;
    std::map<std::string,ColumnEncoding> columns;
    SearchBudget budget = SearchBudget::Balanced;
};
struct Table {
    Columns columns;
    Json schema=Json::object();
    Json metadata=Json::object();
    std::string symbol;
    // 原始数据尚未绑定程序。已编码块的空源码表示默认 DSL。
    std::optional<Encoding> encoding;
};
std::vector<uint8_t> encode(const Table& table);
std::vector<uint8_t> encode(Table&& table);
std::vector<uint8_t> encode(const Table& table,const Encoding& encoding);
std::vector<uint8_t> encode(Table&& table,const Encoding& encoding);
Table decode(std::span<const uint8_t> bytes);
Table decode(std::span<const uint8_t> bytes,const std::vector<std::string>& requested);
Table decode(const std::vector<uint8_t>& bytes);
Table decode(const std::vector<uint8_t>& bytes,const std::vector<std::string>& requested);
Json info(const std::filesystem::path& path);
Json info(const std::vector<uint8_t>& bytes);
Table read(const std::filesystem::path& path);
void write(const std::filesystem::path& path,const Table& table);
void write(const std::filesystem::path& path,const Table& table,const Encoding& encoding);
void write(const std::filesystem::path& path,const std::vector<uint8_t>& bytes);
std::optional<Table> merge_if_same_program(const std::vector<Table>& tables);
Table merge(const std::vector<Table>& tables);
void merge_files(const std::vector<std::filesystem::path>& paths,const std::filesystem::path& destination);
int64_t rescale(__int128 value,int from,int to);
void set_taker_encoding(Json& schema,bool enabled);
}
