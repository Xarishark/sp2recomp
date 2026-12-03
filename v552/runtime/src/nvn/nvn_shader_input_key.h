// Only declared SPIR-V input locations can consume integer vertex-format kinds.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <vector>
namespace nx::nvn {
inline uint16_t integer_input_locations(const std::vector<uint32_t>& words) {
    if (words.size() < 5 || words[0] != 0x07230203u) return 0xffff;
    std::map<uint32_t, uint32_t> locations;
    std::set<uint32_t> inputs;
    for (std::size_t at = 5; at < words.size();) {
        const uint32_t length = words[at] >> 16, op = words[at] & 0xffff;
        if (!length || length > words.size() - at) return 0xffff;
        if (op == 71 && length >= 3 && words[at + 2] == 30) {
            if (length < 4) return 0xffff;
            locations[words[at + 1]] = words[at + 3];
        } else if (op == 59) {
            if (length < 4) return 0xffff;
            if (words[at + 3] == 1) inputs.insert(words[at + 2]);
        }
        at += length;
    }
    uint16_t mask = 0;
    for (uint32_t input : inputs) {
        auto found = locations.find(input);
        if (found != locations.end() && found->second < 16) mask |= uint16_t(1u << found->second);
    }
    return mask;
}
}
