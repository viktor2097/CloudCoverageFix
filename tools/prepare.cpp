// Build from an x64 Visual Studio Native Tools prompt with Windows SDK 10.0.26100.0.
// See rebuild.py for the offline build command.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "guard.hpp"
#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;
using u8 = uint8_t;
using u32 = uint32_t;
#define EXPORT extern "C" __declspec(dllexport) u32 __cdecl
#define REQUIRE(call)                                                                                        \
    do {                                                                                                     \
        HRESULT hr = (call);                                                                                 \
        if (FAILED(hr)) {                                                                                    \
            fprintf(stderr, "DXC error %08lx at line %d\n", hr, __LINE__);                                   \
            return 0;                                                                                        \
        }                                                                                                    \
    } while (0)

static DxcCreateInstanceProc create;

EXPORT initialize(const wchar_t *path) {
    auto dll =
        LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll)
        return 0;
    create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance"));
    return create != nullptr;
}

static bool result(IDxcOperationResult *op, IDxcBlob **out) {
    HRESULT status = E_FAIL;
    if (SUCCEEDED(op->GetStatus(&status)) && SUCCEEDED(status))
        return SUCCEEDED(op->GetResult(out));
    ComPtr<IDxcBlobEncoding> messages;
    op->GetErrorBuffer(&messages);
    if (messages)
        fwrite(messages->GetBufferPointer(), 1, messages->GetBufferSize(), stderr);
    return false;
}

// Operation 0 disassembles a container, 1 assembles DXIL, 2 validates the stripped container.
// No shader files are written. The caller supplies the bounded output buffer.
EXPORT convert(u32 operation, const u8 *src, u32 size, u8 *dst, u32 capacity) {
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcBlobEncoding> input;
    ComPtr<IDxcBlob> object;
    REQUIRE(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
    REQUIRE(utils->CreateBlob(src, size, operation == 1 ? DXC_CP_UTF8 : DXC_CP_ACP, &input));
    if (operation == 0) {
        ComPtr<IDxcCompiler> compiler;
        ComPtr<IDxcBlobEncoding> text;
        REQUIRE(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)));
        REQUIRE(compiler->Disassemble(input.Get(), &text));
        object = text;
    } else {
        ComPtr<IDxcValidator> validator;
        ComPtr<IDxcOperationResult> checked;
        REQUIRE(create(CLSID_DxcValidator, IID_PPV_ARGS(&validator)));
        if (operation == 1) {
            ComPtr<IDxcAssembler> assembler;
            ComPtr<IDxcOperationResult> assembled;
            REQUIRE(create(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler)));
            REQUIRE(assembler->AssembleToContainer(input.Get(), &assembled));
            if (!result(assembled.Get(), &object))
                return 0;
        } else {
            object = input;
        }
        REQUIRE(validator->Validate(object.Get(), DxcValidatorFlags_Default, &checked));
        object.Reset();
        if (!result(checked.Get(), &object))
            return 0;
    }
    if (object->GetBufferSize() > capacity)
        return 0;
    std::memcpy(dst, object->GetBufferPointer(), object->GetBufferSize());
    return static_cast<u32>(object->GetBufferSize());
}

struct Map {
    static constexpr u32 cap = 1 << 18;
    u32 heads[cap];
};
u32 key(const u8 *p, u32 shift = 0) {
    uint64_t k;
    std::memcpy(&k, p, 8);
    return ((u32)(k >> shift) * 2654435761u) >> (32 - 18);
}
u32 test(const u8 *a, const u8 *b, u32 n, u32 off) {
    u32 i = 0;
    while (i + 8 <= n) {
        uint64_t h;
        memcpy(&h, a + i, 8);
        u32 t;
        memcpy(&t, b + i, 4);
        if (u32(h >> off) != t)
            break;
        i += 4;
    }
    for (; i < n; ++i) {
        uint16_t u;
        std::memcpy(&u, a + i, 2);
        if ((u8)(u >> off) != b[i])
            break;
    }
    return i;
}
// Greedy bit-aligned ranges over the original file. Each group is
// literal length (unsigned LEB128), xor bytes, copy length and source bit index.
EXPORT splice(const u8 *a, u32 na, const u8 *b, u32 nb, u8 *out, u32 cap) {
    if (na < 16 || nb < 16 || na > 1024 * 1024 || nb > 1024 * 1024 || cap < nb * 3)
        return 0;
    std::unique_ptr<Map> map(new Map{});
    std::vector<u32> chain(na * 8);
    auto put = [&](u32 x) {
        while (x >= 128) {
            *out++ = (u8)(x | 128);
            x >>= 7;
        }
        *out++ = (u8)x;
    };
    for (u32 i = 0; i < na - 8; ++i)
        for (u32 s = 0; s < 8; ++s) {
            auto h = key(a + i, s);
            u32 p = i * 8 + s;
            chain[p] = map->heads[h];
            map->heads[h] = p + 1;
        }
    u8 *start = out;
    u32 last = 0;
    auto lit = [&](u32 until) {
        put(until - last);
        for (; last < until; ++last)
            *out++ = b[last] ^ a[last % na];
    };
    put(nb);
    for (u32 i = 0; i < nb - 8;) {
        u32 best = 0, at = 0, c = 0;
        for (u32 p = map->heads[key(b + i)]; p && ++c < 48; p = chain[p - 1]) {
            const u32 src = (p - 1) / 8;
            u32 n = test(a + src, b + i, std::min(nb - i, na - src - 1), (p - 1) & 7);
            if (n > best) {
                at = p - 1;
                best = n;
            }
            if (n >= 256)
                break;
        }
        if (best < 7) {
            ++i;
            continue;
        }
        lit(i);
        put(best);
        put(at);
        last = i += best;
    }
    if (last < nb)
        lit(nb);
    return (u32)(out - start);
}


// Only existing volumetric cloud render programs with the recognized coverage
// graph pass. The D3D12 program and interface are checked again by the add-on.
EXPORT identify(const char *text, u32 length, const char *input, u32 bytes, char *out, u32 limit, u32 *kind) {
    std::string ir(text,length);
    ccf::Container shader;
    if(!shader.read({input,bytes}))return 0;
    for (auto pass : {ccf::Pass::Sky,ccf::Pass::SkyPixel,ccf::Pass::Shadow}) {
        if (!shader.matches(pass)) continue;
        if (!ccf::apply_guard(ir,pass) || ir.size()>limit)return 0;
        *kind=static_cast<u32>(pass);
        memcpy(out,ir.data(),ir.size());
        return static_cast<u32>(ir.size());
    }
    return 0;
}
