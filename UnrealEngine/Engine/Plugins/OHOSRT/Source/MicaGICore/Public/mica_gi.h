/* =============================================================================
 *  mica_gi.h -- Mica GI plug-in, public interface (DRAFT 0.1, design stage: no implementation yet)
 *
 *  Diffuse global illumination for a Vulkan renderer that the plug-in does not own: a game that
 *  integrates it natively, or a hook layer that injects it into a game.
 *
 *  What the caller gives every frame : depth, (normals), the lit scene colour, camera matrices,
 *                                      and an image of ITS OWN for the result.
 *  What the plug-in does             : fills that image with the indirect diffuse light per pixel.
 *  Sizes                             : the input images and the output image each have their own size, both
 *                                      fixed at creation. All GI work runs at the OUTPUT size.
 *  What the plug-in never needs      : the game's geometry, materials, lights or acceleration structures.
 *
 *  How it is called
 *    - The plug-in RECORDS commands into a command buffer of the caller. It never submits, never
 *      waits for the GPU and never reads anything back, so it cannot stall the caller's CPU or GPU.
 *    - micaGiCmdRender() is recorded OUTSIDE a render pass. It leaves the compute pipeline, the compute
 *      descriptor sets and the push constants changed: the caller rebinds its own afterwards.
 *      Graphics state is not touched.
 *    - Every image view handed in must stay valid until the command buffer has finished executing.
 *      The plug-in keeps no handle of the caller beyond that.
 *    - One context is used by one thread at a time.
 *
 *  In the engine this code is the module MicaGICore, linked statically (it used to ship as libmica_gi.so). Only the functions marked MICA_GI_API are visible.
 *  All Vulkan calls of the plug-in go through the getDeviceProcAddr / getInstanceProcAddr given at
 *  creation: a hook layer passes its NEXT layer's functions there, so the plug-in's calls do not come
 *  back into the layer's own hooks.
 * ============================================================================= */
#ifndef MICA_GI_H
#define MICA_GI_H

#include <stdint.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES            /* only the Vulkan types are needed here */
#define MICA_GI_UNDEF_VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#ifdef MICA_GI_UNDEF_VK_NO_PROTOTYPES
#undef VK_NO_PROTOTYPES
#undef MICA_GI_UNDEF_VK_NO_PROTOTYPES
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  ifdef MICA_GI_BUILD
#    define MICA_GI_API __declspec(dllexport)
#  else
#    define MICA_GI_API __declspec(dllimport)
#  endif
#else
#  define MICA_GI_API __attribute__((visibility("default")))
#endif

#define MICA_GI_MAKE_VERSION(major, minor, patch) (((uint32_t)(major) << 22) | ((uint32_t)(minor) << 12) | (uint32_t)(patch))
#define MICA_GI_API_VERSION MICA_GI_MAKE_VERSION(0, 1, 0)

typedef struct MicaGiContext_T* MicaGiContext;

/* ---------------------------------------------------------------------------------------------
 *  Results
 * ------------------------------------------------------------------------------------------- */
typedef enum MicaGiResult {
    MICA_GI_SUCCESS                   =  0,
    MICA_GI_ERROR_INVALID_ARGUMENT    = -1,   /* a required field is missing or out of range */
    MICA_GI_ERROR_VERSION_MISMATCH    = -2,   /* apiVersion / structSize not understood by this library */
    MICA_GI_ERROR_FEATURE_NOT_ENABLED = -3,   /* the device lacks something the chosen mode needs (see micaGiGetDeviceRequirements) */
    MICA_GI_ERROR_OUT_OF_MEMORY       = -4,
    MICA_GI_ERROR_VULKAN              = -5,   /* a Vulkan call failed: micaGiGetLastVkResult() */
    MICA_GI_ERROR_FORMAT_NOT_SUPPORTED= -6,   /* outputFormat is not one micaGiGetOutputImageRequirements() lists */
    MICA_GI_ERROR_NOT_IMPLEMENTED     = -7    /* declared in this header, not in this version of the library yet */
} MicaGiResult;

/* ---------------------------------------------------------------------------------------------
 *  Choices fixed at creation
 * ------------------------------------------------------------------------------------------- */
/* how a GI ray is tested against the current frame */
typedef enum MicaGiTraceMode {
    MICA_GI_TRACE_DEPTH_MARCH = 0,   /* walks the depth buffer; needs no ray tracing support */
    MICA_GI_TRACE_RAY_QUERY   = 1    /* ray query into a mesh built from the depth buffer every frame (the plug-in's OWN
                                        acceleration structure, never the game's) */
} MicaGiTraceMode;

/* MICA_GI_TRACE_RAY_QUERY only: pixels per quad of that mesh. Coarser = fewer triangles, faster build */
typedef enum MicaGiSheetGrid {
    MICA_GI_SHEET_GRID_4 = 4,
    MICA_GI_SHEET_GRID_8 = 8
} MicaGiSheetGrid;

/* what the caller's VkDevice really has ENABLED (not merely supports) */
typedef enum MicaGiDeviceFeatureBits {
    MICA_GI_DEVICE_RAY_QUERY                 = 0x1,   /* VK_KHR_ray_query + VK_KHR_acceleration_structure + bufferDeviceAddress */
    MICA_GI_DEVICE_STORAGE_EXTENDED_FORMATS  = 0x2    /* shaderStorageImageExtendedFormats: smaller internal images when set */
} MicaGiDeviceFeatureBits;

typedef struct MicaGiDeviceRequirements {
    uint32_t           extensionCount;        /* device extensions to enable at vkCreateDevice */
    const char* const* extensionNames;        /* static strings owned by the library */
    uint32_t           requiredFeatures;      /* MicaGiDeviceFeatureBits that MUST be enabled for this mode */
    uint32_t           optionalFeatures;      /* MicaGiDeviceFeatureBits that are used when enabled */
} MicaGiDeviceRequirements;

/* What a device must have for a trace mode. A hook layer calls this inside its vkCreateDevice hook and
 * adds the extensions / feature bits to the game's request. Callable before any context exists. */
MICA_GI_API MicaGiResult micaGiGetDeviceRequirements(MicaGiTraceMode mode, MicaGiDeviceRequirements* outRequirements);

/* What the caller's output image must look like. The plug-in writes it from a compute shader. */
typedef struct MicaGiOutputImageRequirements {
    VkImageUsageFlags requiredUsage;          /* VK_IMAGE_USAGE_STORAGE_BIT (add SAMPLED etc. for your own use) */
    uint32_t          formatCount;            /* formats the plug-in can write, best first */
    const VkFormat*   formats;                /* static array owned by the library. Always contains
                                                 VK_FORMAT_R16G16B16A16_SFLOAT; with MICA_GI_DEVICE_STORAGE_EXTENDED_FORMATS
                                                 also VK_FORMAT_B10G11R11_UFLOAT_PACK32 (half the size) */
} MicaGiOutputImageRequirements;

/* enabledDeviceFeatures: MicaGiDeviceFeatureBits of the device the image will be created on */
MICA_GI_API MicaGiResult micaGiGetOutputImageRequirements(uint32_t enabledDeviceFeatures, MicaGiOutputImageRequirements* outRequirements);

/* quality / cost; 0 in a field = the library's default (given in the comment) */
typedef struct MicaGiQuality {
    uint32_t probeSpacing;          /* 64   pixels between two uniform screen probes */
    uint32_t probeRaysPerSide;      /* 8    rays per probe = this squared */
    float    adaptiveProbeFraction; /* 0.5  budget of extra probes at edges, x the uniform probe count */
    uint32_t worldProbesPerFrame;   /* 64   world probes re-traced per frame (new ones: up to 4x) */
    float    worldProbeSpacing;     /* 1.0  metres between two world probes, in the caller's world units */
    float    worldProbeDistance;    /* 2.0  beyond this distance a screen probe ray is answered by the world probes */
} MicaGiQuality;

typedef void (*MicaGiLogCallback)(int level /* 0 info, 1 warning, 2 error */, const char* message, void* userData);

typedef struct MicaGiCreateInfo {
    uint32_t structSize;            /* sizeof(MicaGiCreateInfo) */
    uint32_t apiVersion;            /* MICA_GI_API_VERSION */

    VkInstance       instance;
    VkPhysicalDevice physicalDevice;
    VkDevice         device;
    /* where the plug-in gets every Vulkan function from. A hook layer passes the NEXT layer's. */
    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    PFN_vkGetDeviceProcAddr   getDeviceProcAddr;
    const VkAllocationCallbacks* allocator;       /* may be NULL */

    /* Two sizes, independent of each other, both fixed for the life of the context (a change = destroy + create):
     *   input  : the depth / normal / radiance images given per frame (the caller's GBuffer size)
     *   output : the caller's GI image. Every GI pass, the per pixel history and the probe grid work at THIS size;
     *            the inputs are resampled to it once per frame (depth and normal by nearest pixel, never averaged).
     * Typical: output = input, or output = half the input in each direction for a cheaper GI. */
    uint32_t inputWidth,  inputHeight;
    uint32_t outputWidth, outputHeight;
    VkFormat outputFormat;                        /* format of the images that will be given as MicaGiFrameInfo::output;
                                                     one of micaGiGetOutputImageRequirements() */
    uint32_t maxFramesInFlight;                   /* 1..4: how many frames the caller may have recorded but not yet finished
                                                     on the GPU. The plug-in keeps this many copies of what it rewrites per frame */
    MicaGiTraceMode  traceMode;
    MicaGiSheetGrid  sheetGrid;                   /* ray query mode only */
    uint32_t         enabledDeviceFeatures;       /* MicaGiDeviceFeatureBits */
    MicaGiQuality    quality;

    MicaGiLogCallback logCallback;                /* may be NULL */
    void*             logUserData;
} MicaGiCreateInfo;

/* Allocates everything (images, buffers, pipelines). Records nothing and submits nothing: what needs
 * the GPU once is recorded into the first command buffer given to micaGiCmdRender(). */
MICA_GI_API MicaGiResult micaGiCreate(const MicaGiCreateInfo* createInfo, MicaGiContext* outContext);

/* The caller makes sure no command buffer that the plug-in recorded into is still executing. */
MICA_GI_API void micaGiDestroy(MicaGiContext context);

/* ---------------------------------------------------------------------------------------------
 *  Per frame
 * ------------------------------------------------------------------------------------------- */
typedef struct MicaGiImage {
    VkImageView   view;             /* VK_NULL_HANDLE = not provided (only where a field says it is optional) */
    VkImageLayout layout;           /* the layout it is in when micaGiCmdRender() is recorded; it is left in that layout.
                                       The plug-in only samples it */
} MicaGiImage;

/* The caller's image that receives the result.
 *   rgb = indirect diffuse light arriving at the pixel's surface, as irradiance / pi; the caller's lighting adds
 *         albedo * rgb * (its own ambient occlusion, if any).   a = 1 where the format has one.
 *   Sky pixels (depth at the far plane) are written as 0. Every pixel of the image is written every frame. */
typedef struct MicaGiOutputImage {
    VkImage       image;            /* needed for the layout changes */
    VkImageView   view;
    VkImageLayout initialLayout;    /* the layout it is in; VK_IMAGE_LAYOUT_UNDEFINED is allowed (old content is not needed) */
    VkImageLayout finalLayout;      /* the layout the plug-in leaves it in, e.g. SHADER_READ_ONLY_OPTIMAL */
} MicaGiOutputImage;

typedef enum MicaGiNormalEncoding {
    MICA_GI_NORMAL_NONE        = 0, /* no normal image: normals are rebuilt from depth (flat shading normals) */
    MICA_GI_NORMAL_UNORM_XYZ   = 1, /* rgb = n * 0.5 + 0.5 */
    MICA_GI_NORMAL_SIGNED_XYZ  = 2, /* rgb = n (float or SNORM image) */
    MICA_GI_NORMAL_OCTAHEDRAL  = 3  /* rg = octahedral(n) * 0.5 + 0.5 */
} MicaGiNormalEncoding;

typedef enum MicaGiFrameFlagBits {
    MICA_GI_FRAME_REVERSE_Z      = 0x1,  /* depth 1 = near, 0 = far (else 0 = near, 1 = far) */
    MICA_GI_FRAME_NORMALS_IN_VIEW_SPACE = 0x2,  /* else world space */
    MICA_GI_FRAME_RESET_HISTORY  = 0x4,  /* camera cut / teleport: drop the per pixel history and the world probes */
    /* For A/B comparisons while a change is being evaluated; each bit switches ONE recent change back off. Not a stable interface. */
    MICA_GI_FRAME_DEBUG_NO_SKY_MISS   = 0x10000,  /* a ray that meets nothing is unknown, even where the screen shows the sky there */
    MICA_GI_FRAME_DEBUG_WC_UNBOUNDED  = 0x20000,  /* world probes also outside the box around the camera (slots collide)       */
    MICA_GI_FRAME_DEBUG_NO_COVERAGE   = 0x40000,  /* a direction is known or unknown, and unknown ones are left out of averages */
    MICA_GI_FRAME_INPUTS_READY   = 0x8   /* the caller has ALREADY made the writes to depth / normal / radiance visible to the
                                            compute stage (its own barrier or render pass dependency). Without this flag the
                                            plug-in records one broad barrier in front of its first pass to be safe. */
} MicaGiFrameFlagBits;

typedef struct MicaGiFrameInfo {
    uint32_t structSize;            /* sizeof(MicaGiFrameInfo) */
    uint32_t flags;                 /* MicaGiFrameFlagBits */

    /* Column-major, column vectors: clip = proj * view * vec4(world, 1). EXACTLY the matrices the depth buffer
     * was rendered with (including any Y flip; WITHOUT the temporal anti-aliasing jitter, which goes below). */
    float view[16];                 /* world -> view */
    float proj[16];                 /* view -> clip */
    float jitterPixels[2];          /* sub-pixel offset the depth buffer was rendered with; 0,0 if none */

    /* For engines that render in a camera-relative ("translated") world: worldOrigin is what must be ADDED to a
     * position of that space to get a position that stays the same from frame to frame. 0,0,0 if `view` already
     * starts from such a space. The world probes are anchored to the stable space. */
    double worldOrigin[3];

    MicaGiImage depth;              /* required. inputWidth x inputHeight, like normal and radiance */
    MicaGiImage normal;             /* optional (see normalEncoding) */
    MicaGiNormalEncoding normalEncoding;

    /* required: what every surface on screen sends towards the camera, linear HDR, BEFORE post processing, i.e. the
     * lit scene colour. This frame's or last frame's are both fine. It may already contain indirect light (that is
     * what gives more than one bounce). */
    MicaGiImage radiance;
    float       radianceScale;      /* multiplied onto `radiance` to undo a pre-exposure; 1 if none */

    float skyRadiance[3];           /* what a ray that leaves the scene through the sky receives; used where nothing better is known */

    /* Upper limit for the luminance one ray may bring back, in the units of `radiance` * `radianceScale`.
     * It removes the rare very bright samples (sun-lit spots, lamps, sky) that a few rays per probe cannot
     * average out. Lower = steadier and darker. 0 = default (24). */
    float maxRayLuminance;

    /* time filter; 0 = default */
    uint32_t maxHistoryFrames;      /* 16  for pixels that moved on screen */
    uint32_t maxHistoryFramesStill; /* 48  for pixels that did not */

    /* required: where the result goes. Created and owned by the CALLER: outputWidth x outputHeight, outputFormat,
     * usage as in micaGiGetOutputImageRequirements(), one mip, one layer. A different image every frame is fine
     * (the plug-in keeps its own history; it never reads this image). */
    MicaGiOutputImage output;
} MicaGiFrameInfo;

/* Records the whole GI frame into `commandBuffer` (outside a render pass). No submit, no wait, no read-back.
 * Afterwards the caller rebinds its compute pipeline / compute descriptor sets / push constants if it goes on
 * using compute in this command buffer. */
MICA_GI_API MicaGiResult micaGiCmdRender(MicaGiContext context, VkCommandBuffer commandBuffer,
                                         const MicaGiFrameInfo* frameInfo);

/* ---------------------------------------------------------------------------------------------
 *  Optional: let the plug-in add the result to the caller's colour target
 *  (for a hook layer that cannot change the game's lighting shader)
 *  NOT IMPLEMENTED in library version 0.1: returns MICA_GI_ERROR_NOT_IMPLEMENTED.
 * ------------------------------------------------------------------------------------------- */
typedef struct MicaGiCompositeInfo {
    uint32_t structSize;            /* sizeof(MicaGiCompositeInfo) */

    /* The render pass that is ACTIVE in the command buffer and the subpass index: the plug-in draws one full-screen
     * triangle into colour attachment 0 with additive blending. renderPassKey identifies that render pass for the
     * plug-in's pipeline cache: give a number that is never reused (a creation counter), NOT the handle value,
     * because drivers reuse handle values after a destroy. */
    VkRenderPass renderPass;
    uint32_t     subpass;
    uint64_t     renderPassKey;
    VkRect2D     renderArea;        /* viewport and scissor of the draw */

    MicaGiImage  gi;                /* the image micaGiCmdRender() filled this frame, in a layout that can be sampled.
                                       Sampled with linear filtering, so its size need not match the target's */
    MicaGiImage  albedo;            /* optional: rgb diffuse albedo, sampled at the pixel. Without it `constantAlbedo` is used */
    float        constantAlbedo[3];
    float        intensity;         /* multiplied onto the added light; 1 = physically consistent */
    float        outputScale;       /* the inverse of radianceScale: back to the target's pre-exposed values; 1 if none */
} MicaGiCompositeInfo;

/* Recorded INSIDE the caller's render pass, after micaGiCmdRender() of the same frame was recorded before that
 * render pass began. Leaves the graphics pipeline, graphics descriptor set 0, viewport and scissor changed. */
MICA_GI_API MicaGiResult micaGiCmdComposite(MicaGiContext context, VkCommandBuffer commandBuffer,
                                            const MicaGiCompositeInfo* compositeInfo);

/* ---------------------------------------------------------------------------------------------
 *  Diagnostics
 * ------------------------------------------------------------------------------------------- */
typedef struct MicaGiStats {
    uint32_t structSize;            /* sizeof(MicaGiStats) */
    uint32_t framesRecorded;
    uint64_t deviceMemoryBytes;     /* everything the context allocated */
    uint32_t inputWidth, inputHeight, outputWidth, outputHeight;
    uint32_t uniformProbes;         /* fixed by the output size */
    uint32_t sheetTriangles;        /* ray query mode: triangles of the depth mesh; 0 when marching */
    /* The counters that only the GPU knows (probes placed, world probes in use / traced) are deliberately not here:
     * reading them back is what the plug-in avoids. A debug build can expose them through a separate call. */
} MicaGiStats;

MICA_GI_API MicaGiResult micaGiGetStats(MicaGiContext context, MicaGiStats* outStats);

/* the VkResult behind the last MICA_GI_ERROR_VULKAN of this context */
MICA_GI_API VkResult micaGiGetLastVkResult(MicaGiContext context);

/* the library's MICA_GI_API_VERSION */
MICA_GI_API uint32_t micaGiGetLibraryVersion(void);

#ifdef __cplusplus
}
#endif
#endif /* MICA_GI_H */
