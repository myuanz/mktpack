#pragma once
#include <mktpack/core.hpp>

namespace mktpack::ctp_futures {
struct Options {
    std::filesystem::path root, mirror;
    std::filesystem::path profile;
    std::vector<std::string> symbols;
    std::vector<std::string> products;
    std::string start, end;
    size_t jobs=16;
    size_t readers=1;
};

Json import_ticks(const Options& options);
}

namespace mktpack::ctp_options {
using Options=ctp_futures::Options;
Json import_ticks(const Options& options);
}
