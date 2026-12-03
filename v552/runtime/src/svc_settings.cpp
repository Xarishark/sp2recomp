// The 'set' service: system settings. This SDK maps a Language enum to a LanguageCode by reading the available
// language list (nn::settings::detail::MakeLanguageCode fills codes[15] and returns codes[lang]), so the list has to
// be in enum order; the system language must be one of its entries.
#include "ipc.h"

#include <nx/runtime.h>

namespace nx {

namespace {

// nn::settings::Language order in this SDK: ja, en-US, fr, de, es-419, es, it, nl, fr-CA, pt, ru, en-GB, zh-CN,
// zh-TW, ko. A LanguageCode is a char[8] holding the ASCII tag, so the bytes have to land in memory in reading
// order: the tag's first character is the low byte (little-endian), not the high one. Writing these as "readable"
// numbers (0x656E2D5553 for "en-US") made memory say "SU-ne"; the game matched no language and fell back to ja.
template <int N>
constexpr uint64_t language_code(const char (&tag)[N]) {
    uint64_t code = 0;
    for (int i = 0; i + 1 < N; i++) code |= uint64_t(uint8_t(tag[i])) << (8 * i);
    return code;
}
constexpr uint64_t kLanguageCodes[] = {
    language_code("ja"),       // 0  Japanese
    language_code("en-US"),    // 1  AmericanEnglish
    language_code("fr"),       // 2  French
    language_code("de"),       // 3  German
    language_code("es-419"),   // 4  LatinAmericanSpanish
    language_code("es"),       // 5  Spanish
    language_code("it"),       // 6  Italian
    language_code("nl"),       // 7  Dutch
    language_code("fr-CA"),    // 8  CanadianFrench
    language_code("pt"),       // 9  Portuguese
    language_code("ru"),       // 10 Russian
    language_code("en-GB"),    // 11 BritishEnglish
    language_code("zh-CN"),    // 12 SimplifiedChinese
    language_code("zh-TW"),    // 13 TraditionalChinese
    language_code("ko"),       // 14 Korean
};

constexpr uint32_t kLanguageCount = uint32_t(sizeof(kLanguageCodes) / sizeof(kLanguageCodes[0]));
constexpr uint32_t kSystemLanguage = 1;  // American English (-US console, like the other region defaults)
constexpr uint32_t kRegion = 1;          // Americas

void settings(Service& s) {
    s.cmds[0] = [](IpcCtx& c) {  // GetLanguageCode -> LanguageCode
        c.push<uint64_t>(kLanguageCodes[kSystemLanguage]);
        return 0u;
    };
    s.cmds[1] = [](IpcCtx& c) {  // GetAvailableLanguageCodes(Out<int> count, OutArray<LanguageCode> codes)
        Buffer out = c.out_buf(0);
        if (!out.addr) out = c.in_buf(0);  // pointer (X) buffer
        uint32_t n = kLanguageCount;
        if (out.addr) {
            uint32_t room = uint32_t(out.size / 8);
            if (room < n) n = room;
            for (uint32_t k = 0; k < n; k++) st<uint64_t>(out.addr + 8 * uint64_t(k), kLanguageCodes[k]);
        }
        c.push<uint32_t>(n);
        return 0u;
    };
    s.cmds[2] = [](IpcCtx& c) {  // MakeLanguageCode(Language) -> LanguageCode
        uint32_t lang = c.arg<uint32_t>(0);
        c.push<uint64_t>(lang < kLanguageCount ? kLanguageCodes[lang] : 0ull);
        return 0u;
    };
    s.cmds[3] = [](IpcCtx& c) {  // GetAvailableLanguageCodeCount
        c.push<uint32_t>(kLanguageCount);
        return 0u;
    };
    s.cmds[4] = [](IpcCtx& c) {  // GetRegionCode
        c.push<uint32_t>(kRegion);
        return 0u;
    };
}

}  // namespace

ServiceRegistrar r_set("set", [] {
    auto s = std::make_shared<Service>("set");
    settings(*s);
    return s;
});

}  // namespace nx
