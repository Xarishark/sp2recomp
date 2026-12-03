// Real translation/validation into fresh OWN caches; never boots a guest or Vulkan.
#include "nvn/nvn_shader_compile.h"
#include "nvn/nvn_shader_progress.h"
#include "nvn/nvn_shaders.h"
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>
#define NOMINMAX
#include <windows.h>
namespace fs = std::filesystem;
using namespace nx::nvn;
static std::string data;
namespace nx::plat { std::string data_root() { return data; } }
static std::string read(const fs::path& p) {
    std::ifstream f(p,std::ios::binary);if(!f)throw std::runtime_error("fixture read failed");
    return {std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>()};
}
static void put(const fs::path& p,const std::string& text) {
    std::ofstream f(p,std::ios::binary|std::ios::trunc);f.write(text.data(),text.size());f.close();assert(f);
}
int main(int argc,char** argv) {
    assert(argc==8); // fresh fixture, captured inputs, tools, workers, batch size, stages, mode
    try {
        const auto fixture=fs::absolute(fs::u8path(argv[1]));assert(fs::create_directory(fixture));
        data=fixture.string();SetEnvironmentVariableA("RECOMPLAUNCHER_DATA",nullptr);
        SetEnvironmentVariableA("NX_SHADER_COMPILER_ROOT",nullptr);
        const auto source=fs::u8path(argv[2]),tools=fs::u8path(argv[3]);
        fs::create_directory(fixture/"shader-compiler");
        for(const auto& e:fs::directory_iterator(tools))assert(e.is_regular_file()&&fs::copy_file(e.path(),fixture/"shader-compiler"/e.path().filename()));
        const unsigned workers=std::stoul(argv[4]),batch=std::stoul(argv[5]),count=std::stoul(argv[6]);
        const std::string mode=argv[7];assert(workers>=1&&workers<=8&&batch>=1&&batch<=32&&count>=4&&count<=512);
        assert(shader_batch_limit(nullptr)==16&&shader_batch_limit("1")==1&&shader_batch_limit("32")==32);
        for(const char* invalid:{"0","33","-1","999999999999999","abc"})assert(shader_batch_limit(invalid)==16);
        std::vector<fs::path> dirs;
        for(const auto& e:fs::directory_iterator(source))if(e.is_directory())dirs.push_back(e.path());
        std::sort(dirs.begin(),dirs.end());std::set<std::string> selected;
        std::vector<ShaderCompileJob> jobs;
        for(const auto& dir:dirs) {
            const auto hash=dir.filename().string().substr(0,16);
            if(selected.contains(hash)||!fs::exists(dir/"input"/("code_"+hash+".bin")))continue;
            if(!fs::exists(source.parent_path()/"spirv/runtime"/hash/(hash+".spv")))continue;
            auto code=read(dir/"input"/("code_"+hash+".bin")),ctrl=read(dir/"input"/("ctrl_"+hash+".bin"));
            if(mode=="invalid-program"&&jobs.size()+1==count) {
                // Coherent captured bounds/hash, but no valid shader program/header.
                code.assign(4,'\0');std::memset(ctrl.data()+0x6f8,0,20);
                const uint32_t four=4;std::memcpy(ctrl.data()+0x6f8,&four,4);std::memcpy(ctrl.data()+0x704,&four,4);
                std::memset(ctrl.data()+0x748,0,12);
            }
            ShaderCompileJob job;std::string error;
            assert(capture_shader_compile(reinterpret_cast<const uint8_t*>(code.data()),reinterpret_cast<const uint8_t*>(ctrl.data()),job,error));
            selected.insert(hash);jobs.push_back(std::move(job));if(jobs.size()==count)break;
        }
        assert(jobs.size()==count);
        if(mode=="changed-input") {
            auto p=fs::u8path(jobs.back().directory)/"input"/("code_"+jobs.back().hash+".bin");
            auto bytes=read(p);bytes.back()^=1;put(p,bytes);
        }
        std::stop_source stopped;if(mode=="cancelled")stopped.request_stop();
        std::atomic<unsigned> next{0};std::vector<std::string> errors(count);
        const auto start=std::chrono::steady_clock::now();std::vector<std::jthread> pool;
        for(unsigned n=0;n<workers;++n)pool.emplace_back([&] {
            for(;;) {
                const unsigned at=next.fetch_add(batch);if(at>=count)return;
                std::vector<ShaderCompileJob> chunk(jobs.begin()+at,jobs.begin()+std::min(count,at+batch));
                std::vector<std::string> result;compile_shader_batch(chunk,stopped.get_token(),result);
                assert(result.size()==chunk.size());
                for(size_t i=0;i<result.size();++i)errors[at+i]=result[i];
            }
        });
        pool.clear();const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        unsigned built=0,failed=0;
        for(size_t i=0;i<jobs.size();++i) {
            std::string bytes,resources;
            if(errors[i].empty()){++built;assert(read_compiled_shader(jobs[i].hash,bytes,resources));}
            else {++failed;assert(!fs::exists(fixture/"spirv/runtime"/jobs[i].hash));}
        }
        if(mode=="changed-input"||mode=="invalid-program")assert(failed==1&&built==count-1);
        else if(mode=="cancelled")assert(failed==count&&built==0);
        else assert(failed==0&&built==count);
        if(mode=="cache-conflict") {
            const auto destination=fixture/"spirv/runtime"/jobs.front().hash/(jobs.front().hash+".spv");
            auto changed=read(destination);changed[8]^=1;put(destination,changed);
            std::vector<ShaderCompileJob> fresh;
            for(const auto& job:jobs) {
                auto p=fs::u8path(job.directory)/"input";
                auto code=read(p/("code_"+job.hash+".bin")),ctrl=read(p/("ctrl_"+job.hash+".bin"));
                ShaderCompileJob next;std::string error;
                assert(capture_shader_compile(reinterpret_cast<const uint8_t*>(code.data()),reinterpret_cast<const uint8_t*>(ctrl.data()),next,error));fresh.push_back(next);
            }
            std::vector<std::string> retry;compile_shader_batch(fresh,{},retry);
            assert(!retry.front().empty()&&read(destination)==changed);
            for(size_t i=1;i<retry.size();++i)assert(retry[i].empty());
        }
        unsigned launches=0;for(const auto& e:fs::recursive_directory_iterator(fixture/"shader-compile"))
            if(e.is_regular_file()&&e.path().filename()=="translator.log")++launches;
        std::cout<<"stages="<<count<<" built="<<built<<" failed="<<failed<<" workers="<<workers<<" batch="<<batch
                 <<" compiler_launches="<<launches<<" seconds="<<seconds<<"\n";
        std::ofstream result(fixture/"result.json");result<<"{\"stages\":"<<count<<",\"built\":"<<built<<",\"failed\":"<<failed
          <<",\"workers\":"<<workers<<",\"batch\":"<<batch<<",\"compiler_launches\":"<<launches<<",\"seconds\":"<<seconds<<"}\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
