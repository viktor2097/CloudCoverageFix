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
constexpr size_t header_size=76, block=128, capacity=65536;
inline bool valid_delta(View delta) noexcept {
    if (delta.size()<header_size || delta.substr(0,4)!="CCF1") return false;
    const auto in=word(delta,4), out=word(delta,8);
    return in>=block && in<=1024*1024 && out>=1024 && out<=capacity &&
        delta.size()==header_size+out+4*((out+block-1)/block);
}
// Each block stores a bit offset in the original executable program and a
// difference mask. A single inserted instruction can shift bit alignment.
inline bool materialize(View code, View delta, char *out, size_t room) noexcept {
    if (!out || !valid_delta(delta) || code.size()!=word(delta,4) || room<word(delta,8))
        return false;
    size_t pos=header_size;
    const size_t size=word(delta,8);
    const auto *src=reinterpret_cast<const unsigned char*>(code.data());
    for(size_t start=0;start<size;start+=block) {
        const size_t n=size-start<block?size-start:block;
        const size_t offset=word(delta,pos);
        pos+=4;
        if(offset>code.size()*8 || n*8>code.size()*8-offset) return false;
        const size_t base=offset/8, shift=offset%8;
        for(size_t j=0;j<n;++j) {
            unsigned val=src[base+j] >> shift;
            if(shift) val|=static_cast<unsigned>(src[base+j+1]) << (8-shift);
            out[start+j]=static_cast<char>((val^static_cast<unsigned char>(delta[pos+j])) & 255);
        }
        pos+=n;
    }
    return pos==delta.size() && sha256_matches({out,size},delta.substr(44,32));
}

struct Replacement {
    SRWLOCK lock=SRWLOCK_INIT;
    char data[capacity]{};
    View delta;
    bool ready=false;

    // payload is immutable after initialization. The first known, verified
    // output is stored until unload. Every later candidate must still match.
    View lookup(View input, Pass p, bool &first) noexcept {
        first=false;
        if (!valid_delta(delta)) return {};
        Container old;
        if (!old.read(input) || old.code.size()!=word(delta,4) || !old.matches(p) ||
            !sha256_matches(old.code,delta.substr(12,32))) return {};
        const View fixed(data,word(delta,8));
        Container replacement;
        AcquireSRWLockExclusive(&lock);
        const bool ok=(ready || materialize(old.code,delta,data,sizeof(data))) &&
            replacement.read(fixed) && replacement.matches(p) && old.same_interface(replacement);
        if(ok && !ready) {ready=true;first=true;}
        ReleaseSRWLockExclusive(&lock);
        return ok?fixed:View{};
    }
};
} // namespace ccf
