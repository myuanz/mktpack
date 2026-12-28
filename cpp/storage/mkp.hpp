#pragma once
#include "database.hpp"
#include "../core/column_codec.hpp"

namespace mktpack::storage {
struct BlockIds {
    int64_t program = 0, metadata = 0;

    static BlockIds read(const Statement& q, int column) {
        return {q.integer(column), q.integer(column + 1)};
    }
    void bind(Statement& q, int column) const;
};

// 老索引没有这两列，读取时无需改库。
inline std::string block_fields(Database& db) {
    return has_programs(db) ? "f.program_id,f.metadata_id" : "NULL,NULL";
}

BlockIds share_block(Database& db, int64_t group, detail::Bytes& bytes,
                     Json& header, size_t offset);
BlockIds share_block(Database& db, int64_t group, detail::Bytes& bytes);

// 每次打开索引独立缓存。查询线程只读取不可变声明。
struct Programs {
    Database& db;
    std::map<int64_t, Json> programs;
    std::map<int64_t, Json> metadata;

    const Json* get(int64_t id);
    const Json& attrs(int64_t id);
    std::pair<Json, size_t> open(detail::ByteSpan bytes, BlockIds ids, const std::string& symbol,
                                 int64_t rows, int64_t first, int64_t last);
    detail::Bytes standalone(detail::Bytes bytes, BlockIds ids, const std::string& symbol,
                             int64_t rows, int64_t first, int64_t last);
};

Table read_block(detail::ByteSpan bytes, const Json* program, size_t rows,
                 const std::vector<std::string>* fields = nullptr);

// 两个索引的字典编号彼此独立。合并时每个源编号只映射一次。
struct BlockMapping {
    Programs& source;
    Database& target;
    std::map<int64_t, int64_t> programs, metadata;

    BlockIds map(BlockIds ids, int64_t group);
};
}
