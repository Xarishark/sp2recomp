// One borrowed readback buffer, one disk job. No Vulkan calls or GpuImage access
// on this thread. The caller keeps the fenced, host-visible buffer alive until
// take() succeeds, including during cancellation and shutdown.
#pragma once
#include "image_disk_backing.h"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <chrono>

namespace nx::nvn {
class ImageBackingWorker {
public:
    using Writer=std::function<std::shared_ptr<ImageDiskBacking>(const void*,size_t,const std::string&)>;
private:
    enum class State { Idle, Working, Ready };
    std::mutex mutex_;
    std::condition_variable wake_;
    State state_=State::Idle;
    bool stopping_=false;
    const void* data_=nullptr;
    size_t bytes_=0;
    std::string directory_;
    std::shared_ptr<ImageDiskBacking> result_;
    uint64_t elapsed_ns_=0;
    Writer writer_;
    std::thread thread_;
    void run(){
        std::unique_lock lock(mutex_);
        for(;;){
            wake_.wait(lock,[&]{return stopping_||state_==State::Working;});
            if(stopping_&&state_!=State::Working)return;
            auto* data=data_;auto bytes=bytes_;auto directory=directory_;
            lock.unlock();
            auto start=std::chrono::steady_clock::now();
            std::shared_ptr<ImageDiskBacking> result;
            try{result=writer_(data,bytes,directory);}catch(...){/* retain native contents on failure */}
            const uint64_t elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
            lock.lock();result_=std::move(result);elapsed_ns_=elapsed;state_=State::Ready;
            wake_.notify_all();
        }
    }
public:
    explicit ImageBackingWorker(Writer writer=[](const void* p,size_t n,const std::string& d){return ImageDiskBacking::create(p,n,d);})
        :writer_(std::move(writer)),thread_([this]{run();}){}
    ~ImageBackingWorker(){
        {std::lock_guard lock(mutex_);stopping_=true;}
        wake_.notify_all();thread_.join();
    }
    bool start(const void* data,size_t bytes,std::string directory){
        std::lock_guard lock(mutex_);
        if(stopping_||state_!=State::Idle||!data||!bytes)return false;
        data_=data;bytes_=bytes;directory_=std::move(directory);state_=State::Working;wake_.notify_all();return true;
    }
    bool take(std::shared_ptr<ImageDiskBacking>& result,uint64_t& elapsed_ns){
        std::lock_guard lock(mutex_);
        if(state_!=State::Ready)return false;
        result=std::move(result_);elapsed_ns=elapsed_ns_;data_=nullptr;bytes_=0;state_=State::Idle;return true;
    }
    // Exit/fixture cleanup only; never called by the renderer's maintenance pass.
    void wait(){std::unique_lock lock(mutex_);wake_.wait(lock,[&]{return state_!=State::Working;});}
};
}
