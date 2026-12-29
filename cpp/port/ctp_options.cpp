#include "ctp_options.hpp"
#include <cmath>
#include <stdexcept>

namespace mktpack::ctp_options {
// 仅当数值接近更短的十进制数且至少能去掉三位时消除浮点尾差。
DecimalInteger normalize(DecimalInteger value) {
    const auto tolerance=std::abs(double(value.value))*1e-14;
    if (value.decimals<3 || tolerance<1) return value;
    int64_t divisor=1000;
    int digits=3;
    while (divisor/2<=tolerance && digits<value.decimals) {
        divisor*=10;
        ++digits;
    }
    const auto remainder=std::remainder(double(value.value%divisor),double(divisor));
    if (std::abs(remainder)>tolerance) return value;
    value.value=(static_cast<__int128>(value.value)-int64_t(remainder))/divisor;
    value.decimals-=digits;
    while (value.decimals && value.value%10==0) {
        value.value/=10;
        --value.decimals;
    }
    return value;
}

// 稳定排序后，要求合约全天跨多个时刻、所有字段均成对相同。
bool repeated_batch(const Table& table) {
    const auto& times=table.columns.at("time");
    if (times.size()%2 || times.front()==times.back() || times[0]!=times[1]) return false;
    for (const auto& [name,values]:table.columns)
        for (size_t i=0;i<values.size();i+=2)
            if (values[i]!=values[i+1]) return false;
    return true;
}

bool supported(std::string_view product) {
    return product=="IO" || product=="HO" || product=="MO" || product=="510500" || product=="159922";
}

std::string symbol(std::string_view product,std::string_view id) {
    if (product.size()==6) {
        if (id.size()==8 && id.find_first_not_of("0123456789")==id.npos) return std::string(id);
    } else {
        // 中金所旧镜像省略了行权方向两侧的连字符。
        std::string code(id);
        std::erase(code,'-');
        if (code.starts_with(product) && code.size()>7 && (code[6]=='C' || code[6]=='P') &&
            code.find_first_not_of("0123456789",2)==6 && code.find_first_not_of("0123456789",7)==code.npos)
            return code.substr(0,6)+"-"+code[6]+"-"+code.substr(7);
    }
    throw std::runtime_error("无效期权合约代码："+std::string(id));
}
}
