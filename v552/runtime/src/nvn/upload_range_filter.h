// Monotone page filter for one submit's CPU upload snapshots. False positives
// are allowed; a negative answer must prove no cached source bytes overlap.
// Removing/replacing a cache entry leaves bits set until reset.
#pragma once
#include <array>
#include <cstdint>
#include <algorithm>
namespace nx::nvn {
class UploadRangeFilter {
    static constexpr unsigned PageShift=12,BitCount=1u<<17;
    std::array<uint64_t,BitCount/64> bits_{};
    bool unknown_=false;
    static unsigned bit(uintptr_t page){return unsigned((page^(page>>17))*0x9e3779b97f4a7c15ull)&(BitCount-1);}
public:
    void reset(){bits_.fill(0);unknown_=false;}
    void add(uintptr_t begin,uint64_t size){
        if(!size)return;
        if(size-1>UINTPTR_MAX-begin){unknown_=true;return;}
        const uintptr_t first=begin>>PageShift,last=(begin+size-1)>>PageShift;
        if(last-first>=16384){unknown_=true;return;} // bounded work for malformed/huge requests
        for(uintptr_t page=first;;++page){const unsigned at=bit(page);bits_[at>>6]|=uint64_t(1)<<(at&63);if(page==last)break;}
    }
    bool may_overlap(uintptr_t begin,uint64_t size)const{
        if(!size)return false;
        if(unknown_||size-1>UINTPTR_MAX-begin)return true;
        const uintptr_t first=begin>>PageShift,last=(begin+size-1)>>PageShift;
        if(last-first>=256)return true; // large invalidations use the original exact range walk
        for(uintptr_t page=first;;++page){const unsigned at=bit(page);if(bits_[at>>6]&(uint64_t(1)<<(at&63)))return true;if(page==last)break;}
        return false;
    }
};
}
