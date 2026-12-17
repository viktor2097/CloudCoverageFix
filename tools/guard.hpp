// Structural matcher for the two volumetric cloud materials. This code only recognizes
// a specific graph. No game shader bytecode or fixed instruction IDs are included.
#pragma once
#include "container.hpp"
#include <algorithm>
#include <charconv>
#include <map>
#include <string>
#include <vector>

namespace ccf {
namespace detail {
using std::string;

inline bool take(View &s, View prefix) noexcept {
    if (s.substr(0,prefix.size())!=prefix) return false;
    s.remove_prefix(prefix.size());
    return true;
}
inline bool number(View &s, u32 &v) noexcept {
    if (s.empty()) return false;
    const auto rc=std::from_chars(s.data(),s.data()+s.size(),v);
    if (rc.ec!=std::errc{} || v>65535) return false;
    s.remove_prefix(static_cast<std::size_t>(rc.ptr-s.data()));
    return true;
}
inline bool reg(View &s, u32 &v) noexcept {return take(s,"%") && number(s,v) && v>0;}
inline View trim(View s) noexcept {
    while (!s.empty() && (s.back()==' ' || s.back()=='\t' || s.back()=='\r')) s.remove_suffix(1);
    while (!s.empty() && (s.front()==' ' || s.front()=='\t')) s.remove_prefix(1);
    return s;
}

enum class Op {
    Unknown, Add, Sub, Mul, Div, Scale, Negate, Base, Saturate,
    Binding, Material, Load, Component
};
struct Node {
    Op op=Op::Unknown;
    u32 a=0,b=0;
    bool fast=false;
};
inline Node decode(View s,Pass pass,bool paired) {
    u32 a=0,b=0;
    for (const auto &entry : {std::pair<View,Op>{"fadd ",Op::Add},{"fsub ",Op::Sub},
                              {"fmul ",Op::Mul},{"fdiv ",Op::Div}}) {
        if (!take(s,entry.first)) continue;
        const bool fast=take(s,"fast ");
        if (!take(s,"float ")) return {};
        if (entry.second==Op::Sub) {
            if (take(s,"-0.000000e+00, ") && reg(s,a) && s.empty()) return {Op::Negate,a};
            if (take(s,"-1.000000e+00, ") && reg(s,a) && s.empty()) return {Op::Base,a};
        }
        if (entry.second==Op::Mul && take(s,"-1.500000e+00, ") && reg(s,a) && s.empty())
            return {Op::Scale,a};
        if (!reg(s,a) || !take(s,", ")) return {};
        if (entry.second==Op::Mul && s=="-1.500000e+00") return {Op::Scale,a};
        if (reg(s,b) && s.empty()) return {entry.second,a,b,fast};
        return {};
    }
    if (take(s,"call float @dx.op.unary.f32(i32 7, float ") && reg(s,a) && s==")")
        return {Op::Saturate,a};
    if (take(s,"extractvalue %dx.types.CBufRet.f32 ") && reg(s,a) &&
        take(s,", ") && number(s,b) && s.empty()) return {Op::Component,a,b};
    if (take(s,"call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ") &&
        reg(s,a) && take(s,", i32 ") && number(s,b) && s==")") return {Op::Load,a,b};
    if (take(s,"call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ") &&
        reg(s,a) && s==(paired ? ", %dx.types.ResourceProperties { i32 13, i32 924 })" :
                                 ", %dx.types.ResourceProperties { i32 13, i32 844 })")) return {Op::Material,a};
    if (take(s,"call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")) {
        const View expected = pass==Pass::Sky ?
            "4, i32 4, i32 0, i8 2 }, i32 4, i1 false)" :
            pass==Pass::SkyPixel ? "3, i32 3, i32 0, i8 2 }, i32 3, i1 false)" :
            "2, i32 2, i32 0, i8 2 }, i32 2, i1 false)";
        if (s==expected) return {Op::Binding};
    }
    return {};
}

struct Definition {
    Node node;
    std::size_t start=0,len=0;
    unsigned uses=0;
    bool defined=false;
};

class Graph {
    bool paired=false;
    std::vector<Definition> defs{1};
    Definition &slot(u32 i) {
        if (i>=defs.size()) defs.resize(i+1);
        return defs[i];
    }
    const Node &node(u32 i) const {
        return defs[i<defs.size()?i:0].node;
    }
    // A material scalar comes from a two-component linear interpolation.
    // The xy pair of material vector 3 and the zw pair of vector 26 share a
    // blend factor for each pair of cloud layers in the ray marcher.
    int coverage_layer(u32 id,u32 &blend) const {
        const Node &sum=node(id);
        if (sum.op!=Op::Add) return 0;
        u32 product=sum.a, last=sum.b;
        if (node(product).op!=Op::Mul) std::swap(product,last);
        const Node &mul=node(product), &second=node(last);
        if (mul.op!=Op::Mul || second.op!=Op::Component) return 0;
        u32 diff=mul.a; blend=mul.b;
        if (node(diff).op!=Op::Sub || node(diff).b!=last) std::swap(diff,blend);
        const Node &sub=node(diff);
        if (sub.op!=Op::Sub || sub.b!=last || node(blend).op!=Op::Mul) return 0;
        const Node &first=node(sub.a);
        if (first.op!=Op::Component || first.a!=second.a || second.b!=first.b+1) return 0;
        const Node &load=node(first.a);
        if (load.op!=Op::Load || node(load.a).op!=Op::Material ||
            node(node(load.a).a).op!=Op::Binding) return 0;
        if (load.b==3 && first.b==0) return 1;
        if (load.b==26 && first.b==2) return 2;
        return 0;
    }
    // The numerator must add two terms to (-1 - product). An unrelated
    // divide or a future engine-side guard must never be treated as this bug.
    bool numerator(u32 id,u32 product) const {
        const Node &outer=node(id);
        if (outer.op!=Op::Add) return false;
        for (u32 j : {outer.a,outer.b}) {
            if (node(j).op!=Op::Add) continue;
            for (u32 k : {node(j).a,node(j).b}) {
                if (node(k).op==Op::Base && node(k).a==product) return true;
            }
        }
        return false;
    }
public:
    bool parse(View ir,Pass pass) {
        if (ir.empty() || ir.size()>4*1024*1024 || ir.find("%hasCoverage")!=View::npos ||
            ir.find("%safeWidth")!=View::npos || ir.find("%ratio")!=View::npos) return false;
        const auto fn=(pass==Pass::Sky ? "define void @MainCS() {" : "define void @MainPS() {");
        const auto begin=ir.find(fn);
        paired=ir.find("%UniformBufferConstants_Material = type { [55 x <4 x float>]")!=View::npos;
        if (begin==View::npos || ir.find("define void @")!=begin ||
            ir.find("define void @",begin+1)!=View::npos ||
            ir.find("UniformBufferConstants_RenderVolumetricCloudParameters = type {")==View::npos ||
            (!paired && ir.find("%UniformBufferConstants_Material = type { [50 x <4 x float>]")==View::npos))
            return false;
        for (std::size_t off=begin;off<ir.size();) {
            auto end=ir.find('\n',off);
            if (end==View::npos) end=ir.size();
            View line=ir.substr(off,end-off);
            line=trim(line.substr(0,line.find(';')));
            if (line=="}") return true;
            u32 id=0;
            View rhs=line;
            if (reg(rhs,id) && take(rhs," = ")) {
                auto &d=slot(id);
                if (d.defined) return false;
                d.node=decode(rhs,pass,paired);
                d.start=static_cast<std::size_t>(line.data()-ir.data());d.len=line.size();
                d.defined=true;
            } else rhs=line;
            // Count explicit SSA uses, including those in instructions we do
            // not interpret. The quotient must feed the single saturate only.
            while (!rhs.empty()) {
                auto pos=rhs.find('%');
                if (pos==View::npos) break;
                rhs.remove_prefix(pos+1);
                if (number(rhs,id) && id) ++slot(id).uses;
            }
            off=end+1;
        }
        return false;
    }
    bool rewrite(string &ir,Pass pass) const {
        std::map<u32,unsigned> pairs;
        std::vector<u32> quotients;
        unsigned products=0;
        for (u32 i=1;i<defs.size();++i) {
            const Node &sat=node(i);
            if (sat.op==Op::Scale) ++products;
            if (sat.op!=Op::Saturate) continue;
            const Node &div=node(sat.a);
            if (div.op!=Op::Div || node(div.b).op!=Op::Negate) continue;
            const u32 prod=node(div.b).a;
            if (node(prod).op!=Op::Scale) continue;
            if (defs[sat.a].uses!=1 || defs[div.b].uses!=1 || defs[prod].uses!=2 ||
                !numerator(div.a,prod)) return false;
            u32 factor=0;
            const int layer=coverage_layer(node(prod).a,factor);
            if (!layer || (pairs[factor]&layer)) return false;
            pairs[factor]|=layer;
            quotients.push_back(sat.a);
        }
        // A ray can take samples from each of the two layers. The single-layer
        // material still samples both at its initial step, except for shadows.
        if (products!=quotients.size()) return false;
        if (pass==Pass::Shadow) {
            if (products!=(paired?2u:1u)) return false;
        } else if (pass==Pass::Sky) {
            if (paired ? (products<6 || products>12 || (products&1)) :
                         (products<4 || products>7)) return false;
        } else if (paired ? (products!=6 && products!=10) :
                            (products!=4 && products!=6)) return false;
        unsigned both=0;
        for (const auto &pair:pairs) {
            if (pair.second==3) ++both;
            else if (paired || pair.second!=1) return false;
        }
        if (!paired && both!=(pass==Pass::Shadow?0u:1u)) return false;

        // Work from the last definition to the first, so recorded offsets remain valid.
        std::sort(quotients.begin(),quotients.end(),[&](u32 a,u32 b){return defs[a].start>defs[b].start;});
        for (const u32 q:quotients) {
            const auto &def=defs[q];
            const Node &div=def.node;
            const u32 cov=node(node(div.b).a).a;
            const auto num=[](u32 n){return "%"+std::to_string(n);};
            const auto suffix=std::to_string(q);
            const string on="%hasCoverage"+suffix, safe="%safeWidth"+suffix, ratio="%ratio"+suffix;
            // Do not divide by zero, even on a GPU that evaluates both arms.
            // Retain the game's exact numerator and divisor when the layer is present.
            const string fixed=on+" = fcmp ogt float "+num(cov)+", 0.000000e+00\n"
                "  "+safe+" = select i1 "+on+", float "+num(div.b)+", float 1.000000e+00\n"
                "  "+ratio+" = fdiv "+(div.fast?"fast ":"")+"float "+num(div.a)+", "+safe+"\n"
                "  "+num(q)+" = select i1 "+on+", float "+ratio+", float 0.000000e+00";
            ir.replace(def.start,def.len,fixed);
        }
        return true;
    }
};
} // namespace detail
inline bool apply_guard(std::string &ir,Pass pass) {
    detail::Graph graph;
    return graph.parse(ir,pass) && graph.rewrite(ir,pass);
}
} // namespace ccf
