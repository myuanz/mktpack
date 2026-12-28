#pragma once
#include <mktpack/storage.hpp>
#include "database.hpp"
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mktpack::storage {

inline constexpr int64_t package_application_id = 0x4d4b5450;
inline constexpr char hot_volume_name[] = "hot.data";

struct TimefileEntry {
    int64_t id = 0;
    int64_t group_id = 0;
    int64_t symbol_id = 0;
    int period = 0;
    int64_t first_time = 0;
    int64_t last_time = 0;
    int64_t rows = 0;
    std::optional<int64_t> volume_id;
    std::string volume_path;
};

bool is_packed(Database& db);
uint64_t sqlite_file_size(Database& db);
void copy_sqlite_file(Database& source, Database& destination);
void replace_file(const std::filesystem::path& from, const std::filesystem::path& to);
int64_t ensure_volume(Database& db, const std::string& path);
void merge_group_schema(Database& db, const std::string& group, const Json& incoming_schema);

std::optional<std::string> meta_get(Database& db, const std::string& key);
void meta_set(Database& db, const std::string& key, const std::string& value);
Json meta_all(Database& db);
uint64_t meta_max_file_size(Database& db, uint64_t fallback = default_max_file_size);
int64_t current_year_start_ms();
std::string today_version();
void ensure_default_version(Database& db);

// 解析 "<prefix><N>" 形式的正整数分卷号（如 "mkt.data." 或 "hot.data."）；不匹配返回 0。
int64_t parse_volume_number(std::string_view path, std::string_view prefix);
bool is_hot_volume(std::string_view path);
void prune_hot_volumes(Database& db);

struct Blob {
    int64_t id;
    std::string label;
    std::vector<uint8_t> bytes;
};

// 批次超限时只重放这一批。单条放不下由写入方切卷重试。
template<class T = Blob>
class BlobBatch {
    std::vector<T> items_;
    size_t bytes_ = 0;
public:
    void push(T item, auto&& write) {
        constexpr size_t budget = 1024 * 1024;
        if (bytes_ + item.bytes.size() > budget) flush(write);
        bytes_ += item.bytes.size();
        items_.push_back(std::move(item));
        if (items_.size() >= volume_batch_size || bytes_ >= budget) flush(write);
    }

    void flush(auto&& write) {
        if (items_.empty()) return;
        if (!write(std::span<const T>(items_))) {
            for (const auto& item : items_) write(std::span<const T>(&item, 1));
        }
        items_.clear();
        bytes_ = 0;
    }
};

class WritableVolume final : public Database {
    std::optional<uint64_t> limit_;
    std::optional<Statement> insert_;
    bool has_entries_ = false;

public:
    WritableVolume(const std::filesystem::path& path, int flags, std::optional<uint64_t> limit);
    void begin_blob_batch();

    bool try_blobs(auto batch) {
        if (!insert_) {
            exec("CREATE TABLE blob(id INTEGER PRIMARY KEY,bytes BLOB NOT NULL)");
            insert_.emplace(*this, "INSERT INTO blob(id,bytes) VALUES(?,?)");
        }
        return try_append(batch.front().label, batch.size(), [&] {
            for (const auto& item : batch) insert_blob(*insert_, item.id, item.bytes);
        });
    }

    bool try_append(const std::string& label, size_t count, auto&& write) {
        if (!limit_) {
            write();
            return true;
        }
        exec("SAVEPOINT entry");
        write();
        const auto size = sqlite_file_size(*this);
        if (size <= *limit_) {
            exec("RELEASE entry");
            has_entries_ = true;
            return true;
        }
        exec("ROLLBACK TO entry;RELEASE entry");
        if (count == 1 && !has_entries_)
            throw std::runtime_error(label + "需要至少 " + std::to_string(size) +
                                     " 字节分卷，超过 --max-file-size=" + std::to_string(*limit_));
        return false;
    }
};

// 打包库写入单个 hot.data 或直接追加到末尾 mkt.data.N。
class PayloadStore {
    Database& db_;
    bool packed_ = false;
    bool needs_prune_ = false;
    std::optional<uint64_t> volume_limit_;

    // 当前写入卷使用独立连接，只有冷卷需要切卷。
    int64_t active_hot_num_ = 0;
    int64_t active_hot_vol_id_ = 0;
    std::string active_hot_path_;
    std::unique_ptr<WritableVolume> hot_db_;
    bool hot_in_txn_ = false;
    bool hot_batch_mode_ = false;
    struct PendingBlob : Blob { int64_t previous; };
    BlobBatch<PendingBlob> pending_;

    std::map<std::string, std::unique_ptr<Database>> readonly_volumes_;

    Database& readonly_volume(const std::string& volume_path);
    void open_hot_volume(int64_t num);
    void ensure_hot_open();
    void close_hot_volume(bool commit);
    bool write_batch(std::span<const PendingBlob> batch);
public:
    explicit PayloadStore(Database& database, uint64_t max_file_size_override = 0);
    PayloadStore(const PayloadStore&) = delete;
    PayloadStore& operator=(const PayloadStore&) = delete;
    ~PayloadStore();

    bool packed() const noexcept { return packed_; }
    bool needs_prune() const noexcept { return needs_prune_; }
    std::filesystem::path loose_path(const std::string& group, const std::string& symbol, int period) const;

    // 批量写入时，必须在主库 COMMIT 前调用 commit_hot_batch() 写完待处理载荷并回填卷号。
    void begin_hot_batch();
    void commit_hot_batch();
    void rollback_hot_batch();

    std::vector<TimefileEntry> list(int64_t group_id, int64_t symbol_id);
    bool exists(int64_t file_id);
    std::vector<uint8_t> read(const TimefileEntry& entry, const std::string& group, const std::string& symbol);

    // 写入或覆盖 MKP 载荷并更新 __timefile__。
    int64_t write_blob(int64_t group_id, const std::string& group,
                       int64_t symbol_id, const std::string& symbol,
                       int period, int64_t first_time, int64_t last_time, int64_t rows,
                       std::vector<uint8_t> bytes);

    // 热卷的旧 BLOB 在整批索引提交后由 prune_hot_volumes 统一回收。
    void erase(const TimefileEntry& entry, const std::string& group, const std::string& symbol,
               std::vector<std::filesystem::path>* deferred_unlink = nullptr);

    void close_readonly();
};

}
