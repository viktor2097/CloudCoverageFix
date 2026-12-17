// Read the DirectX shader container and its pipeline state validation (PSV) table.
// The hash of the program selects the patch. Its interface must also be identical.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace ccf {
using u32 = std::uint32_t;
using View = std::string_view;

enum class Pass : u32 { Shadow=0, SkyPixel=1, Sky=5 };
inline const char *name(Pass p) { return p==Pass::Shadow ? "shadow" : p==Pass::Sky ? "sky compute" : "sky pixel"; }

inline u32 word(View b, std::size_t offset) noexcept {
    u32 v = 0;
    if (offset <= b.size() && b.size()-offset >= 4)
        std::memcpy(&v,b.data()+offset,4);
    return v;
}

struct Container {
    View features, inputs, outputs, psv, code;

    bool read(View data) noexcept {
        *this = {};
        if (data.size()<64 || data.size()>1024*1024 || data.substr(0,4)!="DXBC" ||
            word(data,20)!=1 || word(data,24)!=data.size()) return false;
        const u32 count = word(data,28);
        if (count<4 || count>32 || 32+4*count>data.size()) return false;
        u32 last=32+4*count;
        for (u32 i=0;i<count;++i) {
            const u32 off=word(data,32+4*i);
            if ((off&3) || off<last || off>data.size()-8) return false;
            const auto key=data.substr(off,4);
            const u32 size=word(data,off+4);
            if (size>data.size()-off-8) return false;
            last=off+8+size;
            View *slot=nullptr;
            if      (key=="SFI0") slot=&features;
            else if (key=="ISG1") slot=&inputs;
            else if (key=="OSG1") slot=&outputs;
            else if (key=="PSV0") slot=&psv;
            else if (key=="DXIL") slot=&code;
            // Accept separate reflection, hash and debug name sections. Embedded
            // root signatures, vendor extensions and unfamiliar parts are skipped.
            else if (key=="STAT" || key=="HASH" || key=="ILDN") continue;
            else return false;
            if (!size || !slot->empty()) return false;
            *slot=data.substr(off+8,size);
        }
        if (last!=data.size() || inputs.empty() || outputs.empty() || psv.empty() ||
            code.size()<28 || word(code,4)!=code.size()/4 || (code.size()&3) ||
            code.substr(8,4)!="DXIL") return false;
        const u32 offset=word(code,16);
        const u32 bytes=word(code,20);
        return offset>=16 && offset<=code.size()-12 && bytes>=4 && bytes<=code.size()-8-offset &&
               code.substr(8+offset,4)==View("BC\xc0\xde",4);
    }

    bool same_interface(const Container &b) const noexcept {
        return features==b.features && inputs==b.inputs && outputs==b.outputs && psv==b.psv &&
               word(code,0)==word(b.code,0) && word(code,12)==word(b.code,12);
    }

    bool matches(Pass pass) const noexcept {
        const u32 kind=pass==Pass::Sky ? 5u : 0u;
        const u32 prog=word(code,0);
        if (prog>>16!=kind || (prog & 0xFFF0)!=0x60 || (prog & 0xF)<6) return false;
        const u32 runtime=word(psv,0);
        if (runtime<48 || runtime>256 || runtime+12>psv.size() ||
            static_cast<unsigned char>(psv[4+24])!=kind) return false;
        const bool sky=pass==Pass::Sky;
        if (sky && (word(psv,40)!=8 || word(psv,44)!=8 || word(psv,48)!=1)) return false;
        const u32 n=word(psv,4+runtime), stride=word(psv,8+runtime);
        if (n<5 || n>160 || stride!=24 || runtime+12+n*stride>psv.size()) return false;
        // The last constant buffer is the material, with a different slot
        // in each of the three volumetric render passes.
        const u32 material = sky ? 4u : pass==Pass::Shadow ? 2u : 3u;
        u32 buffers=0;
        for (u32 i=0;i<n;++i) {
            const u32 r=runtime+12+i*stride, type=word(psv,r), reg=word(psv,r+8);
            if (type!=2) continue;
            if (word(psv,r+4)!=0 || word(psv,r+12)!=reg || word(psv,r+16)!=13 ||
                reg>material || (buffers&(1u<<reg))) return false;
            buffers|=1u<<reg;
        }
        return buffers==(2u<<material)-1;
    }
};
}  // namespace ccf
