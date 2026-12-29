#include <mktpack/update.hpp>
#include <mktpack/binance.hpp>
#include "archive_reader.hpp"
#include <algorithm>
#include <mbedtls/sha256.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace mktpack::update {
namespace {
namespace fs = std::filesystem;

std::string to_lower_ascii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return text;
}

std::string resolve_url(const std::string& base_url, const std::string& rel) {
    if (rel.starts_with("http://") || rel.starts_with("https://")) return rel;
    if (rel.starts_with('/')) {
        const auto scheme = base_url.find("://");
        if (scheme == std::string::npos) return rel;
        const auto slash = base_url.find('/', scheme + 3);
        const auto origin = slash == std::string::npos ? base_url : base_url.substr(0, slash);
        return origin + rel;
    }
    const auto slash = base_url.rfind('/');
    if (slash == std::string::npos) return rel;
    return base_url.substr(0, slash + 1) + rel;
}

Json read_zip_meta(const fs::path& zip_path) {
    port::ArchiveReader zip(zip_path);
    while (zip.next()) {
        if (!zip.regular() || (zip.name() != "meta.json" && zip.name() != "./meta.json")) continue;
        auto meta = Json::parse(zip.text());
        if (!meta.is_object() || !meta.contains("to") || !meta.at("to").is_string() || meta.at("to").get<std::string>().empty())
            throw std::runtime_error("meta.json 缺少有效的 to 版本号：" + utf8_string(zip_path));
        return meta;
    }
    throw std::runtime_error("ZIP 更新包缺少根目录 meta.json：" + utf8_string(zip_path));
}

fs::path safe_join(const fs::path& base, const std::string& entry_name) {
    const fs::path rel = utf8_path(entry_name);
    if (rel.has_root_path()) throw std::runtime_error("ZIP 包含非法绝对路径：" + entry_name);
    fs::path clean;
    for (const auto& part : rel) {
        if (part == "..") throw std::runtime_error("ZIP 包含非法越界路径：" + entry_name);
        if (part == "." || part.empty()) continue;
        clean /= part;
    }
    return base / clean;
}

void extract_zip(const fs::path& zip_path, const fs::path& dest_dir) {
    port::ArchiveReader zip(zip_path);
    while (zip.next()) {
        const auto out_path = safe_join(dest_dir, std::string(zip.name()));
        if (zip.directory()) {
            fs::create_directories(out_path);
            continue;
        }
        if (!zip.regular()) throw std::runtime_error("更新包包含非常规文件：" + std::string(zip.name()));
        fs::create_directories(out_path.parent_path());
        std::ofstream output(out_path, std::ios::binary);
        zip.read([&](std::string_view data) { output.write(data.data(), data.size()); });
        output.close();
        if (!output) throw std::runtime_error("写入更新文件失败：" + utf8_string(out_path));
    }
}

bool matches_from(const Json& from_spec, const std::optional<std::string>& current) {
    if (from_spec.is_null()) return !current.has_value();
    if (from_spec.is_string()) {
        const auto& s = from_spec.get_ref<const std::string&>();
        if (s == "*") return true;
        return current.has_value() && *current == s;
    }
    if (from_spec.is_array()) {
        for (const auto& item : from_spec) {
            if (matches_from(item, current)) return true;
        }
        return false;
    }
    return false;
}

struct PackageEdge {
    std::string to;
    Json from = "*";
    bool init = false;
    uint64_t weight = 1;
    std::string url;
    std::string sha256;
    fs::path local_path;
    Json meta;
};

// 从当前版本规划到目标版本（或离线最长可达终点）的最优升级路径（按总字节数/步数最小）。
std::vector<size_t> plan_path(const std::optional<std::string>& current,
                              const std::vector<PackageEdge>& edges,
                              const std::string& target_version, bool initialize) {
    using Node = std::optional<std::string>;
    auto key_of = [](const Node& n) -> std::string {
        return n ? ("v:" + *n) : std::string("null");
    };

    if (!target_version.empty() && current && *current == target_version) return {};

    // Dijkstra 搜索：节点为版本号（含 null），边权为包大小（默认 1）。
    std::map<std::string, uint64_t> dist;
    std::map<std::string, std::pair<std::string, size_t>> prev; // node -> (prev_node, edge_idx)
    std::map<std::string, Node> nodes;

    using QItem = std::pair<uint64_t, std::string>;
    std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> pq;

    const std::string start_key = initialize ? "empty" : key_of(current);
    dist[start_key] = 0;
    nodes[start_key] = current;
    pq.push({0, start_key});

    while (!pq.empty()) {
        const auto [d, u_key] = pq.top();
        pq.pop();
        if (d != dist[u_key]) continue;
        const auto& u_ver = nodes.at(u_key);

        for (size_t i = 0; i < edges.size(); ++i) {
            const auto& e = edges[i];
            if (u_ver && *u_ver == e.to) continue;
            if (e.init != (u_key == "empty")) continue;
            if (!e.init && !matches_from(e.from, u_ver)) continue;
            const Node v_ver = e.to;
            const std::string v_key = key_of(v_ver);
            const uint64_t nd = d + std::max<uint64_t>(1, e.weight);
            if (!dist.contains(v_key) || nd < dist[v_key]) {
                dist[v_key] = nd;
                nodes[v_key] = v_ver;
                prev[v_key] = {u_key, i};
                pq.push({nd, v_key});
            }
        }
    }

    if (initialize && dist.size() == 1)
        throw std::runtime_error("空目录需要标记 init: true 的全量包");
    std::string end_key;
    if (!target_version.empty()) {
        end_key = "v:" + target_version;
        if (!dist.contains(end_key)) {
            throw std::runtime_error("无法从当前版本 " + (current ? *current : std::string("<无版本>")) +
                                     " 规划到目标版本 " + target_version + " 的升级路径（可能缺少中间版本包）");
        }
    } else {
        // 离线未指定目标版本：选取可达且无法继续前进的终节点（多终节点时按版本字典序最大）。
        std::string best_ver;
        for (const auto& [k, _] : dist) {
            if (k == start_key) continue;
            const auto& ver = *nodes.at(k);
            bool has_out = false;
            for (const auto& e : edges) {
                if (!e.init && e.to != ver && matches_from(e.from, nodes.at(k))) {
                    has_out = true;
                    break;
                }
            }
            if (!has_out && (end_key.empty() || ver > best_ver)) {
                end_key = k;
                best_ver = ver;
            }
        }
        if (end_key.empty()) {
            // 若所有包均不适用或当前已是终点，检查是否已处于提供的最高版本
            for (const auto& e : edges) {
                if (current && *current == e.to) return {};
            }
            throw std::runtime_error("没有可应用于当前版本 " + (current ? *current : std::string("<无版本>")) + " 的更新包");
        }
    }

    std::vector<size_t> path;
    for (std::string cur = end_key; cur != start_key;) {
        const auto [p_key, edge_idx] = prev.at(cur);
        path.push_back(edge_idx);
        cur = p_key;
    }
    std::reverse(path.begin(), path.end());
    return path;
}

std::string find_python() {
    if (const char* env = std::getenv("MKTPACK_PYTHON"); env && *env) return env;
    if (const char* venv = std::getenv("VIRTUAL_ENV"); venv && *venv) {
#ifdef _WIN32
        const auto candidate = fs::path(venv) / "Scripts" / "python.exe";
#else
        const auto candidate = fs::path(venv) / "bin" / "python";
#endif
        if (fs::exists(candidate)) return utf8_string(candidate);
    }
#ifdef _WIN32
    return "python";
#else
    return "python3";
#endif
}

void set_env_var(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

std::string shell_quote(const std::string& arg) {
    std::string out = "\"";
    for (char c : arg) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

void run_update_script(const fs::path& script_path, const fs::path& target,
                       const fs::path& extract_dir,
                       const std::optional<std::string>& from_ver,
                       const std::string& to_ver) {
    set_env_var("MKTPACK_TARGET", utf8_string(target));
    set_env_var("MKTPACK_PACKAGE_DIR", utf8_string(extract_dir));
    set_env_var("MKTPACK_FROM_VERSION", from_ver ? *from_ver : "");
    set_env_var("MKTPACK_TO_VERSION", to_ver);

    const std::string py = find_python();
    std::string cmd = shell_quote(py) + " " + shell_quote(utf8_string(script_path)) + " " +
                      shell_quote(utf8_string(target)) + " " + shell_quote(utf8_string(extract_dir));
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    const int rc = std::system(cmd.c_str());
    if (rc != 0) throw std::runtime_error("更新脚本执行失败（退出码 " + std::to_string(rc) + "）：" + script_path.string());
}

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& prefix, const fs::path& parent = fs::temp_directory_path()) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = parent / (prefix + "-" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

Json install_snapshot(const fs::path& target, const fs::path& zip_path,
                      const Json& meta, const Options& options) {
    const auto to_ver = meta.at("to").get<std::string>();
    if (fs::exists(target) && (!fs::is_directory(target) || !fs::is_empty(target)))
        throw std::runtime_error("初始化需要空目录：" + target.string());
    if (meta.contains("script") && !meta.at("script").empty())
        throw std::runtime_error("初始化包应直接提供全量数据，不能指定升级脚本");
    if (options.progress) options.progress("初始化数据集 → " + to_ver);
    TempDir tmp(".mkt-init", target);
    extract_zip(zip_path, tmp.path);
    auto data = tmp.path / "data";
    if (!fs::is_regular_file(data / "mkt.sqlite"))
        throw std::runtime_error("初始化包中未找到 data/mkt.sqlite：" + zip_path.string());
    if (!options.merge.groups.empty() || !options.merge.symbols.empty()) {
        PackageOptions filter;
        filter.groups = options.merge.groups;
        filter.symbols = options.merge.symbols;
        filter.progress = options.merge.progress;
        package(data, tmp.path / "filtered", filter);
        data = tmp.path / "filtered";
    } else {
        describe(data); // 在写入版本前确认索引可读
    }
    set_dataset_meta(data, "version", to_ver);
    // 同一文件系统内移动分卷，最后发布索引。
    for (const auto& entry : fs::directory_iterator(data)) {
        const auto name = entry.path().filename();
        if (name != "mkt.sqlite") fs::rename(entry.path(), target / name);
    }
    fs::rename(data / "mkt.sqlite", target / "mkt.sqlite");
    return {{"mode", "init"}, {"to", to_ver}, {"package", zip_path.filename().string()}};
}

Json apply_single_zip(const fs::path& target, const fs::path& zip_path,
                      const Json& meta, const std::optional<std::string>& current_ver,
                      const Options& options) {
    if (meta.value("init", false)) return install_snapshot(target, zip_path, meta, options);
    const std::string to_ver = meta.at("to").get<std::string>();
    const Json from_spec = meta.contains("from") ? meta.at("from") : Json("*");
    if (!matches_from(from_spec, current_ver)) {
        throw std::runtime_error("更新包 " + zip_path.filename().string() + " 不支持从当前版本 " +
                                 (current_ver ? *current_ver : std::string("<无版本>")) + " 升级");
    }

    TempDir tmp("mktpack-update");
    extract_zip(zip_path, tmp.path);

    Json step = {{"to", to_ver}, {"package", zip_path.filename().string()}};
    fs::path script_path;
    if (meta.contains("script") && meta.at("script").is_string() && !meta.at("script").get<std::string>().empty()) {
        script_path = safe_join(tmp.path, meta.at("script").get<std::string>());
        if (!fs::exists(script_path))
            throw std::runtime_error("meta.json 指定的更新脚本不存在：" + meta.at("script").get<std::string>());
    }

    if (!script_path.empty()) {
        if (options.progress) options.progress("执行脚本 " + script_path.filename().string() + " → " + to_ver);
        run_update_script(script_path, target, tmp.path, current_ver, to_ver);
        step["mode"] = "script";
    } else {
        fs::path data_dir;
        if (fs::exists(tmp.path / "data" / "mkt.sqlite")) data_dir = tmp.path / "data";
        else if (fs::exists(tmp.path / "mkt.sqlite")) data_dir = tmp.path;
        else throw std::runtime_error("更新包中未找到 data/mkt.sqlite：" + zip_path.string());

        if (options.progress) options.progress("合并数据 → " + to_ver);
        step["mode"] = "merge";
        auto merged = merge_dataset(target, data_dir, options.merge);
        const bool packed = merged.value("packed", false);
        step["merge"] = std::move(merged);
        if (packed && dataset_meta(target).value("port", std::string{}) == "binance") {
            if (options.progress) options.progress("归档热卷 → " + to_ver);
            step["compact"] = compact(target);
        }
    }

    set_dataset_meta(target, "version", to_ver);
    return step;
}

// 断点放在目标目录旁，避免影响空目录初始化。签名参数变化时由 If-Range 确认对象。
fs::path download_dir(const fs::path& target, const std::string& url) {
    auto root = fs::absolute(target).lexically_normal();
    if (!root.has_filename()) root = root.parent_path();
    const auto key = utf8_string(root) + "\n" + url.substr(0, url.find_first_of("?#"));
    unsigned char digest[32];
    mbedtls_sha256(reinterpret_cast<const unsigned char*>(key.data()), key.size(), digest, 0);
    std::string name = ".mkt-download-";
    for (int i = 0; i < 16; ++i) {
        constexpr char hex[] = "0123456789abcdef";
        name += hex[digest[i] >> 4];
        name += hex[digest[i] & 15];
    }
    return root.parent_path() / name;
}

struct DownloadedZip {
    TempDir dir;
    fs::path path;

    DownloadedZip(const fs::path& cache, const std::string& url, const std::string& sha = {})
        : dir(".mkt-ready", cache.parent_path()), path(dir.path / "package.zip") {
        const auto partial = cache / "package.part";
        const auto actual = http_download(url, partial, {}, sha);
        fs::rename(partial, path);
        fs::remove(cache);
        if (!sha.empty() && actual != sha)
            throw std::runtime_error("下载校验失败（SHA256 不匹配）：" + url.substr(0, url.find_first_of("?#")) +
                                     " 期望 " + sha + " 实际 " + actual);
    }
};

bool needs_init(const fs::path& target) {
    if (!fs::exists(target)) return true;
    if (!fs::is_directory(target) || fs::exists(target / "mkt.sqlite")) return false;
    if (fs::is_empty(target)) return true;
    throw std::runtime_error("目标目录非空且没有 mkt.sqlite：" + target.string());
}

std::optional<std::string> current_version_of(const fs::path& target) {
    const auto meta = dataset_meta(target);
    if (meta.contains("version") && meta.at("version").is_string() && !meta.at("version").get<std::string>().empty())
        return meta.at("version").get<std::string>();
    return std::nullopt;
}
}

Json merge_zips(const fs::path& target,
                const std::vector<fs::path>& zip_paths,
                const Options& options) {
    if (zip_paths.empty()) throw std::runtime_error("至少需要提供一个 ZIP 更新包");

    std::vector<PackageEdge> edges;
    edges.reserve(zip_paths.size());
    for (const auto& p : zip_paths) {
        if (!fs::exists(p)) throw std::runtime_error("更新包不存在：" + p.string());
        auto meta = read_zip_meta(p);
        PackageEdge edge;
        edge.to = meta.at("to").get<std::string>();
        edge.init = meta.value("init", false);
        edge.from = meta.contains("from") ? meta.at("from") : Json("*");
        std::error_code ec;
        const auto sz = fs::file_size(p, ec);
        edge.weight = (!ec && sz > 0) ? sz : 1;
        edge.local_path = p;
        edge.meta = std::move(meta);
        edges.push_back(std::move(edge));
    }

    const bool initialize = needs_init(target);
    auto cur = initialize ? std::nullopt : current_version_of(target);
    const auto plan = plan_path(cur, edges, options.target_version, initialize);
    if (plan.empty()) {
        return {
            {"status", "up_to_date"},
            {"version", cur ? Json(*cur) : Json(nullptr)},
            {"applied", Json::array()},
            {"warnings", Json::array()}
        };
    }

    Json applied = Json::array();
    Json warnings = Json::array();
    for (size_t idx : plan) {
        const auto& edge = edges[idx];
        auto step = apply_single_zip(target, edge.local_path, edge.meta, cur, options);
        if (step.contains("merge") && step["merge"].contains("warnings")) {
            for (const auto& w : step["merge"]["warnings"]) warnings.push_back(w);
        }
        cur = edge.to;
        applied.push_back(std::move(step));
    }
    return {
        {"status", "updated"},
        {"version", cur ? Json(*cur) : Json(nullptr)},
        {"applied", applied},
        {"warnings", warnings}
    };
}

Json merge_remote(const fs::path& target,
                  const std::string& url,
                  const Options& options) {
    const auto address = url.substr(0, url.find_first_of("?#"));
    if (to_lower_ascii(address).ends_with(".zip")) {
        if (options.progress) options.progress("下载 " + address);
        const DownloadedZip zip(download_dir(target, url), url);
        return merge_zips(target, {zip.path}, options);
    }
    if (options.progress) options.progress("获取清单 " + address);
    const auto manifest = Json::parse(binance::http_get(url));
    if (!manifest.is_object() || !manifest.contains("packages") || !manifest.at("packages").is_array())
        throw std::runtime_error("manifest.json 格式无效：缺少 packages 数组");

    const std::string target_ver = !options.target_version.empty()
        ? options.target_version
        : manifest.value("latest", std::string{});
    if (target_ver.empty()) throw std::runtime_error("manifest.json 缺少 latest 版本号");

    std::vector<PackageEdge> edges;
    for (const auto& item : manifest.at("packages")) {
        if (!item.is_object() || !item.contains("to") || !item.contains("url")) continue;
        PackageEdge edge;
        edge.to = item.at("to").get<std::string>();
        edge.init = item.value("init", false);
        edge.from = item.contains("from") ? item.at("from") : Json("*");
        edge.url = resolve_url(url, item.at("url").get<std::string>());
        edge.weight = item.value("size", uint64_t(1));
        edge.sha256 = to_lower_ascii(item.value("sha256", std::string{}));
        edges.push_back(std::move(edge));
    }

    const bool initialize = needs_init(target);
    auto cur = initialize ? std::nullopt : current_version_of(target);
    const auto plan = plan_path(cur, edges, target_ver, initialize);
    if (plan.empty()) {
        return {
            {"status", "up_to_date"},
            {"version", cur ? Json(*cur) : Json(nullptr)},
            {"applied", Json::array()},
            {"warnings", Json::array()}
        };
    }

    Json applied = Json::array();
    Json warnings = Json::array();
    for (size_t step_i = 0; step_i < plan.size(); ++step_i) {
        const auto& edge = edges[plan[step_i]];
        const auto address = edge.url.substr(0, edge.url.find_first_of("?#"));
        if (options.progress)
            options.progress("下载 (" + std::to_string(step_i + 1) + "/" + std::to_string(plan.size()) + ") " + address);
        const DownloadedZip zip(download_dir(target, edge.url), edge.url, edge.sha256);
        const auto meta = read_zip_meta(zip.path);
        if (meta.at("to").get<std::string>() != edge.to) {
            throw std::runtime_error("ZIP 内 meta.json 版本与 manifest 不一致：" + address);
        }
        if (meta.value("init", false) != edge.init)
            throw std::runtime_error("ZIP 内 init 标记与 manifest 不一致：" + address);
        auto step = apply_single_zip(target, zip.path, meta, cur, options);
        if (step.contains("merge") && step["merge"].contains("warnings")) {
            for (const auto& w : step["merge"]["warnings"]) warnings.push_back(w);
        }
        cur = edge.to;
        applied.push_back(std::move(step));
    }

    return {
        {"status", "updated"},
        {"version", cur ? Json(*cur) : Json(nullptr)},
        {"applied", applied},
        {"warnings", warnings}
    };
}

}
