// Small services that only need to answer "yes, fine": parental controls, add-on content, logging, power.
#include <cstdlib>
#include "ipc.h"
#include "nfp_service.h" // PATCH-NFP-NO-READER
#include "aoc_content.h"
#include "platform.h"

namespace nx {

namespace {

std::shared_ptr<Service> make(const char* name, std::function<void(Service&)> setup = {}) {
    auto s = std::make_shared<Service>(name);
    if (setup) setup(*s);
    return s;
}

std::shared_ptr<Service> parental_control() {
    return make("IParentalControlService", [](Service& s) {
        s.cmds[1403] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // IsRestrictionEnabled
        s.cmds[1001] = [](IpcCtx&) { return 0u; };                          // CheckFreeCommunicationPermission
    });
}

void pctl(Service& s) {
    s.cmds[0] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateService
    s.cmds[1] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateServiceWithoutInitialize
}

ServiceRegistrar r_pctl("pctl", [] { return make("pctl", pctl); });
ServiceRegistrar r_pctl_s("pctl:s", [] { return make("pctl:s", pctl); });
ServiceRegistrar r_pctl_a("pctl:a", [] { return make("pctl:a", pctl); });
ServiceRegistrar r_pctl_r("pctl:r", [] { return make("pctl:r", pctl); });

ServiceRegistrar r_lm("lm", [] {
    return make("lm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ILogger")); return 0u; };  // OpenLogger
    });
});

ServiceRegistrar r_apm("apm", [] {
    return make("apm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ISession")); return 0u; };  // OpenSession
        s.cmds[1] = [](IpcCtx& c) {  // GetPerformanceMode: boost (docked), normal with NX_HANDHELD (svc_am.cpp)
            c.push<uint32_t>(std::getenv("NX_HANDHELD") ? 0 : 1);
            return 0u;
        };
    });
});

ServiceRegistrar r_aoc("aoc:u", [] {
    return make("aoc:u", [](Service& s) {
        s.cmds[2] = [](IpcCtx& c) {  // CountAddOnContent
            auto indices = aoc::list(std::filesystem::u8path(plat::data_root()));
            c.push<uint32_t>(uint32_t(indices.size()));
            return 0u;
        };
        s.cmds[3] = [](IpcCtx& c) {  // ListAddOnContent(startIndex, count, pid)
            constexpr uint32_t invalid_buffer = (200u << 9) | 166;
            uint32_t start = c.arg<uint32_t>(0), count = c.arg<uint32_t>(4);
            Buffer out = c.out_buf(0);
            if (c.in_size < 8 || count > out.size / sizeof(uint32_t) || (count && !out.addr))
                return invalid_buffer;
            auto indices = aoc::list(std::filesystem::u8path(plat::data_root()));
            uint32_t written = 0;
            for (uint64_t i = start; i < indices.size() && written < count; ++i, ++written)
                st<uint32_t>(out.addr + written * sizeof(uint32_t), uint32_t(indices[i]));
            c.push<uint32_t>(written);
            log("aoc: ListAddOnContent(start=%u, count=%u) -> %u", start, count, written);
            return 0u;
        };
        s.cmds[5] = [](IpcCtx& c) {  // GetAddOnContentBaseId
            c.push<uint64_t>(0x01003bc0000a1000ull);
            return 0u;
        };
        s.cmds[7] = [](IpcCtx& c) {  // PrepareAddOnContent
            auto path = aoc::romfs(std::filesystem::u8path(plat::data_root()), c.arg<int32_t>(0));
            return path.empty() ? uint32_t(0x202) : 0u;
        };
        s.cmds[8] = [](IpcCtx& c) {                                       // GetAddOnContentListChangedEvent
            auto e = std::make_shared<KEvent>();
            e->state = std::make_shared<EventState>();
            c.out_copy.push_back(handle_add(e));
            return 0u;
        };
    });
});

}  // namespace

}  // namespace nx
