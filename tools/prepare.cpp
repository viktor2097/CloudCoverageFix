// Regenerate the precompiled differences only when a game update changes the shaders.
// Use an x64 Visual Studio Native Tools prompt at the repo root, Python 3, and DXC
// from https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.10.2611.
// Put your own original D3D12 captures in local. Choose a new output directory.
//
//   if not exist build mkdir build
//   cl /std:c++17 /EHsc /MT /O2 /Isrc /IC:\deps\dxc\inc /Fo:build\prepare.obj /Fe:build\prepare.exe tools\prepare.cpp
//   build\prepare.exe C:\deps\dxc\bin\x64\dxcompiler.dll local\sky.dxbc local\shadow.dxbc build\next
//   python tools\create_delta.py local\sky.dxbc build\next\sky.fixed.bin build\next\sky.delta
//   python tools\create_delta.py local\shadow.dxbc build\next\shadow.fixed.bin build\next\shadow.delta
//
// Review the outputs before replacing the two .delta files in src and rebuilding.
// Keep captures and compiled shaders local. The player add-on never links DXC.
#include "guard.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace ccf {
using Bytes=std::vector<unsigned char>;
inline View view(const Bytes &b) noexcept {
    return b.empty()? View{} : View(reinterpret_cast<const char*>(b.data()),b.size());
}
class Compiler {
    template<typename T> using Ptr=Microsoft::WRL::ComPtr<T>;
    Ptr<IDxcUtils> utils;
    Ptr<IDxcCompiler3> compiler;
    Ptr<IDxcAssembler> assembler;
    Ptr<IDxcValidator> validator;
    static bool ready(IDxcOperationResult *op,IDxcBlob **out) {
        HRESULT hr=E_FAIL;
        return op && SUCCEEDED(op->GetStatus(&hr)) && SUCCEEDED(hr) &&
            SUCCEEDED(op->GetResult(out)) && *out && (*out)->GetBufferSize()>32;
    }
public:
    bool open(DxcCreateInstanceProc make) {
        return make && SUCCEEDED(make(CLSID_DxcUtils,IID_PPV_ARGS(&utils))) &&
            SUCCEEDED(make(CLSID_DxcCompiler,IID_PPV_ARGS(&compiler))) &&
            SUCCEEDED(make(CLSID_DxcAssembler,IID_PPV_ARGS(&assembler))) &&
            SUCCEEDED(make(CLSID_DxcValidator,IID_PPV_ARGS(&validator)));
    }
    bool disassemble(View bin,std::string &ir) const {
        DxcBuffer in{bin.data(),bin.size(),0};
        Ptr<IDxcResult> dis;
        Ptr<IDxcBlob> text;
        if (FAILED(compiler->Disassemble(&in,IID_PPV_ARGS(&dis))) || !ready(dis.Get(),&text))
            return false;
        View data(static_cast<const char*>(text->GetBufferPointer()),text->GetBufferSize());
        const auto start=data.find("target datalayout");
        if (start==View::npos || data.size()>5*1024*1024) return false;
        ir=data.substr(start);
        ir.erase(std::remove(ir.begin(),ir.end(),'\r'),ir.end());
        while (!ir.empty() && ir.back()==0) ir.pop_back();
        return true;
    }
    bool assemble(View ir,Bytes &output) const {
        Ptr<IDxcBlobEncoding> source;
        Ptr<IDxcOperationResult> assembled,check;
        Ptr<IDxcBlob> binary,validated;
        if (ir.empty() || ir.size()>5*1024*1024 ||
            FAILED(utils->CreateBlob(ir.data(),static_cast<u32>(ir.size()),DXC_CP_UTF8,&source)) ||
            FAILED(assembler->AssembleToContainer(source.Get(),&assembled)) ||
            !ready(assembled.Get(),&binary) ||
            FAILED(validator->Validate(binary.Get(),DxcValidatorFlags_Default,&check)) ||
            !ready(check.Get(),&validated)) return false;
        const auto ptr=static_cast<const unsigned char*>(validated->GetBufferPointer());
        output.assign(ptr,ptr+validated->GetBufferSize());
        return true;
    }
};

enum class Result { NotTarget, UnknownGraph, CompilerError, InvalidOutput, Ready };
inline Result build_shader(View bin,Pass pass,DxcCreateInstanceProc make,Bytes &out) {
    Container old;
    if (!old.read(bin) || !old.matches(pass)) return Result::NotTarget;
    Compiler compiler;
    std::string ir;
    if (!compiler.open(make) || !compiler.disassemble(bin,ir)) return Result::CompilerError;
    if (ir.find("UniformBufferConstants_RenderVolumetricCloudParameters")==View::npos)
        return Result::NotTarget;
    if (!apply_guard(ir,pass)) return Result::UnknownGraph;
    Bytes updated;
    if (!compiler.assemble(ir,updated)) return Result::CompilerError;
    Container fresh;
    if (!fresh.read(view(updated)) || !fresh.matches(pass) || !old.same_interface(fresh))
        return Result::InvalidOutput;
    out.swap(updated);
    return Result::Ready;
}
} // namespace ccf

namespace fs=std::filesystem;
int wmain(int argc,wchar_t **argv) {
    if(argc!=5) {
        std::cerr<<"Usage: prepare.exe path-to-dxcompiler.dll sky.dxbc shadow.dxbc new-folder\n";
        return 2;
    }
    const fs::path dir=argv[4];
    if(fs::exists(dir)) {std::cerr<<"Please specify a new output directory.\n";return 2;}
    auto mod=LoadLibraryExW(fs::absolute(argv[1]).c_str(),nullptr,
                            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!mod) return 1;
    auto factory=reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(mod,"DxcCreateInstance"));
    ccf::Bytes results[2];
    for(int i=0;i<2;++i){
        std::ifstream in(fs::path(argv[i+2]),std::ios::binary);
        if(!in)return 1;
        std::ostringstream data;data<<in.rdbuf();
        auto pass=i?ccf::Pass::Shadow:ccf::Pass::Sky;
        auto r=ccf::build_shader(data.str(),pass,factory,results[i]);
        if(r!=ccf::Result::Ready){
            std::cerr<<ccf::name(pass)<<" failed validation. Check the shader and matcher.\n";
            return 1;
        }
    }
    if(!FreeLibrary(mod) || !fs::create_directories(dir))return 1;
    for(int i=0;i<2;++i) {
        std::ofstream out(dir/(i?"shadow.fixed.bin":"sky.fixed.bin"),std::ios::binary);
        if(!out.write(reinterpret_cast<const char*>(results[i].data()),results[i].size()))return 1;
    }
    return 0;
}
