#include "column_codec.hpp"

#include <algorithm>
#include <set>

namespace mktpack::detail {
namespace {
using Values=std::vector<int64_t>;
using Wide=__int128;
using Names=std::vector<std::string>;

Wide power10(int scale) {
    Wide value=1;
    while (scale-->0) value*=10;
    return value;
}

enum class Transform { constant, direct, changes, delta, reference, quantity, amount };

Transform transform(const std::string& kind) {
    if (kind=="constant") return Transform::constant;
    if (kind=="direct") return Transform::direct;
    if (kind=="changes") return Transform::changes;
    if (kind=="delta") return Transform::delta;
    if (kind=="reference") return Transform::reference;
    if (kind=="level_quantity") return Transform::quantity;
    if (kind=="trade_value") return Transform::amount;
    throw std::runtime_error("未知列变换："+kind);
}

struct Model {
    Transform kind;
    const Values* self;
    const Values* price=nullptr;
    const Values* volume=nullptr;
    std::vector<const Values*> prices,quantities;
    int64_t multiplier=1;
    Wide numerator=1,denominator=1;

    // 调用方单独保存首行，后续行共享同一预测公式
    bool predict(size_t row,Wide& value) const {
        switch (kind) {
        case Transform::delta: value=(*self)[row-1]; return true;
        case Transform::reference: value=(*price)[row]; return true;
        case Transform::quantity: {
            const auto current=(*price)[row];
            if (current) for (size_t j=0;j<prices.size();++j) {
                if ((*prices[j])[row-1]==current) {
                    value=(*quantities[j])[row-1];
                    return true;
                }
            }
            value=0;
            return true;
        }
        case Transform::amount: {
            const Wide diff=Wide((*volume)[row])-(*volume)[row-1];
            Wide amount;
            if (__builtin_mul_overflow(diff,Wide((*price)[row]),&amount) ||
                __builtin_mul_overflow(amount,Wide(multiplier),&amount) ||
                __builtin_mul_overflow(amount,numerator,&amount)) return false;
            return !__builtin_add_overflow(Wide((*self)[row-1]),amount/denominator,&value);
        }
        default: value=0; return true;
        }
    }
};

Model model_for(const std::string& name,const Json& descriptor,const Columns& columns,const Json& schema) {
    Model model{transform(descriptor.at("transform")), &columns.at(name)};
    if (!descriptor.contains("prediction")) return model;
    const auto& pred=descriptor.at("prediction");
    if (model.kind==Transform::reference) {
        const auto ref=pred.at("column").get<std::string>();
        check(schema.at(ref).value("scale",0)==schema.at(name).value("scale",0),"参照列小数尺度不一致");
        model.price=&columns.at(ref);
    } else if (model.kind==Transform::quantity) {
        model.price=&columns.at(pred.at("price").get<std::string>());
        for (const auto& s:pred.at("prices")) model.prices.push_back(&columns.at(s.get<std::string>()));
        for (const auto& s:pred.at("quantities")) model.quantities.push_back(&columns.at(s.get<std::string>()));
        check(model.prices.size()==model.quantities.size(),"预测档位数量不一致");
    } else if (model.kind==Transform::amount) {
        const auto price=pred.at("price").get<std::string>(),volume=pred.at("volume").get<std::string>();
        model.price=&columns.at(price);
        model.volume=&columns.at(volume);
        model.multiplier=pred.value("multiplier",int64_t(1));
        const int scale=schema.at(name).value("scale",0)-schema.at(price).value("scale",0)-schema.at(volume).value("scale",0);
        model.numerator=power10(std::max(0,scale));
        model.denominator=power10(std::max(0,-scale));
    }
    return model;
}

Names dependencies(const Json& d,bool include_previous) {
    const auto kind=transform(d.at("transform"));
    Names deps;
    if (kind==Transform::reference || kind==Transform::amount || kind==Transform::quantity) {
        const auto& pred=d.at("prediction");
        if (kind==Transform::reference) deps.push_back(pred.at("column"));
        if (kind==Transform::amount) deps={pred.at("price"),pred.at("volume")};
        if (kind==Transform::quantity) {
            deps.push_back(pred.at("price"));
            if (include_previous) {
                for (const auto& s:pred.at("prices")) deps.push_back(s.get<std::string>());
                for (const auto& s:pred.at("quantities")) deps.push_back(s.get<std::string>());
            }
        }
    }
    return deps;
}
}

Table decode_block(ByteSpan bytes,const Json& header,size_t offset,const Names* requested) {
    const size_t rows=header.at("rows");
    struct Column {const Json& descriptor; size_t offset;};
    std::map<std::string,Column> available;
    for (const auto& descriptor:header.at("columns")) {
        const std::string name=descriptor.at("name");
        available.emplace(name,Column{descriptor,offset});
        const size_t size=descriptor.at("size");
        check(offset<=bytes.size() && size<=bytes.size()-offset,"载荷截断");
        offset+=size;
    }
    check(offset==bytes.size(),"文件尾有多余字节");
    std::set<std::string> needed;
    auto require=[&](auto&& self,const std::string& name)->void {
        if (!needed.insert(name).second) return;
        for (const auto& dep:dependencies(available.at(name).descriptor,true)) self(self,dep);
    };
    if (requested) { for (const auto& name:*requested) require(require,name); }
    else { for (const auto& [name,column]:available) needed.insert(name); }

    Table table;
    table.metadata=header.at("metadata");
    for (const auto& name:needed) {
        const auto& col=available.at(name);
        const auto& d=col.descriptor;
        auto& spec=table.schema[name];
        spec={{"type",decimal_as_real(d.at("type").get<std::string>())},{"scale",d.value("scale",0)}};
        for (auto k:{"prediction","scale_group"}) if (d.contains(k)) spec[k]=d.at(k);
        auto& values=table.columns[name];
        const int64_t first=d.at("first");
        const auto& tf=d.at("transform").get_ref<const std::string&>();
        if (tf=="constant") {
            values.assign(rows,first);
        } else if (tf=="changes") {
            const size_t changes=d.at("changes");
            check(changes<rows && changes<=SIZE_MAX/2,"变更计数错误");
            const auto* stream=unpack_stream(bytes,col.offset,d,2*changes);
            const int64_t factor=d.at("factor");
            values.resize(rows);
            int64_t current=first;
            size_t previous=0;
            for (size_t i=0;i<2*changes;i+=2) {
                const auto gap=stream[i];
                check(gap && gap<rows-previous,"变更位置错误");
                std::fill_n(values.begin()+previous,gap,current);
                previous+=gap;
                current=checked(Wide(current)+Wide(unzz(stream[i+1]))*factor);
            }
            std::fill(values.begin()+previous,values.end(),current);
        } else {
            const auto* stream=unpack_stream(bytes,col.offset,d,rows);
            const int64_t factor=d.at("factor");
            values.resize(rows);
            if (rows) values.front()=first;
            if (factor==1) {
                for (size_t i=1;i<rows;++i) values[i]=unzz(stream[i]);
            } else {
                for (size_t i=1;i<rows;++i) {
                    if (__builtin_mul_overflow(unzz(stream[i]),factor,&values[i]))
                        throw std::runtime_error("整数溢出");
                }
            }
        }
    }
    struct Restore {Model model; Values* values;};
    std::vector<Restore> single_pass, quantity_pass;
    std::set<std::string> visiting,ordered;
    auto order=[&](auto&& self,const std::string& name)->void {
        if (ordered.contains(name)) return;
        check(visiting.insert(name).second,"列预测循环依赖");
        const auto& d=available.at(name).descriptor;
        for (const auto& dep:dependencies(d,false)) self(self,dep);
        visiting.erase(name);
        ordered.insert(name);
        auto m=model_for(name,d,table.columns,table.schema);
        if (m.kind==Transform::quantity) quantity_pass.push_back({std::move(m),&table.columns.at(name)});
        else if (m.kind!=Transform::constant && m.kind!=Transform::direct && m.kind!=Transform::changes)
            single_pass.push_back({std::move(m),&table.columns.at(name)});
    };
    for (const auto& name:needed) order(order,name);

    // 无列间依赖或仅单向列依赖的列，按依赖顺序逐列处理以便连续访存与向量化。
    for (auto& [m,values_ptr]:single_pass) {
        int64_t* dst=values_ptr->data();
        if (m.kind==Transform::delta) {
            int64_t acc=rows?dst[0]:0;
            for (size_t i=1;i<rows;++i) {
                if (__builtin_add_overflow(acc,dst[i],&acc)) throw std::runtime_error("预测值溢出");
                dst[i]=acc;
            }
        } else if (m.kind==Transform::reference) {
            const int64_t* ref=m.price->data();
            for (size_t i=1;i<rows;++i) {
                if (__builtin_add_overflow(ref[i],dst[i],&dst[i])) throw std::runtime_error("预测值溢出");
            }
        } else if (m.kind==Transform::amount) {
            for (size_t i=1;i<rows;++i) {
                Wide prediction,sum;
                check(m.predict(i,prediction) && !__builtin_add_overflow(prediction,Wide(dst[i]),&sum),"预测值溢出");
                dst[i]=checked(sum);
            }
        }
    }
    // 互相依赖对方上一行的列，按共享组归并后逐行共同推进。
    std::vector<bool> done(quantity_pass.size(),false);
    for (size_t g=0;g<quantity_pass.size();++g) {
        if (done[g]) continue;
        std::vector<Restore*> group_cols{&quantity_pass[g]};
        done[g]=true;
        const auto& base_qs=quantity_pass[g].model.quantities;
        for (size_t k=g+1;k<quantity_pass.size();++k) {
            if (!done[k] && quantity_pass[k].model.quantities==base_qs) {
                group_cols.push_back(&quantity_pass[k]);
                done[k]=true;
            }
        }
        for (size_t i=1;i<rows;++i) {
            for (auto* r:group_cols) {
                Wide prediction,sum;
                auto& dst=*r->values;
                check(r->model.predict(i,prediction) && !__builtin_add_overflow(prediction,Wide(dst[i]),&sum),"预测值溢出");
                dst[i]=checked(sum);
            }
        }
    }
    if (requested) for (const auto& name:needed) {
        if (std::find(requested->begin(),requested->end(),name)==requested->end()) {
            table.columns.erase(name);
            table.schema.erase(name);
        }
    }
    return table;
}
}
