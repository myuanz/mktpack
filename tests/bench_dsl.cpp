#include "dsl_exec.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace mktpack::dsl;
using I=std::int64_t;
using U=std::uint64_t;
using W=__int128;
using Rows=std::vector<I>;
using Data=std::vector<Rows>;
enum class Case { direct, delta, ohlc, ctp, book };
constexpr ValueType integer{ValueKind::Integer};
constexpr ValueType real2{ValueKind::Real,2}, real3{ValueKind::Real,3};
using Clock=std::chrono::steady_clock;

I signed_bits(U v) { return std::bit_cast<I>(v); }

struct Setup {
    std::string_view name, code;
    std::vector<InputColumn> schema;
    Data data;
};

Setup fixture(Case c, std::size_t rows, I multiplier) {
    Setup s;
    switch (c) {
        case Case::direct: s={"direct", "x { return x }", {{"x",integer}}, {}}; break;
        case Case::delta: s={"delta", "x { return x-x' }", {{"x",integer}}, {}}; break;
        case Case::ohlc:
            s={"ohlc", "x { return x-max(open,close) }",
               {{"x",real2},{"open",real2},{"close",real2}}, {}};
            break;
        case Case::ctp:
            s={"ctp", "x { return (x-x')-trunc(price*(volume-volume')*@k,2) }",
               {{"x",real2},{"price",real3},{"volume",integer}}, {}};
            break;
        case Case::book:
            s={"book", R"(
                keys = [p1,p2,p3,p4,p5]
                sizes = [q1,q2,q3,q4,q5]
                x { return x-get(sizes',find_nonzero(keys',key),0) }
            )", {{"x",integer},{"key",real2}}, {}};
            for (int i=0; i<5; ++i) s.schema.push_back({"p"+std::to_string(i+1),real2});
            for (int i=0; i<5; ++i) s.schema.push_back({"q"+std::to_string(i+1),integer});
            break;
    }
    s.data.assign(s.schema.size(),Rows(rows));
    auto& d=s.data;
    U state=5009341;
    auto next=[&]{state^=state<<13; state^=state>>7; state^=state<<17; return state;};
    for (std::size_t i=0; i<rows; ++i) {
        switch (c) {
            case Case::direct:
            case Case::delta: d[0][i]=i ? d[0][i-1]+I(next()%10) : 1000; break;
            case Case::ohlc: {
                const I base=430000+I(i/200);
                d[1][i]=base+I(next()%51);
                d[2][i]=base+I(next()%51);
                d[0][i]=std::max(d[1][i],d[2][i])+I(next()%13);
                break;
            }
            case Case::ctp: {
                I dv=I(next()%11);
                d[1][i]=4025103+I(next()%101);
                d[2][i]=(i ? d[2][i-1] : 0)+dv;
                d[0][i]=(i ? d[0][i-1] : 0)+d[1][i]*dv*multiplier/10+I(next()%151)-75;
                break;
            }
            case Case::book: {
                const I base=402500+I(i/80);
                for (std::size_t j=0;j<5;++j) {
                    d[2+j][i]=base-I(2*j);
                    d[7+j][i]=1+I(next()%200);
                }
                if (!i || i%17==0) d[1][i]=0;
                else if (i%31==0) d[1][i]=base+100;
                else d[1][i]=d[2+next()%5][i-1];
                d[0][i]=1+I(next()%210);
                break;
            }
        }
    }
    return s;
}

template<Case c>
I prediction(const Data& d, std::size_t i, I multiplier) {
    if constexpr (c==Case::ohlc) return std::max(d[1][i],d[2][i]);
    if constexpr (c==Case::ctp) {
        return I((W(d[1][i])*(W(d[2][i])-d[2][i-1])*multiplier)/10);
    }
    if constexpr (c==Case::book) {
        if (d[1][i]) for (std::size_t j=0;j<5;++j)
            if (d[2+j][i-1]==d[1][i]) return d[7+j][i-1];
    }
    return 0;
}

template<Case c, bool decode>
[[gnu::noinline]] void native(const Data& d, const Rows& input, Rows& output, I multiplier) {
    if constexpr (c==Case::direct) {
        std::copy(input.begin(),input.end(),output.begin());
    } else {
        constexpr std::size_t start=c==Case::ohlc ? 0 : 1;
        if constexpr (start) output[0]=input[0];
        auto a=input.data();
        auto b=output.data();
        for (std::size_t i=start;i<input.size();++i) {
            U p=U(prediction<c>(d,i,multiplier));
            if constexpr (c==Case::delta || c==Case::ctp)
                p+=U((decode ? b : a)[i-1]);
            b[i]=signed_bits(decode ? U(a[i])+p : U(a[i])-p);
        }
    }
}

template<class F>
double measure(F&& f, Rows& output, std::size_t passes) {
    const auto t=Clock::now();
    for (std::size_t pass=0;pass<passes;++pass) {
        f();
        asm volatile("" : : "g"(output.data()) : "memory");
    }
    const auto elapsed=std::chrono::duration<double,std::nano>(Clock::now()-t).count();
    return elapsed/static_cast<double>(passes*output.size());
}

template<Case c>
void run(std::size_t rows, std::size_t passes, std::size_t trials, I multiplier) {
    auto s=fixture(c,rows,multiplier);
    auto ir=compile(parse("edition!(2026)\n" + std::string(s.code)),s.schema);
    auto plan=NumericPlan(ir,0);
    auto& src=s.data.front();
    const auto start=plan.path().lookback;
    BlockParameters params;
    if constexpr (c==Case::ctp) params.emplace(plan.path().parameters.at(0),multiplier);

    Rows native_residual(rows), vm_residual(rows), native_output(rows), vm_output(rows);
    const ColumnReader read_encode=[&](ColumnId col,std::size_t i){return s.data[col][i];};
    const ColumnReader read_decode=[&](ColumnId col,std::size_t i){return col ? s.data[col][i] : vm_output[i];};
    const auto vm_encode=[&] {
        std::copy_n(src.begin(),start,vm_residual.begin());
        for (std::size_t i=start;i<rows;++i) vm_residual[i]=plan.encode(src[i],i,read_encode,params);
    };
    const auto vm_decode=[&] {
        std::copy_n(native_residual.begin(),start,vm_output.begin());
        for (std::size_t i=start;i<rows;++i) vm_output[i]=plan.decode(native_residual[i],i,read_decode,params);
    };
    const auto native_encode=[&] {native<c,false>(s.data,src,native_residual,multiplier);};
    const auto native_decode=[&] {native<c,true>(s.data,native_residual,native_output,multiplier);};
    native_encode(); native_decode(); vm_encode(); vm_decode();
    if (native_residual!=vm_residual || native_output!=src || vm_output!=src)
        throw std::runtime_error(std::string(s.name)+" 的残差或恢复值不一致");

    for (const bool decode : {false,true}) {
        std::vector<double> vm,nat;
        const auto bench_vm=[&]{return decode ? measure(vm_decode,vm_output,passes) :
                                               measure(vm_encode,vm_residual,passes);};
        const auto bench_native=[&]{return decode ? measure(native_decode,native_output,passes) :
                                                   measure(native_encode,native_residual,passes);};
        for (std::size_t i=0;i<trials;++i) {
            if (i%2==0) {vm.push_back(bench_vm()); nat.push_back(bench_native());}
            else {nat.push_back(bench_native()); vm.push_back(bench_vm());}
        }
        std::sort(vm.begin(),vm.end());
        std::sort(nat.begin(),nat.end());
        std::cout<<s.name<<','<<(decode?"decode":"encode")<<','<<rows<<','
                 <<vm[trials/2]<<','<<nat[trials/2]<<','
                 <<vm.front()<<','<<vm.back()<<','<<nat.front()<<','<<nat.back()<<'\n';
    }
}
}
int main(int argc,char** argv) {
    // 乘数从运行时传入，手写基线也不能在编译时折叠乘除。
    if (argc!=2) return 1;
    const I multiplier=std::stoll(argv[1]);
    constexpr std::size_t trials=7;
    std::cout<<"case,direction,rows,vm_ns,native_ns,vm_min,vm_max,native_min,native_max\n"
             <<std::fixed<<std::setprecision(3);
    for (const auto& [size,repeats] : std::array{std::pair{8192U,96U},std::pair{262144U,8U}}) {
        run<Case::direct>(size,repeats,trials,multiplier);
        run<Case::delta>(size,repeats,trials,multiplier);
        run<Case::ohlc>(size,repeats,trials,multiplier);
        run<Case::ctp>(size,repeats,trials,multiplier);
        run<Case::book>(size,repeats,trials,multiplier);
    }
}
