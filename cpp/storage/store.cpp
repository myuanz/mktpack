#include "store.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <stdexcept>

namespace mktpack::storage {
namespace fs = std::filesystem;

bool is_packed(Database& db) {
    Statement check(db, "PRAGMA application_id");
    return check.next() && check.integer(0) == package_application_id;
}

uint64_t sqlite_file_size(Database& db) {
    Statement pages(db, "PRAGMA page_count"), size(db, "PRAGMA page_size");
    pages.next();
    size.next();
    return uint64_t(pages.integer(0)) * uint64_t(size.integer(0));
}

WritableVolume::WritableVolume(const fs::path& path, int flags, std::optional<uint64_t> limit)
    : Database(path, flags), limit_(limit) {
    exec("PRAGMA journal_mode=MEMORY");
    if (!limit_) return;
    Statement size(*this, "PRAGMA page_size");
    size.next();
    page_size_ = size.integer(0);
    pages_.emplace(*this, "PRAGMA page_count");

    // 外部调整过页布局或为 blob 增加索引、触发器的卷仍逐条试写。
    int reserved = -1;
    sqlite3_file_control(db, "main", SQLITE_FCNTL_RESERVE_BYTES, &reserved);
    Statement vacuum(*this, "PRAGMA auto_vacuum");
    Statement extra(*this, "SELECT 1 FROM sqlite_schema WHERE tbl_name='blob' AND type IN ('index','trigger') LIMIT 1");
    can_reserve_ = !reserved && vacuum.next() && !vacuum.integer(0) && !extra.next();
}

uint64_t WritableVolume::refresh_size() {
    pages_->next();
    const auto size = pages_->integer(0) * page_size_;
    sqlite3_reset(pages_->statement);
    budget_pages_ = size < *limit_ ? (*limit_ - size) / page_size_ : 0;
    if (budget_pages_) --budget_pages_;  // SQLite 跳过锁字节所在页
    return size;
}

void WritableVolume::begin_blob_batch() {
    if (!insert_) {
        exec("CREATE TABLE IF NOT EXISTS blob(id INTEGER PRIMARY KEY,bytes BLOB NOT NULL)");
        insert_.emplace(*this, "INSERT OR REPLACE INTO blob(id,bytes) VALUES(?,?)");
    }
    exec("BEGIN IMMEDIATE");
    if (!limit_) return;
    Statement any(*this, "SELECT 1 FROM blob LIMIT 1");
    has_entries_ = any.next();
    budget_pages_ = 0;
}

bool WritableVolume::reserve_blob(size_t bytes) {
    if (!can_reserve_ || !has_entries_) return false;
    // blob 表只有整数主键。SQLite 3.54 的 B 树最多 20 层，每层重平衡至多增 4 页，根加深另占 1 页。
    constexpr uint64_t tree_pages = 20 * 4 + 1;
    const auto overflow = page_size_ - 4;
    const auto need = tree_pages + (bytes + overflow - 1) / overflow;
    if (budget_pages_ < need) refresh_size();
    if (budget_pages_ < need) return false;
    budget_pages_ -= need;
    return true;
}

bool WritableVolume::try_blob(int64_t id, std::span<const uint8_t> bytes, const std::string& label) {
    if (!insert_) {
        exec("CREATE TABLE blob(id INTEGER PRIMARY KEY,bytes BLOB NOT NULL)");
        insert_.emplace(*this, "INSERT INTO blob(id,bytes) VALUES(?,?)");
    }
    auto write = [&] { insert_blob(*insert_, id, bytes); };
    if (limit_ && reserve_blob(bytes.size())) {
        write();
        return true;
    }
    return try_append(label, write);
}

void copy_sqlite_file(Database& source, Database& destination) {
    destination.exec("PRAGMA journal_mode=MEMORY");
    auto* backup = sqlite3_backup_init(destination.db, "main", source.db, "main");
    if (!backup) throw std::runtime_error(sqlite3_errmsg(destination.db));
    const auto status = sqlite3_backup_step(backup, -1);
    const auto finish = sqlite3_backup_finish(backup);
    if (status != SQLITE_DONE || finish != SQLITE_OK)
        throw std::runtime_error("SQLite 复制失败：" + std::string(sqlite3_errmsg(destination.db)));
    destination.exec("PRAGMA journal_mode=MEMORY");
}

void replace_file(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if (ec) {
        fs::remove(to, ec);
        fs::rename(from, to);
    }
}

int64_t ensure_volume(Database& db, const std::string& path) {
    Statement find(db, "SELECT id FROM __volumes__ WHERE path IN (?,?)");
    find.text(1, path);
    find.text(2, fs::path(path).make_preferred().string());
    if (find.next()) return find.integer(0);
    Statement insert(db, "INSERT INTO __volumes__(path) VALUES(?) RETURNING id");
    insert.text(1, path);
    insert.next();
    return insert.integer(0);
}

void merge_group_schema(Database& db, const std::string& group, const Json& incoming_schema) {
    Json merged = Json::object();
    {
        Statement previous(db, "SELECT schema FROM __group__ WHERE name=?");
        previous.text(1, group);
        if (previous.next()) {
            const auto text = previous.text(0);
            if (!text.empty()) merged = Json::parse(text);
        }
    }
    for (const auto& [name, spec] : incoming_schema.items()) {
        auto& target = merged[name];
        if (target.is_null()) {
            target = spec;
        } else {
            const int old_scale = target.value("scale", 0);
            const int new_scale = spec.value("scale", 0);
            target["scale"] = std::max(old_scale, new_scale);
            if (spec.contains("type")) target["type"] = spec.at("type");
        }
    }
    Statement upsert(db, "INSERT INTO __group__(name,kind,schema) VALUES(?,'timeseries',?) "
                         "ON CONFLICT(name) DO UPDATE SET schema=excluded.schema");
    upsert.text(1, group);
    upsert.text(2, merged.dump());
    upsert.next();
}

namespace {
bool has_meta_table(Database& db) {
    Statement check(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='__meta__'");
    return check.next();
}
}

std::optional<std::string> meta_get(Database& db, const std::string& key) {
    if (!has_meta_table(db)) return std::nullopt;
    Statement q(db, "SELECT value FROM __meta__ WHERE key=?");
    q.text(1, key);
    if (!q.next()) return std::nullopt;
    return q.text(0);
}

void meta_set(Database& db, const std::string& key, const std::string& value) {
    db.exec("CREATE TABLE IF NOT EXISTS __meta__(key TEXT PRIMARY KEY,value TEXT NOT NULL) WITHOUT ROWID");
    Statement upsert(db, "INSERT INTO __meta__(key,value) VALUES(?,?) "
                         "ON CONFLICT(key) DO UPDATE SET value=excluded.value");
    upsert.text(1, key);
    upsert.text(2, value);
    upsert.next();
}

Json meta_all(Database& db) {
    Json result = Json::object();
    if (!has_meta_table(db)) return result;
    Statement q(db, "SELECT key,value FROM __meta__ ORDER BY key");
    while (q.next()) result[q.text(0)] = q.text(1);
    return result;
}

uint64_t meta_max_file_size(Database& db, uint64_t fallback) {
    const auto text = meta_get(db, "max_file_size");
    if (!text || text->empty()) return fallback;
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text->data(), text->data() + text->size(), value);
    if (ec != std::errc{} || ptr != text->data() + text->size() || !value) return fallback;
    return value;
}

int64_t current_year_start_ms() {
    using namespace std::chrono;
    const auto today = year_month_day{floor<days>(system_clock::now())};
    return duration_cast<milliseconds>(sys_days{today.year() / January / 1}.time_since_epoch()).count();
}

std::string today_version() {
    using namespace std::chrono;
    const auto today = year_month_day{floor<days>(system_clock::now() + hours(8))};
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d.%02u.%02u",
                  int(today.year()), unsigned(today.month()), unsigned(today.day()));
    return buf;
}

void ensure_default_version(Database& db) {
    if (!meta_get(db, "version")) meta_set(db, "version", today_version());
}

int64_t parse_volume_number(std::string_view path, std::string_view prefix) {
    if (!path.starts_with(prefix)) return 0;
    const auto rest = path.substr(prefix.size());
    if (rest.empty()) return 0;
    int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), value);
    if (ec != std::errc{} || ptr != rest.data() + rest.size() || value <= 0) return 0;
    return value;
}

bool is_hot_volume(std::string_view path) {
    return path == hot_volume_name || parse_volume_number(path, "hot.data.") > 0;
}

// 等索引提交后再回收。跨卷覆盖会复用 id，因此要同时匹配卷号。
void prune_hot_volumes(Database& db) {
    std::vector<std::pair<int64_t,std::string>> volumes;
    {
        Statement q(db, "SELECT id,path FROM __volumes__");
        while (q.next()) {
            auto path = q.text(1);
            if (!is_hot_volume(path)) continue;
            volumes.emplace_back(q.integer(0), std::move(path));
        }
    }
    for (const auto& [id,path] : volumes) {
        {
            Statement attach(db, "ATTACH DATABASE ? AS hot");
            attach.text(1, utf8_string(db.root / path));
            attach.next();
            // 写入方先提交载荷，再提交索引。回收时也先取得索引的写锁。
            db.exec("BEGIN IMMEDIATE");
            Statement clean(db, "DELETE FROM hot.blob WHERE NOT EXISTS ("
                                "SELECT 1 FROM main.__timefile__ f WHERE f.id=blob.id AND f.volume_id=?)");
            clean.integer(1, id);
            clean.next();
        }
        db.exec("COMMIT;DETACH DATABASE hot");
    }
}

PayloadStore::PayloadStore(Database& database, uint64_t max_file_size_override)
    : db_(database), packed_(is_packed(database)) {
    if (meta_get(db_, "port").value_or("") != "binance")
        volume_limit_ = max_file_size_override ? max_file_size_override : meta_max_file_size(db_);
}

PayloadStore::~PayloadStore() {
    close_readonly();
    try {
        close_hot_volume(false);
    } catch (...) {}
}

void PayloadStore::open_hot_volume(int64_t num) {
    close_hot_volume(true);
    active_hot_num_ = num;
    active_hot_path_ = volume_limit_ ? "mkt.data." + std::to_string(num) : hot_volume_name;
    active_hot_vol_id_ = ensure_volume(db_, active_hot_path_);
    readonly_volumes_.erase(active_hot_path_);

    hot_db_ = std::make_unique<WritableVolume>(db_.root / active_hot_path_,
                                               SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, volume_limit_);
    if (hot_batch_mode_) {
        hot_db_->begin_blob_batch();
        hot_in_txn_ = true;
    }
}

void PayloadStore::ensure_hot_open() {
    if (hot_db_) return;
    if (!volume_limit_) return open_hot_volume(0);
    int64_t max_num = 0;
    Statement q(db_, "SELECT path FROM __volumes__");
    while (q.next()) {
        max_num = std::max(max_num, parse_volume_number(q.text(0), "mkt.data."));
    }
    open_hot_volume(max_num ? max_num : 1);
}

void PayloadStore::close_hot_volume(bool commit) {
    if (!hot_db_) return;
    if (hot_in_txn_) {
        if (commit) hot_db_->exec("COMMIT");
        else sqlite3_exec(hot_db_->db, "ROLLBACK", nullptr, nullptr, nullptr);
        hot_in_txn_ = false;
    }
    hot_db_.reset();
}

void PayloadStore::begin_hot_batch() {
    if (!packed_) return;
    hot_batch_mode_ = true;
    if (hot_db_ && !hot_in_txn_) {
        hot_db_->begin_blob_batch();
        hot_in_txn_ = true;
    }
}

void PayloadStore::commit_hot_batch() {
    if (!packed_) return;
    if (hot_db_ && hot_in_txn_) {
        hot_db_->exec("COMMIT");
        hot_in_txn_ = false;
    }
    hot_batch_mode_ = false;
}

void PayloadStore::rollback_hot_batch() {
    if (!packed_) return;
    if (hot_db_ && hot_in_txn_) {
        sqlite3_exec(hot_db_->db, "ROLLBACK", nullptr, nullptr, nullptr);
        hot_in_txn_ = false;
    }
    hot_batch_mode_ = false;
}

fs::path PayloadStore::loose_path(const std::string& group, const std::string& symbol, int period) const {
    return db_.root / group / symbol / (std::to_string(period) + ".mkp");
}

Database& PayloadStore::readonly_volume(const std::string& volume_path) {
    if (hot_db_ && volume_path == active_hot_path_) return *hot_db_;
    auto& vol = readonly_volumes_[volume_path];
    if (!vol) {
        vol = std::make_unique<Database>(db_.root / fs::path(volume_path),
                                         SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX);
    }
    return *vol;
}

void PayloadStore::close_readonly() {
    readonly_volumes_.clear();
}

std::vector<TimefileEntry> PayloadStore::list(int64_t group_id, int64_t symbol_id) {
    Statement q(db_, "SELECT f.id,f.group_id,f.symbol_id,f.period,f.first_time,f.last_time,f.rows,"
                     "f.volume_id,coalesce(v.path,'')," + block_fields(db_) + " "
                     "FROM __timefile__ f LEFT JOIN __volumes__ v ON v.id=f.volume_id "
                     "WHERE f.group_id=? AND f.symbol_id=? ORDER BY f.period,f.id");
    q.integer(1, group_id);
    q.integer(2, symbol_id);
    std::vector<TimefileEntry> result;
    while (q.next()) {
        std::optional<int64_t> vol;
        if (sqlite3_column_type(q.statement, 7) != SQLITE_NULL) vol = q.integer(7);
        result.push_back({q.integer(0), q.integer(1), q.integer(2), int(q.integer(3)),
                          q.integer(4), q.integer(5), q.integer(6), vol, q.text(8), BlockIds::read(q, 9)});
    }
    return result;
}

bool PayloadStore::exists(int64_t file_id) {
    Statement q(db_, "SELECT g.name,s.name,f.period,f.volume_id,coalesce(v.path,'') "
                     "FROM __timefile__ f JOIN __group__ g ON g.id=f.group_id "
                     "JOIN __symbols__ s ON s.id=f.symbol_id "
                     "LEFT JOIN __volumes__ v ON v.id=f.volume_id WHERE f.id=?");
    q.integer(1, file_id);
    if (!q.next()) return false;
    if (sqlite3_column_type(q.statement, 3) == SQLITE_NULL) {
        return fs::exists(loose_path(q.text(0), q.text(1), int(q.integer(2))));
    }
    const auto volume_path = q.text(4);
    if (volume_path.empty()) return false;
    const auto full_path = db_.root / fs::path(volume_path);
    if (!fs::exists(full_path)) return false;
    Statement check(readonly_volume(volume_path), "SELECT 1 FROM blob WHERE id=?");
    check.integer(1, file_id);
    return check.next();
}

Table PayloadStore::read(const TimefileEntry& entry, const std::string& group, const std::string& symbol) {
    if (!entry.volume_id || entry.volume_path.empty()) {
        return mktpack::read(loose_path(group, symbol, entry.period));
    }
    const auto label = group + "/" + symbol + "/" + std::to_string(entry.period) + ".mkp";
    Statement q(readonly_volume(entry.volume_path), "SELECT bytes FROM blob WHERE id=?");
    auto bytes = read_blob(q, entry.id, label);
    auto [header, offset] = programs_.open(bytes, entry.ids, symbol, entry.rows, entry.first_time, entry.last_time);
    return detail::decode_body(bytes, header, offset);
}

int64_t PayloadStore::write_to_hot(int64_t id, std::span<const uint8_t> bytes, const std::string& label) {
    for (;;) {
        ensure_hot_open();
        const bool local_txn = !hot_in_txn_;
        if (local_txn) {
            hot_db_->begin_blob_batch();
            hot_in_txn_ = true;
        }
        if (hot_db_->try_blob(id, bytes, label)) {
            if (local_txn) {
                const int64_t vol_id = active_hot_vol_id_;
                close_hot_volume(true);
                return vol_id;
            }
            return active_hot_vol_id_;
        }
        open_hot_volume(active_hot_num_ + 1);
    }
}

int64_t PayloadStore::write_blob(int64_t group_id, const std::string& group,
                                 int64_t symbol_id, const std::string& symbol,
                                 int period, int64_t first_time, int64_t last_time, int64_t rows,
                                 std::vector<uint8_t> bytes, BlockIds ids) {
    if (!packed_) {
        const auto target = loose_path(group, symbol, period);
        fs::create_directories(target.parent_path());
        auto temporary = target;
        temporary += ".tmp";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            if (!output) throw std::runtime_error("无法写入：" + utf8_string(temporary));
            if (!bytes.empty()) output.write(reinterpret_cast<const char*>(bytes.data()),
                                             static_cast<std::streamsize>(bytes.size()));
            if (!output) throw std::runtime_error("载荷写入失败：" + utf8_string(temporary));
        }
        replace_file(temporary, target);
        Statement upsert(db_, "INSERT INTO __timefile__(group_id,symbol_id,period,first_time,last_time,rows,volume_id) "
                              "VALUES(?,?,?,?,?,?,NULL) "
                              "ON CONFLICT(group_id,symbol_id,period) DO UPDATE "
                              "SET first_time=excluded.first_time,last_time=excluded.last_time,"
                              "rows=excluded.rows,volume_id=NULL,program_id=NULL,metadata_id=NULL RETURNING id");
        upsert.integer(1, group_id);
        upsert.integer(2, symbol_id);
        upsert.integer(3, period);
        upsert.integer(4, first_time);
        upsert.integer(5, last_time);
        upsert.integer(6, rows);
        upsert.next();
        return upsert.integer(0);
    }

    if (!ids.program) ids = share_block(db_, group_id, bytes);
    // 先分配稳定 id，写入成功后回填 volume_id。
    Statement upsert(db_, "INSERT INTO __timefile__(group_id,symbol_id,period,first_time,last_time,rows,volume_id) "
                          "VALUES(?,?,?,?,?,?,NULL) "
                          "ON CONFLICT(group_id,symbol_id,period) DO UPDATE "
                          "SET first_time=excluded.first_time,last_time=excluded.last_time,"
                          "rows=excluded.rows RETURNING id,volume_id");
    upsert.integer(1, group_id);
    upsert.integer(2, symbol_id);
    upsert.integer(3, period);
    upsert.integer(4, first_time);
    upsert.integer(5, last_time);
    upsert.integer(6, rows);
    upsert.next();
    const int64_t id = upsert.integer(0);

    const auto label = group + "/" + symbol + "/" + std::to_string(period) + ".mkp";
    const int64_t vol_id = write_to_hot(id, bytes, label);
    const auto previous = upsert.integer(1);
    if (previous && previous != vol_id) needs_prune_ = true;

    Statement set_vol(db_, "UPDATE __timefile__ SET volume_id=?,program_id=?,metadata_id=? WHERE id=?");
    set_vol.integer(1, vol_id);
    ids.bind(set_vol, 2);
    set_vol.integer(4, id);
    set_vol.next();
    return id;
}

void PayloadStore::erase(const TimefileEntry& entry, const std::string& group, const std::string& symbol,
                         std::vector<fs::path>* deferred_unlink) {
    Statement remove(db_, "DELETE FROM __timefile__ WHERE id=?");
    remove.integer(1, entry.id);
    remove.next();
    if (entry.volume_id && !entry.volume_path.empty()) {
        if (is_hot_volume(entry.volume_path)) needs_prune_ = true;
        return;
    }
    const auto path = loose_path(group, symbol, entry.period);
    if (deferred_unlink) deferred_unlink->push_back(path);
    else {
        std::error_code ec;
        fs::remove(path, ec);
    }
}

}
