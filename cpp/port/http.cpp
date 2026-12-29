#include <mktpack/binance.hpp>
#include <mktpack/update.hpp>
#include <httplib.h>
#include <mbedtls/error.h>
#include <mbedtls/sha256.h>
#include <cstdio>
#include <sstream>
#include <limits>
#include <array>
#include <fstream>
#include <stdexcept>
#include <chrono>
#include <map>
#include <memory>
#include <thread>

namespace mktpack::binance {
std::string http_get(const std::string& url) {
    const auto scheme=url.find("://");
    if(scheme==std::string::npos) throw std::runtime_error("HTTP 地址缺少协议");
    const auto split=url.find('/',scheme+3);
    const auto origin=url.substr(0,split);
    const auto path=split==std::string::npos?std::string("/"):url.substr(split);
    thread_local std::map<std::string,std::unique_ptr<httplib::Client>> clients;
    auto& client=clients[origin];
    httplib::Result response;
    for(int attempt=0;attempt<5;++attempt) {
        if(!client) {
            client=std::make_unique<httplib::Client>(origin);
            client->set_path_encode(false);
            client->set_connection_timeout(30);
            client->set_read_timeout(60);
            client->set_follow_location(true);
            client->set_keep_alive(true);
        }
        response=client->Get(path);
        if(response && response->status==200) return response->body;
        const bool retry=!response || response->status==408 || response->status==429 || (response->status>=500 && response->status<600);
        client.reset();
        if(!retry || attempt==4) break;
        std::this_thread::sleep_for(std::chrono::seconds(1 << attempt));
    }
    if(!response) {
        std::string message="HTTP 请求失败："+httplib::to_string(response.error());
        if(response.ssl_backend_error()) {
            char detail[256]{};
            mbedtls_strerror(-static_cast<int>(response.ssl_backend_error()),detail,sizeof(detail));
            message+="（"+std::string(detail)+"）";
        }
        throw std::runtime_error(message+" "+url.substr(0,url.find_first_of("?#")));
    }
    throw std::runtime_error("HTTP 返回状态 "+std::to_string(response->status)+" "+url.substr(0,url.find_first_of("?#")));
}
}

namespace mktpack::update {
std::string http_download(const std::string& url,
                          const std::filesystem::path& destination,
                          const std::function<void(uint64_t, uint64_t)>& progress,
                          const std::string& expected_sha256) {
    const auto scheme=url.find("://");
    if(scheme==std::string::npos) throw std::runtime_error("HTTP 地址缺少协议");
    const auto split=url.find('/',scheme+3);
    const auto origin=url.substr(0,split);
    const auto path=split==std::string::npos?std::string("/"):url.substr(split,url.find('#')-split);
    namespace fs=std::filesystem;
    if(destination.has_parent_path()) fs::create_directories(destination.parent_path());
    auto state=destination;
    state+=".validator";
    std::string validator;
    std::getline(std::ifstream(state),validator);
    const auto sha_tag="sha256:"+expected_sha256;
    const bool by_hash=!expected_sha256.empty();
    uint64_t downloaded=0;
    if(fs::exists(destination) && (by_hash ? validator==sha_tag :
            !validator.empty() && !validator.starts_with("sha256:"))) {
        downloaded=fs::file_size(destination);
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha,0);
    if(downloaded) {
        std::ifstream prefix(destination,std::ios::binary);
        std::array<char,65536> buf;
        while(prefix.read(buf.data(),buf.size()) || prefix.gcount())
            mbedtls_sha256_update(&sha,reinterpret_cast<const unsigned char*>(buf.data()),prefix.gcount());
        if(!prefix.eof()) throw std::runtime_error("无法读取断点文件："+destination.string());
    }

    httplib::Result response;
    for(int attempt=0;attempt<5;++attempt) {
        httplib::Client client(origin);
        client.set_path_encode(false);
        client.set_connection_timeout(30);
        client.set_read_timeout(300);
        client.set_follow_location(true);
        client.set_decompress(false);
        client.set_payload_max_length(std::numeric_limits<size_t>::max());

        httplib::Headers headers{{"Accept-Encoding","identity"}};
        if(downloaded && !validator.empty()) {
            headers.emplace("Range","bytes="+std::to_string(downloaded)+"-");
            if(!by_hash) headers.emplace("If-Range",validator);
        }
        std::ofstream out;
        uint64_t total=0;
        bool restart=false;
        response=client.Get(path,headers,
            [&](const httplib::Response& res) {
                auto tag=res.get_header_value("ETag");
                if(tag.empty() || tag.starts_with("W/")) tag=res.get_header_value("Last-Modified");
                if(res.status==206) {
                    std::istringstream range(res.get_header_value("Content-Range"));
                    std::string unit;
                    uint64_t first,last;
                    char dash,slash;
                    if(!headers.count("Range") || !(range>>unit>>first>>dash>>last>>slash>>total) ||
                       unit!="bytes" || dash!='-' || slash!='/' || first!=downloaded ||
                       last<first || last>=total ||
                       (res.has_header("Content-Length") && res.get_header_value_u64("Content-Length")!=last-first+1) ||
                       (!by_hash && !tag.empty() && tag!=validator)) {
                        restart=true;
                        return false;
                    }
                    out.open(destination,std::ios::binary|std::ios::app);
                } else if(res.status==200) {
                    // 服务端忽略 Range 或对象已更换，当前响应本身就是完整文件。
                    downloaded=0;
                    mbedtls_sha256_starts(&sha,0);
                    out.open(destination,std::ios::binary|std::ios::trunc);
                    validator=by_hash?sha_tag:tag;
                    std::ofstream sidecar(state,std::ios::trunc);
                    sidecar<<validator;
                    sidecar.close();
                    if(!sidecar) out.setstate(std::ios::failbit);
                    if(res.has_header("Content-Length"))
                        total=res.get_header_value_u64("Content-Length");
                }
                return bool(out);
            },
            [&](const char* data,size_t len) {
                if(!out.is_open()) return true;
                if(total && len>total-downloaded) { restart=true; return false; }
                if(!out.write(data,static_cast<std::streamsize>(len))) return false;
                mbedtls_sha256_update(&sha,reinterpret_cast<const unsigned char*>(data),len);
                downloaded+=len;
                if(progress) progress(downloaded,total);
                return true;
            });
        if(out.is_open()) out.close();
        if(!out) throw std::runtime_error("下载写入失败："+destination.string());
        if(response && (response->status==200 || response->status==206) &&
           (!total || downloaded==total)) {
            fs::remove(state);
            unsigned char digest[32]{};
            mbedtls_sha256_finish(&sha,digest);
            mbedtls_sha256_free(&sha);
            char buf[65]{};
            for(int i=0;i<32;++i) std::snprintf(buf+i*2,3,"%02x",digest[i]);
            return buf;
        }
        if(restart || (response && response->status==416 && downloaded)) {
            downloaded=0;
            fs::remove(state);
            continue;
        }
        const bool retry=!response || response->status==408 || response->status==429 ||
                         response->status==206 || (response->status>=500 && response->status<600);
        if(!retry || attempt==4) break;
        std::this_thread::sleep_for(std::chrono::seconds(1 << attempt));
    }
    mbedtls_sha256_free(&sha);
    if(!response) {
        std::string message="HTTP 下载失败："+httplib::to_string(response.error());
        if(response.ssl_backend_error()) {
            char detail[256]{};
            mbedtls_strerror(-static_cast<int>(response.ssl_backend_error()),detail,sizeof(detail));
            message+="（"+std::string(detail)+"）";
        }
        throw std::runtime_error(message+" "+url.substr(0,url.find_first_of("?#")));
    }
    throw std::runtime_error("HTTP 返回状态 "+std::to_string(response->status)+" "+url.substr(0,url.find_first_of("?#")));
}
}
