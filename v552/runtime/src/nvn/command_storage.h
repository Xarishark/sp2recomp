// Lossless cold storage for immutable command arrays. Texture owners and replay
// metadata stay in the list. create() only reads immutable arrays through a
// pinned owner. A cache commit must exclude other readers before detaching the
// originals; restore finishes before publishing a reader.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

namespace nx::nvn {
class PackedCommandArrays {
    size_t commands_ = 0;
    std::vector<size_t> blobs_;
    uint64_t hash_ = 0;
    static uint64_t hash(uint64_t h, const void* data, size_t size) {
        const auto* p = static_cast<const uint8_t*>(data);
        while (size >= 8) { uint64_t word; std::memcpy(&word, p, 8); h = (h ^ word) * 0x100000001b3ull; p += 8; size -= 8; }
        while (size--) h = (h ^ *p++) * 0x100000001b3ull;
        return h;
    }
    void append(const void* data, size_t size) {
        const auto* p = static_cast<const uint8_t*>(data);
        size_t at = 0;
        auto zeros = [&](size_t n) { return size - n >= 4 && !p[n] && !p[n+1] && !p[n+2] && !p[n+3]; };
        while (at < size) {
            size_t start = at;
            if (zeros(at)) {
                while (at < size && at - start < 128 && !p[at]) ++at;
                bytes.push_back(uint8_t(0x80 | (at - start - 1)));
            } else {
                ++at;
                while (at < size && at - start < 128 && !zeros(at)) ++at;
                bytes.push_back(uint8_t(at - start - 1));
                bytes.insert(bytes.end(), p + start, p + at);
            }
        }
        hash_ = hash(hash_, data, size);
    }
    bool decode(size_t& at, void* data, size_t size) const {
        auto* p = static_cast<uint8_t*>(data);
        size_t written = 0;
        while (written < size) {
            if (at == bytes.size()) return false;
            uint8_t control = bytes[at++]; size_t count = (control & 127) + 1;
            if (count > size - written) return false;
            if (control & 128) std::memset(p + written, 0, count);
            else {
                if (count > bytes.size() - at) return false;
                std::memcpy(p + written, bytes.data() + at, count); at += count;
            }
            written += count;
        }
        return true;
    }
public:
    std::vector<uint8_t> bytes;
    uint64_t resident_bytes() const { return bytes.capacity() + blobs_.capacity() * sizeof(size_t); }
    template<class List> static std::unique_ptr<PackedCommandArrays> create(const List& list) {
        using Command = typename std::decay_t<decltype(list.cmds)>::value_type;
        static_assert(std::is_trivially_copyable_v<Command>);
        size_t before = list.cmds.capacity() * sizeof(Command) + list.blobs.capacity() * sizeof(typename std::decay_t<decltype(list.blobs)>::value_type);
        for (const auto& blob : list.blobs) before += blob.capacity();
        if (before < 4096) return {};
        try {
            auto result = std::make_unique<PackedCommandArrays>();
            result->commands_ = list.cmds.size();
            result->bytes.reserve(before + before / 128 + list.blobs.size() + 1);
            result->blobs_.reserve(list.blobs.size());
            result->append(list.cmds.data(), list.cmds.size() * sizeof(Command));
            for (const auto& blob : list.blobs) { result->blobs_.push_back(blob.size()); result->append(blob.data(), blob.size()); }
            result->bytes.shrink_to_fit();
            if (result->resident_bytes() >= before - before / 8) return {};
            return result;
        } catch (const std::bad_alloc&) { return {}; } // keep the complete original arrays
    }
    template<class List> bool restore(List& list) const {
        using Command = typename std::decay_t<decltype(list.cmds)>::value_type;
        try {
            decltype(list.cmds) commands(commands_);
            decltype(list.blobs) blobs(blobs_.size());
            size_t at = 0; uint64_t checksum = 0;
            if (!decode(at, commands.data(), commands.size() * sizeof(Command))) return false;
            checksum = hash(checksum, commands.data(), commands.size() * sizeof(Command));
            for (size_t n = 0; n < blobs.size(); ++n) {
                blobs[n].resize(blobs_[n]);
                if (!decode(at, blobs[n].data(), blobs[n].size())) return false;
                checksum = hash(checksum, blobs[n].data(), blobs[n].size());
            }
            if (at != bytes.size() || checksum != hash_) return false;
            list.cmds.swap(commands); list.blobs.swap(blobs);
            return true;
        } catch (const std::bad_alloc&) { return false; } // leave cold storage intact
    }
};
} // namespace nx::nvn
