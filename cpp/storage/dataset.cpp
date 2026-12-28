#include <mktpack/storage.hpp>
#include "result.hpp"
#include "mkp.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace mktpack {
using namespace storage;

Json describe(const std::filesystem::path& root, const std::string& group, const std::string& symbol) {
    Database database(root);
    if (group.empty()) {
        Statement query(database,"SELECT name,kind,storage FROM __group__ ORDER BY name");
        Json result=Json::array();
        while (query.next()) result.push_back({{"name",query.text(0)},{"kind",query.text(1)},{"storage",query.text(2)}});
        return result;
    }
    const auto spec=group_spec(database,group);
    const auto& schema=spec.schema;
    if (spec.storage=="sqlite" && spec.kind=="timeseries") {
        SqlReader reader(database,spec);
        int64_t rows=0,first=INT64_MAX,last=INT64_MIN;
        if (symbol.empty()) {
            for (const auto& part:reader.partitions()) {
                rows+=part.rows; first=std::min(first,part.first); last=std::max(last,part.last);
            }
        } else if (!spec.symbol.empty()) {
            Statement lookup(database,"SELECT id FROM __symbols__ WHERE name=?");
            lookup.text(1,symbol);
            if (lookup.next()) {
                const auto symbol_id=lookup.integer(0);
                const auto sql="SELECT count(*),min("+identifier(spec.time)+"),max("+identifier(spec.time)+") FROM "+
                               identifier(spec.table)+" WHERE "+identifier(spec.symbol)+"=?";
                for (const auto& part:reader.partitions()) {
                    Statement q(reader.database(part.volume),sql);
                    q.integer(1,symbol_id);
                    if (q.next() && q.integer(0)>0) {
                        rows+=q.integer(0);
                        first=std::min(first,q.integer(1));
                        last=std::max(last,q.integer(2));
                    }
                }
            }
        }
        Json result={{"name",group},{"schema",schema},{"rows",rows},{"time_column",spec.time},
                     {"symbol_column",spec.symbol},
                     {"first_time",rows?Json(first):Json(nullptr)},
                     {"last_time",rows?Json(last):Json(nullptr)}};
        if (!symbol.empty()) result["symbol"]=symbol;
        return result;
    }
    int64_t rows=0;
    Json first=nullptr,last=nullptr;
    if (symbol.empty()) {
        Statement stats(database,"SELECT coalesce(sum(rows),0),min(first_time),max(last_time) FROM __timefile__ WHERE group_id=? AND rows>0");
        stats.integer(1,spec.id);
        stats.next();
        rows=sqlite3_column_int64(stats.statement,0);
        if (rows>0) {
            first=sqlite3_column_int64(stats.statement,1);
            last=sqlite3_column_int64(stats.statement,2);
        }
    } else {
        Statement stats(database,"SELECT coalesce(sum(f.rows),0),min(f.first_time),max(f.last_time) "
                                 "FROM __timefile__ f JOIN __symbols__ s ON s.id=f.symbol_id "
                                 "WHERE f.group_id=? AND s.name=? AND f.rows>0");
        stats.integer(1,spec.id);
        stats.text(2,symbol);
        stats.next();
        rows=sqlite3_column_int64(stats.statement,0);
        if (rows>0) {
            first=sqlite3_column_int64(stats.statement,1);
            last=sqlite3_column_int64(stats.statement,2);
        }
    }
    Json result={{"name",group},{"schema",schema},{"rows",rows},{"first_time",first},{"last_time",last}};
    if (!symbol.empty()) result["symbol"]=symbol;
    return result;
}

std::vector<std::string> groups(const std::filesystem::path& root) {
    Database database(root);
    Statement query(database,"SELECT name FROM __group__ ORDER BY name");
    std::vector<std::string> names;
    while(query.next())names.push_back(query.text(0));
    return names;
}

std::optional<std::string> group_kind(const std::filesystem::path& root, const std::string& group) {
    Database database(root);
    Statement query(database,"SELECT kind FROM __group__ WHERE name=?");
    query.text(1,group);
    if(!query.next())return std::nullopt;
    return query.text(0);
}

std::vector<std::string> symbols(const std::filesystem::path& root, const std::string& group,
                                 int64_t start, int64_t end) {
    Database database(root);
    const auto spec=group_spec(database,group);
    if(start>=end)return {};
    if(spec.storage=="sqlite") {
        if(spec.kind!="timeseries" || spec.symbol.empty())return {};
        SqlReader reader(database,spec);
        std::set<int64_t> ids;
        const auto sql="SELECT DISTINCT "+identifier(spec.symbol)+" FROM "+identifier(spec.table)+
                       " WHERE "+identifier(spec.time)+">=? AND "+identifier(spec.time)+"<? AND "+
                       identifier(spec.symbol)+" IS NOT NULL";
        for(const auto& part:reader.partitions(start,end)) {
            Statement q(reader.database(part.volume),sql);
            q.integer(1,std::max(start,part.start));
            q.integer(2,std::min(end,part.end));
            while(q.next())ids.insert(q.integer(0));
        }
        if(ids.empty())return {};
        std::string lookup="SELECT name FROM __symbols__ WHERE id IN (";
        for(size_t i=0;i<ids.size();++i)lookup+=(i?",?":"?");
        lookup+=") ORDER BY name";
        Statement names(database,lookup);
        int index=1;
        for(const auto id:ids)names.integer(index++,id);
        std::vector<std::string> result;
        while(names.next())result.push_back(names.text(0));
        return result;
    }
    Programs programs{database};
    Statement files(database,
        "SELECT s.name,g.name||'/'||s.name||'/'||f.period||'.mkp',f.id,coalesce(v.path,''),f.first_time,f.last_time,f.rows," + block_fields(database) + " "
        "FROM __timefile__ f JOIN __group__ g ON g.id=f.group_id JOIN __symbols__ s ON s.id=f.symbol_id "
        "LEFT JOIN __volumes__ v ON v.id=f.volume_id "
        "WHERE g.name=? AND f.rows>0 AND f.first_time<? AND f.last_time>=? "
        "ORDER BY s.name,f.first_time,f.period,f.id");
    files.text(1,group);
    files.integer(2,end);
    files.integer(3,start);
    struct Candidate { std::string symbol,path,volume; int64_t id,rows,program; };
    std::set<std::string> confirmed;
    std::vector<Candidate> uncertain;
    while(files.next()) {
        auto symbol=files.text(0);
        if(confirmed.contains(symbol))continue;
        const auto first=files.integer(4),last=files.integer(5);
        if(first>=start || last<end)confirmed.insert(std::move(symbol));
        else uncertain.push_back({std::move(symbol),files.text(1),files.text(3),files.integer(2),files.integer(6),files.integer(7)});
    }
    if(!uncertain.empty()) {
        const std::vector<std::string> time_only{"time"};
        std::map<std::string,std::unique_ptr<Database>> volumes;
        for(const auto& entry:uncertain) {
            if(confirmed.contains(entry.symbol))continue;
            std::vector<uint8_t> bytes;
            if(entry.volume.empty())bytes=read_file_bytes(database.root/entry.path);
            else {
                auto& volume=volumes[entry.volume];
                if(!volume)volume=std::make_unique<Database>(database.root/std::filesystem::path(entry.volume),
                                                             SQLITE_OPEN_READONLY|SQLITE_OPEN_NOMUTEX);
                Statement blob(*volume,"SELECT bytes FROM blob WHERE id=?");
                bytes=read_blob(blob,entry.id,entry.path);
            }
            const auto table=read_block(bytes,programs.get(entry.program),entry.rows,&time_only);
            const auto& times=table.columns.at("time");
            const auto it=std::lower_bound(times.begin(),times.end(),start);
            if(it!=times.end() && *it<end)confirmed.insert(entry.symbol);
        }
    }
    return {confirmed.begin(),confirmed.end()};
}

Json ordinary(const std::filesystem::path& root, const std::string& group) {
    Database index(root);
    const auto spec=group_spec(index,group);
    if(spec.kind!="ordinary") throw std::runtime_error("普通表不存在");
    SqlReader reader(index,spec);
    Statement query(reader.database(),"SELECT * FROM "+identifier(spec.table));
    Json rows=Json::array();
    while(query.next()) {
        Json row=Json::object();
        for(int i=0;i<sqlite3_column_count(query.statement);++i) {
            auto value=sql_value(query.statement,i);
            if(value.is_string()) {
                auto parsed=Json::parse(value.get_ref<const std::string&>(),nullptr,false);
                if(!parsed.is_discarded() && parsed.is_structured()) value=std::move(parsed);
            }
            row[sqlite3_column_name(query.statement,i)]=std::move(value);
        }
        rows.push_back(std::move(row));
    }
    return rows.empty()?Json::object():rows.size()==1?rows[0]:rows;
}

namespace {
std::vector<std::string> output_names(const Json& schema, bool symbol, const Projection& requested) {
    if (requested) {
        for (const auto& name : *requested)
            if (!schema.contains(name) && !(symbol && name=="symbol"))
                throw std::out_of_range("未知列："+name);
        return *requested;
    }
    std::vector<std::string> names;
    for (const auto& [name,field] : schema.items())
        if (!symbol || name!="symbol") names.push_back(name);
    if (symbol) names.emplace_back("symbol");
    return names;
}

struct Entry {
    std::string symbol, path, volume;
    int64_t id, first_time, last_time;
    size_t rows;
    bool boundary;
    const Json* program;
};

std::vector<Entry> select_entries(Database& database, Programs& programs, const std::string& group,
                                  const std::vector<std::string>& symbols, int64_t start, int64_t end) {
    if (start >= end) return {};
    std::string sql = "SELECT s.name,g.name||'/'||s.name||'/'||f.period||'.mkp',f.id,coalesce(v.path,''),"
                      "f.first_time,f.last_time,f.rows," + block_fields(database) + " "
                      "FROM __timefile__ f JOIN __group__ g ON g.id=f.group_id JOIN __symbols__ s ON s.id=f.symbol_id "
                      "LEFT JOIN __volumes__ v ON v.id=f.volume_id "
                      "WHERE g.name=? AND f.rows>0 AND f.first_time<? AND f.last_time>=?";
    if (!symbols.empty()) {
        sql += " AND s.name IN (";
        for (size_t i = 0; i < symbols.size(); ++i) sql += (i ? ",?" : "?");
        sql += ")";
    }
    Statement files(database, sql + " ORDER BY s.name,f.first_time,f.period,f.id");
    files.text(1, group);
    files.integer(2, end);
    files.integer(3, start);
    for (size_t i = 0; i < symbols.size(); ++i) files.text(int(i + 4), symbols[i]);

    std::vector<Entry> entries;
    while (files.next()) {
        auto volume = files.text(3);
        const bool loose = volume.empty();
        const int64_t first = files.integer(4), last = files.integer(5);
        entries.push_back({files.text(0), loose ? files.text(1) : std::string{}, std::move(volume),
                           files.integer(2), first, last, static_cast<size_t>(files.integer(6)),
                           first < start || last >= end, programs.get(files.integer(7))});
    }
    return entries;
}

// 常驻读线程池，避免每次查询重复创建与销毁大量系统线程。
class ReadPool {
    std::mutex mu_;
    std::condition_variable cv_work_, cv_done_;
    std::vector<std::thread> workers_;
    std::function<void()>* task_ = nullptr;
    uint64_t epoch_ = 0;
    size_t target_workers_ = 0;
    size_t remaining_ = 0;
    bool stop_ = false;
    std::atomic_flag busy_ = ATOMIC_FLAG_INIT;

    void worker_loop(size_t worker_id) {
        uint64_t seen = 0;
        while (true) {
            std::function<void()>* fn = nullptr;
            {
                std::unique_lock lock(mu_);
                cv_work_.wait(lock, [&] { return stop_ || epoch_ != seen; });
                if (stop_) return;
                seen = epoch_;
                if (worker_id < target_workers_) fn = task_;
            }
            if (fn) {
                (*fn)();
                std::lock_guard lock(mu_);
                if (--remaining_ == 0) cv_done_.notify_one();
            }
        }
    }
public:
    ReadPool() {
        const size_t hw = std::max(1u, std::thread::hardware_concurrency());
        const size_t n = std::min<size_t>(hw, 32);
        if (n > 1) {
            workers_.reserve(n - 1);
            for (size_t i = 0; i < n - 1; ++i)
                workers_.emplace_back(&ReadPool::worker_loop, this, i);
        }
    }
    ~ReadPool() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_work_.notify_all();
        for (auto& w : workers_) w.join();
    }
    size_t max_threads() const noexcept { return workers_.size() + 1; }

    void run(size_t n_threads, std::function<void()> fn) {
        if (n_threads <= 1 || workers_.empty() || busy_.test_and_set(std::memory_order_acquire)) {
            fn();
            return;
        }
        const size_t helpers = std::min(n_threads - 1, workers_.size());
        {
            std::lock_guard lock(mu_);
            task_ = &fn;
            target_workers_ = helpers;
            remaining_ = helpers;
            ++epoch_;
        }
        cv_work_.notify_all();
        fn();
        {
            std::unique_lock lock(mu_);
            cv_done_.wait(lock, [&] { return remaining_ == 0; });
            task_ = nullptr;
            target_workers_ = 0;
        }
        busy_.clear(std::memory_order_release);
    }
};

ReadPool& read_pool() {
    static ReadPool pool;
    return pool;
}

struct FileIdentity {
    uint64_t dev, ino, size;
    int64_t mtime_sec, mtime_nsec;
    bool operator==(const FileIdentity&) const = default;
};

std::optional<FileIdentity> file_identity(const std::filesystem::path& path) {
#if defined(_WIN32)
    // SQLite 持有的 Windows 文件句柄会阻止替换热卷，查询结束时必须释放。
    return std::nullopt;
#else
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
#if defined(__APPLE__)
    const auto mtime = st.st_mtimespec;
#else
    const auto mtime = st.st_mtim;
#endif
    return FileIdentity{uint64_t(st.st_dev), uint64_t(st.st_ino), uint64_t(st.st_size),
                        mtime.tv_sec, mtime.tv_nsec};
#endif
}

struct Volume {
    std::filesystem::path path;
    std::optional<FileIdentity> id;
    std::vector<size_t> indices;

    Volume(const std::filesystem::path& root, const std::string& name)
        : path(root / name), id(file_identity(path)) {}
};

struct VolumeReader {
    std::optional<FileIdentity> id;
    Database db;
    Statement query;

    explicit VolumeReader(const Volume& v)
        : id(v.id), db(v.path, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX),
          query(db, "SELECT bytes FROM blob WHERE id=?") {}
};

struct VolumeCache {
    std::optional<VolumeReader> current;

    Statement& get(const Volume& volume) {
        if (!volume.id) {
            // 批次按卷排列，同一线程只需保留当前卷。
            if (!current || current->db.path != volume.path) current.emplace(volume);
            return current->query;
        }
        thread_local std::map<std::filesystem::path, VolumeReader> cache;
        auto it = cache.find(volume.path);
        if (it != cache.end()) {
            if (it->second.id == volume.id) return it->second.query;
            cache.erase(it);
        }
        if (cache.size() == 8) cache.clear();
        return cache.try_emplace(volume.path, volume).first->second.query;
    }
};

// 解码抛出异常时也要结束读事务，避免缓存的连接一直持有读锁。
struct ResetStatement {
    sqlite3_stmt* statement;
    ~ResetStatement() { sqlite3_reset(statement); }
};

// 按自适应小批次并行读取松散文件或分卷 BLOB 零拷贝视图，并调用 visit(entry_idx, span)。
template<class Visit>
void for_each_payload(const std::filesystem::path& root, const std::vector<Entry>& entries,
                      std::span<const size_t> selected, Visit&& callback) {
    if (selected.empty()) return;
    std::map<std::string, Volume> volumes;
    std::vector<size_t> loose_indices;
    for (size_t idx : selected) {
        const auto& name = entries[idx].volume;
        if (name.empty()) loose_indices.push_back(idx);
        else volumes.try_emplace(name, root, name).first->second.indices.push_back(idx);
    }

    const size_t batch_size = std::clamp<size_t>(selected.size() / 64, 1, 8);
    struct Batch {
        const Volume* volume = nullptr;
        std::vector<size_t> indices;
    };
    std::vector<Batch> batches;
    batches.reserve((selected.size() + batch_size - 1) / batch_size + loose_indices.size());
    for (const auto& [name, volume] : volumes) {
        const auto& indices = volume.indices;
        for (size_t b = 0; b < indices.size(); b += batch_size) {
            const size_t e = std::min(indices.size(), b + batch_size);
            batches.push_back({&volume, std::vector<size_t>(indices.begin() + b, indices.begin() + e)});
        }
    }
    for (size_t idx : loose_indices) batches.push_back({nullptr, {idx}});

    std::atomic_size_t next_batch{0};
    std::atomic_bool cancelled{false};
    std::mutex err_mutex;
    std::exception_ptr first_err;

    auto worker_fn = [&] {
        try {
            // 每个工作线程各持一份当前程序的可写列声明。
            auto visit = callback;
            VolumeCache readers;
            for (size_t b_idx = next_batch.fetch_add(1, std::memory_order_relaxed);
                 b_idx < batches.size() && !cancelled.load(std::memory_order_acquire);
                 b_idx = next_batch.fetch_add(1, std::memory_order_relaxed)) {
                const auto& batch = batches[b_idx];
                if (!batch.volume) {
                    const size_t idx = batch.indices[0];
                    const auto bytes = read_file_bytes(root / entries[idx].path);
                    visit(idx, std::span<const uint8_t>(bytes));
                    continue;
                }
                auto& q = readers.get(*batch.volume);
                for (size_t idx : batch.indices) {
                    if (cancelled.load(std::memory_order_acquire)) break;
                    ResetStatement reset{q.statement};
                    q.integer(1, entries[idx].id);
                    if (!q.next())
                        throw std::runtime_error("分卷缺少载荷：" + batch.volume->path.string());
                    const auto* ptr = static_cast<const uint8_t*>(sqlite3_column_blob(q.statement, 0));
                    const auto sz = static_cast<size_t>(sqlite3_column_bytes(q.statement, 0));
                    visit(idx, std::span<const uint8_t>(ptr, sz));
                }
            }
        } catch (...) {
            {
                std::lock_guard lock(err_mutex);
                if (!first_err) first_err = std::current_exception();
            }
            cancelled.store(true, std::memory_order_release);
        }
    };

    auto& pool = read_pool();
    const size_t n_workers = batches.size() <= 1 ? batches.size() : std::min(batches.size(), pool.max_threads());
    pool.run(n_workers, worker_fn);
    if (first_err) std::rethrow_exception(first_err);
}
}

QueryResult file_result(const std::filesystem::path& path) {
    const auto header=info(path);
    Json schema=Json::object();
    for (const auto& column : header.at("columns"))
        schema[column.at("name").get<std::string>()]=column;
    auto names=output_names(schema,!header.value("symbol","").empty(),{});
    return single_file_result(read(path),schema,std::move(names));
}

QueryResult query(const std::filesystem::path& root, const std::string& group,
                  const std::vector<std::string>& symbols, int64_t start, int64_t end,
                  const Projection& requested) {
    Database database(root);
    const auto spec = group_spec(database, group);
    auto names = output_names(spec.schema, spec.storage == "mkp", requested);
    if (spec.storage == "sqlite") {
        SqlReader reader(database, spec);
        return sql_result(reader, database, symbols, start, end, std::move(names));
    }

    Programs programs{database};
    const auto entries = select_entries(database, programs, group, symbols, start, end);
    if (entries.empty()) return init_mkp_output(spec.schema, std::move(names), 0).result;

    std::set<std::string> field_set;
    for (const auto& name : names) if (name != "symbol") field_set.insert(name);
    field_set.insert("time");
    const std::vector<std::string> boundary_fields(field_set.begin(), field_set.end());

    struct Slice { Table table; size_t first = 0, count = 0; };
    std::vector<size_t> boundary_indices, middle_indices;
    for (size_t i = 0; i < entries.size(); ++i)
        (entries[i].boundary ? boundary_indices : middle_indices).push_back(i);

    std::vector<Slice> boundary_slices(entries.size());
    for_each_payload(database.root, entries, boundary_indices, [&](size_t idx, std::span<const uint8_t> bytes) {
        auto table = read_block(bytes, entries[idx].program, entries[idx].rows, &boundary_fields);
        const auto& time = table.columns.at("time");
        const size_t first = static_cast<size_t>(std::lower_bound(time.begin(), time.end(), start) - time.begin());
        const size_t last = static_cast<size_t>(std::lower_bound(time.begin() + first, time.end(), end) - time.begin());
        boundary_slices[idx] = {std::move(table), first, last - first};
    });

    std::vector<size_t> row_offsets(entries.size(), 0);
    std::vector<std::pair<std::string, size_t>> symbol_runs;
    size_t total_rows = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        const size_t n = entries[i].boundary ? boundary_slices[i].count : entries[i].rows;
        row_offsets[i] = total_rows;
        total_rows += n;
        if (n) {
            if (symbol_runs.empty() || symbol_runs.back().first != entries[i].symbol)
                symbol_runs.emplace_back(entries[i].symbol, n);
            else
                symbol_runs.back().second += n;
        }
    }

    auto out = init_mkp_output(spec.schema, std::move(names), total_rows);
    out.set_symbols(symbol_runs);
    for (size_t idx : boundary_indices)
        out.write_slice(boundary_slices[idx].table, boundary_slices[idx].first, boundary_slices[idx].count, row_offsets[idx]);
    boundary_slices.clear();

    if (!out.fields.empty()) {
        auto read = [&, previous = static_cast<const Json*>(nullptr), header = Json{}]
                    (size_t idx, std::span<const uint8_t> bytes) mutable {
            const auto& entry = entries[idx];
            if (entry.program && previous != entry.program) {
                previous = entry.program;
                header = *previous;
            }
            out.read_block(bytes, entry.program ? &header : nullptr, entry.rows, row_offsets[idx]);
        };
        for_each_payload(database.root, entries, middle_indices, read);
    }
    return std::move(out.result);
}

Json check_dataset(const std::filesystem::path& root) {
    Database database(root);
    Json errors=Json::array();
    {
        Statement missing(database,"SELECT 'timefile',id FROM __timefile__ f WHERE volume_id IS NOT NULL AND NOT EXISTS(SELECT 1 FROM __volumes__ v WHERE v.id=f.volume_id) "
                                   "UNION ALL SELECT 'sqlite',group_id FROM __sqlite_partitions__ p WHERE volume_id IS NOT NULL AND NOT EXISTS(SELECT 1 FROM __volumes__ v WHERE v.id=p.volume_id)");
        while(missing.next())errors.push_back(missing.text(0)+" 卷映射不存在："+std::to_string(missing.integer(1)));
    }
    Programs programs{database};
    Statement files(database,"SELECT f.id,g.name||'/'||s.name||'/'||f.period||'.mkp',first_time,last_time,rows,coalesce(v.path,'')," + block_fields(database) + " "
                             "FROM __timefile__ f JOIN __group__ g ON g.id=f.group_id JOIN __symbols__ s ON s.id=f.symbol_id "
                             "LEFT JOIN __volumes__ v ON v.id=f.volume_id ORDER BY v.path,f.id");
    std::optional<Database> volume;
    std::optional<Statement> blob;
    size_t count=0;
    while (files.next()) {
        const auto path=files.text(1);
        try {
            const auto volume_path=files.text(5);
            std::vector<uint8_t> bytes;
            if(volume_path.empty())bytes=read_file_bytes(database.root/path);
            else {
                const auto location=database.root/std::filesystem::path(volume_path);
                if(!volume || volume->path!=location) {
                    blob.reset();
                    volume.emplace(location);
                }
                if(!blob)blob.emplace(*volume,"SELECT bytes FROM blob WHERE id=?");
                bytes=read_blob(*blob,files.integer(0),path);
                if(bytes.empty())throw std::runtime_error("分卷载荷为空："+path);
            }
            const auto* program=programs.get(files.integer(6));
            if(auto id=files.integer(7)) programs.attrs(id);
            const auto table=read_block(bytes,program,files.integer(4));
            const auto& time=table.columns.at("time");
            const bool valid=!time.empty() && time.size()==size_t(files.integer(4)) && time.front()==files.integer(2) &&
                             time.back()==files.integer(3) && std::is_sorted(time.begin(),time.end());
            if(!valid) errors.push_back({{"path",path},{"error","索引不一致"}});
        } catch (const std::exception& error) {
            errors.push_back(path+": "+error.what());
        }
        ++count;
    }
    blob.reset();
    volume.reset();
    int64_t sql_rows=0;
    Statement groups(database,"SELECT name FROM __group__ WHERE storage='sqlite'");
    while(groups.next()) {
        const auto spec=group_spec(database,groups.text(0));
        try {
            SqlReader reader(database,spec);
            if(spec.kind=="ordinary") {
                Statement check(reader.database(),"SELECT * FROM "+identifier(spec.table)+" LIMIT 0");
                check.next();
                continue;
            }
            std::set<std::string> checked;
            for(const auto& part:reader.partitions()) {
                if(checked.insert(part.volume).second) {
                    Statement integrity(reader.database(part.volume),"PRAGMA quick_check("+identifier(spec.table)+")");
                    while(integrity.next()) if(integrity.text(0)!="ok") errors.push_back(integrity.text(0));
                }
                const auto rows=reader.read_partition(part,part.start,part.end);
                const auto pos=std::find(rows.columns.begin(),rows.columns.end(),spec.time)-rows.columns.begin();
                if(rows.rows.size()!=size_t(part.rows) || rows.rows.empty() || rows.rows.front()[pos]!=part.first || rows.rows.back()[pos]!=part.last)
                    errors.push_back(spec.name+"：分区行数或时间范围不一致");
                sql_rows+=rows.rows.size();
            }
        } catch(const std::exception& error) { errors.push_back(spec.name+"："+error.what()); }
    }
    return {{"files",count},{"sqlite_rows",sql_rows},{"errors",errors}};
}
}
