// Process-owned temporary backing. Never discard native contents unless a complete
// write has succeeded. Windows deletes files when the last handle closes, even
// after TerminateProcess. No guest pointers or independently owned GPU resources.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
namespace nx::nvn {
inline std::atomic<uint64_t> g_image_disk_bytes{0}, g_image_disk_count{0};
inline uint64_t image_backing_hash(const void* data, size_t bytes) {
    const auto* p=static_cast<const unsigned char*>(data);
    uint64_t h[4]={0x9e3779b97f4a7c15ull,1,2,3};size_t at=0;
    for(;at+32<=bytes;at+=32)for(unsigned n=0;n<4;++n){uint64_t v;std::memcpy(&v,p+at+n*8,8);h[n]=(h[n]^v)*0x100000001b3ull+(h[n]>>29);}
    uint64_t out=h[0]^(h[1]*3)^(h[2]*5)^(h[3]*7);
    for(;at<bytes;++at)out=(out^p[at])*0x100000001b3ull;
    return out;
}
class ImageDiskBacking {
#ifdef _WIN32
    HANDLE file_=INVALID_HANDLE_VALUE;
#else
    FILE* file_=nullptr;
#endif
    uint64_t bytes_=0, hash_=0;
    ImageDiskBacking()=default;
public:
    ImageDiskBacking(const ImageDiskBacking&)=delete;
    ~ImageDiskBacking(){
#ifdef _WIN32
        if(file_!=INVALID_HANDLE_VALUE)CloseHandle(file_);
#else
        if(file_)std::fclose(file_);
#endif
        if(bytes_){g_image_disk_bytes-=bytes_;--g_image_disk_count;}
    }
    uint64_t bytes()const{return bytes_;}
    static std::shared_ptr<ImageDiskBacking> create(const void* data,size_t bytes,const std::string& directory,
                                                    uint64_t budget=8ull<<30){
        if(!data||!bytes||uint64_t(bytes)>budget||g_image_disk_bytes.load()>budget-uint64_t(bytes))return {};
        auto result=std::shared_ptr<ImageDiskBacking>(new ImageDiskBacking);
#ifdef _WIN32
        std::error_code error;auto dir=std::filesystem::path(std::u8string(directory.begin(),directory.end()));
        std::filesystem::create_directories(dir,error);if(error)return {};
        ULARGE_INTEGER available{};
        if(!GetDiskFreeSpaceExW(dir.c_str(),&available,nullptr,nullptr)||available.QuadPart<bytes+(2ull<<30))return {};
        static std::atomic<uint64_t> serial{0};
        for(unsigned attempt=0;attempt<8&&result->file_==INVALID_HANDLE_VALUE;++attempt){
            auto name=dir/(L"image-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(++serial)+L".tmp");
            result->file_=CreateFileW(name.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL|FILE_FLAG_DELETE_ON_CLOSE|FILE_FLAG_WRITE_THROUGH,nullptr);
        }
        if(result->file_==INVALID_HANDLE_VALUE)return {};
        const auto* source=static_cast<const unsigned char*>(data);size_t at=0;
        while(at<bytes){DWORD written=0,wanted=DWORD((std::min)(bytes-at,size_t(16ull<<20)));
            if(!WriteFile(result->file_,source+at,wanted,&written,nullptr)||!written)return {};at+=written;}
        if(!FlushFileBuffers(result->file_))return {};
#else
        result->file_=std::tmpfile();if(!result->file_)return {};
        if(std::fwrite(data,1,bytes,result->file_)!=bytes||std::fflush(result->file_))return {};
#endif
        result->bytes_=bytes;result->hash_=image_backing_hash(data,bytes);g_image_disk_bytes+=bytes;++g_image_disk_count;return result;
    }
    bool read(void* output,size_t bytes)const{
        if(!output||bytes!=bytes_)return false;
#ifdef _WIN32
        LARGE_INTEGER zero{};if(!SetFilePointerEx(file_,zero,nullptr,FILE_BEGIN))return false;
        auto* target=static_cast<unsigned char*>(output);size_t at=0;
        while(at<bytes){DWORD got=0,wanted=DWORD((std::min)(bytes-at,size_t(16ull<<20)));
            if(!ReadFile(file_,target+at,wanted,&got,nullptr)||!got)return false;at+=got;}
#else
        if(std::fseek(file_,0,SEEK_SET)||std::fread(output,1,bytes,file_)!=bytes)return false;
#endif
        return image_backing_hash(output,bytes)==hash_;
    }
};
} // namespace nx::nvn
