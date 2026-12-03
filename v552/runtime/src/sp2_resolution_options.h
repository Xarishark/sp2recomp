// USA v5.5.2 hook at main+1850D08, verified against build592C7051.
#pragma once
#include <nx/runtime.h>
#include <cstdlib>
#include <cstring>
namespace nx::sp2 {
inline bool dynamic_resolution_disabled_v552(){
    static const bool disabled=[] {
        const char* value=std::getenv("NX_DISABLE_DYNAMIC_RESOLUTION");
        const bool on=value&&!std::strcmp(value,"1");
        nx::log("SP2 v5.5.2 option: dynamic resolution %s (main+1850D08 hook)",on?"disabled":"enabled");
        return on;
    }();
    return disabled;
}
}
