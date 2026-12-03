// Small exact raw-state -> canonical-key memo. Values contain no native handles,
// so pipeline LRU eviction never leaves a dangling cached VkPipeline here.
// ShaderInfo inputs are immutable after publication and their identities persist.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <type_traits>
namespace nx::nvn {
template<class Raw,class Key,class Hash,size_t Slots=64> class PipelineKeyMemo {
    static_assert(Slots && (Slots&(Slots-1))==0);
    static_assert(std::is_trivially_copyable_v<Raw>);
    struct Entry {std::array<unsigned char,sizeof(Raw)> raw{};Key key{};bool valid=false;};
    std::array<Entry,Slots> entries_{};
    Entry* last_=nullptr;
    uint64_t hits_=0,misses_=0;
public:
    PipelineKeyMemo()=default;
    PipelineKeyMemo(const PipelineKeyMemo&)=delete;
    uint64_t hits()const{return hits_;}
    uint64_t misses()const{return misses_;}
    template<class Build> Key get(const Raw& raw,Build build){
        if(last_&&std::memcmp(last_->raw.data(),&raw,sizeof raw)==0){++hits_;return last_->key;}
        Key bytes;static_assert(sizeof bytes==sizeof raw);std::memcpy(&bytes,&raw,sizeof raw);
        auto& entry=entries_[Hash{}(bytes)&(Slots-1)];
        if(entry.valid&&std::memcmp(entry.raw.data(),&raw,sizeof raw)==0){last_=&entry;++hits_;return entry.key;}
        Key key=build(raw);std::memcpy(entry.raw.data(),&raw,sizeof raw);entry.key=key;entry.valid=true;
        last_=&entry;++misses_;return key;
    }
};
}
