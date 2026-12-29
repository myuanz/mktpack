#pragma once
#include "sqlite.hpp"

namespace mktpack::storage {
struct MkpOutput {
    QueryResult result;
    std::vector<size_t> symbol_columns;
    std::vector<std::string> fields;
    std::vector<std::vector<size_t>> targets;

    void set_symbols(std::span<const std::pair<std::string, size_t>> symbol_runs);
    void write_slice(const Table& table, size_t slice_first, size_t slice_rows, size_t dst_offset);
    void read_block(std::span<const uint8_t> bytes, Json* program, size_t rows, size_t dst_offset);

private:
    std::span<int64_t> destination(size_t column, size_t rows, size_t offset);
    void write_column(size_t field, std::span<const int64_t> values, int scale, size_t offset);
};

MkpOutput init_mkp_output(const Json& schema, std::vector<std::string> names, size_t total_rows);
void shutdown_read_pool();
QueryResult single_file_result(const Table& table, const Json& schema, std::vector<std::string> names);
QueryResult sql_result(SqlReader& reader, Database& index, const std::vector<std::string>& symbols,
                       int64_t start, int64_t end, std::vector<std::string> names);
}
