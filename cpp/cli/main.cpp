#include <mktpack/binance.hpp>
#include <mktpack/ctp_futures.hpp>
#include <mktpack/storage.hpp>
#include <mktpack/update.hpp>
#include <CLI/CLI.hpp>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include "progress.hpp"
#include "skill.hpp"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
#ifdef _WIN32
struct ConsoleUtf8 {
    UINT out=GetConsoleOutputCP(), in=GetConsoleCP();
    ConsoleUtf8() { SetConsoleOutputCP(CP_UTF8); SetConsoleCP(CP_UTF8); }
    ~ConsoleUtf8() { SetConsoleOutputCP(out); SetConsoleCP(in); }
};
#endif

std::string format_utc_ms(int64_t ms) {
    using namespace std::chrono;
    const auto tp=sys_time<milliseconds>{milliseconds{ms}};
    const auto dp=floor<days>(tp);
    const year_month_day ymd{dp};
    const hh_mm_ss hms{tp-dp};
    char buf[32];
    std::snprintf(buf,sizeof(buf),"%04d-%02u-%02uT%02lld:%02lld:%02lld.%03lldZ",
                  int(ymd.year()),unsigned(ymd.month()),unsigned(ymd.day()),
                  static_cast<long long>(hms.hours().count()),
                  static_cast<long long>(hms.minutes().count()),
                  static_cast<long long>(hms.seconds().count()),
                  static_cast<long long>(hms.subseconds().count()));
    return buf;
}

std::filesystem::path skill_target(const std::filesystem::path& path) {
    if (path.filename()=="SKILL.md") return path;
    if (path.filename()=="mktpack") return path/"SKILL.md";
    return path/"mktpack"/"SKILL.md";
}

uint64_t file_size(const std::string& text) {
    if (text.empty() || text.front()<'0' || text.front()>'9') throw std::runtime_error("分卷大小格式错误");
    size_t used=0;
    const auto value=std::stoull(text,&used);
    const auto unit=text.substr(used);
    const std::map<std::string,uint64_t> factors={{"",1},{"B",1},{"KiB",1024},{"MiB",1024*1024},
        {"GiB",1024ULL*1024*1024},{"KB",1000},{"MB",1000000},{"GB",1000000000}};
    if (!factors.contains(unit) || !value || value>UINT64_MAX/factors.at(unit))
        throw std::runtime_error("分卷大小应为正整数，可带 B、KiB、MiB、GiB、KB、MB、GB");
    return value*factors.at(unit);
}
}

int main(int argc, char** argv) {
#ifdef _WIN32
    ConsoleUtf8 console_utf8;
#endif
    CLI::App app{"MktPack"};
    app.set_version_flag("-v,--version","mkt " MKTPACK_VERSION,"显示版本号");
    std::string root=".", file, start="2024-01-01", end, cache;
    mktpack::binance::Options options;
    app.add_option("--root", root, "数据集目录或 mkt.sqlite 索引路径（默认当前目录）");
    auto info=app.add_subcommand("info","查看单个 .mkp 文件头元数据");
    info->add_option("file", file, "单个 .mkp 文件路径")->required();
    auto describe_cmd=app.add_subcommand("describe","查看数据集或指定数据组的概览信息");
    std::string describe_group, describe_symbol;
    describe_cmd->add_option("group", describe_group, "数据组名称（省略时列出所有数据组）");
    describe_cmd->add_option("--symbol", describe_symbol, "按单个合约查询行数与时间范围");
    auto symbols_cmd=app.add_subcommand("symbols","列出数据组在可选时间区间内有记录的合约");
    std::string symbols_group, symbols_start, symbols_end;
    symbols_cmd->add_option("group", symbols_group, "数据组名称")->required();
    symbols_cmd->add_option("--start", symbols_start, "起始时间（含，UTC）");
    symbols_cmd->add_option("--end", symbols_end, "结束时间（不含，UTC）");
    auto binance=app.add_subcommand("binance","币安 USDT UM 永续数据下载与检查");
    auto download=binance->add_subcommand("download","下载币安历史与增量行情数据");
    download->add_option("--symbols", options.symbols,"品种列表，省略时自动发现全部 USDT 品种")->expected(-1);
    download->add_option("--groups", options.groups,"数据组列表")->expected(-1);
    download->add_option("--start", start,"起始时间（含，UTC）");
    download->add_option("--end", end,"结束时间（不含，UTC）");
    download->add_option("--jobs", options.jobs,"下载并发数（默认 4）")->check(CLI::PositiveNumber);
    download->add_option("--source-cache", cache,"原始 ZIP 缓存目录");
    download->add_flag("--full", options.full,"全量核对远端清单并补齐本地缺失数据");
    download->add_flag("--lossy-taker,!--no-lossy-taker", options.lossy_taker,
                       "主动买量按0.1个百分点量化（默认关闭）");
    auto check=binance->add_subcommand("check","检查数据集索引与载荷完整性");
    mktpack::ctp_futures::Options ctp_options;
    auto ctp=app.add_subcommand("ctp-futures","国内期货时序数据");
    auto check_ctp=ctp->add_subcommand("check","检查数据集索引与载荷");
    auto options_port=app.add_subcommand("ctp-options","国内期权时序数据");
    auto check_options=options_port->add_subcommand("check","检查数据集索引与载荷");
    auto import_ticks=ctp->add_subcommand("import","导入期货 tick 品种 ZIP 或日包");
    auto import_options=options_port->add_subcommand("import","导入股指及 ETF 期权 tick 品种 ZIP");
    for (auto* cmd:{import_ticks,import_options}) {
        cmd->add_option("mirror",ctp_options.mirror,cmd==import_options?"镜像目录":"镜像目录、日包目录或 YYYYMMDD.tar.gz 文件")->required();
        if (cmd==import_options)
            cmd->add_option("--products",ctp_options.products,"品种（默认 IO HO MO 510500 159922）")->expected(-1);
        cmd->add_option("--start",ctp_options.start,"起始交易日（含）");
        cmd->add_option("--end",ctp_options.end,"结束交易日（不含）");
        cmd->add_option("--symbols",ctp_options.symbols,"标准合约代码")->expected(-1);
        cmd->add_option("--jobs",ctp_options.jobs,"解压与编码线程数（默认 16）")->check(CLI::PositiveNumber);
        cmd->add_option("--readers",ctp_options.readers,"源包读取线程数（默认 1）")->check(CLI::PositiveNumber);
        cmd->add_option("--profile",ctp_options.profile,"写入分阶段性能记录 JSON");
    }
    auto packing=app.add_subcommand("package","打包为 SQLite 载荷分卷");
    std::string destination, maximum="8GiB", package_start, package_end;
    mktpack::PackageOptions package_options;
    packing->add_option("destination",destination)->required();
    packing->add_option("--max-file-size",maximum,"每个 mkt.data.N 的大小上限，热卷 hot.data 不限大小");
    packing->add_option("--jobs",package_options.jobs,"并行裁剪重编码的任务数（默认 4）")->check(CLI::PositiveNumber);
    packing->add_option("--groups",package_options.groups)->expected(-1);
    packing->add_option("--symbols",package_options.symbols)->expected(-1);
    packing->add_option("--start",package_start);
    packing->add_option("--end",package_end);
    auto merging=app.add_subcommand("merge","通过本地或远端 ZIP、远端 manifest.json 初始化或升级数据集");
    std::vector<std::string> merge_sources;
    std::string merge_target_version;
    mktpack::MergeOptions merge_options;
    merging->add_option("sources",merge_sources,"一个或多个本地 .zip 更新包，或指向 ZIP 或 manifest.json 的 http(s):// 文件地址")->required()->expected(-1);
    merging->add_option("--groups",merge_options.groups,"仅合并指定数据组")->expected(-1);
    merging->add_option("--symbols",merge_options.symbols,"仅合并指定品种")->expected(-1);
    merging->add_option("--target-version",merge_target_version,"指定升级目标版本（默认 latest）");
    auto compacting=app.add_subcommand("compact","归档热卷并优先封存至末尾冷卷");
    std::string compact_maximum, compact_before;
    mktpack::CompactOptions compact_options;
    compacting->add_option("--max-file-size",compact_maximum,"冷卷大小上限（默认沿用 __meta__ 记录）");
    compacting->add_option("--before",compact_before,"仅归档末时间早于该时间（UTC）的记录，其余保留在 hot.data");
    auto skill=app.add_subcommand("skill","输出或安装 MktPack Agent Skill");
    std::string skill_install;
    skill->add_option("--install",skill_install,"安装 SKILL.md 到指定目录或文件路径");
    try {
        app.parse(argc,app.ensure_utf8(argv));
        if (*info) {
            const auto target=mktpack::utf8_path(file);
            if (std::filesystem::is_directory(target))
                throw std::runtime_error("mkt info 仅用于单个 .mkp 文件；查看数据集请使用 mkt --root <目录> describe");
            std::cout << mktpack::info(target).dump(2) << "\n";
        } else if (*describe_cmd) {
            if (!describe_symbol.empty() && describe_group.empty())
                throw std::runtime_error("指定 --symbol 时必须同时提供数据组名称");
            auto result=mktpack::describe(mktpack::utf8_path(root),describe_group,describe_symbol);
            if (result.is_object()) {
                for (const auto* key:{"first_time","last_time"})
                    if (result.contains(key) && result[key].is_number_integer())
                        result[key]=format_utc_ms(result[key].get<int64_t>());
            }
            std::cout << result.dump(2) << "\n";
        } else if (*symbols_cmd) {
            const auto first=symbols_start.empty()?std::numeric_limits<int64_t>::min():mktpack::binance::timestamp(symbols_start);
            const auto last=symbols_end.empty()?std::numeric_limits<int64_t>::max():mktpack::binance::timestamp(symbols_end);
            for (const auto& name:mktpack::symbols(mktpack::utf8_path(root),symbols_group,first,last))
                std::cout << name << "\n";
        } else if (*download) {
            options.root=root;
            options.cache=cache;
            options.start=mktpack::binance::timestamp(start);
            options.end=end.empty()
                ? std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()).time_since_epoch()).count()
                : mktpack::binance::timestamp(end);
            if (options.start>=options.end) throw std::runtime_error("需要 start < end");
            mktpack::cli::DownloadProgress progress(options.jobs);
            options.progress=[&](const auto& event) { progress.update(event); };
            mktpack::binance::download(options);
        } else if (*import_ticks || *import_options) {
            ctp_options.root=root;
            const auto run=*import_options?mktpack::ctp_options::import_ticks:mktpack::ctp_futures::import_ticks;
            std::cout<<run(ctp_options).dump(2)<<"\n";
        } else if (*packing) {
            package_options.max_file_size=file_size(maximum);
            if (!package_start.empty()) package_options.start=mktpack::binance::timestamp(package_start);
            if (!package_end.empty()) package_options.end=mktpack::binance::timestamp(package_end);
            package_options.progress=[](const auto& message) { std::cerr<<message<<"\n"; };
            const auto result=mktpack::package(root,destination,package_options);
            for (const auto& warning:result.at("warnings")) std::cerr<<"警告："<<warning.get<std::string>()<<"\n";
            std::cout<<result.dump(2)<<"\n";
        } else if (*merging) {
            const auto target=mktpack::utf8_path(root);
            merge_options.progress=[](const auto& message) { std::cerr<<message<<"\n"; };
            mktpack::Json result;
            const bool is_url=merge_sources.size()==1 &&
                (merge_sources[0].starts_with("http://") || merge_sources[0].starts_with("https://"));
            const bool all_zips=std::all_of(merge_sources.begin(),merge_sources.end(),[](const std::string& s) {
                return s.size()>=4 && (s.ends_with(".zip") || s.ends_with(".ZIP"));
            });
            if (is_url) {
                mktpack::update::Options opts{merge_options,merge_target_version,[](const auto& m){std::cerr<<m<<"\n";}};
                result=mktpack::update::merge_remote(target,merge_sources[0],opts);
            } else if (all_zips) {
                std::vector<std::filesystem::path> zips;
                zips.reserve(merge_sources.size());
                for (const auto& s:merge_sources) zips.push_back(mktpack::utf8_path(s));
                mktpack::update::Options opts{merge_options,merge_target_version,[](const auto& m){std::cerr<<m<<"\n";}};
                result=mktpack::update::merge_zips(target,zips,opts);
            } else {
                throw std::runtime_error("mkt merge 仅支持本地 .zip 更新包或指向 ZIP 或 manifest.json 的 http(s):// 地址");
            }
            if (result.contains("warnings"))
                for (const auto& warning:result.at("warnings")) std::cerr<<"警告："<<warning.get<std::string>()<<"\n";
            std::cout<<result.dump(2)<<"\n";
        } else if (*compacting) {
            if (!compact_maximum.empty()) compact_options.max_file_size=file_size(compact_maximum);
            if (!compact_before.empty()) compact_options.before=mktpack::binance::timestamp(compact_before);
            compact_options.progress=[](const auto& message) { std::cerr<<message<<"\n"; };
            const auto result=mktpack::compact(mktpack::utf8_path(root),compact_options);
            std::cout<<result.dump(2)<<"\n";
        } else if (*check || *check_ctp || *check_options) {
            auto result=mktpack::check_dataset(root);
            std::cout << result.dump(2) << "\n";
            return result["errors"].empty()?0:1;
        } else if (*skill) {
            if (skill_install.empty()) {
                std::cout << mktpack::cli::kSkillMarkdown;
            } else {
                const auto target=skill_target(mktpack::utf8_path(skill_install));
                if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path());
                std::ofstream out(target,std::ios::binary|std::ios::trunc);
                const auto display=mktpack::utf8_string(target);
                if (!out) throw std::runtime_error("无法写入："+display);
                out.write(mktpack::cli::kSkillMarkdown.data(),static_cast<std::streamsize>(mktpack::cli::kSkillMarkdown.size()));
                if (!out) throw std::runtime_error("写入失败："+display);
                std::cout << display << "\n";
            }
        } else {
            std::cout << app.help();
        }
        return 0;
    } catch (const CLI::ParseError& e) {
        return app.exit(e);
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
