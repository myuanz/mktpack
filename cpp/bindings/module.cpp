#include <mktpack/core.hpp>
#include <mktpack/storage.hpp>
#ifdef MKTPACK_WITH_PORT
#include <mktpack/binance.hpp>
#include <mktpack/ctp_futures.hpp>
#include <mktpack/update.hpp>
#endif
#include "arrow_input.hpp"
#include "arrow_output.hpp"
#include "../storage/result.hpp"
#include <chrono>
#include <nanobind/nanobind.h>
#include <nanobind/stl/filesystem.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

namespace nb=nanobind;
namespace fs=std::filesystem;
namespace {
nb::object python_value(const mktpack::Json& value) {
    if(value.is_null()) return nb::none();
    if(value.is_boolean()) return nb::bool_(value.get<bool>());
    if(value.is_number_unsigned()) return nb::int_(value.get<uint64_t>());
    if(value.is_number_integer()) return nb::int_(value.get<int64_t>());
    if(value.is_number_float()) return nb::float_(value.get<double>());
    if(value.is_string()) return nb::str(value.get_ref<const std::string&>().data(),value.get_ref<const std::string&>().size());
    if(value.is_binary()) {const auto& b=value.get_binary();return nb::bytes(reinterpret_cast<const char*>(b.data()),b.size());}
    if(value.is_array()) { nb::list result;for(const auto& item:value) result.append(python_value(item));return result; }
    nb::dict result;for(const auto& [key,item]:value.items()) result[nb::str(key.data(),key.size())]=python_value(item);return result;
}

int64_t timestamp(nb::object value,int64_t fallback) {
    if(value.is_none())return fallback;
    const auto dates=nb::module_::import_("datetime");
    const auto datetime=dates.attr("datetime");
    if(nb::isinstance<nb::int_>(value)) {
        const auto raw=nb::cast<int64_t>(value);
        if(raw>=10000101 && raw<=99991231)value=nb::str(value);
        else return raw;
    }
    if(nb::isinstance<nb::str>(value)) {
        value=nb::len(value)==8?datetime.attr("strptime")(value,"%Y%m%d")
                               :datetime.attr("fromisoformat")(value);
    } else if(!nb::isinstance(value,datetime) && nb::isinstance(value,dates.attr("date"))) {
        value=datetime(value.attr("year"),value.attr("month"),value.attr("day"));
    }
    if(value.attr("tzinfo").is_none())
        value=value.attr("replace")(nb::arg("tzinfo")=dates.attr("timezone").attr("utc"));
    return static_cast<int64_t>(nb::cast<double>(value.attr("timestamp")())*1000);
}

nb::object utc_datetime(const mktpack::Json& value) {
    if(value.is_null())return nb::none();
    const auto dates=nb::module_::import_("datetime");
    const auto epoch=dates.attr("datetime")(1970,1,1,nb::arg("tzinfo")=dates.attr("timezone").attr("utc"));
    return epoch+dates.attr("timedelta")(nb::arg("milliseconds")=value.get<int64_t>());
}

struct Group {
    fs::path root;
    std::string name;
};

struct Dataset {
    fs::path root;
};

nb::object describe(const fs::path& root,const std::string& group={},const std::string& symbol={}) {
    mktpack::Json result;
    {
        nb::gil_scoped_release release;
        result=mktpack::describe(root,group,symbol);
    }
    auto obj=python_value(result);
    if(!group.empty() && result.is_object()) {
        auto dict=nb::cast<nb::dict>(obj);
        if(result.contains("first_time"))dict["first_time"]=utc_datetime(result["first_time"]);
        if(result.contains("last_time"))dict["last_time"]=utc_datetime(result["last_time"]);
    }
    return obj;
}

mktpack::Json json_argument(nb::handle value) {
    if(value.is_none())return mktpack::Json::object();
    const auto text=nb::module_::import_("json").attr("dumps")(value);
    return mktpack::Json::parse(nb::cast<std::string>(text));
}
}

NB_MODULE(_native, module) {
    // Windows 卸载 DLL 时已不能等待工作线程退出。
    if (Py_AtExit(mktpack::storage::shutdown_read_pool) != 0)
        throw std::runtime_error("无法注册读取线程池清理函数");
    nb::class_<Group>(module,"Group","数据集中的时序数据组。")
        .def(nb::init<fs::path,std::string>(),nb::arg("root"),nb::arg("name"))
        .def_prop_ro("root",[](const Group& group){return group.root.string();},"数据集根目录或索引路径。")
        .def_ro("name",&Group::name,"数据组名称。")
        .def("describe",[](const Group& group,const std::optional<std::string>& symbol){
            return describe(group.root,group.name,symbol.value_or(std::string{}));
        },nb::arg("symbol")=nb::none(),
          "返回数据组（或指定 symbol）的 schema、行数与 UTC datetime 首末时间（first_time/last_time）。")
        .def("symbols",[](const Group& group,nb::object start,nb::object end) {
            const auto first=timestamp(start,INT64_MIN),last=timestamp(end,INT64_MAX);
            nb::gil_scoped_release release;
            return mktpack::symbols(group.root,group.name,first,last);
        },nb::kw_only(),nb::arg("start")=nb::none(),nb::arg("end")=nb::none(),
          "返回在 UTC [start, end) 区间内实际有记录的品种列表（按名称排序）。start/end 支持 YYYYMMDD 整数、UTC 毫秒整数、ISO 字符串、date 或 datetime（无时区按 UTC 解释）。")
        .def("read",[](const Group& group,const std::optional<std::string>& symbol,
                       std::optional<std::vector<std::string>> symbols,nb::object start,nb::object end,
                       const mktpack::Projection& columns) {
            auto names=std::move(symbols).value_or(std::vector<std::string>{});
            if(names.empty() && symbol && !symbol->empty())names.push_back(*symbol);
            const auto first=timestamp(start,INT64_MIN),last=timestamp(end,INT64_MAX);
            mktpack::QueryResult result;
            try {
                nb::gil_scoped_release release;
                result=mktpack::query(group.root,group.name,names,first,last,columns);
            } catch(const std::out_of_range& e) {
                throw nb::key_error(e.what());
            }
            return mktpack::bindings::arrow_table(std::move(result));
        },nb::kw_only(),nb::arg("symbol")=nb::none(),nb::arg("symbols")=nb::none(),
          nb::arg("start")=nb::none(),nb::arg("end")=nb::none(),nb::arg("columns")=nb::none(),
          "按合约、UTC [start, end) 时间区间与列投影读取时序数据，按 (symbol, time) 顺序返回 pyarrow.Table。start/end 支持 YYYYMMDD 整数、UTC 毫秒整数、ISO 字符串、date 或 datetime（无时区按 UTC 解释）。");

    nb::class_<Dataset>(module,"Dataset","MktPack 数据集入口，支持普通目录、打包目录和 mkt.sqlite 索引路径。")
        .def(nb::init<fs::path>(),nb::arg("root"))
        .def_prop_ro("root",[](const Dataset& dataset){return dataset.root.string();},"数据集根目录或索引路径。")
        .def("describe",[](const Dataset& dataset){return describe(dataset.root);},"列出数据集内所有数据组的名称、类型与存储载体。")
        .def("keys",[](const Dataset& dataset) {
            nb::gil_scoped_release release;
            return mktpack::groups(dataset.root);
        },"返回按名称排序的所有数据组名列表。")
        .def("__len__",[](const Dataset& dataset) {
            nb::gil_scoped_release release;
            return mktpack::groups(dataset.root).size();
        })
        .def("__iter__",[](const Dataset& dataset) {
            std::vector<std::string> names;
            {
                nb::gil_scoped_release release;
                names=mktpack::groups(dataset.root);
            }
            return nb::iter(nb::cast(std::move(names)));
        })
        .def("__contains__",[](const Dataset& dataset,const std::string& name) {
            nb::gil_scoped_release release;
            return mktpack::group_kind(dataset.root,name).has_value();
        },nb::arg("name"))
        .def("__getitem__",[](const Dataset& dataset,const std::string& name) {
            std::optional<std::string> kind;
            mktpack::Json result;
            {
                nb::gil_scoped_release release;
                kind=mktpack::group_kind(dataset.root,name);
                if(kind=="ordinary")result=mktpack::ordinary(dataset.root,name);
            }
            if(!kind)throw nb::key_error(name.c_str());
            if(kind=="ordinary")return python_value(result);
            return nb::cast(Group{dataset.root,name});
        },nb::arg("name"),"按名称获取时序数据组（Group）或普通表数据（dict / list[dict]）。");
    module.def("open",[](fs::path root){return Dataset{std::move(root)};},nb::arg("root"),
               "打开 MktPack 数据集目录或 mkt.sqlite 索引文件。");

    auto raw=module.def_submodule("raw","单个 .mkp 文件的底层读写与头部检查接口。");
    raw.def("write", [](const fs::path& path,nb::handle source,nb::handle schema,
                       nb::handle metadata,bool lossy_taker,const std::optional<std::string>& program,
                       nb::handle parameters,const std::string& budget) {
        auto spec=json_argument(schema);
        auto bindings=json_argument(parameters);
        mktpack::Encoding encoding;
        if (budget=="fast") encoding.budget=mktpack::SearchBudget::Fast;
        else if (budget=="exhaustive") encoding.budget=mktpack::SearchBudget::Exhaustive;
        else if (budget!="balanced") throw nb::value_error("budget 必须是 fast、balanced 或 exhaustive");
        if (program) encoding.program=*program;
        else {
            nb::object attrs=source.attr("schema").attr("metadata");
            if (!attrs.is_none()) {
                auto value=attrs.attr("get")(nb::bytes("mktpack.dsl"));
                if (!value.is_none()) {
                    auto saved=mktpack::Json::parse(nb::cast<std::string>(value.attr("decode")()));
                    encoding.program=saved.at("source");
                    if (schema.is_none()) spec=std::move(saved.at("schema"));
                    if (parameters.is_none()) bindings=std::move(saved["parameters"]);
                }
            }
        }
        for (const auto& [name,values]:bindings.items())
            values.get_to(encoding.columns[name].parameters);
        auto table=mktpack::bindings::table_from_arrow(source,std::move(spec),json_argument(metadata));
        if (lossy_taker) {
            try {
                mktpack::set_taker_encoding(table.schema,true);
            } catch (const mktpack::Json::out_of_range& e) {
                throw nb::key_error(e.what());
            }
        }
        nb::gil_scoped_release release;
        mktpack::write(path,table,encoding);
    },nb::arg("path"),nb::arg("table"),nb::kw_only(),nb::arg("schema")=nb::none(),
      nb::arg("metadata")=nb::none(),nb::arg("lossy_taker")=false,
      nb::arg("program")=nb::none(),nb::arg("parameters")=nb::none(),
      nb::arg("budget")="balanced",
      "将 pyarrow.Table 写入单个 .mkp 文件。budget 控制本次编码搜索，支持 fast、balanced 和 exhaustive。");
    raw.def("read", [](const fs::path& path) {
        mktpack::QueryResult result;
        std::string dsl;
        {
            nb::gil_scoped_release release;
            auto table=mktpack::read(path);
            result=mktpack::file_result(table);
            if (table.encoding && table.encoding->program != mktpack::Encoding::edition) {
                mktpack::Json saved={{"source",table.encoding->program},{"schema",std::move(table.schema)}};
                for (const auto& [name,options]:table.encoding->columns)
                    saved["parameters"][name]=options.parameters;
                dsl=saved.dump();
            }
        }
        auto output=mktpack::bindings::arrow_table(std::move(result));
        if (dsl.empty()) return output;
        // 仅在 Arrow 表上携带重写信息，不写入 MKP 的应急 metadata。
        nb::dict attrs;
        attrs[nb::bytes("mktpack.dsl")]=nb::bytes(dsl.data(),dsl.size());
        return output.attr("replace_schema_metadata")(attrs);
    },nb::arg("path"),"读取单个 .mkp 文件并返回 pyarrow.Table。");
    raw.def("info", [](const fs::path& path) {return python_value(mktpack::info(path));},nb::arg("path"),
            "仅读取单个 .mkp 文件头元数据并返回 dict。");
    module.def("merge", [](const std::vector<fs::path>& paths,const fs::path& destination) {
        nb::gil_scoped_release release;
        mktpack::merge_files({paths.begin(),paths.end()}, destination);
    });
    module.def("meta", [](const fs::path& root) {
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::dataset_meta(root);
        }
        return python_value(result);
    },nb::arg("root"),"读取数据集 __meta__ 元数据字典。");
    module.def("set_meta", [](const fs::path& root,const std::string& key,const std::string& value) {
        nb::gil_scoped_release release;
        mktpack::set_dataset_meta(root,key,value);
    },nb::arg("root"),nb::arg("key"),nb::arg("value"),"写入数据集 __meta__ 键值元数据。");
    module.def("merge_dataset", [](const fs::path& target,const fs::path& source,
                                   std::optional<std::vector<std::string>> groups,
                                   std::optional<std::vector<std::string>> symbols) {
        mktpack::MergeOptions options;
        if(groups)options.groups=std::move(*groups);
        if(symbols)options.symbols=std::move(*symbols);
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::merge_dataset(target,source,options);
        }
        return python_value(result);
    },nb::arg("target"),nb::arg("source"),nb::kw_only(),nb::arg("groups")=nb::none(),nb::arg("symbols")=nb::none(),
      "将源数据集的 MKP 载荷与普通表合入目标数据集。");
    module.def("compact", [](const fs::path& root,std::optional<uint64_t> max_file_size,nb::object before) {
        mktpack::CompactOptions options;
        if(max_file_size)options.max_file_size=*max_file_size;
        if(!before.is_none())options.before=timestamp(before,INT64_MAX);
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::compact(root,options);
        }
        return python_value(result);
    },nb::arg("root"),nb::kw_only(),nb::arg("max_file_size")=nb::none(),nb::arg("before")=nb::none(),
      "整理热卷并封存到冷卷。max_file_size 仅限制冷卷。");
    module.def("check", [](const fs::path& root) {
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::check_dataset(root);
        }
        return python_value(result);
    },nb::arg("root"),"检查数据集索引与载荷完整性。");
    module.def("package", [](const fs::path& source,const fs::path& destination,uint64_t max_file_size,
                             std::optional<std::vector<std::string>> groups,
                             std::optional<std::vector<std::string>> symbols,
                             nb::object start,nb::object end,size_t jobs) {
        mktpack::PackageOptions options;
        options.max_file_size=max_file_size;
        if(groups)options.groups=std::move(*groups);
        if(symbols)options.symbols=std::move(*symbols);
        options.start=timestamp(start,INT64_MIN);
        options.end=timestamp(end,INT64_MAX);
        options.jobs=jobs;
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::package(source,destination,options);
        }
        return python_value(result);
    },nb::arg("source"),nb::arg("destination"),nb::kw_only(),
      nb::arg("max_file_size")=mktpack::default_max_file_size,nb::arg("groups")=nb::none(),nb::arg("symbols")=nb::none(),
      nb::arg("start")=nb::none(),nb::arg("end")=nb::none(),nb::arg("jobs")=4,
      "将数据集打包为 SQLite 分卷。max_file_size 仅限制 mkt.data.N。");
#ifdef MKTPACK_WITH_PORT
    module.def("merge_zips", [](const fs::path& target,const std::vector<fs::path>& zip_paths,
                                std::optional<std::vector<std::string>> groups,
                                std::optional<std::vector<std::string>> symbols,
                                std::string target_version) {
        mktpack::update::Options options;
        if(groups)options.merge.groups=std::move(*groups);
        if(symbols)options.merge.symbols=std::move(*symbols);
        options.target_version=std::move(target_version);
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::update::merge_zips(target,zip_paths,options);
        }
        return python_value(result);
    },nb::arg("target"),nb::arg("paths"),nb::kw_only(),
      nb::arg("groups")=nb::none(),nb::arg("symbols")=nb::none(),nb::arg("target_version")="",
      "通过一个或多个本地发布 ZIP 按版本链升级目标数据集。");
    module.def("merge_remote", [](const fs::path& target,const std::string& url,
                                  std::optional<std::vector<std::string>> groups,
                                  std::optional<std::vector<std::string>> symbols,
                                  std::string target_version) {
        mktpack::update::Options options;
        if(groups)options.merge.groups=std::move(*groups);
        if(symbols)options.merge.symbols=std::move(*symbols);
        options.target_version=std::move(target_version);
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=mktpack::update::merge_remote(target,url,options);
        }
        return python_value(result);
    },nb::arg("target"),nb::arg("url"),nb::kw_only(),
      nb::arg("groups")=nb::none(),nb::arg("symbols")=nb::none(),nb::arg("target_version")="",
      "通过远端 manifest.json 文件地址按版本链流式下载并升级目标数据集。");
    auto import_ctp=[](bool option,const fs::path& root,const fs::path& mirror,
                                      std::string start,std::string end,
                                      std::optional<std::vector<std::string>> symbols,
                                      size_t jobs,size_t readers,std::optional<fs::path> profile,
                                      std::optional<std::vector<std::string>> products) {
        mktpack::ctp_futures::Options options;
        options.root=root;
        options.mirror=mirror;
        options.start=std::move(start);
        options.end=std::move(end);
        if(symbols)options.symbols=std::move(*symbols);
        if (products) options.products=std::move(*products);
        options.jobs=jobs;
        options.readers=readers;
        if(profile)options.profile=std::move(*profile);
        mktpack::Json result;
        {
            nb::gil_scoped_release release;
            result=option?mktpack::ctp_options::import_ticks(options):mktpack::ctp_futures::import_ticks(options);
        }
        return python_value(result);
    };
    module.def("import_ctp_ticks", [import_ctp](const fs::path& root,const fs::path& mirror,
               std::string start,std::string end,std::optional<std::vector<std::string>> symbols,
               size_t jobs,size_t readers,std::optional<fs::path> profile) {
        return import_ctp(false,root,mirror,std::move(start),std::move(end),std::move(symbols),jobs,readers,profile,std::nullopt);
    },nb::arg("root"),nb::arg("mirror"),nb::kw_only(),
      nb::arg("start")="",nb::arg("end")="",nb::arg("symbols")=nb::none(),
      nb::arg("jobs")=16,nb::arg("readers")=1,nb::arg("profile")=nb::none(),
      "导入国内期货镜像目录中的完整 CTP tick ZIP。");
    module.def("import_ctp_options", [import_ctp](const fs::path& root,const fs::path& mirror,
               std::string start,std::string end,std::optional<std::vector<std::string>> symbols,
               size_t jobs,size_t readers,std::optional<fs::path> profile,std::optional<std::vector<std::string>> products) {
        return import_ctp(true,root,mirror,std::move(start),std::move(end),std::move(symbols),jobs,readers,profile,std::move(products));
    },nb::arg("root"),nb::arg("mirror"),nb::kw_only(),
      nb::arg("start")="",nb::arg("end")="",nb::arg("symbols")=nb::none(),
      nb::arg("jobs")=16,nb::arg("readers")=1,nb::arg("profile")=nb::none(),
      nb::arg("products")=nb::none(),"按品种导入股指和 ETF 期权 Tick。");
    module.def("download_binance", [](const fs::path& root,
                                      std::optional<std::vector<std::string>> symbols,
                                      std::optional<std::vector<std::string>> groups,
                                      nb::object start,nb::object end,
                                      size_t jobs,std::optional<fs::path> cache,bool full,bool lossy_taker) {
        mktpack::binance::Options options;
        options.root=root;
        if(symbols)options.symbols=std::move(*symbols);
        if(groups)options.groups=std::move(*groups);
        options.start=timestamp(start,mktpack::binance::timestamp("2024-01-01"));
        const auto today_ms=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()).time_since_epoch()).count();
        options.end=timestamp(end,today_ms);
        options.jobs=jobs;
        if(cache)options.cache=std::move(*cache);
        options.full=full;
        options.lossy_taker=lossy_taker;
        nb::gil_scoped_release release;
        mktpack::binance::download(options);
    },nb::arg("root"),nb::kw_only(),nb::arg("symbols")=nb::none(),nb::arg("groups")=nb::none(),
      nb::arg("start")="2024-01-01",nb::arg("end")=nb::none(),nb::arg("jobs")=4,
      nb::arg("cache")=nb::none(),nb::arg("full")=false,nb::arg("lossy_taker")=false,
      "下载币安 USDT UM 永续行情、OI、资金费率或交易所信息。");
#endif
}
