#include "nvn_descriptor_trace.h"
#include "cpu_replay_profile.h"
// NVN's GPU side on Vulkan (docs/NVN.md, N3): the host device, a VkImage per NVN texture the GPU touches, the
// replay of recorded command lists, and presenting a window texture on the host swapchain.
//
// First version: every submit is recorded into one Vulkan command buffer and waited for (NX_PIPELINED, NX_ASYNC_GPU:
// into a slot's, not waited for, nvn_frames.cpp); image layouts are tracked per image, in submission order. The image
// behind a texture is nvn_image.cpp. On macOS this is MoltenVK: the instance enumerates portability drivers and the
// device enables VK_KHR_portability_subset.
#if !defined(_WIN32)
#include <unistd.h>  // _exit (stdlib.h on Windows)
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "nvn_draw_state.h"
#include "nvn_stats.h"
#include "nvn_vk.h"
#include "platform.h"

#include <nx/game.h>
#include <nx/runtime.h>  // NX_SHADER_STATS (nx::g_frame)

#if defined(_WIN32)
namespace nx::plat { void fps_presented(uint64_t now); }
#endif

namespace nx::nvn {

using namespace nx::vk;
void counter_queries_discard(VkCommandBuffer cb);
void counter_queries_collect(VkCommandBuffer cb,const std::vector<WriteBack>* pending_write_backs=nullptr);
bool counter_queries_pending(VkCommandBuffer cb);

void pipeline_compile_totals(uint64_t& count, uint64_t& ns);


namespace {

std::recursive_mutex g_gpu;  // the whole GPU side: one submitting thread at a time

// Optional bounded frame-time capture. No per-frame file I/O: write once when the
// window closes, outside gameplay. Useful for p95/p99 checks rather than averages.
// PATCH-RECENT-FRAME-COSTS: bounded recent history; final file I/O only.
const char* frame_csv_path() {
    static const char* path = std::getenv("NX_FRAME_CSV");
    return path && *path ? path : nullptr;
}
std::atomic<uint32_t> g_present_interval{1};
struct SubmitCost { uint64_t replay_ns = 0, encode_ns = 0, fence_ns = 0, total_ns = 0, draws = 0; };
struct PresentSample { uint64_t frame, ns; uint32_t interval; uint64_t pipeline_count, pipeline_ns; SubmitCost cost; };
std::vector<PresentSample> g_present_samples;
size_t g_present_next = 0;
SubmitCost g_submit_cost;
uint64_t g_last_present_ns = 0, g_last_pipeline_count = 0, g_last_pipeline_ns = 0;
void note_submit_cost(uint64_t replay, uint64_t encode, uint64_t fence, uint64_t total, uint64_t draws) {
    if (!frame_csv_path()) return;
    g_submit_cost.replay_ns += replay; g_submit_cost.encode_ns += encode;
    g_submit_cost.fence_ns += fence; g_submit_cost.total_ns += total; g_submit_cost.draws += draws;
}
void sample_present(uint64_t now) {
    if (!frame_csv_path()) return;
    uint64_t count, ns;
    pipeline_compile_totals(count, ns);
    if (g_last_present_ns) {
        PresentSample sample{nx::g_frame.load(), now - g_last_present_ns, g_present_interval.load(),
                             count - g_last_pipeline_count, ns - g_last_pipeline_ns, g_submit_cost};
        if (g_present_samples.size() < 120000) g_present_samples.push_back(sample);
        else { g_present_samples[g_present_next] = sample; g_present_next = (g_present_next + 1) % 120000; }
    }
    g_submit_cost = {};
    g_last_present_ns = now; g_last_pipeline_count = count; g_last_pipeline_ns = ns;
}
void flush_present_samples() {
    const char* path = frame_csv_path();
    if (!path || g_present_samples.empty()) return;
    if (FILE* f = plat::fopen_utf8(path, "wb")) {
        std::fprintf(f, "frame,interval_ms,requested_interval,pipeline_count,pipeline_ms,replay_ms,encode_ms,fence_ms,submit_ms,draws\n");
        for (size_t i = 0; i < g_present_samples.size(); ++i) {
            const auto& sample = g_present_samples[(g_present_next + i) % g_present_samples.size()];
            std::fprintf(f, "%llu,%.6f,%u,%llu,%.6f,%.6f,%.6f,%.6f,%.6f,%llu\n",
                         (unsigned long long)sample.frame, double(sample.ns) / 1e6, sample.interval,
                         (unsigned long long)sample.pipeline_count, double(sample.pipeline_ns) / 1e6,
                         double(sample.cost.replay_ns) / 1e6, double(sample.cost.encode_ns) / 1e6,
                         double(sample.cost.fence_ns) / 1e6, double(sample.cost.total_ns) / 1e6,
                         (unsigned long long)sample.cost.draws);
        }
        std::fclose(f);
    }
}

bool g_ready = false, g_failed = false;
VkInstance g_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_physical = VK_NULL_HANDLE;
VkDevice g_device = VK_NULL_HANDLE;
VkQueue g_queue = VK_NULL_HANDLE;
uint32_t g_family = 0;
VkPhysicalDeviceMemoryProperties g_memory{};
VkCommandPool g_pool = VK_NULL_HANDLE;
VkCommandBuffer g_cb = VK_NULL_HANDLE;
VkFence g_fence = VK_NULL_HANDLE;

VkSurfaceKHR g_surface = VK_NULL_HANDLE;
VkSwapchainKHR g_swapchain = VK_NULL_HANDLE;
std::vector<VkImage> g_sc_images;
VkExtent2D g_sc_extent{};
VkExtent2D g_sc_current{};  // the surface's currentExtent when the swapchain was made (SUBOPTIMAL: did it change?)
VkSurfaceTransformFlagBitsKHR g_sc_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
VkFormat g_sc_format = VK_FORMAT_B8G8R8A8_UNORM;
VkSemaphore g_acquired = VK_NULL_HANDLE, g_rendered = VK_NULL_HANDLE;
VkBool32 g_depth_clip_control = VK_FALSE;
VkPhysicalDeviceFeatures g_features{};  // the core features enabled (vk_features())
bool g_pipeline_libraries = false;
VkDescriptorPool g_descriptors = VK_NULL_HANDLE;

// The per-submit upload buffer (nvn_vk.h): one host-visible buffer, bump-allocated, reset at every submit.
VkBuffer g_upload = VK_NULL_HANDLE;
VkDeviceMemory g_upload_memory = VK_NULL_HANDLE;
uint8_t* g_upload_ptr = nullptr;
uint64_t g_upload_size = 0, g_upload_used = 0;
void make_upload_buffer(uint64_t size);

// Commands the Hades bridge intercepts are not in the generated table: ours are loaded here.
PFN_vkEnumerateInstanceExtensionProperties p_enum_instance_ext = nullptr;
PFN_vkCreateInstance p_create_instance = nullptr;
PFN_vkEnumeratePhysicalDevices p_enum_physical = nullptr;
PFN_vkCreateDevice p_create_device = nullptr;

}  // namespace

// A lost device means the GPU hung (a shader looping for ever): the process ends at once. Submitting more work, or
// waiting, keeps the GPU stuck, and on macOS that froze WindowServer and restarted the machine.
uint64_t fence_timeout_ns() {
    // A frame's work takes milliseconds on a GPU; a software rasterizer needs much longer (NX_FENCE_TIMEOUT_MS).
    static const uint64_t ns = [] {
        const char* e = std::getenv("NX_FENCE_TIMEOUT_MS");
        if (!e || !e[0]) return uint64_t(2'000'000'000);
        return uint64_t(std::strtoull(e, nullptr, 10) * 1000000ull);
    }();
    return ns;
}

[[noreturn]] void gpu_hung(const char* why) {
    log("nvn/vk: GPU hang (%s): stopping", why);
    std::fprintf(stderr, "nvn/vk: GPU hang (%s): stopping\n", why);
    _exit(4);
}

namespace {

bool check(VkResult r, const char* what) {
    if (r >= 0) return true;
    log("nvn/vk: %s failed (%d)", what, int(r));
    if (r == VK_ERROR_DEVICE_LOST) gpu_hung(what);
    return false;
}

bool has_extension(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (auto& e : list)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

void* g_gipa = nullptr;  // vkGetInstanceProcAddr, for surfaces made later (make_surface)
PFN_vkCreateDebugUtilsMessengerEXT g_dbg_messenger_create = nullptr;
VkDebugUtilsMessengerEXT g_dbg_messenger = VK_NULL_HANDLE;
uint64_t g_dbg_lines = 0;

VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                             VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    // A bounded, greppable line: the marker "[VK]" is what the run scripts and the docs look for, so a run can
    // prove the layer was live rather than infer it from silence.
    if (g_dbg_lines++ < 4000)
        log("[VK] %s %s: %s", severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "ERROR" : "WARN",
            data && data->pMessageIdName ? data->pMessageIdName : "-",
            data && data->pMessage ? data->pMessage : "-");
    return VK_FALSE;
}

bool make_surface();

bool init() {
    if (g_ready || g_failed) return g_ready;
    g_failed = true;  // until everything below succeeds
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(plat::vulkan_get_instance_proc_addr());
    if (!gipa) {
        log("nvn/vk: no Vulkan loader");
        return false;
    }
    for (size_t k = 0; k < g_entry_count; k++) *g_entries[k].pfn = gipa(nullptr, g_entries[k].name);
    p_enum_instance_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    p_create_instance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));

    uint32_t n = 0;
    p_enum_instance_ext(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> iext(n);
    p_enum_instance_ext(nullptr, &n, iext.data());
    std::vector<const char*> exts = {VK_KHR_SURFACE_EXTENSION_NAME, plat::vulkan_surface_extension()};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (has_extension(iext, "VK_KHR_portability_enumeration")) {
        exts.push_back("VK_KHR_portability_enumeration");
        ici.flags |= 0x00000001;  // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = nx::game::kInfo.title;
    app.apiVersion = VK_API_VERSION_1_3;
    ici.pApplicationInfo = &app;

    // NX_VK_VALIDATION=1: ask the loader for the Khronos validation layer on the instance the port ACTUALLY
    // creates. Before this, the switch lived only in vk_bridge.cpp's w_vkCreateInstance -- a path the port never
    // takes -- so validation could not be enabled even with the SDK installed (docs/VALIDATION_LAYER_GAP.md).
    ////
    // The layer alone produces NO output: it needs a VK_EXT_debug_utils messenger to report through. Enabling
    // only the layer here would repeat the silent-switch defect this project has already paid for three times
    // (the hard-coded data root, -Window on run-headless, and this very switch), so both go in together and the
    // layers+extensions actually enabled are logged at startup. A run with NX_VK_VALIDATION=1 that cannot get
    // the layer says so loudly instead of looking clean.
    static const bool want_validation = [] {
        const char* v = std::getenv("NX_VK_VALIDATION");
        return v && *v == '1';
    }();
    std::vector<const char*> layers;
    bool have_debug_utils = has_extension(iext, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (want_validation) {
        layers.push_back("VK_LAYER_KHRONOS_validation");
        if (have_debug_utils) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        log("nvn/vk: NX_VK_VALIDATION=1: requesting %s, debug-utils %s", layers.back(),
            have_debug_utils ? "available" : "MISSING (validation will be silent)");
    }
    ici.enabledExtensionCount = uint32_t(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    ici.enabledLayerCount = uint32_t(layers.size());
    ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();
    if (!check(p_create_instance(&ici, nullptr, &g_instance), "vkCreateInstance")) {
        if (want_validation) log("nvn/vk: vkCreateInstance failed WITH validation requested -- is the layer registered?");
        return false;
    }
    if (want_validation) {
        // Report through the messenger, not through an assumption: without this the layer validates into the void.
        g_dbg_messenger_create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            gipa(g_instance, "vkCreateDebugUtilsMessengerEXT"));
        if (have_debug_utils && g_dbg_messenger_create) {
            VkDebugUtilsMessengerCreateInfoEXT dci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                  VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            dci.pfnUserCallback = &debug_callback;
            if (g_dbg_messenger_create(g_instance, &dci, nullptr, &g_dbg_messenger) == VK_SUCCESS)
                log("nvn/vk: validation messenger installed -- [VK] lines below come from the layer");
            else
                log("nvn/vk: validation messenger FAILED to install -- the layer cannot report, treat this run as unvalidated");
        } else {
            log("nvn/vk: no debug-utils messenger -- the layer cannot report, treat this run as unvalidated");
        }
    }
    for (size_t k = 0; k < g_entry_count; k++)
        if (auto p = gipa(g_instance, g_entries[k].name)) *g_entries[k].pfn = p;
    p_enum_physical = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(g_instance, "vkEnumeratePhysicalDevices"));
    p_create_device = reinterpret_cast<PFN_vkCreateDevice>(gipa(g_instance, "vkCreateDevice"));

    n = 0;
    p_enum_physical(g_instance, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    p_enum_physical(g_instance, &n, gpus.data());
    gpus.resize(n);
    g_physical = pick_physical_device(gpus);  // NX_GPU, default: the first discrete GPU (nvn_gpu_pick.cpp)
    if (!g_physical) {
        log("nvn/vk: no GPU");
        return false;
    }
    VkPhysicalDeviceProperties props{};
    p_vkGetPhysicalDeviceProperties(g_physical, &props);
    p_vkGetPhysicalDeviceMemoryProperties(g_physical, &g_memory);

    g_gipa = reinterpret_cast<void*>(gipa);
    // A window needs the surface; headless only needs a graphics queue (present_headless does no swapchain).
    if (!make_surface() && !plat::headless()) return false;

    p_vkGetPhysicalDeviceQueueFamilyProperties(g_physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    p_vkGetPhysicalDeviceQueueFamilyProperties(g_physical, &n, families.data());
    g_family = UINT32_MAX;
    for (uint32_t k = 0; k < n; k++) {
        VkBool32 present = VK_FALSE;
        if (g_surface) p_vkGetPhysicalDeviceSurfaceSupportKHR(g_physical, k, g_surface, &present);
        if ((families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (present || !g_surface)) {
            g_family = k;
            break;
        }
    }
    if (g_family == UINT32_MAX) {
        log("nvn/vk: no graphics + present queue");
        return false;
    }

    p_vkEnumerateDeviceExtensionProperties(g_physical, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> dext(n);
    p_vkEnumerateDeviceExtensionProperties(g_physical, nullptr, &n, dext.data());
    std::vector<const char*> dexts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    // Features: everything core the GPU has, dynamic rendering (1.3), 8-bit indices (NVN has them), clip-space
    // depth -1..1 (NVN's default depth mode, what Wonder uses), and on MoltenVK the portability subset's own
    // features, which must be enabled to be used.
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    // The translated shaders use the BaseVertex/BaseInstance builtins (the DrawParameters capability), which needs
    // the Vulkan 1.1 shaderDrawParameters feature to be enabled: without it the SPIR-V is invalid (validation
    // VUID-VkShaderModuleCreateInfo-pCode-08740) and llvmpipe's vertex path faults.
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT fgpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
    const char* gpl_env = std::getenv("NX_PIPELINE_LIBRARIES");
    const bool gpl_extensions = has_extension(dext, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                                has_extension(dext, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    if (gpl_extensions && (!gpl_env || std::strcmp(gpl_env, "0"))) {
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &gpl;
        p_vkGetPhysicalDeviceProperties2(g_physical, &properties);
    }
    struct {  // VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT, without its header (1.3-era)
        VkStructureType sType = VkStructureType(1000544000);
        void* pNext = nullptr;
        VkBool32 dynamicRenderingUnusedAttachments = VK_FALSE;
    } fdu;
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT fu8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT};
    VkPhysicalDeviceDepthClipControlFeaturesEXT fclip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    struct {  // VkPhysicalDevicePortabilitySubsetFeaturesKHR, without its header (beta extensions)
        VkStructureType sType = VkStructureType(1000163000);
        void* pNext = nullptr;
        VkBool32 fields[15] = {};
    } fport;
    features.pNext = &f11;
    f11.pNext = &f13;
    void** tail = &f13.pNext;
    if (gpl.graphicsPipelineLibraryFastLinking) {
        dexts.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        dexts.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        *tail = &fgpl, tail = &fgpl.pNext;
    }
    if (has_extension(dext, "VK_EXT_dynamic_rendering_unused_attachments")) {
        // Draws leave color slots NULL while the pipeline keeps their formats (NVN's targets come and go).
        dexts.push_back("VK_EXT_dynamic_rendering_unused_attachments");
        *tail = &fdu, tail = &fdu.pNext;
    }
    if (has_extension(dext, "VK_EXT_index_type_uint8")) {
        dexts.push_back("VK_EXT_index_type_uint8");
        *tail = &fu8, tail = &fu8.pNext;
    }
    if (has_extension(dext, "VK_EXT_depth_clip_control")) {
        dexts.push_back("VK_EXT_depth_clip_control");
        *tail = &fclip, tail = &fclip.pNext;
    }
    if (has_extension(dext, "VK_KHR_portability_subset")) {
        dexts.push_back("VK_KHR_portability_subset");
        *tail = &fport, tail = &fport.pNext;
    }
    p_vkGetPhysicalDeviceFeatures2(g_physical, &features);  // fills every chained struct with what it supports
    log("nvn/vk: shaderDrawParameters %u, dynamicRendering %u, dynamicRenderingUnusedAttachments %u",
        f11.shaderDrawParameters, f13.dynamicRendering, fdu.dynamicRenderingUnusedAttachments);
    g_depth_clip_control = fclip.depthClipControl;
    g_features = features.features;
    g_pipeline_libraries = gpl.graphicsPipelineLibraryFastLinking && fgpl.graphicsPipelineLibrary;
    log("nvn/vk: graphics pipeline libraries %s (extensions %u, fast linking %u, feature %u; NX_PIPELINE_LIBRARIES=0 disables)",
        g_pipeline_libraries ? "enabled" : "disabled: monolithic fallback", unsigned(gpl_extensions),
        gpl.graphicsPipelineLibraryFastLinking, fgpl.graphicsPipelineLibrary);
    // NX_ASTC_DECODE=1|linear|srgb: the CPU decoder even where the GPU has ASTC (to compare the two on one GPU).
    set_astc_native(g_features.textureCompressionASTC_LDR);
    log("nvn/vk: ASTC %s", astc_native() ? "native" : "decoded to RGBA8 at upload (no textureCompressionASTC_LDR)");
    log("nvn/vk: depthClamp %u, depthBiasClamp %u, depthBounds %u, depth clip control %u (extension %u)",
        g_features.depthClamp, g_features.depthBiasClamp, g_features.depthBounds, g_depth_clip_control,
        has_extension(dext, "VK_EXT_depth_clip_control") ? 1u : 0u);
    log("nvn/vk: portability: format reinterpretation %u, format swizzle %u", fport.fields[2], fport.fields[3]);
    log_device_caps(g_physical, dext);  // nvn_caps.cpp
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dexts.size());
    dci.ppEnabledExtensionNames = dexts.data();
    dci.pNext = &features;
    if (!check(p_create_device(g_physical, &dci, nullptr, &g_device), "vkCreateDevice")) return false;
    p_vkGetDeviceQueue(g_device, g_family, 0, &g_queue);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g_family;
    p_vkCreateCommandPool(g_device, &pci, nullptr, &g_pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    p_vkAllocateCommandBuffers(g_device, &cai, &g_cb);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    p_vkCreateFence(g_device, &fci, nullptr, &g_fence);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    p_vkCreateSemaphore(g_device, &sci, nullptr, &g_acquired);
    p_vkCreateSemaphore(g_device, &sci, nullptr, &g_rendered);

    // A busy submit reached 67 MB (uniforms padded to 4 KB, storage to 64 KB). Android: 128 MB, half, for an 8 GB
    // phone (docs/nvn/android-perf/MEMORY.md: the phone never filled it; big uploads have staging buffers, #72).
#if defined(__ANDROID__)
    make_upload_buffer(128ull << 20);
#else
    make_upload_buffer(256ull << 20);
#endif
    if (async_gpu() || synchronous_chunks()) // PATCH-SYNC-CHUNKS
        frame_init(g_pool, g_family, g_upload, g_upload_ptr, g_upload_size);
    if (!async_gpu())
        g_descriptors = make_descriptor_pool();
    log("nvn/vk: %s, Vulkan %u.%u, queue family %u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
        VK_API_VERSION_MINOR(props.apiVersion), g_family);
    g_failed = false;
    g_ready = true;
    return true;
}

// The window's surface, and the swapchain format from what the surface offers: B8G8R8A8_UNORM (the Mac), else
// R8G8B8A8_UNORM (Android surfaces offer no BGRA: a swapchain made with it showed nothing on a Galaxy S23), else the
// first. A new Android window (the app back from home or the lock screen) needs a new surface (gpu_present).
void* g_window = nullptr;
uint64_t g_window_gen = 0;
bool make_surface() {
    if (g_surface) p_vkDestroySurfaceKHR(g_instance, g_surface, nullptr);
    if (g_window) plat::release_window(g_window);
    g_surface = VK_NULL_HANDLE;
    g_window = plat::create_window();  // waits for a window (Android); the generation is read once it is there
    g_window_gen = plat::window_generation();
    uint64_t surface = 0;
    if (!check(VkResult(plat::vulkan_create_surface(g_instance, g_window, &surface, g_gipa)), "surface")) return false;
    g_surface = reinterpret_cast<VkSurfaceKHR>(surface);
    uint32_t n = 0;
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_physical, g_surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_physical, g_surface, &n, formats.data());
    auto offered = [&](VkFormat f) {
        for (const VkSurfaceFormatKHR& x : formats)
            if (x.format == f) return true;
        return false;
    };
    g_sc_format = offered(VK_FORMAT_B8G8R8A8_UNORM)   ? VK_FORMAT_B8G8R8A8_UNORM
                  : offered(VK_FORMAT_R8G8B8A8_UNORM) ? VK_FORMAT_R8G8B8A8_UNORM
                  : n                                  ? formats[0].format
                                                       : VK_FORMAT_B8G8R8A8_UNORM;
    log("nvn/vk: surface: %u formats offered, swapchain format %d", n, int(g_sc_format));
    return true;
}

bool make_swapchain() {
    if (g_swapchain) {
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
        present_pass_release();
        p_vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
    }
    VkSurfaceCapabilitiesKHR caps{};
    p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_physical, g_surface, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        uint32_t w = 0, h = 0;
        plat::window_size(w, h);
        extent = {w ? w : 1280, h ? h : 720};
    }
    if (!extent.width || !extent.height) return false;  // minimized
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = g_surface;
    ci.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = g_sc_format;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    // The present pass (nvn_present.cpp) draws the picture pre-rotated: the images are in the display's own
    // orientation (portrait on a phone held sideways). Without it the images stay upright (the Mac: identity).
    bool sideways = caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
    bool pass = present_pass_wanted() && !present_pass_failed();
    g_sc_current = caps.currentExtent;
    if (pass && sideways && extent.width > extent.height) std::swap(extent.width, extent.height);
    if (!pass && (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    // Some drivers report maxImageExtent in the other orientation: the larger side bounds both.
    uint32_t most = std::max(caps.maxImageExtent.width, caps.maxImageExtent.height);
    if (most) extent.width = std::min(extent.width, most), extent.height = std::min(extent.height, most);
    ci.imageExtent = extent;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ci.compositeAlpha))
        for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                              VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) {
                ci.compositeAlpha = a;
                break;
            }
    log("nvn/vk: surface %ux%u (current %ux%u), transform %u of %#x, composite alpha %#x of %#x, usage %#x",
        extent.width, extent.height, caps.currentExtent.width, caps.currentExtent.height, unsigned(caps.currentTransform),
        caps.supportedTransforms, unsigned(ci.compositeAlpha), caps.supportedCompositeAlpha,
        caps.supportedUsageFlags);
    // The game paces itself on its vsync event (hle_vi.cpp, 60 Hz): a FIFO present also waited for the display's own
    // refresh, two clocks drifting against each other (stutter near 60 fps, docs/nvn/DEBUG.md #33). MAILBOX never
    // blocks and shows the newest frame at each refresh; else IMMEDIATE (MoltenVK: no display sync in the Metal
    // layer, the macOS compositor still shows whole frames at its refresh), FIFO last. NX_FIFO=1: FIFO (DEBUG.md #62).
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t modes_n = 0;
    p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_physical, g_surface, &modes_n, nullptr);
    std::vector<VkPresentModeKHR> modes(modes_n);
    p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_physical, g_surface, &modes_n, modes.data());
    auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    if (!std::getenv("NX_FIFO")) {
        if (has(VK_PRESENT_MODE_MAILBOX_KHR))
            ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (has(VK_PRESENT_MODE_IMMEDIATE_KHR))
            ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    static const char* const mode_names[] = {"IMMEDIATE", "MAILBOX", "FIFO", "FIFO_RELAXED"};
    log("nvn/vk: present mode %s (%u modes offered)", ci.presentMode <= 3 ? mode_names[ci.presentMode] : "?", modes_n);
    ci.clipped = VK_TRUE;
    if (!check(p_vkCreateSwapchainKHR(g_device, &ci, nullptr, &g_swapchain), "vkCreateSwapchainKHR")) return false;
    uint32_t n = 0;
    p_vkGetSwapchainImagesKHR(g_device, g_swapchain, &n, nullptr);
    g_sc_images.resize(n);
    p_vkGetSwapchainImagesKHR(g_device, g_swapchain, &n, g_sc_images.data());
    g_sc_extent = extent;
    g_sc_transform = ci.preTransform;
    if (n > 8) log("nvn/vk: %u swapchain images: more than the 8 present semaphores (nvn_frames.cpp)", n);
    bool drawn = pass && present_pass_targets(g_sc_format, g_sc_images, extent, ci.preTransform);
    if (pass && !drawn && present_pass_failed()) {  // the pass is out: an upright swapchain for the blit
        log("nvn/vk: present pass failed: swapchain made again for the blit");
        return make_swapchain();
    }
    log("nvn/vk: swapchain %ux%u, %u images, transform %u, %s", extent.width, extent.height, n,
        unsigned(ci.preTransform), drawn ? "drawn by the present pass" : "blitted");
    return true;
}

}  // namespace

std::recursive_mutex& gpu_lock() { return g_gpu; }

void record_present_interval(uint32_t interval) { g_present_interval = interval; }

void save_pipeline_cache_on_exit() {
    // WM_CLOSE runs on the window thread. Serialize with graphics/compute pipeline
    // creation; saving here cannot interrupt an otherwise healthy presented frame.
    std::lock_guard lk(g_gpu);
    flush_present_samples();
    pipeline_cache_save();
    if (descriptor_cache_trace_on()) {
        auto& trace = descriptor_cache_trace();
        if (trace.save()) log("descriptor trace: saved %llu of %llu events at normal close",
            (unsigned long long)trace.retained(), (unsigned long long)trace.total());
        else log("descriptor trace: failed to save at normal close");
    }
}

VkDevice vk_device() { return g_device; }
VkPhysicalDevice vk_physical() { return g_physical; }
VkQueue vk_queue() { return g_queue; }
uint32_t vk_queue_family() { return g_family; }
bool vk_depth_clip_control() { return g_depth_clip_control; }
const VkPhysicalDeviceFeatures& vk_features() { return g_features; }
bool vk_graphics_pipeline_libraries() { return g_pipeline_libraries; }

uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t k = 0; k < g_memory.memoryTypeCount; k++)
        if ((bits >> k) & 1 && (g_memory.memoryTypes[k].propertyFlags & want) == want) return k;
    return 0;
}

// PATCH-SYNC-UPLOAD-STAGING: capacity/usage of the allocator upload_alloc uses.
uint64_t upload_capacity() { return async_gpu() ? frame_ring_size() : g_upload_size; }
uint64_t upload_bytes_used() { return async_gpu() ? frame_upload_used() : g_upload_used; }

Upload upload_alloc(uint64_t size, uint64_t align) {
    if (async_gpu()) return frame_upload_alloc(size, align);
    uint64_t at = (g_upload_used + align - 1) & ~(align - 1);
    if (at + size > g_upload_size) {
        log("nvn/vk: upload buffer full (%llu + %llu bytes)", (unsigned long long)at, (unsigned long long)size);
        at = 0;  // wraps: this submit's earlier data may be overwritten (grow the buffer when this shows)
        replay::dedup_reset();  // shared copies may be among them
    }
    g_upload_used = at + size;
    return {g_upload, at, g_upload_ptr + at};
}

Upload upload(const void* data, uint64_t size, uint64_t align) {
    Upload u = upload_alloc(size, align);
    if (data && size) std::memcpy(u.ptr, data, size);
    return u;
}

VkDescriptorSet descriptor_set(VkDescriptorSetLayout layout) {
    if (async_gpu()) return frame_descriptor_set(layout);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_descriptors;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (p_vkAllocateDescriptorSets(g_device, &ai, &set) != VK_SUCCESS) log("nvn/vk: descriptor pool exhausted");
    return set;
}

VkDescriptorPool make_descriptor_pool() {
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 65536}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16384},
                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4096},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 32768;
    dpi.poolSizeCount = uint32_t(sizeof sizes / sizeof sizes[0]);
    dpi.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    p_vkCreateDescriptorPool(g_device, &dpi, nullptr, &pool);
    return pool;
}

namespace {

void make_upload_buffer(uint64_t size) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = kUploadUsage;
    p_vkCreateBuffer(g_device, &bi, nullptr, &g_upload);
    VkMemoryRequirements req{};
    p_vkGetBufferMemoryRequirements(g_device, g_upload, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = upload_memory_type(req.memoryTypeBits);  // nvn_caps.cpp (NX_RING_CACHED)
    p_vkAllocateMemory(g_device, &ai, nullptr, &g_upload_memory);
    p_vkBindBufferMemory(g_device, g_upload, g_upload_memory, 0);
    void* p = nullptr;
    p_vkMapMemory(g_device, g_upload_memory, 0, VK_WHOLE_SIZE, 0, &p);
    g_upload_ptr = static_cast<uint8_t*>(p);
    g_upload_size = size;
}

bool begin(bool replay = false) {
    // PATCH-SYNC-CHUNKS: presentation keeps its own original command buffer.
    static const VkCommandBuffer legacy_cb = g_cb;
    if (async_gpu() || (replay && synchronous_chunks()))
        return (g_cb = frame_begin(replay)) != VK_NULL_HANDLE;
    g_cb = legacy_cb;
    p_vkResetCommandBuffer(g_cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    const bool ok=check(p_vkBeginCommandBuffer(g_cb,&bi),"vkBeginCommandBuffer");
    if (ok) counter_queries_discard(g_cb);
    return ok;
}

// Where the submitting thread's time goes, logged with the draw stats, per presented frame: the replay (recording
// into Vulkan), vkQueueSubmit (Metal encoding happens inside it), fences waited for, the rest of gpu_submit (object
// drain, image frees, write-backs), and gpu_present as a whole; bytes through the upload buffer.
struct Timing {
    uint64_t submits = 0, replay_ns = 0, encode_ns = 0, fence_ns = 0, submit_ns = 0, present_ns = 0, upload_bytes = 0;
} g_timing;

void end_and_wait(VkSemaphore wait, VkSemaphore signal) {
    uint64_t t0 = plat::monotonic_ns();
    p_vkEndCommandBuffer(g_cb);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_cb;
    if (wait) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &wait;
        si.pWaitDstStageMask = &stage;
    }
    if (signal) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &signal;
    }
    p_vkResetFences(g_device, 1, &g_fence);
    bool queued = check(p_vkQueueSubmit(g_queue, 1, &si, g_fence), "vkQueueSubmit");
    uint64_t t1 = plat::monotonic_ns();
    // PATCH-SUBMIT-TIMING: log every submit's encode and its fence wait above 250 ms, so a frame that stalls in the
    // driver (a submit that never completes) is told apart from one that stalls in the guest. Nothing here assumes the
    // fence completes: the timeout below turns a hung submit into a logged GPU hang, which the port can report.
    // 2 s at most: a frame's work takes milliseconds; longer is a shader that does not end.
    if (queued) {
        VkResult w = p_vkWaitForFences(g_device, 1, &g_fence, VK_TRUE, fence_timeout_ns());
        uint64_t waited = plat::monotonic_ns() - t1;
        if (waited > 250'000'000ull)
            log("nvn/vk: submit fence waited %.1f ms (encode %.1f ms, wait %s signal %s)", double(waited) / 1e6,
                double(t1 - t0) / 1e6, wait ? "set" : "none", signal ? "set" : "none");
        if (w == VK_TIMEOUT) gpu_hung("a submit did not finish in 2 s");
        if (check(w,"vkWaitForFences")) counter_queries_collect(g_cb);
    }
    frame_times().encode_ns += t1 - t0, frame_times().fence_ns += plat::monotonic_ns() - t1;
}

bool render_stats_enabled() {
    static const bool on = [] { const char* e = std::getenv("NX_RENDER_STATS"); return e && e[0] == '1'; }();
    return on;
}

void log_timing(uint64_t frames) {
    auto ms = [&](uint64_t ns) { return double(ns) / 1e6 / double(frames); };
    static uint64_t last = 0;  // wall clock: the real frame rate
    uint64_t now = plat::monotonic_ns();
    double fps = last ? double(frames) * 1e9 / double(now - last) : 0.0;
    last = now;
    const Timing& t = g_timing;
    uint64_t known = t.replay_ns + t.encode_ns + t.fence_ns;
    if (render_stats_enabled()) log("nvn/vk: per frame over %llu: %.1f fps, %.1f submits, replay %.2f ms, submit (encode) %.2f ms, fence wait "
        "%.2f ms, other %.2f ms, present %.2f ms, upload %.2f MB",
        (unsigned long long)frames, fps, double(t.submits) / double(frames), ms(t.replay_ns), ms(t.encode_ns),
        ms(t.fence_ns), ms(t.submit_ns > known ? t.submit_ns - known : 0), ms(t.present_ns),
        double(t.upload_bytes) / 1e6 / double(frames));
    static const bool gpu_stats = std::getenv("NX_GPU_PROFILE") != nullptr;
    if (render_stats_enabled() || gpu_stats) frame_log(frames);
    cpu_replay_profile_log(frames);
    creation_log(frames);  // pipelines and ASTC decodes of the window; saves the pipeline cache now and then
    g_timing = {};
}

// gpu_present's time, whatever way it returns.
struct PresentTimer {
    uint64_t t0 = plat::monotonic_ns();
    ~PresentTimer() {
        const uint64_t now = plat::monotonic_ns();
        g_timing.present_ns += now - t0;
    }
};

}  // namespace

uint64_t draw_take_dump_request();          // nvn_draw.cpp

namespace {
std::shared_ptr<const DeferredValues> g_deferred;  // the submit being replayed (replay thread only)
}
const DeferredValues* current_deferred() { return g_deferred.get(); }

void gpu_submit(const std::vector<std::shared_ptr<CmdList>>& lists, std::shared_ptr<const DeferredValues> deferred) {
    g_deferred = std::move(deferred);
    std::lock_guard lk(g_gpu);
    // NX_SHADER_STATS: a submit that reflects/paches/compiles on first use blocks the loop that waits for it, and
    // there is no present log until it returns. Start/end lines bracket it, so a start without an end is the stall.
    const bool stats_on = host_stats_on();
    const uint64_t stats_frame = nx::g_frame.load();
    const HostStatsSnapshot stats_before = stats_on ? host_stats_snapshot() : HostStatsSnapshot{};
    const uint64_t stats_draws_before = replay::g_stats.total;
    const uint64_t stats_replay_before = g_timing.replay_ns, stats_fence_before = g_timing.fence_ns;
    static uint64_t stats_submits = 0;
    const bool stats_start = stats_on && stats_frame >= 1 && stats_frame < 300;
    if (stats_start)
        log("NSUB start f=%llu lists=%zu draws=%llu refl=%llu modules=%llu pipes=%llu", (unsigned long long)stats_frame,
            lists.size(), (unsigned long long)replay::g_stats.total, (unsigned long long)stats_before.reflect_calls,
            (unsigned long long)stats_before.module_calls, (unsigned long long)stats_before.pipe_builds);
    uint64_t t_in = plat::monotonic_ns();
    // NX_SHADER_STATS: the submit's phases, so a slow one is not just "not replay and not the fence". 0 pre, 1 setup,
    // 2 replay, 3 wait, 4 write-backs, 5 profile/dump.
    uint64_t ph[8] = {};
    ph[0] = t_in;
    const FrameTimes f_in = frame_times();
    uint64_t lists_epoch = 0;
    for (auto& l : lists) lists_epoch = std::max(lists_epoch, l->epoch);
    ReplayScope replay(lists_epoch);  // the texture mark (#55, #57), then drain_objects (under the GPU lock, #50)
    if (!init()) return;
    CpuReplaySession cpu_profile(g_frame.load(std::memory_order_relaxed));
    bool async = async_gpu();
    if (!async) {  // the previous submit was waited for: all of it is free
        free_retired_images(UINT64_MAX);
        p_vkResetDescriptorPool(g_device, g_descriptors, 0);
        g_upload_used = 0;
        maintain_image_residency(); // no main command buffer is recording yet
    } else if (pipelined()) {  // what the retired submits were the last to use (they free nothing themselves)
        free_retired_images(frame_completed());
    }
    if (!begin(true)) return;
    draw_begin_submit();
    rdoc_capture_begin(stats_frame, lists);  // opt-in only; inspect the same nested-list snapshots as replay
    gpu_profile_begin(g_cb);
    zero_draws_begin_submit(g_cb);
    ph[1] = plat::monotonic_ns();
    // Pipelined: the part up to the last dispatch is queued as soon as it is recorded (nvn_frames.cpp). Not with the
    // profile or the zero-draw queries: they span the submit, which is then waited for whole.
    size_t split_after = gpu_profile_on() || zero_draws_on() ? SIZE_MAX : frame_plan_split(lists);
    uint64_t t0 = plat::monotonic_ns();
    const FrameTimes f0 = frame_times();
    Targets st;
    for (size_t k = 0; k < lists.size(); k++) {
        replay_list(g_cb, st, *lists[k], 0);
        // After the last list with a dispatch, unless nothing follows it (replay_list may have split inside a list).
        g_cb = k == split_after && k + 1 < lists.size() ? frame_split(g_cb) : frame_cb(g_cb);
    }
    draw_end_rendering(g_cb);
    nx::nvn::draw_end_frame(g_cb);  // NX_SNAP_PASSES: the frame's per-pass report and end-of-pass snapshots
    const FrameTimes f1 = frame_times();  // the first part's submit and ring waits are not replay time
    g_timing.submits++;
    g_timing.replay_ns += plat::monotonic_ns() - t0 - (f1.encode_ns - f0.encode_ns) - (f1.fence_ns - f0.fence_ns);
    g_timing.upload_bytes += async ? frame_upload_used() : g_upload_used;
    gpu_profile_mark(g_cb, "end");
    ph[2] = plat::monotonic_ns();
    if (async || synchronous_chunks()) // PATCH-SYNC-CHUNKS: all parts retire before a synchronous return
        frame_submit(VK_NULL_HANDLE, VK_NULL_HANDLE, draw_take_write_backs(),
                     !async || gpu_profile_on() || zero_draws_on() || debug_snapshots_pending());
    else
        end_and_wait(VK_NULL_HANDLE, VK_NULL_HANDLE);
    ph[3] = plat::monotonic_ns();
    rdoc_capture_end(stats_frame);  // NX_RDCAP: the frame's submit is in, so the capture is one complete frame
    draw_end_submit();  // not waited for: snapshots only (the write-backs went with the submit)
    ph[4] = plat::monotonic_ns();
    gpu_profile_collect(), zero_draws_collect();
    debug_dump_requested(draw_take_dump_request());  // reads back in a submit of its own, which it waits for
    ph[5] = plat::monotonic_ns();
    const FrameTimes f2 = frame_times();
    g_timing.encode_ns += f2.encode_ns - f_in.encode_ns, g_timing.fence_ns += f2.fence_ns - f_in.fence_ns;
    const uint64_t stats_end_ns = plat::monotonic_ns();
    g_timing.submit_ns += stats_end_ns - t_in;
    note_submit_cost(g_timing.replay_ns - stats_replay_before,
                     f2.encode_ns - f_in.encode_ns, f2.fence_ns - f_in.fence_ns,
                     stats_end_ns - t_in, replay::g_stats.total - stats_draws_before);
    if (stats_on) {
        stats_submits++;
        const uint64_t elapsed = stats_end_ns - t_in;
        if (stats_start || elapsed > 20'000'000ull) {
            const HostStatsSnapshot a = stats_before, b = host_stats_snapshot();
            log("NSUB end f=%llu %.1fms draws=+%llu replay=%.1fms fence=%.1fms rfl=+%llu %.1fms %lluKB mod=+%llu "
                "%.1fms pipe=+%llu %.1fms hit=+%llu ev=+%llu",
                (unsigned long long)stats_frame, double(elapsed) / 1e6,
                (unsigned long long)(replay::g_stats.total - stats_draws_before),
                double(g_timing.replay_ns - stats_replay_before) / 1e6,
                double(g_timing.fence_ns - stats_fence_before) / 1e6,
                (unsigned long long)(b.reflect_calls - a.reflect_calls),
                double(b.reflect_ns - a.reflect_ns) / 1e6, (unsigned long long)((b.reflect_bytes - a.reflect_bytes) >> 10),
                (unsigned long long)(b.module_calls - a.module_calls), double(b.module_ns - a.module_ns) / 1e6,
                (unsigned long long)(b.pipe_builds - a.pipe_builds), double(b.pipe_build_ns - a.pipe_build_ns) / 1e6,
                (unsigned long long)(b.pipe_hits - a.pipe_hits), (unsigned long long)(b.pipe_evicted - a.pipe_evicted));
            if (elapsed > 100'000'000ull || stats_frame <= 12)
                log("NSUB phase f=%llu pre=%.1f replay=%.1f wait=%.1f wb=%.1f post=%.1f", (unsigned long long)stats_frame,
                    double(ph[1] - ph[0]) / 1e6, double(ph[2] - ph[1]) / 1e6, double(ph[3] - ph[2]) / 1e6,
                    double(ph[4] - ph[3]) / 1e6, double(stats_end_ns - ph[5]) / 1e6);
        }
    }
}

// Headless: the presented texture is only counted, logged and dumped (no swapchain). Nothing is submitted unless a
// frame dump is due: the empty submit was a Metal command buffer and a fence wait per frame.
void present_headless(uint64_t texture) {
    GpuImage* src = image_of(texture);  // made here if new, as before (the targets rendered into it share it, #44)
    static uint64_t presents = 0;
    presents++;
    if (host_stats_on() && presents <= 200)
        log("NP p=%llu f=%llu draws=%llu", (unsigned long long)presents, (unsigned long long)nx::g_frame.load(),
            (unsigned long long)replay::g_stats.total);
    // NX_PRESENT_TRACE=1: the first presents' texture identity and image state (why a frame reads back black).
    static const bool present_trace = std::getenv("NX_PRESENT_TRACE") != nullptr;
    static int traced = 0;
    if (present_trace && (traced < 12 || (presents % 1200 == 0 && traced < 40))) {
        traced++;
        log("nvn/vk: present %llu texture %llx image %p %ux%u fmt %d layout %d rendered %d uploaded %d texels %d at %llu",
            (unsigned long long)presents, (unsigned long long)texture, (void*)src, src ? src->width : 0u,
            src ? src->height : 0u, src ? int(src->format) : 0, src ? int(src->layout) : 0, src ? int(src->rendered) : 0,
            src ? int(src->uploaded) : 0, src ? int(src->texels) : 0,
            src ? (unsigned long long)src->rendered_at : 0ull);
    }
    if (render_stats_enabled() && presents % (presents < 300 ? 60 : 300) == 0) draw_log_stats();
    if (presents % 60 == 0) log_timing(60), gpu_profile_log(60);
    if (presents % 300 == 0) zero_draws_log();
    // NX_PRESENT_TEST_ALL=1 (with NX_PRESENT_TEST): the present pass runs for every frame, and its submit is timed.
    static const bool every = std::getenv("NX_PRESENT_TEST_ALL") != nullptr;
    bool due = frame_dump_due(presents);
    if (!due && !every) return;
    static uint64_t timed_ns = 0, timed = 0;
    const uint64_t t0 = plat::monotonic_ns();
    if (src && src->layout != VK_IMAGE_LAYOUT_UNDEFINED && begin()) {
        GpuImage* shown = src;  // NX_PRESENT_TEST: what the present pass would put on a display (nvn_present.cpp)
        if (GpuImage* test = present_pass_test_target(); test && present_pass_record(g_cb, *src, nullptr, 0))
            test->layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, shown = test;
        transition(g_cb, *shown, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        // NX_PRESENT_FILL=RRGGBB: bisecting "why does every readback come back black". A vkCmdClearColorImage of the
        // presented image, in this very command buffer and right before the copy to host, is the smallest write the
        // device can do. If the dumped file shows this colour, the command buffer, the image and the readback all
        // work, and black means the game's own draws put nothing there. If it is still black, the device is not
        // storing these writes at all (a host/driver fault, not a rendering defect).
        static const int fill = [] {
            const char* e = std::getenv("NX_PRESENT_FILL");
            return e ? int(std::strtol(e, nullptr, 16)) : -1;
        }();
        if (fill >= 0) {
            transition(g_cb, *shown, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue v{};
            v.float32[0] = float((fill >> 16) & 0xFF) / 255.0f;
            v.float32[1] = float((fill >> 8) & 0xFF) / 255.0f;
            v.float32[2] = float(fill & 0xFF) / 255.0f;
            v.float32[3] = 1.0f;
            VkImageSubresourceRange rr{shown->aspect, 0, 1, 0, 1};
            p_vkCmdClearColorImage(g_cb, shown->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rr);
            transition(g_cb, *shown, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        }
        bool dump = due && frame_dump_record(g_cb, *shown);
        if (async_gpu())
            frame_submit(VK_NULL_HANDLE, VK_NULL_HANDLE, {}, dump);  // a dumped frame is waited for
        else
            end_and_wait(VK_NULL_HANDLE, VK_NULL_HANDLE);
        if (dump) frame_dump_write(*shown, presents);
        if (every && !due && ++timed % 120 == 0) {
            log("nvn/vk: present test: pass + wait %.2f ms/frame over the last %llu", double(timed_ns) / 1e6 / 120, 120ull);
            timed_ns = 0;
        } else if (every && !due) {
            timed_ns += plat::monotonic_ns() - t0;
        }
    }
    debug_dump_textures(presents);
}

void gpu_present(uint64_t texture, const int32_t* crop) {
    plat::perf_hint_thread();  // the thread that presents takes part in the frame (perf_hint.cpp)
    std::lock_guard lk(g_gpu);
    PresentTimer timer;
    drain_objects();  // under the GPU lock, as in gpu_submit
    if (!init()) return;
    // PATCH-PRESENT-DRAIN (diagnostic, NX_PRESENT_DRAIN=1): wait for ALL GPU work before this present.
    //
    // Why: the news viewport alternates bright/dark, the recorded commands and every resolved resource are identical
    // per frame, yet the same build goes UNIFORMLY DARK when a diagnostic logs per line (nview2, blend1: ten
    // consecutive frames at 91.5-91.7% dark) and alternates when logging is light (dummy1: 6484-6491 dark, 6492
    // bright at 7.2%). A defect whose PRESENCE depends on how fast the host loop runs is a synchronisation/timing
    // hazard, not a data defect. A full drain per present is the bluntest possible ordering probe: if the flicker
    // disappears with it, the hazard is in the submit/present ordering and the fix belongs in the barrier/semaphore
    // handoff, not in any rendering path.
    static const bool present_drain = std::getenv("NX_PRESENT_DRAIN") != nullptr;
    if (present_drain) {
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
    }
    if (!async_gpu() || pipelined()) free_retired_images(async_gpu() ? frame_completed() : UINT64_MAX);
    if (plat::headless()) return present_headless(texture);
    if (plat::window_minimized()) return;
    if (plat::window_generation() != g_window_gen) {  // Android: a new window after home or the lock screen
        if (async_gpu()) frame_wait_all();
        p_vkDeviceWaitIdle(g_device);
        present_pass_release();
        if (g_swapchain) p_vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
        log("nvn/vk: new window: surface and swapchain re-made");
        if (!make_surface()) return;
    }
    if (!g_swapchain && !make_swapchain()) return;
    uint32_t index = 0;
    VkSemaphore acquired = async_gpu() ? frame_acquire_semaphore() : g_acquired;
    VkResult r = p_vkAcquireNextImageKHR(g_device, g_swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        make_swapchain();
        return;
    }
    if (!check(r, "vkAcquireNextImageKHR") || !begin()) return;
    GpuImage* src = image_of(texture);
    GpuImage dst;
    dst.image = g_sc_images[index];
    dst.format = g_sc_format;
    if (src) {
        if (src->layout == VK_IMAGE_LAYOUT_UNDEFINED) {  // never rendered: dark grey, to tell it from a failure
            transition(g_cb, *src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue v{{0.08f, 0.08f, 0.1f, 1.0f}};
            VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            p_vkCmdClearColorImage(g_cb, src->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rr);
        }
    }
    bool drawn = src && present_pass_record(g_cb, *src, crop, index);  // nvn_present.cpp: leaves dst PRESENT_SRC
    if (src && !drawn) transition(g_cb, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (!drawn) transition(g_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (src && !drawn) {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(src->width), int32_t(src->height), 1};
        if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] + crop[2] <= int32_t(src->width) &&
            crop[1] + crop[3] <= int32_t(src->height))  // nvnWindowSetCrop
            blit.srcOffsets[0] = {crop[0], crop[1], 0}, blit.srcOffsets[1] = {crop[0] + crop[2], crop[1] + crop[3], 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {int32_t(g_sc_extent.width), int32_t(g_sc_extent.height), 1};
        p_vkCmdBlitImage(g_cb, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    if (!drawn) transition(g_cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    static uint64_t presents = 0;
    presents++;
    if (render_stats_enabled() && presents % (presents < 300 ? 60 : 300) == 0) draw_log_stats();
    if (presents % 60 == 0) log_timing(60), gpu_profile_log(60);
    if (presents % 300 == 0) zero_draws_log();
    frame_sig_flush(presents);
    const bool due = frame_dump_due(presents);
    bool dump = src && due;
    if (dump) transition(g_cb, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);  // the present pass left it sampled
    dump = dump && frame_dump_record(g_cb, *src);
    // NX_DUMP_SC=1: also dump the swapchain image the driver scans out, copied right after the blit that filled it (so
    // it still holds the frame, and no second submit is needed). The dump above is the game's window texture; a window
    // that shows something else (a flicker, a missing model) is only ever visible in the image the driver presents, and
    // nothing else reads that one back.
    static const bool dump_sc = std::getenv("NX_DUMP_SC") != nullptr;
    bool dump_swap = false;
    if (dump_sc && due && src && !drawn) {  // dst is PRESENT_SRC here: the blit just wrote every pixel of it
        dst.width = g_sc_extent.width, dst.height = g_sc_extent.height, dst.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        transition(g_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        dump_swap = frame_dump_record(g_cb, dst, 1);
        transition(g_cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);  // back, in the same command buffer
    }
    VkSemaphore rendered = async_gpu() ? frame_rendered_semaphore(index) : g_rendered;
    if (async_gpu())  // the blit's fence is not waited for (vkQueuePresentKHR waits on `rendered`); a dumped frame is
        frame_submit(acquired, rendered, {}, dump);
    else
        end_and_wait(acquired, rendered);
    if (dump) frame_dump_write(*src, presents);
    if (dump_swap) frame_dump_write(dst, presents, 1, "_sc");
    if (due) debug_dump_textures(presents);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &index;
    r = p_vkQueuePresentKHR(g_queue, &pi);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        const uint64_t now = plat::monotonic_ns();
        sample_present(now);
#if defined(_WIN32)
        plat::fps_presented(now);
#endif
    }
    plat::frame_presented();  // cores, CPU time, present intervals (frame_stats.cpp)
    // SUBOPTIMAL re-makes the swapchain only when the surface size changed: Android returns it for every present when
    // the swapchain's transform is not the display's (a Galaxy S23 did for Hades), a rebuild per frame.
    bool remake = r == VK_ERROR_OUT_OF_DATE_KHR;
    if (r == VK_SUBOPTIMAL_KHR) {  // compared with what the swapchain was made from (its extent may be turned)
        VkSurfaceCapabilitiesKHR caps{};
        p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_physical, g_surface, &caps);
        remake = caps.currentExtent.width != g_sc_current.width || caps.currentExtent.height != g_sc_current.height ||
                 (present_pass_wanted() && !present_pass_failed() && caps.currentTransform != g_sc_transform);
    }
    if (remake) make_swapchain();
}

}  // namespace nx::nvn
