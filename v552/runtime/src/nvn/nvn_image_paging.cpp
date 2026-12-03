// Lossless residency for cold uncompressed colour targets. This module never decides
// that GPU contents are obsolete: the exact mip bytes survive until storage ends.
#include "nvn_vk.h"
#include "image_disk_backing.h"
#include "image_backing_worker.h"
#include "platform.h"
#include "recomp_paths.h"
#include <algorithm>
#include <limits>
#include <vector>
namespace nx::nvn {
using namespace nx::vk;
VkQueue vk_queue();
uint32_t vk_queue_family();
namespace {
struct PagingContext {
    VkDevice device{};VkCommandPool pool{};VkCommandBuffer command{};VkFence fence{};
    VkBuffer buffer{};VkDeviceMemory memory{};uint8_t* mapped=nullptr;uint64_t capacity=0;
    void clear(){
        if(!device)return;
        if(mapped)p_vkUnmapMemory(device,memory);
        if(buffer)p_vkDestroyBuffer(device,buffer,nullptr);
        if(memory)p_vkFreeMemory(device,memory,nullptr);
        if(fence)p_vkDestroyFence(device,fence,nullptr);
        if(pool)p_vkDestroyCommandPool(device,pool,nullptr);
        *this={};
    }
    bool prepare(uint64_t bytes){
        if(!bytes||bytes>(64ull<<20))return false;
        if(!device){
            device=vk_device();
            VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pi.queueFamilyIndex=vk_queue_family();
            if(p_vkCreateCommandPool(device,&pi,nullptr,&pool)!=VK_SUCCESS){clear();return false;}
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool;
            ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if(p_vkAllocateCommandBuffers(device,&ai,&command)!=VK_SUCCESS||p_vkCreateFence(device,&fi,nullptr,&fence)!=VK_SUCCESS){clear();return false;}
        }
        if(bytes<=capacity)return true;
        if(mapped)p_vkUnmapMemory(device,memory);mapped=nullptr;
        if(buffer)p_vkDestroyBuffer(device,buffer,nullptr);buffer={};
        if(memory)p_vkFreeMemory(device,memory,nullptr);memory={};capacity=0;
        uint64_t size=65536;while(size<bytes)size*=2;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=size;
        bi.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if(p_vkCreateBuffer(device,&bi,nullptr,&buffer)!=VK_SUCCESS)return false;
        VkMemoryRequirements req{};p_vkGetBufferMemoryRequirements(device,buffer,&req);
        VkPhysicalDeviceMemoryProperties props{};p_vkGetPhysicalDeviceMemoryProperties(vk_physical(),&props);
        uint32_t type=UINT32_MAX;
        const auto flags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        // CPU reads must prefer cached host memory; a write-combined upload
        // heap can make hashing/writing readback bytes needlessly expensive.
        for(uint32_t n=0;n<props.memoryTypeCount;++n)if((req.memoryTypeBits>>n&1)&&(props.memoryTypes[n].propertyFlags&flags)==flags){
            if(type==UINT32_MAX)type=n;
            if(props.memoryTypes[n].propertyFlags&VK_MEMORY_PROPERTY_HOST_CACHED_BIT){type=n;break;}
        }
        if(type==UINT32_MAX)return false;
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};mi.allocationSize=req.size;mi.memoryTypeIndex=type;
        void* ptr=nullptr;
        if(p_vkAllocateMemory(device,&mi,nullptr,&memory)!=VK_SUCCESS||p_vkBindBufferMemory(device,buffer,memory,0)!=VK_SUCCESS||
           p_vkMapMemory(device,memory,0,VK_WHOLE_SIZE,0,&ptr)!=VK_SUCCESS)return false;
        mapped=static_cast<uint8_t*>(ptr);capacity=size;return true;
    }
    bool begin(){
        if(p_vkResetCommandBuffer(command,0)!=VK_SUCCESS)return false;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        return p_vkBeginCommandBuffer(command,&bi)==VK_SUCCESS;
    }
    bool submit(bool wait=true){
        if(p_vkEndCommandBuffer(command)!=VK_SUCCESS||p_vkResetFences(device,1,&fence)!=VK_SUCCESS)return false;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&command;
        VkResult result=p_vkQueueSubmit(vk_queue(),1,&si,fence);
        if(result==VK_ERROR_DEVICE_LOST)gpu_hung("image residency queue submission");
        if(result!=VK_SUCCESS)gpu_hung("image residency queue submission failed");
        if(!wait)return true;
        result=p_vkWaitForFences(device,1,&fence,VK_TRUE,2'000'000'000ull);
        if(result!=VK_SUCCESS)gpu_hung("image residency transfer fence");
        return result==VK_SUCCESS;
    }
};
PagingContext& context(){static auto* value=new PagingContext;return *value;}
uint64_t g_spills=0,g_restores=0,g_paging_ns=0;
uint32_t texel_bytes(VkFormat format){
    switch(format){
    case VK_FORMAT_R8_UNORM:case VK_FORMAT_R8_SNORM:case VK_FORMAT_R8_UINT:case VK_FORMAT_R8_SINT:return 1;
    case VK_FORMAT_R16_SFLOAT:case VK_FORMAT_R16_UNORM:case VK_FORMAT_R16_SNORM:case VK_FORMAT_R16_UINT:case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R8G8_UNORM:case VK_FORMAT_R8G8_SNORM:case VK_FORMAT_R8G8_UINT:case VK_FORMAT_R8G8_SINT:return 2;
    case VK_FORMAT_R32G32_SFLOAT:case VK_FORMAT_R32G32_UINT:case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:case VK_FORMAT_R16G16B16A16_UNORM:case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:case VK_FORMAT_R16G16B16A16_SINT:return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT:case VK_FORMAT_R32G32B32A32_UINT:case VK_FORMAT_R32G32B32A32_SINT:return 16;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R8G8B8A8_UNORM:case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_SNORM:case VK_FORMAT_R8G8B8A8_UINT:case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16G16_SFLOAT:case VK_FORMAT_R16G16_UNORM:case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R32_SFLOAT:case VK_FORMAT_R32_UINT:case VK_FORMAT_R32_SINT:
    case VK_FORMAT_B8G8R8A8_UNORM:case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:case VK_FORMAT_A2B10G10R10_UINT_PACK32:return 4;
    default:return 0;
    }
}
struct CopyPlan {std::vector<VkBufferImageCopy> copies;uint64_t bytes=0;};
CopyPlan copy_plan(const GpuImage& image){
    CopyPlan plan;
    for(uint32_t level=0;level<image.levels;++level){
        uint32_t width=(std::max)(1u,image.width>>level),height=(std::max)(1u,image.height>>level);
        // Four-byte alignment also covers transfer-only queues and odd-sized
        // R8/RG8 mip tails. Every layer of a mip is stored contiguously.
        plan.bytes=(plan.bytes+3)&~uint64_t(3);
        VkBufferImageCopy copy{};copy.bufferOffset=plan.bytes;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,level,0,image.layers};
        copy.imageExtent={width,height,1};plan.copies.push_back(copy);plan.bytes+=uint64_t(width)*height*image.layers*texel_bytes(image.format);
    }
    return plan;
}
void barrier(VkCommandBuffer command,VkImage image,uint32_t levels,uint32_t layers,VkImageLayout from,VkImageLayout to){
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.image=image;b.oldLayout=from;b.newLayout=to;
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,levels,0,layers};
    b.srcAccessMask=from==VK_IMAGE_LAYOUT_UNDEFINED?0:VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    p_vkCmdPipelineBarrier(command,from==VK_IMAGE_LAYOUT_UNDEFINED?VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
}
bool record_readback(PagingContext& ctx,const GpuImage& image,const CopyPlan& plan){
    if(!ctx.begin())return false;
    uint64_t end=0;
    for(const auto& copy:plan.copies){if(copy.bufferOffset>end)std::memset(ctx.mapped+end,0,size_t(copy.bufferOffset-end));
        end=copy.bufferOffset+uint64_t(copy.imageExtent.width)*copy.imageExtent.height*image.layers*texel_bytes(image.format);}
    barrier(ctx.command,image.image,image.levels,image.layers,image.layout,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    p_vkCmdCopyImageToBuffer(ctx.command,image.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,ctx.buffer,uint32_t(plan.copies.size()),plan.copies.data());
    barrier(ctx.command,image.image,image.levels,image.layers,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,image.layout);
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};host.buffer=ctx.buffer;host.size=VK_WHOLE_SIZE;
    host.srcQueueFamilyIndex=host.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    host.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;host.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    p_vkCmdPipelineBarrier(ctx.command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,0,nullptr,1,&host,0,nullptr);
    return true;
}
struct PendingSpill {
    PagingContext readback;
    std::unique_ptr<ImageBackingWorker> worker;
    std::shared_ptr<GpuImage> image;
    VkImage native{};
    VkImageLayout layout{};
    uint64_t used=0,written=0,bytes=0,started=0;
    bool writing=false;
    uint64_t queued=0,committed=0,canceled=0,failed=0,foreground_peak_ns=0,worker_peak_ns=0;
    bool unchanged()const{return image&&image->image==native&&!image->backing_released&&
        image->last_access_submit==used&&image->rendered_at==written&&image->layout==layout;}
    void release(){retire_image(std::move(image));writing=false;}
};
PendingSpill& pending(){static auto* value=new PendingSpill;return *value;}
#ifdef NX_IMAGE_PAGING_TEST
std::atomic<unsigned> test_delay_ms{0};
std::atomic<bool> test_write_failure{false};
#endif
}
bool image_can_page(const GpuImage& image){
    const auto& ci=image.paging_create;
    const bool ordinary=image.view_type==VK_IMAGE_VIEW_TYPE_2D&&image.layers==1;
    const bool array=image.view_type==VK_IMAGE_VIEW_TYPE_2D_ARRAY&&image.layers>=1;
    const bool cube=(image.view_type==VK_IMAGE_VIEW_TYPE_CUBE&&image.layers==6)||
        (image.view_type==VK_IMAGE_VIEW_TYPE_CUBE_ARRAY&&image.layers>=6&&image.layers%6==0);
    const bool view=ordinary||array||(cube&&image.width==image.height&&(ci.flags&VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT));
    const VkImageCreateFlags non_dense=VK_IMAGE_CREATE_SPARSE_BINDING_BIT|VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT|
        VK_IMAGE_CREATE_SPARSE_ALIASED_BIT|VK_IMAGE_CREATE_PROTECTED_BIT|VK_IMAGE_CREATE_DISJOINT_BIT;
    const bool supported=ci.sType==VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO&&!ci.pNext&&!ci.queueFamilyIndexCount&&
        ci.imageType==VK_IMAGE_TYPE_2D&&ci.format==image.format&&texel_bytes(ci.format)&&
        ci.extent.width==image.width&&ci.extent.height==image.height&&ci.extent.depth==1&&
        ci.mipLevels==image.levels&&ci.arrayLayers==image.layers&&!(ci.flags&non_dense)&&
        ci.samples==VK_SAMPLE_COUNT_1_BIT&&view&&image.aspect==VK_IMAGE_ASPECT_COLOR_BIT&&image.depth==1&&
        image.levels>=1&&image.levels<=32&&image.width&&image.height&&!image.block_renderable&&
        (ci.usage&(VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT))==
            (VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if(!supported||image.backing_released)return false;
    uint64_t bytes=0;
    for(uint32_t level=0;level<image.levels;++level){
        const uint64_t pixels=uint64_t((std::max)(1u,image.width>>level))*(std::max)(1u,image.height>>level);
        bytes=(bytes+3)&~uint64_t(3);
        if(pixels>((64ull<<20)-bytes)/(uint64_t(texel_bytes(image.format))*image.layers))return false;
        bytes+=pixels*texel_bytes(image.format)*image.layers;
    }
    return bytes!=0;
}
bool spill_image_to_disk(GpuImage& image){
    if(!image.image||image.disk_backing||!image_can_page(image)||image.layout==VK_IMAGE_LAYOUT_UNDEFINED)return false;
    auto plan=copy_plan(image);auto& ctx=context();if(!ctx.prepare(plan.bytes))return false;
    // Every reader on the one queue must retire before freeing native handles,
    // including the previous frame's presentation and synchronous chunks.
    VkResult idle=p_vkQueueWaitIdle(vk_queue());
    if(idle==VK_ERROR_DEVICE_LOST)gpu_hung("image residency queue idle");
    if(idle!=VK_SUCCESS||!record_readback(ctx,image,plan))return false;
    const uint64_t start=plat::monotonic_ns();if(!ctx.submit())return false;
    auto file=ImageDiskBacking::create(ctx.mapped,size_t(plan.bytes),plat::cache_root()+"/image-backing");
    if(!file){static uint64_t failures=0;if(++failures==1||failures%128==0)log("nvn/vk: image backing unavailable; keeping GPU contents resident (%llu failures)",(unsigned long long)failures);return false;}
    // A checked full write owns every mip before any Vulkan resource is freed.
    image.disk_backing=std::move(file);forget_image_views(image);
    if(image.view)p_vkDestroyImageView(vk_device(),image.view,nullptr);
    p_vkDestroyImage(vk_device(),image.image,nullptr);discard_image_memory(image.memory);
    g_image_live_bytes-=image.bytes;--g_image_live_count;image_stats_sub(image.nvn_format,image.bytes);
    image.image={};image.memory={};image.view={};++g_spills;g_paging_ns+=plat::monotonic_ns()-start;return true;
}
bool image_spill_pending(){return bool(pending().image);}
bool queue_image_spill(const std::shared_ptr<GpuImage>& image){
    auto& job=pending();
    if(job.image||!image||!image->image||image->disk_backing||!image_can_page(*image)||image->layout==VK_IMAGE_LAYOUT_UNDEFINED)return false;
    const uint64_t start=plat::monotonic_ns();
    auto plan=copy_plan(*image);
    if(!job.readback.prepare(plan.bytes)||!record_readback(job.readback,*image,plan)||!job.readback.submit(false))return false;
    job.image=image;job.native=image->image;job.layout=image->layout;job.used=image->last_access_submit;
    job.written=image->rendered_at;job.bytes=plan.bytes;job.started=start;job.writing=false;++job.queued;
    job.foreground_peak_ns=std::max(job.foreground_peak_ns,plat::monotonic_ns()-start);
    return true;
}
void poll_image_spill(uint64_t epoch){
    auto& job=pending();if(!job.image)return;
    const uint64_t start=plat::monotonic_ns();
    struct Timer{PendingSpill& job;uint64_t start;~Timer(){job.foreground_peak_ns=std::max(job.foreground_peak_ns,plat::monotonic_ns()-start);}} timer{job,start};
    if(!job.writing){
        VkResult status=p_vkGetFenceStatus(vk_device(),job.readback.fence);
        if(status==VK_NOT_READY){if(start-job.started>2'000'000'000ull)gpu_hung("asynchronous image readback fence");return;}
        if(status!=VK_SUCCESS)gpu_hung("asynchronous image readback fence failed");
        if(!job.unchanged()){
            ++job.canceled;job.image->paging_protect_until=epoch+120;job.release();return;
        }
        if(!job.worker)job.worker=std::make_unique<ImageBackingWorker>([](const void* data,size_t bytes,const std::string& directory){
#ifdef NX_IMAGE_PAGING_TEST
            if(auto delay=test_delay_ms.load())std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            if(test_write_failure.load())return std::shared_ptr<ImageDiskBacking>{};
#endif
            return ImageDiskBacking::create(data,bytes,directory);
        });
        if(!job.worker->start(job.readback.mapped,size_t(job.bytes),plat::cache_root()+"/image-backing")){
            ++job.failed;job.image->paging_retry_after=epoch+120;job.release();return;
        }
        job.writing=true;
    }
    std::shared_ptr<ImageDiskBacking> file;uint64_t elapsed=0;
    if(!job.worker->take(file,elapsed))return;
    job.worker_peak_ns=std::max(job.worker_peak_ns,elapsed);
    auto& image=*job.image;
    if(!file){++job.failed;image.paging_retry_after=epoch+120;}
    else if(!job.unchanged()){++job.canceled;image.paging_protect_until=epoch+120;}
    else{
        image.disk_backing=std::move(file);forget_image_views(image);
        if(image.view)p_vkDestroyImageView(vk_device(),image.view,nullptr);
        p_vkDestroyImage(vk_device(),image.image,nullptr);discard_image_memory(image.memory);
        g_image_live_bytes-=image.bytes;--g_image_live_count;image_stats_sub(image.nvn_format,image.bytes);
        image.image={};image.memory={};image.view={};++g_spills;++job.committed;
    }
    g_paging_ns+=plat::monotonic_ns()-job.started;
    // Graveyard entries can disappear while the job pins the image. Retire
    // this reference too, so a canceled final owner cannot strand native memory.
    job.release();
}
#ifdef NX_IMAGE_PAGING_TEST
void image_paging_test_delay(unsigned ms,bool fail){test_delay_ms=ms;test_write_failure=fail;}
#endif
bool restore_image_from_disk(GpuImage& image){
    if(image.image)return true;
    if(!image.disk_backing||!image_can_page(image)||image.backing_released)return false;
    auto plan=copy_plan(image);auto& ctx=context();if(!ctx.prepare(plan.bytes))return false;
    const uint64_t start=plat::monotonic_ns();
    if(!image.disk_backing->read(ctx.mapped,size_t(plan.bytes))){log("nvn/vk: image backing read/integrity failure; preserved backing is not replaced with empty contents");return false;}
    VkImage created{};VkDeviceMemory memory{};VkImageView view{};
    auto cleanup=[&]{if(view)p_vkDestroyImageView(vk_device(),view,nullptr);if(created)p_vkDestroyImage(vk_device(),created,nullptr);if(memory)discard_image_memory(memory);};
    if(p_vkCreateImage(vk_device(),&image.paging_create,nullptr,&created)!=VK_SUCCESS)return false;
    VkMemoryRequirements req{};p_vkGetImageMemoryRequirements(vk_device(),created,&req);
    VkPhysicalDeviceMemoryProperties props{};p_vkGetPhysicalDeviceMemoryProperties(vk_physical(),&props);uint32_t type=UINT32_MAX;
    for(uint32_t n=0;n<props.memoryTypeCount;++n)if((req.memoryTypeBits>>n&1)&&(props.memoryTypes[n].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){type=n;break;}
    if(type==UINT32_MAX){cleanup();return false;}
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};mi.allocationSize=req.size;mi.memoryTypeIndex=type;
    if(allocate_image_memory(mi,&memory)!=VK_SUCCESS||p_vkBindImageMemory(vk_device(),created,memory,0)!=VK_SUCCESS){cleanup();return false;}
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=created;vi.viewType=image.view_type;vi.format=image.format;
    vi.subresourceRange={image.aspect,0,image.levels,0,image.layers};
    if(p_vkCreateImageView(vk_device(),&vi,nullptr,&view)!=VK_SUCCESS||!ctx.begin()){cleanup();return false;}
    barrier(ctx.command,created,image.levels,image.layers,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    p_vkCmdCopyBufferToImage(ctx.command,ctx.buffer,created,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,uint32_t(plan.copies.size()),plan.copies.data());
    const VkImageLayout layout=image.layout==VK_IMAGE_LAYOUT_UNDEFINED?VK_IMAGE_LAYOUT_GENERAL:image.layout;
    barrier(ctx.command,created,image.levels,image.layers,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,layout);
    if(!ctx.submit()){cleanup();return false;}
    image.image=created;image.memory=memory;image.view=view;image.layout=layout;image.bytes=req.size;
    g_image_live_bytes+=req.size;++g_image_live_count;image_stats_add(image.nvn_format,req.size);
    image.disk_backing.reset();++g_restores;g_paging_ns+=plat::monotonic_ns()-start;return true;
}
void image_paging_shutdown(){
    auto& job=pending();
    if(job.image){
        if(p_vkWaitForFences(vk_device(),1,&job.readback.fence,VK_TRUE,2'000'000'000ull)!=VK_SUCCESS)gpu_hung("image readback shutdown fence");
        if(job.writing){job.worker->wait();std::shared_ptr<ImageDiskBacking> file;uint64_t ns=0;job.worker->take(file,ns);}
        ++job.canceled;job.release();
    }
    job.worker.reset();job.readback.clear();context().clear();
}
void image_paging_log(){
    if(!g_spills&&!g_restores)return;
    log("nvn/vk: image residency: %llu MiB resident, %llu backed images (%llu MiB on temporary disk), %llu spills, %llu restores, %.1f ms cumulative transfers/I/O",
        (unsigned long long)(g_image_live_bytes.load()>>20),(unsigned long long)g_image_disk_count.load(),
        (unsigned long long)(g_image_disk_bytes.load()>>20),(unsigned long long)g_spills,(unsigned long long)g_restores,double(g_paging_ns)/1e6);
    const auto& job=pending();
    log("nvn/vk: async image backing: %llu queued, %llu committed, %llu canceled, %llu failed; foreground peak %.3f ms, worker peak %.3f ms; pending %u, staging %llu MiB",
        (unsigned long long)job.queued,(unsigned long long)job.committed,(unsigned long long)job.canceled,(unsigned long long)job.failed,
        double(job.foreground_peak_ns)/1e6,double(job.worker_peak_ns)/1e6,unsigned(bool(job.image)),(unsigned long long)(job.readback.capacity>>20));
}
} // namespace nx::nvn
