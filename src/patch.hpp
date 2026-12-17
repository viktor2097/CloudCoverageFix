// Apply offline-compiled shader differences only to exactly identified DXIL programs.
// The player build contains no compiler and no standalone game shader.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <memory>
#include <new>
#include "container.hpp"
#pragma comment(lib,"bcrypt.lib")

namespace ccf {
inline bool sha256_matches(View bytes, View expected) noexcept {
    if (expected.size()!=32 || bytes.empty() || bytes.size()>1024*1024) return false;
    BCRYPT_ALG_HANDLE alg=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    UCHAR digest[32]{};
    bool ok = BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0 &&
              BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0)>=0 &&
              BCryptHashData(hash,reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                             static_cast<ULONG>(bytes.size()),0)>=0 &&
              BCryptFinishHash(hash,digest,sizeof(digest),0)>=0;
    if(hash) BCryptDestroyHash(hash);
    if(alg) BCryptCloseAlgorithmProvider(alg,0);
    return ok && std::memcmp(digest,expected.data(),sizeof(digest))==0;
}
inline View resource(HMODULE lib, WORD id) noexcept {
    auto entry=FindResourceW(lib,MAKEINTRESOURCEW(id),MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!entry) return {};
    auto h=LoadResource(lib,entry);
    const auto *p=h?static_cast<const char*>(LockResource(h)):nullptr;
    return p?View(p,SizeofResource(lib,entry)):View{};
}
using u8 = unsigned char;
using u64 = std::uint64_t;
struct Record {
    u32 size, offset, bytes;
    Pass pass;
    u8 before[32], after[32];
    u64 key; // Original file identifier for diagnostics only.
};
static_assert(sizeof(Record)==88);

template<class T> inline T get(const u8 *p) noexcept {
    T value;
    std::memcpy(&value,p,sizeof value);
    return value;
}
struct Stream {
    const u8 *p,*end;
    bool read(u32 &value) noexcept {
        value=0;
        for(u32 shift=0;shift<=28;shift+=7) {
            if(p==end)return false;
            const u32 c=*p++;
            if(shift==28 && c>15)return false;
            value|=(c&127)<<shift;
            if(c<128)return true;
        }
        return false;
    }
    // A group holds an XOR span followed by an unchanged bit range
    // from the original shader. DXIL instructions need not be byte aligned.
    bool decode(const u8 *src,u32 size,u8 *dst,u32 count) noexcept {
        u32 pos=0;
        while(pos<count) {
            u32 run=0,bits=0;
            if(!read(run) || run>count-pos || size_t(end-p)<run)return false;
            for(u32 k=0;k<run;++k,++pos)dst[pos]=src[pos%size]^*p++;
            if(pos==count)break;
            if(!read(run) || !run || run>count-pos || !read(bits) ||
                bits>size*8 || run>(size*8-bits)/8)return false;
            const u32 from=bits/8,shift=bits&7;
            if(!shift)std::memcpy(dst+pos,src+from,run);
            else for(u32 k=0;k<run;++k)
                dst[pos+k]=static_cast<u8>(get<uint16_t>(src+from+k)>>shift);
            pos+=run;
        }
        return pos==count && p==end;
    }
};


struct Change {
    Record rule{};
    std::unique_ptr<u8[]> data;
    u32 size=0;
};
class Table {
    static constexpr u32 limit=1024u*1024u;
    const u8 *index=nullptr, *edits=nullptr;
    u32 count=0;

    static View hash(const u8 (&value)[32]) noexcept {
        return {reinterpret_cast<const char*>(value),32};
    }
    const u8 *at(u32 i) const noexcept {
        return index+i*sizeof(Record);
    }
public:
    bool load(View blob) noexcept {
        if (blob.size()<16 || blob.substr(0,4)!="CCF2" || word(blob,8)!=sizeof(Record) ||
            word(blob,12)!=0) return false;
        const u32 n=word(blob,4);
        if (!n || n>4096 || blob.size()<16+n*sizeof(Record)) return false;
        const auto *items=reinterpret_cast<const u8*>(blob.data())+16;
        const size_t span=blob.size()-16-n*sizeof(Record);
        size_t used=0;
        u32 last=0;
        for (u32 j=0;j<n;++j) {
            const auto r=get<Record>(items+j*sizeof(Record));
            if (r.size<28 || r.size<last || r.size>limit || !r.bytes ||
                r.offset!=used || r.bytes>span-used ||
                (r.pass!=Pass::Shadow && r.pass!=Pass::Sky && r.pass!=Pass::SkyPixel)) return false;
            last=r.size;
            used+=r.bytes;
        }
        if (used!=span) return false;
        index=items;
        edits=items+n*sizeof(Record);
        count=n;
        return true;
    }
    // Program length narrows the search. Only an exact SHA-256 match can
    // select a patch. Separate debug metadata never identifies a shader.
    bool lookup(View input,bool compute,Change &out) const noexcept {
        Container old;
        if (!count || input.size()<get<u32>(index) || !old.read(input)) return false;
        const auto size=old.code.size();
        u32 low=0,high=count;
        while (low<high) {
            const u32 mid=low+(high-low)/2;
            if (get<u32>(at(mid))<size) low=mid+1; else high=mid;
        }
        for (u32 i=low;i<count && get<u32>(at(i))==size;++i) {
            const auto rec=get<Record>(at(i));
            if ((rec.pass==Pass::Sky)!=compute || !old.matches(rec.pass) ||
                !sha256_matches(old.code,hash(rec.before))) continue;
            const auto *start=edits+rec.offset;
            Stream stream{start,start+rec.bytes};
            u32 n=0;
            if (!stream.read(n) || n<64 || n>limit) return false;
            std::unique_ptr<u8[]> buffer(new(std::nothrow)u8[n]);
            if (!buffer || !stream.decode(reinterpret_cast<const u8*>(old.code.data()),
                                          rec.size,buffer.get(),n)) return false;
            const View candidate(reinterpret_cast<const char*>(buffer.get()),n);
            Container replacement;
            if (!sha256_matches(candidate,hash(rec.after)) || !replacement.read(candidate) ||
                !replacement.matches(rec.pass) || !old.same_interface(replacement)) return false;
            out.rule=rec;
            out.size=n;
            out.data=std::move(buffer);
            return true;
        }
        return false;
    }
};
} // namespace ccf
