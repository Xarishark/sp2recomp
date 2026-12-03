// Exact register effects of the user's v5.5.2 pchtxt visual patches.
#pragma once
#include <nx/runtime.h>
#include <cstdlib>
#include <cstring>
namespace nx::sp2 {
inline bool visual_option(const char* key, const char* label) {
    const char* value=std::getenv(key);const bool enabled=value && !std::strcmp(value,"1");
    nx::log("SP2 visual mod: %s %s",label,enabled?"enabled":"disabled");return enabled;
}
inline bool ultrawide_enabled(){static const bool on=visual_option("NX_SP2_ULTRAWIDE","ultrawide 3440:1440 aspect");return on;}
inline bool resolution_2580_enabled(){static const bool on=visual_option("NX_SP2_RES_2580","2580x1080 docked resolution");return on;}
inline bool lod_mod_enabled(){static const bool on=visual_option("NX_SP2_LOD_MOD","LOD bias and16x anisotropic filtering");return on;}
inline void visual_ultrawide(CPU& c){c.x[30]=uint32_t(0x4018e38e);c.v[0]=nx::vzero();c.v[0].u32[0]=0x4018e38e;}
inline void visual_resolution(CPU& c){c.x[9]=uint64_t(2580);}
inline void visual_bias_near(CPU& c){c.v[0]=nx::vzero();c.v[0].u32[0]=0xbe000000;}
inline void visual_bias_far(CPU& c){c.v[0]=nx::vzero();c.v[0].u32[0]=0xbf800000;}
inline void visual_anisotropy(CPU& c){c.v[0]=nx::vzero();c.v[0].u32[0]=0x41800000;}
} // namespace nx::sp2
