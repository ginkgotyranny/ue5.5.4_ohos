// =============================================================================
//  mica_gi.cpp -- the Mica GI plug-in (see Public/mica_gi.h for the contract).
//
//  One file on purpose: the library has no dependency except the Vulkan headers and the SPIR-V that
//  the build embeds (mica_gi_spv.h, generated from ../Shaders by MicaGICore.Build.cs). Nothing here is exported except the
//  micaGi* functions.
//
//  Passes recorded by micaGiCmdRender(), all compute, all at the OUTPUT image's size:
//    P0  ingest             caller's depth / normal / radiance -> the plug-in's own images
//    P1  screen sheet       (ray query mode) depth -> coarse mesh, then its BLAS + TLAS
//    P2  place uniform probes        P3  place adaptive probes
//    P4  world probe schedule        (on the GPU; writes the trace list and P5's indirect dispatch size)
//    P5  world probe trace           P6  screen probe trace
//    P7  probe filter A              P8  probe filter B              P9  probe SH
//    P10 per pixel GI + time filter  -> history + the caller's output image
//  Nothing is read back and nothing waits: what the CPU writes per frame (the constants, the two
//  descriptor sets that reference caller images) exists maxFramesInFlight times.
// =============================================================================
#define MICA_GI_BUILD 1
#include "mica_gi.h"
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>
#include "mica_gi_spv.h"

namespace {
typedef uint32_t u32;

// ---------------------------------------------------------------------------------------------
//  Vulkan entry points: only what is used, fetched through the caller's proc-addr functions
// ---------------------------------------------------------------------------------------------
#define MGI_DEVICE_FUNCS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
    X(MapMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CreateImageView) \
    X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) \
    X(CmdDispatchIndirect) X(CmdPipelineBarrier) X(CmdFillBuffer) X(CmdClearColorImage)
#define MGI_RT_FUNCS(X) \
    X(CreateAccelerationStructureKHR) X(DestroyAccelerationStructureKHR) X(GetAccelerationStructureBuildSizesKHR) \
    X(GetAccelerationStructureDeviceAddressKHR) X(CmdBuildAccelerationStructuresKHR)

struct Fn {
#define X(n) PFN_vk##n n = nullptr;
    MGI_DEVICE_FUNCS(X)
    MGI_RT_FUNCS(X)
#undef X
    PFN_vkGetBufferDeviceAddress GetBufferDeviceAddress = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2 = nullptr;
};

struct Buf { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void* mapped = nullptr; VkDeviceAddress addr = 0; VkDeviceSize size = 0; };
struct Img { VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFormat fmt = VK_FORMAT_UNDEFINED; u32 w = 0, h = 0; };
struct Bind { u32 binding; VkDescriptorType type; };
struct Pass {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE, dsl1 = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSet sets[4]{};          // set 0 variants: history parity, or the frames-in-flight ring
    VkDescriptorSet sets1[4]{};         // set 1 (P10 only): the caller's output image, frames-in-flight ring
    u32 pushSize = 0;
};

// mirrors `struct Frame` in Shaders/g_common.glsl (std140, no holes)
struct FrameData {
    float viewProj[16], prevViewProj[16], invViewProj[16], proj[16], normalToWorld[16];
    float camPos[4], ambientColor[4], worldOrigin[4], inputSize[4], inputParams[4];
    float resolution[2], invResolution[2];
    u32   frameIndex; float pixelAngle; u32 screenW, screenH;
    u32   screenStep, probeSpacing, probeOct, flags;
};

const u32 kWcSlots = 16384, kWcOct = 16, kWcAtlasProbes = 128, kWcListMax = 512;
const auto UBO  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
const auto SBUF = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
const auto CIS  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
const auto SI   = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
const auto TLAS = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
const auto GEN  = VK_IMAGE_LAYOUT_GENERAL;
const VkPipelineStageFlags CSTAGE = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
const VkPipelineStageFlags ASTAGE = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;

// ---- small column-major matrix helpers (double where precision matters) ----
void matMul(const double* a, const double* b, double* o){        // o = a * b
    double r[16];
    for (int c=0;c<4;c++) for (int rr=0;rr<4;rr++){
        double s=0; for (int k=0;k<4;k++) s += a[k*4+rr]*b[c*4+k];
        r[c*4+rr]=s;
    }
    memcpy(o,r,sizeof(r));
}
bool matInverse(const double* m, double* o){
    double inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (det == 0.0) return false;
    det = 1.0/det;
    for (int i=0;i<16;i++) o[i] = inv[i]*det;
    return true;
}
void toFloat(const double* d, float* f){ for (int i=0;i<16;i++) f[i]=(float)d[i]; }
VkDeviceSize alignUp(VkDeviceSize v, VkDeviceSize a){ return (v + a - 1) / a * a; }
} // namespace

// ---------------------------------------------------------------------------------------------
struct MicaGiContext_T {
    Fn fn;
    VkInstance instance = VK_NULL_HANDLE; VkPhysicalDevice phys = VK_NULL_HANDLE; VkDevice dev = VK_NULL_HANDLE;
    const VkAllocationCallbacks* alloc = nullptr;
    MicaGiLogCallback log = nullptr; void* logUser = nullptr;
    VkResult lastVk = VK_SUCCESS;
    VkPhysicalDeviceMemoryProperties memProps{};
    VkDeviceSize deviceMemory = 0;

    // ---- configuration ----
    u32 inW = 0, inH = 0, W = 0, H = 0, ring = 1;
    bool rayQuery = false, extFormats = false;
    u32 sheetStep = 8;
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
    MicaGiQuality q{};
    u32 probeSpacing = 64, probeSpacingB = 16, probeOct = 8;
    u32 probeWA = 0, probeHA = 0, probeWB = 0, probeHB = 0, probeW = 0, probeH = 0;
    u32 scrW = 0, scrH = 0;                             // sheet grid vertices per row / column

    // ---- resources ----
    VkSampler nearest = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Buf frameUbo; VkDeviceSize uboStride = 0;
    Img depth, normal, radiance;                        // P0
    Img probePos, probeNrm, probeTrace, probeFiltA, probeFiltB, probeSH, probeValid;
    Img wcAtlas, wcCov;                                 // world probes: radiance + distance, coverage (same layout)
    Img giPix[2], giPixN[2];                            // history, swapped every frame
    Buf stats[2];                                       // per frame counters, swapped every frame (GPU only)
    Buf wcSlots, wcList, dispatchArgs;
    Buf scrVB, gridIB, blasStorage, blasScratch, tlasInst, tlasStorage, tlasScratch;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkDeviceSize scratchAlign = 1;

    Pass ingest, sheet, placeUniform, placeAdaptive, wcSchedule, wcTrace, probeTracePass, filterA, filterB, probeSh, apply;

    // ---- per frame state (CPU side only) ----
    u32 frameIndex = 0;
    bool initialised = false, havePrev = false;
    double prevViewProj[16]{}; double prevOrigin[3]{};

    void logf(int level, const char* fmt, ...){
        if (!log) return;
        char b[512]; va_list ap; va_start(ap,fmt); vsnprintf(b,sizeof(b),fmt,ap); va_end(ap);
        log(level,b,logUser);
    }
};

namespace {
typedef MicaGiContext_T Ctx;
#define VKC(expr) do { VkResult _r = (expr); if (_r != VK_SUCCESS){ c.lastVk = _r; c.logf(2,"mica_gi: %s failed (%d)", #expr, (int)_r); return false; } } while(0)

bool allocMemory(Ctx& c, const VkMemoryRequirements& mr, VkMemoryPropertyFlags props, bool deviceAddress, VkDeviceMemory* out){
    u32 type = UINT32_MAX;
    for (u32 i=0;i<c.memProps.memoryTypeCount;i++)
        if ((mr.memoryTypeBits & (1u<<i)) && (c.memProps.memoryTypes[i].propertyFlags & props) == props){ type = i; break; }
    if (type == UINT32_MAX){ c.logf(2,"mica_gi: no memory type for 0x%x", (unsigned)props); return false; }
    VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size; ai.memoryTypeIndex = type;
    if (deviceAddress) ai.pNext = &fi;
    VKC(c.fn.AllocateMemory(c.dev,&ai,c.alloc,out));
    c.deviceMemory += mr.size;
    return true;
}
bool makeBuffer(Ctx& c, VkDeviceSize size, VkBufferUsageFlags usage, bool host, Buf& b){
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKC(c.fn.CreateBuffer(c.dev,&bi,c.alloc,&b.buf));
    VkMemoryRequirements mr; c.fn.GetBufferMemoryRequirements(c.dev,b.buf,&mr);
    const bool addr = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0;
    if (!allocMemory(c,mr, host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, addr, &b.mem)) return false;
    VKC(c.fn.BindBufferMemory(c.dev,b.buf,b.mem,0));
    if (host) VKC(c.fn.MapMemory(c.dev,b.mem,0,VK_WHOLE_SIZE,0,&b.mapped));
    if (addr){
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO}; ai.buffer = b.buf;
        b.addr = c.fn.GetBufferDeviceAddress(c.dev,&ai);
    }
    b.size = size;
    return true;
}
void freeBuffer(Ctx& c, Buf& b){
    if (b.buf) c.fn.DestroyBuffer(c.dev,b.buf,c.alloc);
    if (b.mem) c.fn.FreeMemory(c.dev,b.mem,c.alloc);          // unmaps
    b = Buf{};
}
bool makeImage(Ctx& c, u32 w, u32 h, VkFormat fmt, Img& im){
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt; ii.extent = {w,h,1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(c.fn.CreateImage(c.dev,&ii,c.alloc,&im.img));
    VkMemoryRequirements mr; c.fn.GetImageMemoryRequirements(c.dev,im.img,&mr);
    if (!allocMemory(c,mr,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,false,&im.mem)) return false;
    VKC(c.fn.BindImageMemory(c.dev,im.img,im.mem,0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VKC(c.fn.CreateImageView(c.dev,&vi,c.alloc,&im.view));
    im.fmt = fmt; im.w = w; im.h = h;
    return true;
}
void freeImage(Ctx& c, Img& im){
    if (im.view) c.fn.DestroyImageView(c.dev,im.view,c.alloc);
    if (im.img)  c.fn.DestroyImage(c.dev,im.img,c.alloc);
    if (im.mem)  c.fn.FreeMemory(c.dev,im.mem,c.alloc);
    im = Img{};
}

// one compute pass: descriptor set layout(s), `setCount` copies of set 0, pipeline layout, pipeline
bool makePass(Ctx& c, const uint32_t* spv, size_t spvBytes, const std::vector<Bind>& binds, u32 pushSize, u32 setCount, Pass& p,
              const std::vector<Bind>* binds1 = nullptr, u32 set1Count = 0){
    auto makeLayout = [&](const std::vector<Bind>& bs, VkDescriptorSetLayout* out)->bool{
        std::vector<VkDescriptorSetLayoutBinding> lb(bs.size());
        for (size_t i=0;i<bs.size();i++){ lb[i] = {}; lb[i].binding = bs[i].binding; lb[i].descriptorType = bs[i].type; lb[i].descriptorCount = 1; lb[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; }
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (u32)lb.size(); li.pBindings = lb.data();
        VKC(c.fn.CreateDescriptorSetLayout(c.dev,&li,c.alloc,out));
        return true;
    };
    auto allocSets = [&](VkDescriptorSetLayout dsl, u32 n, VkDescriptorSet* out)->bool{
        for (u32 i=0;i<n;i++){
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = c.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &dsl;
            VKC(c.fn.AllocateDescriptorSets(c.dev,&ai,&out[i]));
        }
        return true;
    };
    if (!makeLayout(binds,&p.dsl) || !allocSets(p.dsl,setCount,p.sets)) return false;
    VkDescriptorSetLayout layouts[2] = { p.dsl, VK_NULL_HANDLE }; u32 nLayouts = 1;
    if (binds1){
        if (!makeLayout(*binds1,&p.dsl1) || !allocSets(p.dsl1,set1Count,p.sets1)) return false;
        layouts[1] = p.dsl1; nLayouts = 2;
    }
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT,0,pushSize};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = nLayouts; pl.pSetLayouts = layouts;
    if (pushSize){ pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pr; }
    VKC(c.fn.CreatePipelineLayout(c.dev,&pl,c.alloc,&p.layout));
    p.pushSize = pushSize;

    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = spvBytes; sm.pCode = spv;
    VkShaderModule mod = VK_NULL_HANDLE;
    VKC(c.fn.CreateShaderModule(c.dev,&sm,c.alloc,&mod));
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = mod; ci.stage.pName = "main";
    ci.layout = p.layout;
    VkResult r = c.fn.CreateComputePipelines(c.dev,VK_NULL_HANDLE,1,&ci,c.alloc,&p.pipeline);
    c.fn.DestroyShaderModule(c.dev,mod,c.alloc);
    if (r != VK_SUCCESS){ c.lastVk = r; c.logf(2,"mica_gi: compute pipeline creation failed (%d)",(int)r); return false; }
    return true;
}
void freePass(Ctx& c, Pass& p){
    if (p.pipeline) c.fn.DestroyPipeline(c.dev,p.pipeline,c.alloc);
    if (p.layout)   c.fn.DestroyPipelineLayout(c.dev,p.layout,c.alloc);
    if (p.dsl)      c.fn.DestroyDescriptorSetLayout(c.dev,p.dsl,c.alloc);
    if (p.dsl1)     c.fn.DestroyDescriptorSetLayout(c.dev,p.dsl1,c.alloc);
    p = Pass{};
}

// descriptor writes are collected and sent in one call; the info structs must not move meanwhile
struct Writer {
    std::vector<VkWriteDescriptorSet> w; std::vector<VkDescriptorImageInfo> ii; std::vector<VkDescriptorBufferInfo> bi;
    std::vector<VkWriteDescriptorSetAccelerationStructureKHR> ai; std::vector<VkAccelerationStructureKHR> as;
    Writer(){ w.reserve(256); ii.reserve(256); bi.reserve(256); ai.reserve(16); as.reserve(16); }
    VkWriteDescriptorSet& add(VkDescriptorSet s, u32 b, VkDescriptorType t){
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstSet = s; x.dstBinding = b; x.descriptorCount = 1; x.descriptorType = t;
        w.push_back(x); return w.back();
    }
    void image(VkDescriptorSet s, u32 b, VkDescriptorType t, VkImageView v, VkSampler smp, VkImageLayout l){
        ii.push_back({smp,v,l}); add(s,b,t).pImageInfo = &ii.back();
    }
    void buffer(VkDescriptorSet s, u32 b, VkDescriptorType t, VkBuffer buf, VkDeviceSize range = VK_WHOLE_SIZE){
        bi.push_back({buf,0,range}); add(s,b,t).pBufferInfo = &bi.back();
    }
    void accel(VkDescriptorSet s, u32 b, VkAccelerationStructureKHR a){
        as.push_back(a);
        VkWriteDescriptorSetAccelerationStructureKHR x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        x.accelerationStructureCount = 1; x.pAccelerationStructures = &as.back();
        ai.push_back(x); add(s,b,TLAS).pNext = &ai.back();
    }
    void flush(Ctx& c){ if (!w.empty()) c.fn.UpdateDescriptorSets(c.dev,(u32)w.size(),w.data(),0,nullptr); w.clear(); ii.clear(); bi.clear(); ai.clear(); as.clear(); }
};

void memBarrier(Ctx& c, VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkAccessFlags sa, VkAccessFlags da){
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; mb.srcAccessMask = sa; mb.dstAccessMask = da;
    c.fn.CmdPipelineBarrier(cb,src,dst,0,1,&mb,0,nullptr,0,nullptr);
}
// compute wrote -> the next compute pass reads; only placed where that is the case
void computeBarrier(Ctx& c, VkCommandBuffer cb){
    memBarrier(c,cb,CSTAGE,CSTAGE,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
}
void imageLayout(Ctx& c, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                 VkPipelineStageFlags src, VkPipelineStageFlags dst, VkAccessFlags sa, VkAccessFlags da){
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    c.fn.CmdPipelineBarrier(cb,src,dst,0,0,nullptr,0,nullptr,1,&b);
}
void bindPass(Ctx& c, VkCommandBuffer cb, const Pass& p, u32 set, u32 uboOffset, const void* push, int set1 = -1){
    c.fn.CmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,p.pipeline);
    c.fn.CmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,p.layout,0,1,&p.sets[set],1,&uboOffset);
    if (set1 >= 0) c.fn.CmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,p.layout,1,1,&p.sets1[set1],0,nullptr);
    if (p.pushSize && push) c.fn.CmdPushConstants(cb,p.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,p.pushSize,push);
}

bool loadFunctions(Ctx& c, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa){
    bool ok = true;
#define X(n) c.fn.n = (PFN_vk##n)gdpa(c.dev,"vk" #n); if (!c.fn.n){ c.logf(2,"mica_gi: vk" #n " not found"); ok = false; }
    MGI_DEVICE_FUNCS(X)
    if (c.rayQuery){ MGI_RT_FUNCS(X) }
#undef X
    c.fn.GetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)gdpa(c.dev,"vkGetBufferDeviceAddress");
    if (!c.fn.GetBufferDeviceAddress) c.fn.GetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)gdpa(c.dev,"vkGetBufferDeviceAddressKHR");
    if (c.rayQuery && !c.fn.GetBufferDeviceAddress){ c.logf(2,"mica_gi: vkGetBufferDeviceAddress not found"); ok = false; }
    c.fn.GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(c.instance,"vkGetPhysicalDeviceMemoryProperties");
    c.fn.GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)gipa(c.instance,"vkGetPhysicalDeviceProperties");
    c.fn.GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)gipa(c.instance,"vkGetPhysicalDeviceProperties2");
    if (!c.fn.GetPhysicalDeviceProperties2) c.fn.GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)gipa(c.instance,"vkGetPhysicalDeviceProperties2KHR");
    if (!c.fn.GetPhysicalDeviceMemoryProperties || !c.fn.GetPhysicalDeviceProperties){ c.logf(2,"mica_gi: instance functions not found"); ok = false; }
    if (c.rayQuery && !c.fn.GetPhysicalDeviceProperties2){ c.logf(2,"mica_gi: vkGetPhysicalDeviceProperties2 not found"); ok = false; }
    return ok;
}

void sheetBuildInfo(Ctx& c, VkAccelerationStructureGeometryKHR& geo, VkAccelerationStructureBuildGeometryInfoKHR& bi, bool top){
    geo = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    bi = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    if (top){
        geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geo.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        geo.geometry.instances.data.deviceAddress = c.tlasInst.addr;
        bi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    } else {
        geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR; geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto& tri = geo.geometry.triangles;
        tri.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT; tri.vertexData.deviceAddress = c.scrVB.addr; tri.vertexStride = 16;
        tri.maxVertex = c.scrW*c.scrH - 1;
        tri.indexType = VK_INDEX_TYPE_UINT32; tri.indexData.deviceAddress = c.gridIB.addr;
        bi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    }
    bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.geometryCount = 1; bi.pGeometries = &geo;
}

bool createResources(Ctx& c){
    const u32 W = c.W, H = c.H;
    c.probeSpacing  = c.q.probeSpacing;
    c.probeSpacingB = c.probeSpacing/4 < 4 ? 4 : c.probeSpacing/4;
    c.probeOct      = c.q.probeRaysPerSide;
    c.probeWA = (W+c.probeSpacing-1)/c.probeSpacing;   c.probeHA = (H+c.probeSpacing-1)/c.probeSpacing;
    c.probeWB = (W+c.probeSpacingB-1)/c.probeSpacingB; c.probeHB = (H+c.probeSpacingB-1)/c.probeSpacingB;
    c.probeW = c.probeWA > c.probeWB ? c.probeWA : c.probeWB; c.probeH = c.probeHA + c.probeHB;
    c.scrW = (W+c.sheetStep-1)/c.sheetStep + 1; c.scrH = (H+c.sheetStep-1)/c.sheetStep + 1;

    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VKC(c.fn.CreateSampler(c.dev,&si,c.alloc,&c.nearest));
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    VKC(c.fn.CreateSampler(c.dev,&si,c.alloc,&c.linear));

    VkDescriptorPoolSize sizes[] = { {UBO,48}, {SBUF,64}, {CIS,160}, {SI,64}, {TLAS,4} };
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 48; pci.poolSizeCount = c.rayQuery ? 5u : 4u; pci.pPoolSizes = sizes;
    VKC(c.fn.CreateDescriptorPool(c.dev,&pci,c.alloc,&c.pool));

    // ---- images (formats: the small ones only when the device has the extended storage formats on) ----
    const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
    const VkFormat fColor  = c.extFormats ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : F16;
    const VkFormat fNormal = c.extFormats ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    const VkFormat fCount  = c.extFormats ? VK_FORMAT_R16_SFLOAT : VK_FORMAT_R32_SFLOAT;
    const u32 aw = c.probeW*c.probeOct, ah = c.probeH*c.probeOct;
    if (!makeImage(c,W,H,VK_FORMAT_R32_SFLOAT,c.depth) || !makeImage(c,W,H,fNormal,c.normal) || !makeImage(c,W,H,fColor,c.radiance)) return false;
    if (!makeImage(c,c.probeW,c.probeH,VK_FORMAT_R32G32B32A32_SFLOAT,c.probePos) || !makeImage(c,c.probeW,c.probeH,F16,c.probeNrm)) return false;
    if (!makeImage(c,aw,ah,F16,c.probeTrace) || !makeImage(c,aw,ah,F16,c.probeFiltA) || !makeImage(c,aw,ah,F16,c.probeFiltB)) return false;
    if (!makeImage(c,c.probeW*3,c.probeH*3,F16,c.probeSH) || !makeImage(c,c.probeW,c.probeH,VK_FORMAT_R8G8B8A8_UNORM,c.probeValid)) return false;
    if (!makeImage(c,kWcAtlasProbes*kWcOct,kWcAtlasProbes*kWcOct,F16,c.wcAtlas)) return false;
    if (!makeImage(c,kWcAtlasProbes*kWcOct,kWcAtlasProbes*kWcOct,c.extFormats ? VK_FORMAT_R8_UNORM : VK_FORMAT_R32_SFLOAT,c.wcCov)) return false;
    for (int i=0;i<2;i++) if (!makeImage(c,W,H,F16,c.giPix[i]) || !makeImage(c,W,H,fCount,c.giPixN[i])) return false;

    // ---- buffers ----
    VkPhysicalDeviceProperties pp{}; c.fn.GetPhysicalDeviceProperties(c.phys,&pp);
    c.uboStride = alignUp(sizeof(FrameData), pp.limits.minUniformBufferOffsetAlignment ? pp.limits.minUniformBufferOffsetAlignment : 1);
    if (!makeBuffer(c,c.uboStride*c.ring,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,true,c.frameUbo)) return false;
    const auto gpuBuf = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    for (int i=0;i<2;i++) if (!makeBuffer(c,8*sizeof(u32),gpuBuf,false,c.stats[i])) return false;
    if (!makeBuffer(c,kWcSlots*4*sizeof(u32),gpuBuf,false,c.wcSlots)) return false;
    if (!makeBuffer(c,kWcListMax*2*sizeof(u32),gpuBuf,false,c.wcList)) return false;
    if (!makeBuffer(c,4*sizeof(u32),gpuBuf|VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,false,c.dispatchArgs)) return false;

    // ---- screen sheet: shared vertices, a fixed index buffer, BLAS + one-instance TLAS ----
    if (c.rayQuery){
        VkPhysicalDeviceAccelerationStructurePropertiesKHR ap{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; p2.pNext = &ap;
        c.fn.GetPhysicalDeviceProperties2(c.phys,&p2);
        c.scratchAlign = ap.minAccelerationStructureScratchOffsetAlignment ? ap.minAccelerationStructureScratchOffsetAlignment : 1;

        const u32 qw = c.scrW-1, qh = c.scrH-1, prims = qw*qh*2;
        const auto inUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        const auto asUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        const auto scUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        if (!makeBuffer(c,(VkDeviceSize)c.scrW*c.scrH*16,inUsage|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,false,c.scrVB)) return false;
        if (!makeBuffer(c,(VkDeviceSize)prims*3*4,inUsage,true,c.gridIB)) return false;
        u32* ix = (u32*)c.gridIB.mapped;
        for (u32 y=0;y<qh;y++) for (u32 x=0;x<qw;x++){
            const u32 v00 = y*c.scrW+x, v10 = v00+1, v01 = v00+c.scrW, v11 = v01+1;
            *ix++=v00; *ix++=v10; *ix++=v01; *ix++=v10; *ix++=v11; *ix++=v01;
        }
        VkAccelerationStructureGeometryKHR geo; VkAccelerationStructureBuildGeometryInfoKHR bi;
        sheetBuildInfo(c,geo,bi,false);
        u32 n = prims;
        VkAccelerationStructureBuildSizesInfoKHR sz{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        c.fn.GetAccelerationStructureBuildSizesKHR(c.dev,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&bi,&n,&sz);
        if (!makeBuffer(c,sz.accelerationStructureSize,asUsage,false,c.blasStorage) || !makeBuffer(c,sz.buildScratchSize+c.scratchAlign,scUsage,false,c.blasScratch)) return false;
        VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        ci.buffer = c.blasStorage.buf; ci.size = sz.accelerationStructureSize; ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        VKC(c.fn.CreateAccelerationStructureKHR(c.dev,&ci,c.alloc,&c.blas));
        VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ai.accelerationStructure = c.blas;
        const VkDeviceAddress blasAddr = c.fn.GetAccelerationStructureDeviceAddressKHR(c.dev,&ai);

        if (!makeBuffer(c,sizeof(VkAccelerationStructureInstanceKHR),inUsage,true,c.tlasInst)) return false;
        VkAccelerationStructureInstanceKHR inst{};
        inst.transform.matrix[0][0] = inst.transform.matrix[1][1] = inst.transform.matrix[2][2] = 1.0f;
        inst.mask = 0xFF; inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        inst.accelerationStructureReference = blasAddr;
        memcpy(c.tlasInst.mapped,&inst,sizeof(inst));
        sheetBuildInfo(c,geo,bi,true);
        n = 1; sz = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        c.fn.GetAccelerationStructureBuildSizesKHR(c.dev,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&bi,&n,&sz);
        if (!makeBuffer(c,sz.accelerationStructureSize,asUsage,false,c.tlasStorage) || !makeBuffer(c,sz.buildScratchSize+c.scratchAlign,scUsage,false,c.tlasScratch)) return false;
        ci.buffer = c.tlasStorage.buf; ci.size = sz.accelerationStructureSize; ci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        VKC(c.fn.CreateAccelerationStructureKHR(c.dev,&ci,c.alloc,&c.tlas));
    }

    // ---- pipelines: only those of the chosen mode ----
#define SPV(n) n, sizeof(n)
    const bool rq = c.rayQuery, ext = c.extFormats;
    if (ext){ if (!makePass(c,SPV(g_ingest_ext), {{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,SI},{5,SI},{6,SI}},0,c.ring,c.ingest)) return false; }
    else    { if (!makePass(c,SPV(g_ingest_base),{{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,SI},{5,SI},{6,SI}},0,c.ring,c.ingest)) return false; }
    if (rq){
        if (c.sheetStep == 4){ if (!makePass(c,SPV(g_sheet_grid4),{{0,UBO},{1,CIS},{2,SBUF}},0,1,c.sheet)) return false; }
        else                 { if (!makePass(c,SPV(g_sheet_grid8),{{0,UBO},{1,CIS},{2,SBUF}},0,1,c.sheet)) return false; }
    }
    if (!makePass(c,SPV(g_probe_place_uniform), {{0,UBO},{1,CIS},{2,CIS},{3,SI},{4,SI},{5,SBUF},{6,SBUF}},0,2,c.placeUniform)) return false;
    if (!makePass(c,SPV(g_probe_place_adaptive),{{0,UBO},{1,CIS},{2,CIS},{3,SI},{4,SI},{5,SBUF},{6,SBUF},{7,CIS},{8,CIS},{9,SBUF}},8,2,c.placeAdaptive)) return false;
    if (!makePass(c,SPV(g_wc_schedule),{{0,UBO},{1,SBUF},{2,SBUF},{3,SBUF},{4,SBUF},{5,SBUF}},12,2,c.wcSchedule)) return false;
    if (rq){
        const std::vector<Bind> wb = {{0,UBO},{1,TLAS},{2,CIS},{3,SI},{4,SBUF},{5,CIS},{6,CIS},{7,SI}};
        if (!(ext ? makePass(c,SPV(g_wc_trace_rq_ext),wb,8,1,c.wcTrace) : makePass(c,SPV(g_wc_trace_rq_base),wb,8,1,c.wcTrace))) return false;
        if (!makePass(c,SPV(g_probe_trace_rq),{{0,UBO},{1,TLAS},{2,CIS},{3,CIS},{4,CIS},{5,SI},{6,CIS},{7,SBUF},{8,CIS},{9,CIS},{10,CIS}},8,1,c.probeTracePass)) return false;
    } else {
        const std::vector<Bind> wb = {{0,UBO},{2,CIS},{3,SI},{4,SBUF},{5,CIS},{6,CIS},{7,SI}};
        if (!(ext ? makePass(c,SPV(g_wc_trace_march_ext),wb,8,1,c.wcTrace) : makePass(c,SPV(g_wc_trace_march_base),wb,8,1,c.wcTrace))) return false;
        if (!makePass(c,SPV(g_probe_trace_march),{{0,UBO},{2,CIS},{3,CIS},{4,CIS},{5,SI},{6,CIS},{7,SBUF},{8,CIS},{9,CIS},{10,CIS}},8,1,c.probeTracePass)) return false;
    }
    if (!makePass(c,SPV(g_probe_filter_a),{{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,SI}},0,1,c.filterA)) return false;
    if (!makePass(c,SPV(g_probe_filter_b),{{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,SI}},0,1,c.filterB)) return false;
    if (!makePass(c,SPV(g_probe_sh),{{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,SI},{5,SI}},0,1,c.probeSh)) return false;
    {
        const std::vector<Bind> b0 = {{0,UBO},{1,CIS},{2,CIS},{3,CIS},{4,CIS},{5,CIS},{6,CIS},{7,CIS},{8,SI},{9,SI},{10,CIS}};
        const std::vector<Bind> b1 = {{0,SI}};
        const bool r11 = c.outputFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        bool ok = !ext ? makePass(c,SPV(g_apply_base),b0,64,2,c.apply,&b1,c.ring)
                : r11  ? makePass(c,SPV(g_apply_ext_r11),b0,64,2,c.apply,&b1,c.ring)
                       : makePass(c,SPV(g_apply_ext_f16),b0,64,2,c.apply,&b1,c.ring);
        if (!ok) return false;
    }
#undef SPV

    // ---- descriptors that never change ----
    const VkSampler nn = c.nearest, lin = c.linear;
    const VkBuffer ubo = c.frameUbo.buf; const VkDeviceSize ur = sizeof(FrameData);
    Writer w;
    for (u32 k=0;k<c.ring;k++){ VkDescriptorSet s = c.ingest.sets[k];       // bindings 1..3 (caller images) are written per frame
        w.buffer(s,0,UBO,ubo,ur);
        w.image(s,4,SI,c.depth.view,VK_NULL_HANDLE,GEN); w.image(s,5,SI,c.normal.view,VK_NULL_HANDLE,GEN); w.image(s,6,SI,c.radiance.view,VK_NULL_HANDLE,GEN); }
    if (rq){ VkDescriptorSet s = c.sheet.sets[0];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.depth.view,nn,GEN); w.buffer(s,2,SBUF,c.scrVB.buf); }
    for (u32 p=0;p<2;p++){          // set p is used on frames whose counters go to stats[p]
        VkDescriptorSet s = c.placeUniform.sets[p];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.depth.view,nn,GEN); w.image(s,2,CIS,c.normal.view,nn,GEN);
        w.image(s,3,SI,c.probePos.view,VK_NULL_HANDLE,GEN); w.image(s,4,SI,c.probeNrm.view,VK_NULL_HANDLE,GEN);
        w.buffer(s,5,SBUF,c.stats[p].buf); w.buffer(s,6,SBUF,c.wcSlots.buf);
        s = c.placeAdaptive.sets[p];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.depth.view,nn,GEN); w.image(s,2,CIS,c.normal.view,nn,GEN);
        w.image(s,3,SI,c.probePos.view,VK_NULL_HANDLE,GEN); w.image(s,4,SI,c.probeNrm.view,VK_NULL_HANDLE,GEN);
        w.buffer(s,5,SBUF,c.stats[p].buf); w.buffer(s,6,SBUF,c.wcSlots.buf);
        w.image(s,7,CIS,c.probePos.view,nn,GEN); w.image(s,8,CIS,c.probeNrm.view,nn,GEN); w.buffer(s,9,SBUF,c.stats[1-p].buf);
        s = c.wcSchedule.sets[p];
        w.buffer(s,0,UBO,ubo,ur); w.buffer(s,1,SBUF,c.wcSlots.buf); w.buffer(s,2,SBUF,c.wcList.buf);
        w.buffer(s,3,SBUF,c.stats[p].buf); w.buffer(s,4,SBUF,c.stats[1-p].buf); w.buffer(s,5,SBUF,c.dispatchArgs.buf);
    }
    { VkDescriptorSet s = c.wcTrace.sets[0];
        w.buffer(s,0,UBO,ubo,ur); if (rq) w.accel(s,1,c.tlas);
        w.image(s,2,CIS,c.radiance.view,lin,GEN); w.image(s,3,SI,c.wcAtlas.view,VK_NULL_HANDLE,GEN); w.buffer(s,4,SBUF,c.wcList.buf);
        w.image(s,5,CIS,c.depth.view,nn,GEN); w.image(s,6,CIS,c.normal.view,nn,GEN);
        w.image(s,7,SI,c.wcCov.view,VK_NULL_HANDLE,GEN); }
    { VkDescriptorSet s = c.probeTracePass.sets[0];
        w.buffer(s,0,UBO,ubo,ur); if (rq) w.accel(s,1,c.tlas);
        w.image(s,2,CIS,c.radiance.view,lin,GEN); w.image(s,3,CIS,c.probePos.view,nn,GEN); w.image(s,4,CIS,c.probeNrm.view,nn,GEN);
        w.image(s,5,SI,c.probeTrace.view,VK_NULL_HANDLE,GEN); w.image(s,6,CIS,c.wcAtlas.view,nn,GEN); w.buffer(s,7,SBUF,c.wcSlots.buf);
        w.image(s,8,CIS,c.depth.view,nn,GEN); w.image(s,9,CIS,c.normal.view,nn,GEN); w.image(s,10,CIS,c.wcCov.view,nn,GEN); }
    { VkDescriptorSet s = c.filterA.sets[0];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.probeTrace.view,nn,GEN); w.image(s,2,CIS,c.probePos.view,nn,GEN); w.image(s,3,CIS,c.probeNrm.view,nn,GEN);
        w.image(s,4,SI,c.probeFiltA.view,VK_NULL_HANDLE,GEN); }
    { VkDescriptorSet s = c.filterB.sets[0];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.probeFiltA.view,nn,GEN); w.image(s,2,CIS,c.probePos.view,nn,GEN); w.image(s,3,CIS,c.probeNrm.view,nn,GEN);
        w.image(s,4,SI,c.probeFiltB.view,VK_NULL_HANDLE,GEN); }
    { VkDescriptorSet s = c.probeSh.sets[0];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.probeFiltB.view,nn,GEN); w.image(s,2,CIS,c.probePos.view,nn,GEN); w.image(s,3,CIS,c.probeNrm.view,nn,GEN);
        w.image(s,4,SI,c.probeSH.view,VK_NULL_HANDLE,GEN); w.image(s,5,SI,c.probeValid.view,VK_NULL_HANDLE,GEN); }
    for (u32 p=0;p<2;p++){          // set p WRITES history p and reads the other one
        VkDescriptorSet s = c.apply.sets[p];
        w.buffer(s,0,UBO,ubo,ur); w.image(s,1,CIS,c.depth.view,nn,GEN); w.image(s,2,CIS,c.normal.view,nn,GEN);
        w.image(s,3,CIS,c.probeSH.view,nn,GEN); w.image(s,4,CIS,c.probePos.view,nn,GEN); w.image(s,5,CIS,c.probeNrm.view,nn,GEN);
        w.image(s,6,CIS,c.giPix[1-p].view,nn,GEN); w.image(s,7,CIS,c.giPixN[1-p].view,nn,GEN);
        w.image(s,8,SI,c.giPix[p].view,VK_NULL_HANDLE,GEN); w.image(s,9,SI,c.giPixN[p].view,VK_NULL_HANDLE,GEN);
        w.image(s,10,CIS,c.probeValid.view,nn,GEN);
    }
    w.flush(c);
    return true;
}

void destroyAll(Ctx& c){
    if (!c.dev) return;
    Pass* passes[] = { &c.ingest,&c.sheet,&c.placeUniform,&c.placeAdaptive,&c.wcSchedule,&c.wcTrace,&c.probeTracePass,&c.filterA,&c.filterB,&c.probeSh,&c.apply };
    for (Pass* p : passes) freePass(c,*p);
    if (c.tlas) c.fn.DestroyAccelerationStructureKHR(c.dev,c.tlas,c.alloc);
    if (c.blas) c.fn.DestroyAccelerationStructureKHR(c.dev,c.blas,c.alloc);
    Img* imgs[] = { &c.depth,&c.normal,&c.radiance,&c.probePos,&c.probeNrm,&c.probeTrace,&c.probeFiltA,&c.probeFiltB,&c.probeSH,&c.probeValid,
                    &c.wcAtlas,&c.wcCov,&c.giPix[0],&c.giPix[1],&c.giPixN[0],&c.giPixN[1] };
    for (Img* im : imgs) freeImage(c,*im);
    Buf* bufs[] = { &c.frameUbo,&c.stats[0],&c.stats[1],&c.wcSlots,&c.wcList,&c.dispatchArgs,&c.scrVB,&c.gridIB,&c.blasStorage,&c.blasScratch,
                    &c.tlasInst,&c.tlasStorage,&c.tlasScratch };
    for (Buf* b : bufs) freeBuffer(c,*b);
    if (c.pool)    c.fn.DestroyDescriptorPool(c.dev,c.pool,c.alloc);
    if (c.nearest) c.fn.DestroySampler(c.dev,c.nearest,c.alloc);
    if (c.linear)  c.fn.DestroySampler(c.dev,c.linear,c.alloc);
}

const char* const kRqExtensions[] = { "VK_KHR_deferred_host_operations", "VK_KHR_acceleration_structure", "VK_KHR_ray_query" };
const VkFormat kOutFormatsExt[]  = { VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT };
const VkFormat kOutFormatsBase[] = { VK_FORMAT_R16G16B16A16_SFLOAT };
} // namespace

// =============================================================================================
//  exported functions
// =============================================================================================
uint32_t micaGiGetLibraryVersion(void){ return MICA_GI_API_VERSION; }

MicaGiResult micaGiGetDeviceRequirements(MicaGiTraceMode mode, MicaGiDeviceRequirements* out){
    if (!out) return MICA_GI_ERROR_INVALID_ARGUMENT;
    *out = MicaGiDeviceRequirements{};
    if (mode == MICA_GI_TRACE_RAY_QUERY){
        out->extensionCount = 3; out->extensionNames = kRqExtensions;
        out->requiredFeatures = MICA_GI_DEVICE_RAY_QUERY;
    } else if (mode != MICA_GI_TRACE_DEPTH_MARCH) return MICA_GI_ERROR_INVALID_ARGUMENT;
    out->optionalFeatures = MICA_GI_DEVICE_STORAGE_EXTENDED_FORMATS;
    return MICA_GI_SUCCESS;
}

MicaGiResult micaGiGetOutputImageRequirements(uint32_t enabledDeviceFeatures, MicaGiOutputImageRequirements* out){
    if (!out) return MICA_GI_ERROR_INVALID_ARGUMENT;
    out->requiredUsage = VK_IMAGE_USAGE_STORAGE_BIT;
    if (enabledDeviceFeatures & MICA_GI_DEVICE_STORAGE_EXTENDED_FORMATS){ out->formatCount = 2; out->formats = kOutFormatsExt; }
    else { out->formatCount = 1; out->formats = kOutFormatsBase; }
    return MICA_GI_SUCCESS;
}

MicaGiResult micaGiCreate(const MicaGiCreateInfo* ci, MicaGiContext* outContext){
    if (!ci || !outContext) return MICA_GI_ERROR_INVALID_ARGUMENT;
    *outContext = nullptr;
    if (ci->structSize != sizeof(MicaGiCreateInfo) || (ci->apiVersion >> 22) != (MICA_GI_API_VERSION >> 22) ||
        ((ci->apiVersion >> 12) & 0x3FF) > ((MICA_GI_API_VERSION >> 12) & 0x3FF)) return MICA_GI_ERROR_VERSION_MISMATCH;
    if (!ci->instance || !ci->physicalDevice || !ci->device || !ci->getInstanceProcAddr || !ci->getDeviceProcAddr) return MICA_GI_ERROR_INVALID_ARGUMENT;
    if (!ci->inputWidth || !ci->inputHeight || ci->outputWidth < 64 || ci->outputHeight < 64) return MICA_GI_ERROR_INVALID_ARGUMENT;
    if (ci->maxFramesInFlight < 1 || ci->maxFramesInFlight > 4) return MICA_GI_ERROR_INVALID_ARGUMENT;
    const bool rq = ci->traceMode == MICA_GI_TRACE_RAY_QUERY;
    if (!rq && ci->traceMode != MICA_GI_TRACE_DEPTH_MARCH) return MICA_GI_ERROR_INVALID_ARGUMENT;
    if (rq && ci->sheetGrid != MICA_GI_SHEET_GRID_4 && ci->sheetGrid != MICA_GI_SHEET_GRID_8) return MICA_GI_ERROR_INVALID_ARGUMENT;
    if (rq && !(ci->enabledDeviceFeatures & MICA_GI_DEVICE_RAY_QUERY)) return MICA_GI_ERROR_FEATURE_NOT_ENABLED;
    const bool ext = (ci->enabledDeviceFeatures & MICA_GI_DEVICE_STORAGE_EXTENDED_FORMATS) != 0;
    if (ci->outputFormat != VK_FORMAT_R16G16B16A16_SFLOAT && !(ext && ci->outputFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32))
        return MICA_GI_ERROR_FORMAT_NOT_SUPPORTED;

    Ctx* cp = new (std::nothrow) Ctx();
    if (!cp) return MICA_GI_ERROR_OUT_OF_MEMORY;
    Ctx& c = *cp;
    c.instance = ci->instance; c.phys = ci->physicalDevice; c.dev = ci->device; c.alloc = ci->allocator;
    c.log = ci->logCallback; c.logUser = ci->logUserData;
    c.inW = ci->inputWidth; c.inH = ci->inputHeight; c.W = ci->outputWidth; c.H = ci->outputHeight;
    c.ring = ci->maxFramesInFlight; c.rayQuery = rq; c.extFormats = ext;
    c.sheetStep = rq ? (u32)ci->sheetGrid : 8u; c.outputFormat = ci->outputFormat;
    c.q = ci->quality;
    if (!c.q.probeSpacing) c.q.probeSpacing = 64;
    if (c.q.probeSpacing < 16) c.q.probeSpacing = 16;
    if (c.q.probeSpacing > 128) c.q.probeSpacing = 128;
    if (!c.q.probeRaysPerSide) c.q.probeRaysPerSide = 8;
    if (c.q.probeRaysPerSide != 8){ c.logf(1,"mica_gi: probeRaysPerSide %u not supported yet, using 8", c.q.probeRaysPerSide); c.q.probeRaysPerSide = 8; }
    if (!(c.q.adaptiveProbeFraction > 0.0f)) c.q.adaptiveProbeFraction = 0.5f;
    if (!c.q.worldProbesPerFrame) c.q.worldProbesPerFrame = 64;
    if (c.q.worldProbesPerFrame > kWcListMax/4) c.q.worldProbesPerFrame = kWcListMax/4;
    if (!(c.q.worldProbeSpacing > 0.0f)) c.q.worldProbeSpacing = 1.0f;
    if (c.q.worldProbeSpacing != 1.0f){ c.logf(1,"mica_gi: worldProbeSpacing other than 1 is not supported yet, using 1"); c.q.worldProbeSpacing = 1.0f; }
    if (!(c.q.worldProbeDistance > 0.0f)) c.q.worldProbeDistance = 2.0f;

    if (!loadFunctions(c,ci->getInstanceProcAddr,ci->getDeviceProcAddr)){ delete cp; return MICA_GI_ERROR_FEATURE_NOT_ENABLED; }
    c.fn.GetPhysicalDeviceMemoryProperties(c.phys,&c.memProps);
    if (!createResources(c)){
        const VkResult r = c.lastVk;
        destroyAll(c); delete cp;
        return (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) ? MICA_GI_ERROR_OUT_OF_MEMORY : MICA_GI_ERROR_VULKAN;
    }
    c.logf(0,"mica_gi: created. input %ux%u, output %ux%u, %s, sheet grid %u (%u triangles), frames in flight %u, extended formats %d, %.1f MB",
           c.inW,c.inH,c.W,c.H, rq?"ray query":"depth march", rq?c.sheetStep:0u, rq?(c.scrW-1)*(c.scrH-1)*2:0u, c.ring, (int)ext,
           (double)c.deviceMemory/1048576.0);
    *outContext = cp;
    return MICA_GI_SUCCESS;
}

void micaGiDestroy(MicaGiContext context){
    if (!context) return;
    destroyAll(*context);
    delete context;
}

VkResult micaGiGetLastVkResult(MicaGiContext context){ return context ? context->lastVk : VK_SUCCESS; }

MicaGiResult micaGiGetStats(MicaGiContext context, MicaGiStats* out){
    if (!context || !out || out->structSize != sizeof(MicaGiStats)) return MICA_GI_ERROR_INVALID_ARGUMENT;
    Ctx& c = *context;
    out->framesRecorded = c.frameIndex; out->deviceMemoryBytes = c.deviceMemory;
    out->inputWidth = c.inW; out->inputHeight = c.inH; out->outputWidth = c.W; out->outputHeight = c.H;
    out->uniformProbes = c.probeWA*c.probeHA;
    out->sheetTriangles = c.rayQuery ? (c.scrW-1)*(c.scrH-1)*2 : 0;
    return MICA_GI_SUCCESS;
}

MicaGiResult micaGiCmdComposite(MicaGiContext, VkCommandBuffer, const MicaGiCompositeInfo*){
    return MICA_GI_ERROR_NOT_IMPLEMENTED;       // second stage of the plug-in
}

MicaGiResult micaGiCmdRender(MicaGiContext context, VkCommandBuffer cb, const MicaGiFrameInfo* fi){
    if (!context || !cb || !fi || fi->structSize != sizeof(MicaGiFrameInfo)) return MICA_GI_ERROR_INVALID_ARGUMENT;
    if (!fi->depth.view || !fi->radiance.view || !fi->output.image || !fi->output.view) return MICA_GI_ERROR_INVALID_ARGUMENT;
    const u32 enc = (u32)fi->normalEncoding;
    if (enc > 3 || (enc != 0 && !fi->normal.view)) return MICA_GI_ERROR_INVALID_ARGUMENT;
    Ctx& c = *context;
    c.frameIndex++;
    const u32 slot = c.frameIndex % c.ring;             // which copy of the per-frame things this frame uses
    const u32 par  = c.frameIndex & 1u;                 // history / counter parity
    const bool reset = !c.initialised || !c.havePrev || (fi->flags & MICA_GI_FRAME_RESET_HISTORY);

    // ---- per-frame constants ----
    double view[16], proj[16], vp[16], ivp[16], iview[16];
    for (int i=0;i<16;i++){ view[i] = fi->view[i]; proj[i] = fi->proj[i]; }
    if (!(fi->flags & MICA_GI_FRAME_REVERSE_Z))         // z' = w - z: depth 0 becomes the far plane
        for (int col=0;col<4;col++) proj[col*4+2] = proj[col*4+3] - proj[col*4+2];
    matMul(proj,view,vp);
    if (!matInverse(vp,ivp) || !matInverse(view,iview) || proj[5] == 0.0 || proj[11] == 0.0) return MICA_GI_ERROR_INVALID_ARGUMENT;
    FrameData fd{};
    toFloat(vp,fd.viewProj); toFloat(ivp,fd.invViewProj); toFloat(proj,fd.proj);
    if (c.havePrev){        // last frame's view-projection, taking positions of THIS frame's space
        double t[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}, pv[16];
        for (int k=0;k<3;k++) t[12+k] = fi->worldOrigin[k] - c.prevOrigin[k];
        matMul(c.prevViewProj,t,pv); toFloat(pv,fd.prevViewProj);
    } else toFloat(vp,fd.prevViewProj);
    { double n[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
      if (fi->flags & MICA_GI_FRAME_NORMALS_IN_VIEW_SPACE) for (int col=0;col<3;col++) for (int r=0;r<3;r++) n[col*4+r] = iview[col*4+r];
      toFloat(n,fd.normalToWorld); }
    for (int k=0;k<3;k++){
        fd.camPos[k] = (float)iview[12+k]; fd.ambientColor[k] = fi->skyRadiance[k]; fd.worldOrigin[k] = (float)fi->worldOrigin[k];
    }
    fd.inputSize[0] = (float)c.inW; fd.inputSize[1] = (float)c.inH; fd.inputSize[2] = 1.0f/c.inW; fd.inputSize[3] = 1.0f/c.inH;
    fd.inputParams[0] = fi->radianceScale > 0.0f ? fi->radianceScale : 1.0f;
    fd.inputParams[1] = fi->jitterPixels[0]/c.inW; fd.inputParams[2] = fi->jitterPixels[1]/c.inH;
    fd.resolution[0] = (float)c.W; fd.resolution[1] = (float)c.H; fd.invResolution[0] = 1.0f/c.W; fd.invResolution[1] = 1.0f/c.H;
    fd.frameIndex = c.frameIndex;
    fd.pixelAngle = (float)(2.0/(std::fabs(proj[5])*c.H));
    fd.screenW = c.scrW; fd.screenH = c.scrH; fd.screenStep = c.sheetStep;
    fd.probeSpacing = c.probeSpacing; fd.probeOct = c.probeOct;
    fd.flags = ((fi->flags & MICA_GI_FRAME_REVERSE_Z) ? 1u : 0u) | (enc << 4) | (fi->flags & 0x00FF0000u);   // 16..23: MICA_GI_FRAME_DEBUG_*
    const u32 uboOff = (u32)(c.uboStride*slot);
    memcpy((char*)c.frameUbo.mapped + uboOff,&fd,sizeof(fd));

    // ---- the two descriptor sets that reference caller images: this frame's copy ----
    {
        Writer w;
        VkDescriptorSet s = c.ingest.sets[slot];
        w.image(s,1,CIS,fi->depth.view,c.nearest,fi->depth.layout);
        if (enc != 0) w.image(s,2,CIS,fi->normal.view,c.nearest,fi->normal.layout);
        else          w.image(s,2,CIS,fi->depth.view,c.nearest,fi->depth.layout);
        w.image(s,3,CIS,fi->radiance.view,c.linear,fi->radiance.layout);
        w.image(c.apply.sets1[slot],0,SI,fi->output.view,VK_NULL_HANDLE,GEN);
        w.flush(c);
    }

    // ---- GPU-side bookkeeping (replaces what a CPU would read back and rewrite) ----
    if (!c.initialised){
        Img* all[] = { &c.depth,&c.normal,&c.radiance,&c.probePos,&c.probeNrm,&c.probeTrace,&c.probeFiltA,&c.probeFiltB,&c.probeSH,&c.probeValid,
                       &c.wcAtlas,&c.wcCov,&c.giPix[0],&c.giPix[1],&c.giPixN[0],&c.giPixN[1] };
        VkClearColorValue zero{}; VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        for (Img* im : all){
            imageLayout(c,cb,im->img,VK_IMAGE_LAYOUT_UNDEFINED,GEN,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,VK_ACCESS_TRANSFER_WRITE_BIT);
            c.fn.CmdClearColorImage(cb,im->img,GEN,&zero,1,&rg);
        }
        c.fn.CmdFillBuffer(cb,c.stats[1-par].buf,0,VK_WHOLE_SIZE,0);
        if (c.rayQuery) c.fn.CmdFillBuffer(cb,c.scrVB.buf,0,VK_WHOLE_SIZE,0);
    }
    if (reset) c.fn.CmdFillBuffer(cb,c.wcSlots.buf,0,VK_WHOLE_SIZE,0);          // forget every world probe
    c.fn.CmdFillBuffer(cb,c.stats[par].buf,0,VK_WHOLE_SIZE,0);                 // this frame's counters
    c.fn.CmdFillBuffer(cb,c.dispatchArgs.buf,0,4,kWcOct/8);                    // P5's dispatch: x fixed, y counted by P4, z = 1
    c.fn.CmdFillBuffer(cb,c.dispatchArgs.buf,4,4,0);
    c.fn.CmdFillBuffer(cb,c.dispatchArgs.buf,8,4,1);
    memBarrier(c,cb,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_HOST_BIT,CSTAGE,VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_HOST_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_UNIFORM_READ_BIT);
    if (!(fi->flags & MICA_GI_FRAME_INPUTS_READY))      // whatever wrote the caller's images -> our compute reads
        memBarrier(c,cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,CSTAGE,VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);

    const u32 gx = (c.W+7)/8, gy = (c.H+7)/8;
    const bool rq = c.rayQuery;

    // ---- P0 ingest ----
    bindPass(c,cb,c.ingest,slot,uboOff,nullptr);
    c.fn.CmdDispatch(cb,gx,gy,1);
    computeBarrier(c,cb);

    // ---- P1 screen sheet, P2 uniform probes: both only read P0's images ----
    if (rq){ bindPass(c,cb,c.sheet,0,uboOff,nullptr); c.fn.CmdDispatch(cb,c.scrW,c.scrH,1); }
    bindPass(c,cb,c.placeUniform,par,uboOff,nullptr);
    c.fn.CmdDispatch(cb,(c.probeWA+7)/8,(c.probeHA+7)/8,1);
    // P1 -> BLAS build, P2 -> P3
    memBarrier(c,cb,CSTAGE, rq ? (CSTAGE|ASTAGE) : CSTAGE, VK_ACCESS_SHADER_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|(rq ? (u32)VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR : 0u));

    // ---- P3 adaptive probes; next to it the sheet's BLAS and TLAS ----
    { float pp[2] = { c.q.adaptiveProbeFraction*(float)(c.probeWA*c.probeHA), 0.35f };
      bindPass(c,cb,c.placeAdaptive,par,uboOff,pp);
      c.fn.CmdDispatch(cb,(c.probeWB+7)/8,(c.probeHB+7)/8,1); }
    if (rq){
        VkAccelerationStructureGeometryKHR geo; VkAccelerationStructureBuildGeometryInfoKHR bi;
        VkAccelerationStructureBuildRangeInfoKHR rg{}; const VkAccelerationStructureBuildRangeInfoKHR* pr = &rg;
        sheetBuildInfo(c,geo,bi,false);
        bi.dstAccelerationStructure = c.blas; bi.scratchData.deviceAddress = alignUp(c.blasScratch.addr,c.scratchAlign);
        rg.primitiveCount = (c.scrW-1)*(c.scrH-1)*2;
        c.fn.CmdBuildAccelerationStructuresKHR(cb,1,&bi,&pr);
        memBarrier(c,cb,ASTAGE,ASTAGE,VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        sheetBuildInfo(c,geo,bi,true);
        bi.dstAccelerationStructure = c.tlas; bi.scratchData.deviceAddress = alignUp(c.tlasScratch.addr,c.scratchAlign);
        rg.primitiveCount = 1;
        c.fn.CmdBuildAccelerationStructuresKHR(cb,1,&bi,&pr);
    }
    computeBarrier(c,cb);                               // P3's marks -> P4

    // ---- P4 world probe schedule ----
    { u32 sp[3] = { c.q.worldProbesPerFrame, c.q.worldProbesPerFrame*4, kWcListMax };
      bindPass(c,cb,c.wcSchedule,par,uboOff,sp);
      c.fn.CmdDispatch(cb,128/8,(kWcSlots/128)/8,1); }
    // P3 / P4 / TLAS -> the two trace passes (P5 also reads its dispatch size)
    memBarrier(c,cb, rq ? (CSTAGE|ASTAGE) : CSTAGE, CSTAGE|VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
               VK_ACCESS_SHADER_WRITE_BIT|(rq ? (u32)VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR : 0u),
               VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_INDIRECT_COMMAND_READ_BIT|
               (rq ? (u32)VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR : 0u));

    // ---- P5 world probe trace (indirect: the GPU decided how many) ----
    const float maxLum = fi->maxRayLuminance > 0.0f ? fi->maxRayLuminance : 24.0f;
    { float wp[2] = { 0.5f, maxLum };
      bindPass(c,cb,c.wcTrace,0,uboOff,wp);
      c.fn.CmdDispatchIndirect(cb,c.dispatchArgs.buf,0); }
    computeBarrier(c,cb);

    // ---- P6 screen probe trace, P7 / P8 filters, P9 SH ----
    const u32 ax = (c.probeW*c.probeOct+7)/8, ay = (c.probeH*c.probeOct+7)/8;
    { float tp[2] = { c.q.worldProbeDistance < 0.25f ? 0.25f : c.q.worldProbeDistance, maxLum };
      bindPass(c,cb,c.probeTracePass,0,uboOff,tp);
      c.fn.CmdDispatch(cb,ax,ay,1); }
    computeBarrier(c,cb);
    bindPass(c,cb,c.filterA,0,uboOff,nullptr); c.fn.CmdDispatch(cb,ax,ay,1); computeBarrier(c,cb);
    bindPass(c,cb,c.filterB,0,uboOff,nullptr); c.fn.CmdDispatch(cb,ax,ay,1); computeBarrier(c,cb);
    bindPass(c,cb,c.probeSh,0,uboOff,nullptr); c.fn.CmdDispatch(cb,(c.probeW+7)/8,(c.probeH+7)/8,1);

    // ---- P10 per pixel GI + time filter -> history and the caller's image ----
    // (this barrier is also P9 -> P10)
    imageLayout(c,cb,fi->output.image,fi->output.initialLayout,GEN,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT|CSTAGE,CSTAGE,
                VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    computeBarrier(c,cb);
    {
        struct { int gridA[2], gridB[2]; float jitA[2], jitB[2]; float invA, invB, spanK, maxFrames, maxFramesStill, changeLo, changeHi; u32 reset; } ap{};
        ap.gridA[0] = (int)c.probeWA; ap.gridA[1] = (int)c.probeHA; ap.gridB[0] = (int)c.probeWB; ap.gridB[1] = (int)c.probeHB;
        const float fidx = (float)(c.frameIndex % 8u) + 1.0f;       // mirrors probeJitterL in g_probe.glsl
        for (int level=0; level<2; level++){
            const int sp = level==0 ? (int)c.probeSpacing : (int)c.probeSpacingB;
            float* jit = level==0 ? ap.jitA : ap.jitB;
            const float u[2] = { 0.5f + (float)level*0.37f + fidx*0.7548776662f, 0.5f + (float)level*0.71f + fidx*0.5698402910f };
            for (int k=0;k<2;k++){ int j = (int)((u[k]-std::floor(u[k]))*(float)sp); if (j > sp-1) j = sp-1; jit[k] = (float)j + 0.5f; }
        }
        ap.invA = 1.0f/(float)c.probeSpacing; ap.invB = 1.0f/(float)c.probeSpacingB;
        ap.spanK = fd.pixelAngle*(float)c.probeSpacing;
        const u32 mf = fi->maxHistoryFrames ? fi->maxHistoryFrames : 16, ms = fi->maxHistoryFramesStill ? fi->maxHistoryFramesStill : 48;
        ap.maxFrames = (float)mf; ap.maxFramesStill = (float)ms; ap.changeLo = 0.25f; ap.changeHi = 0.6f; ap.reset = reset ? 1u : 0u;
        bindPass(c,cb,c.apply,par,uboOff,&ap,(int)slot);
        c.fn.CmdDispatch(cb,gx,gy,1);
    }
    imageLayout(c,cb,fi->output.image,GEN,fi->output.finalLayout,CSTAGE,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT);

    memcpy(c.prevViewProj,vp,sizeof(vp));
    for (int k=0;k<3;k++) c.prevOrigin[k] = fi->worldOrigin[k];
    c.havePrev = true; c.initialised = true;
    return MICA_GI_SUCCESS;
}
