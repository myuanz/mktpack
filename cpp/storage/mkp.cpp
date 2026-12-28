#include "mkp.hpp"

namespace mktpack::storage {
using namespace detail;
namespace {
int64_t save_program(Database& db, int64_t group, const Json& header) {
    const auto columns = header.at("columns").dump();
    const auto& program = header.at("program");
    auto bind = [&](Statement& q) {
        q.integer(1, group);
        q.text(2, columns);
        q.text(3, program.at("source").get_ref<const std::string&>());
        q.text(4, program.at("defaults").get_ref<const std::string&>());
    };
    // 一个组通常只有一个程序，避免在唯一索引中再存一份完整源码。
    Statement find(db, "SELECT id FROM __mkp_program__ WHERE group_id=? AND columns=? AND source=? AND defaults=?");
    bind(find);
    if (find.next()) return find.integer(0);
    Statement add(db, "INSERT INTO __mkp_program__(group_id,columns,source,defaults) VALUES(?,?,?,?) RETURNING id");
    bind(add);
    add.next();
    return add.integer(0);
}

int64_t save_metadata(Database& db, const Json& metadata) {
    const auto attrs = metadata.dump();
    Statement find(db, "SELECT id FROM __mkp_metadata__ WHERE attrs=?");
    find.text(1, attrs);
    if (find.next()) return find.integer(0);
    Statement add(db, "INSERT INTO __mkp_metadata__(attrs) VALUES(?) RETURNING id");
    add.text(1, attrs);
    add.next();
    return add.integer(0);
}
}

void BlockIds::bind(Statement& q, int column) const {
    if (program) q.integer(column, program);
    else sqlite3_bind_null(q.statement, column);
    if (metadata) q.integer(column + 1, metadata);
    else sqlite3_bind_null(q.statement, column + 1);
}

BlockIds share_block(Database& db, int64_t group, Bytes& bytes) {
    auto [h, offset] = header(bytes);
    return share_block(db, group, bytes, h, offset);
}

BlockIds share_block(Database& db, int64_t group, Bytes& bytes,
                     Json& h, size_t offset) {
    if (h.value("column_version", 1) == 1) return {};
    bytes = pack_block(h.at("columns"), h.at("streams"), ByteSpan(bytes).subspan(offset));
    BlockIds ids{save_program(db, group, h)};
    if (auto it = h.find("metadata"); it != h.end() && !it->empty()) ids.metadata = save_metadata(db, *it);
    return ids;
}

const Json* Programs::get(int64_t id) {
    if (!id) return nullptr;
    if (auto it = programs.find(id); it != programs.end()) return &it->second;
    Statement q(db, "SELECT columns,source,defaults FROM __mkp_program__ WHERE id=?");
    q.integer(1, id);
    check(q.next(), "索引缺少 MKP 程序");
    Json h = {{"column_version", 2}, {"columns", parse_header_json(q.text(0))},
              {"program", {{"source", q.text(1)}, {"defaults", q.text(2)}}}};
    return &programs.emplace(id, std::move(h)).first->second;
}

const Json& Programs::attrs(int64_t id) {
    if (auto it = metadata.find(id); it != metadata.end()) return it->second;
    Statement q(db, "SELECT attrs FROM __mkp_metadata__ WHERE id=?");
    q.integer(1, id);
    check(q.next(), "索引缺少 MKP 元数据");
    return metadata.emplace(id, parse_header_json(q.text(0))).first->second;
}

std::pair<Json, size_t> Programs::open(ByteSpan bytes, BlockIds ids, const std::string& symbol,
                                      int64_t rows, int64_t first, int64_t last) {
    if (!ids.program) return header(bytes);
    auto h = *get(ids.program);
    const auto offset = unpack_block(h, bytes);
    if (ids.metadata) h["metadata"] = attrs(ids.metadata);
    h["symbol"] = symbol;
    h["version"] = 1;
    h["time_column"] = "time";
    h["rows"] = rows;
    h["first_time"] = rows ? Json(first) : Json(nullptr);
    h["last_time"] = rows ? Json(last) : Json(nullptr);
    return {std::move(h), offset};
}

Bytes Programs::standalone(Bytes bytes, BlockIds ids, const std::string& symbol,
                           int64_t rows, int64_t first, int64_t last) {
    if (!ids.program) return bytes;
    auto [h, offset] = open(bytes, ids, symbol, rows, first, last);
    auto file = assemble(h, {});
    file.insert(file.end(), bytes.begin() + offset, bytes.end());
    return file;
}

Table read_block(ByteSpan bytes, const Json* program, size_t rows,
                 const std::vector<std::string>* fields) {
    if (!program) return fields ? decode(bytes, *fields) : decode(bytes);
    auto h = *program;
    h["rows"] = rows;
    const auto offset = unpack_block(h, bytes);
    return decode_columns(bytes, h, offset, fields, {});
}

BlockIds BlockMapping::map(BlockIds ids, int64_t group) {
    auto& program = programs[ids.program];
    if (!program) program = save_program(target, group, *source.get(ids.program));
    if (!ids.metadata) return {program};
    auto& attrs = metadata[ids.metadata];
    if (!attrs) attrs = save_metadata(target, source.attrs(ids.metadata));
    return {program, attrs};
}
}
