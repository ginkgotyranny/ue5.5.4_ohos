// Mica GI integration.
//
// A scene view extension hooks the deferred renderer right before post processing (the scene colour then holds
// the lit scene) and adds three render graph passes for the first view of a view family:
//
//   MicaGI.Prepare    pixel shader: the view rect of scene depth / GBuffer normal / scene colour -> images of the
//                     view rect's size that the library can sample (plus the diffuse albedo for the composite)
//   MicaGI.Render     no shader of ours: the Mica GI library (module MicaGICore) records its compute passes straight into the Vulkan RHI's
//                     active command buffer and fills the output image with the indirect diffuse light
//   MicaGI.Composite  pixel shader: scene colour += GI x albedo
//
// Unit conventions: the library works in metres and expects column-vector matrices, a clip space whose +y is the
// bottom of the image and reverse-Z depth. Unreal works in centimetres with row-vector matrices and +y up.
// BuildFrame() converts.

#include "CoreMinimal.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DiffuseIndirectVisualize.h"
#include "FXRenderingUtils.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PixelShaderUtils.h"
#include "PostProcess/PostProcessInputs.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RHIGlobals.h"
#include "SceneManagement.h"
#include "SceneRenderTargetParameters.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "ShaderCore.h"
#include "ShaderParameterStruct.h"
#include "SystemTextures.h"

#include <atomic>

#if WITH_MICA_GI
#include "IVulkanDynamicRHI.h"
#include "mica_gi.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogMicaGI, Log, All);

static TAutoConsoleVariable<int32> CVarMicaGIEnable(
	TEXT("r.MicaGI.Enable"), 0,
	TEXT("1: add Mica GI (screen-space diffuse global illumination) to the scene colour. Turn the engine's own dynamic GI off when using it."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGITraceMode(
	TEXT("r.MicaGI.TraceMode"), 1,
	TEXT("How a GI ray is tested against the frame. 0: march the depth buffer. 1: ray query into a mesh built from the depth buffer (needs ray tracing enabled on the device; falls back to 0 without it)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGISheetGrid(
	TEXT("r.MicaGI.SheetGrid"), 8,
	TEXT("Ray query mode: pixels per quad of the depth mesh, 4 or 8."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMicaGIIntensity(
	TEXT("r.MicaGI.Intensity"), 1.8f,
	TEXT("Scale of the indirect light that is added to the scene colour."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMicaGIAmbient(
	TEXT("r.MicaGI.Ambient"), 0.0f,
	TEXT("Backstop for the indirect light, relative to the current exposure (pre-exposed scene colour units, about 1 = white on screen): where the scaled Mica GI is darker than this it is lifted towards it with a neutral colour, where it is brighter next to nothing is added. 0: off. For what a screen-space method cannot see (light sources outside the view, further bounces)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGIHistory(
	TEXT("r.MicaGI.History"), 0,
	TEXT("1: keep, per surface point, the indirect light it had while its light source was still on screen, and use it when this frame's GI is darker (the source left the view). Surfaces that are new on screen get the average loss of the others, scaled by their own GI. 0: off."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMicaGIHistoryHalfDistance(
	TEXT("r.MicaGI.History.HalfDistance"), 4.0f,
	TEXT("r.MicaGI.History: the kept light is halved every time the camera has travelled this many metres."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGIDebug(
	TEXT("r.MicaGI.Debug"), 0,
	TEXT("1: show the indirect light alone instead of adding it."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarGITestShowGIOnly(
	TEXT("r.GITest.ShowGIOnly"), 0,
	TEXT("1: show the indirect diffuse light alone (as it arrives at a white surface) instead of the final image. Works for Mica GI and for the engine's Lumen final gather, the reference gather included."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMicaGIMaxRayLuminance(
	TEXT("r.MicaGI.MaxRayLuminance"), 1.2f,
	TEXT("Upper limit for the luminance one GI ray may bring back, relative to the current exposure (in pre-exposed scene colour units). Lower = steadier and darker."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGIHistoryFrames(
	TEXT("r.MicaGI.HistoryFrames"), 0,
	TEXT("Frames accumulated for pixels that moved on screen. 0: the library's default (16)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGIHistoryFramesStill(
	TEXT("r.MicaGI.HistoryFramesStill"), 0,
	TEXT("Frames accumulated for pixels that did not move. 0: the library's default (48)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMicaGICoverage(
	TEXT("r.MicaGI.Coverage"), 0,
	TEXT("0: unknown directions are left out of averages (the library's released rule). 1: experimental, a direction nobody knows lowers the coverage of an average; small bright things in front of an off-screen background are not blown up, but the far field loses weight (darker, colours shift)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarMicaGISkyRadiance(
	TEXT("r.MicaGI.SkyRadiance"), 0.0f,
	TEXT("Indirect light used where no probe can answer, relative to the current exposure."),
	ECVF_RenderThreadSafe);

// =====================================================================================================
//  Shaders
// =====================================================================================================
class FMicaGIPreparePS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMicaGIPreparePS);
	SHADER_USE_PARAMETER_STRUCT(FMicaGIPreparePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTextures)
		SHADER_PARAMETER(FIntPoint, ViewRectMin)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMicaGIPreparePS, "/Plugin/OHOSRT/Private/MicaGI.usf", "MicaGIPreparePS", SF_Pixel);

class FMicaGICompositePS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMicaGICompositePS);
	SHADER_USE_PARAMETER_STRUCT(FMicaGICompositePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaGITexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaAlbedoTexture)
		SHADER_PARAMETER(FIntPoint, ViewRectMin)
		SHADER_PARAMETER(float, MicaIntensity)
		SHADER_PARAMETER(float, MicaAmbient)
		SHADER_PARAMETER(int32, MicaDebugMode)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaHeldTexture)
		SHADER_PARAMETER(int32, MicaUseHeld)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMicaGICompositePS, "/Plugin/OHOSRT/Private/MicaGI.usf", "MicaGICompositePS", SF_Pixel);

/** r.MicaGI.History: per pixel, the indirect light kept from when its source was on screen (see MicaGI.usf). */
class FMicaGIHoldPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMicaGIHoldPS);
	SHADER_USE_PARAMETER_STRUCT(FMicaGIHoldPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaCurrentGI)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaDepthTexture)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaHeldPrev)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaStatsPrev0)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaStatsPrev1)
		SHADER_PARAMETER(FVector2f, MicaHoldSize)
		SHADER_PARAMETER(float, MicaHoldDecay)
		SHADER_PARAMETER(float, MicaHoldReset)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMicaGIHoldPS, "/Plugin/OHOSRT/Private/MicaGI.usf", "MicaGIHoldPS", SF_Pixel);

/** r.MicaGI.History: one frame of FMicaGIHoldPS reduced to a few numbers for the next frame (two 1x1 targets). */
class FMicaGIHoldStatsPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMicaGIHoldStatsPS);
	SHADER_USE_PARAMETER_STRUCT(FMicaGIHoldStatsPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaCurrentGI)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaHoldInfo)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaStatsPrev0)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, MicaStatsPrev1)
		SHADER_PARAMETER(FVector2f, MicaHoldSize)
		SHADER_PARAMETER(float, MicaHoldDecay)
		SHADER_PARAMETER(float, MicaHoldReset)
		SHADER_PARAMETER(float, MicaHoldSettled)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FMicaGIHoldStatsPS, "/Plugin/OHOSRT/Private/MicaGI.usf", "MicaGIHoldStatsPS", SF_Pixel);

/** Replaces the scene colour by the indirect diffuse lighting the Lumen final gather produced (FDiffuseIndirectVisualizeData). */
class FGITestShowLumenGIPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FGITestShowLumenGIPS);
	SHADER_USE_PARAMETER_STRUCT(FGITestShowLumenGIPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, LumenDiffuseIndirect)
		SHADER_PARAMETER(int32, bHasLumenDiffuseIndirect)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FGITestShowLumenGIPS, "/Plugin/OHOSRT/Private/MicaGI.usf", "GITestShowLumenGIPS", SF_Pixel);

BEGIN_SHADER_PARAMETER_STRUCT(FMicaGIRenderParameters, )
	RDG_TEXTURE_ACCESS(Depth, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(Normal, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(Radiance, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(Output, ERHIAccess::UAVCompute)
END_SHADER_PARAMETER_STRUCT()

// =====================================================================================================
//  What one frame hands to the library (built on the render thread, used on the RHI thread)
// =====================================================================================================
struct FMicaGIFrame
{
	FIntPoint Size = FIntPoint::ZeroValue;
	float View[16];
	float Proj[16];
	double WorldOrigin[3];
	float SkyRadiance = 0.0f;
	float MaxRayLuminance = 0.0f;
	uint32 HistoryFrames = 0;
	uint32 HistoryFramesStill = 0;
	bool bCoverage = true;
	bool bRayQuery = false;
	int32 SheetGrid = 8;
	bool bReset = false;
};

static void BuildFrame(const FSceneView& View, const FIntPoint& Size, FMicaGIFrame& Out)
{
	// Unreal: row vectors, clip = world * View * Proj, centimetres, +y up.
	// Library: column vectors stored column-major, i.e. the same 16 numbers in the same memory order;
	// metres; reverse-Z; uv = ndc * 0.5 + 0.5 with v pointing down the image.
	const double CmPerMetre = 100.0;
	const FViewMatrices& Matrices = View.ViewMatrices;

	// metres (library world) -> translated world cm -> view cm -> view metres
	const FMatrix ViewM = FScaleMatrix(CmPerMetre) * Matrices.GetTranslatedViewMatrix() * FScaleMatrix(1.0 / CmPerMetre);

	// view metres -> view cm -> clip. The whole matrix is divided by 100 so that clip w is the view depth in
	// metres (the library's distance tolerances are in clip-w units); the depth z / w is unchanged by that.
	// Projection without the temporal AA jitter: a camera that stands still then reprojects exactly onto itself.
	FMatrix ProjM = FScaleMatrix(CmPerMetre) * Matrices.GetProjectionNoAAMatrix();
	ProjM *= 1.0 / CmPerMetre;
	for (int32 Row = 0; Row < 4; ++Row)
	{
		ProjM.M[Row][1] = -ProjM.M[Row][1];		// texture row 0 is the top of the view
	}

	for (int32 Row = 0; Row < 4; ++Row)
	{
		for (int32 Col = 0; Col < 4; ++Col)
		{
			Out.View[Row * 4 + Col] = (float)ViewM.M[Row][Col];
			Out.Proj[Row * 4 + Col] = (float)ProjM.M[Row][Col];
		}
	}

	// world = translated world - PreViewTranslation: the world probes stay put while the camera moves
	const FVector PreViewTranslation = Matrices.GetPreViewTranslation();
	Out.WorldOrigin[0] = -PreViewTranslation.X / CmPerMetre;
	Out.WorldOrigin[1] = -PreViewTranslation.Y / CmPerMetre;
	Out.WorldOrigin[2] = -PreViewTranslation.Z / CmPerMetre;

	// MicaGI.Prepare removes the pre-exposure from the radiance, so limits given relative to the exposure
	// are converted to scene units here.
	const float PreExposure = View.State ? FMath::Max(View.State->GetPreExposure(), 1.0e-6f) : 1.0f;
	Out.MaxRayLuminance = FMath::Max(CVarMicaGIMaxRayLuminance.GetValueOnRenderThread(), 0.0f) / PreExposure;
	Out.SkyRadiance = FMath::Max(CVarMicaGISkyRadiance.GetValueOnRenderThread(), 0.0f) / PreExposure;

	Out.Size = Size;
	Out.HistoryFrames = (uint32)FMath::Clamp(CVarMicaGIHistoryFrames.GetValueOnRenderThread(), 0, 1024);
	Out.HistoryFramesStill = (uint32)FMath::Clamp(CVarMicaGIHistoryFramesStill.GetValueOnRenderThread(), 0, 1024);
	Out.bCoverage = CVarMicaGICoverage.GetValueOnRenderThread() != 0;
	Out.bRayQuery = CVarMicaGITraceMode.GetValueOnRenderThread() != 0 && GRHISupportsRayTracing && GRHISupportsInlineRayTracing;
	Out.SheetGrid = CVarMicaGISheetGrid.GetValueOnRenderThread() == 4 ? 4 : 8;
	Out.bReset = View.bCameraCut;
}

// =====================================================================================================
//  The library context. Everything here runs on the thread that translates RHI commands.
// =====================================================================================================
class FMicaGIRunner
{
public:
	/** True once a frame has been recorded successfully with the current context: the output image holds GI. */
	bool IsReady() const { return bReady.load(std::memory_order_relaxed); }

#if WITH_MICA_GI
	void Record(const FMicaGIFrame& Frame, FRHITexture* Depth, FRHITexture* Normal, FRHITexture* Radiance, FRHITexture* Output)
	{
		IVulkanDynamicRHI* VulkanRHI = GetIVulkanDynamicRHI();
		++FrameNumber;

		// A replaced context may still be referenced by command buffers that have not finished on the GPU.
		// It is destroyed a few frames later instead of waiting for the GPU.
		for (int32 Index = Retired.Num() - 1; Index >= 0; --Index)
		{
			if (FrameNumber - Retired[Index].Frame > 8)
			{
				micaGiDestroy(Retired[Index].Context);
				Retired.RemoveAtSwap(Index);
			}
		}

		if (Context && (Frame.Size != ContextSize || Frame.bRayQuery != bContextRayQuery || Frame.SheetGrid != ContextSheetGrid))
		{
			Retired.Add({ Context, FrameNumber });
			Context = nullptr;
			bReady = false;
		}

		if (!Context)
		{
			// one attempt per configuration: a failure is not retried every frame
			if (bCreateFailed && Frame.Size == ContextSize && Frame.bRayQuery == bContextRayQuery && Frame.SheetGrid == ContextSheetGrid)
			{
				return;
			}
			ContextSize = Frame.Size;
			bContextRayQuery = Frame.bRayQuery;
			ContextSheetGrid = Frame.SheetGrid;
			bCreateFailed = !Create(VulkanRHI, Frame);
			if (bCreateFailed)
			{
				return;
			}
		}

		const FVulkanRHIImageViewInfo DepthView = VulkanRHI->RHIGetImageViewInfo(Depth);
		const FVulkanRHIImageViewInfo NormalView = VulkanRHI->RHIGetImageViewInfo(Normal);
		const FVulkanRHIImageViewInfo RadianceView = VulkanRHI->RHIGetImageViewInfo(Radiance);
		const FVulkanRHIImageViewInfo OutputView = VulkanRHI->RHIGetImageViewInfo(Output);

		MicaGiFrameInfo Info;
		FMemory::Memzero(Info);
		Info.structSize = sizeof(Info);
		Info.flags = MICA_GI_FRAME_REVERSE_Z | ((Frame.bReset || bFirstFrame) ? MICA_GI_FRAME_RESET_HISTORY : 0)
			| (Frame.bCoverage ? 0 : MICA_GI_FRAME_DEBUG_NO_COVERAGE);
		FMemory::Memcpy(Info.view, Frame.View, sizeof(Info.view));
		FMemory::Memcpy(Info.proj, Frame.Proj, sizeof(Info.proj));
		Info.worldOrigin[0] = Frame.WorldOrigin[0];
		Info.worldOrigin[1] = Frame.WorldOrigin[1];
		Info.worldOrigin[2] = Frame.WorldOrigin[2];

		// The render graph has moved the three inputs to "SRV for compute" and the output to "UAV for compute"
		// before this pass: SHADER_READ_ONLY_OPTIMAL and GENERAL in the Vulkan RHI. The library leaves them so.
		Info.depth = { DepthView.ImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		Info.normal = { NormalView.ImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		Info.normalEncoding = MICA_GI_NORMAL_UNORM_XYZ;
		Info.radiance = { RadianceView.ImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		Info.radianceScale = 1.0f;
		Info.skyRadiance[0] = Info.skyRadiance[1] = Info.skyRadiance[2] = Frame.SkyRadiance;
		Info.maxRayLuminance = Frame.MaxRayLuminance;
		Info.maxHistoryFrames = Frame.HistoryFrames;
		Info.maxHistoryFramesStill = Frame.HistoryFramesStill;
		Info.output.image = OutputView.Image;
		Info.output.view = OutputView.ImageView;
		Info.output.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
		Info.output.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

		const VkCommandBuffer CommandBuffer = VulkanRHI->RHIGetActiveVkCommandBuffer();
		const MicaGiResult Result = micaGiCmdRender(Context, CommandBuffer, &Info);

		// the library changed the compute pipeline, descriptor sets and push constants behind the RHI's back
		VulkanRHI->RHIFinishExternalComputeWork(CommandBuffer);

		if (Result == MICA_GI_SUCCESS)
		{
			bFirstFrame = false;
			bReady = true;
		}
		else
		{
			bReady = false;
			UE_CLOG(!bRenderErrorLogged, LogMicaGI, Error, TEXT("micaGiCmdRender failed: %d (VkResult %d)"), (int32)Result, (int32)micaGiGetLastVkResult(Context));
			bRenderErrorLogged = true;
		}
	}

private:
	static void LogCallback(int Level, const char* Message, void* /*UserData*/)
	{
		if (Level >= 2)
		{
			UE_LOG(LogMicaGI, Error, TEXT("%s"), UTF8_TO_TCHAR(Message));
		}
		else if (Level == 1)
		{
			UE_LOG(LogMicaGI, Warning, TEXT("%s"), UTF8_TO_TCHAR(Message));
		}
		else
		{
			UE_LOG(LogMicaGI, Log, TEXT("%s"), UTF8_TO_TCHAR(Message));
		}
	}

	bool Create(IVulkanDynamicRHI* VulkanRHI, const FMicaGIFrame& Frame)
	{
		MicaGiCreateInfo Info;
		FMemory::Memzero(Info);
		Info.structSize = sizeof(Info);
		Info.apiVersion = MICA_GI_API_VERSION;
		Info.instance = VulkanRHI->RHIGetVkInstance();
		Info.physicalDevice = VulkanRHI->RHIGetVkPhysicalDevice();
		Info.device = VulkanRHI->RHIGetVkDevice();
		Info.getInstanceProcAddr = (PFN_vkGetInstanceProcAddr)VulkanRHI->RHIGetVkInstanceProcAddr("vkGetInstanceProcAddr");
		Info.getDeviceProcAddr = (PFN_vkGetDeviceProcAddr)VulkanRHI->RHIGetVkInstanceProcAddr("vkGetDeviceProcAddr");
		if (!Info.getDeviceProcAddr)
		{
			Info.getDeviceProcAddr = (PFN_vkGetDeviceProcAddr)VulkanRHI->RHIGetVkDeviceProcAddr("vkGetDeviceProcAddr");
		}
		Info.allocator = nullptr;
		Info.inputWidth = Info.outputWidth = (uint32)Frame.Size.X;
		Info.inputHeight = Info.outputHeight = (uint32)Frame.Size.Y;
		Info.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;		// PF_FloatRGBA
		Info.maxFramesInFlight = 3;
		Info.traceMode = Frame.bRayQuery ? MICA_GI_TRACE_RAY_QUERY : MICA_GI_TRACE_DEPTH_MARCH;
		Info.sheetGrid = Frame.SheetGrid == 4 ? MICA_GI_SHEET_GRID_4 : MICA_GI_SHEET_GRID_8;
		// Only what the RHI is known to have enabled. The extended storage formats would make the library's own
		// images smaller, but the RHI does not say whether that feature is on.
		Info.enabledDeviceFeatures = Frame.bRayQuery ? MICA_GI_DEVICE_RAY_QUERY : 0;
		Info.logCallback = &FMicaGIRunner::LogCallback;

		if (!Info.getInstanceProcAddr || !Info.getDeviceProcAddr)
		{
			UE_LOG(LogMicaGI, Error, TEXT("vkGetInstanceProcAddr / vkGetDeviceProcAddr not available from the Vulkan RHI"));
			return false;
		}

		const MicaGiResult Result = micaGiCreate(&Info, &Context);
		if (Result != MICA_GI_SUCCESS)
		{
			UE_LOG(LogMicaGI, Error, TEXT("micaGiCreate failed: %d (%dx%d, %s)"), (int32)Result, Frame.Size.X, Frame.Size.Y, Frame.bRayQuery ? TEXT("ray query") : TEXT("depth march"));
			Context = nullptr;
			return false;
		}

		MicaGiStats Stats;
		FMemory::Memzero(Stats);
		Stats.structSize = sizeof(Stats);
		micaGiGetStats(Context, &Stats);
		const uint32 Version = micaGiGetLibraryVersion();
		UE_LOG(LogMicaGI, Log, TEXT("Mica GI context created: library %u.%u.%u, %dx%d, %s, sheet grid %d, %u sheet triangles, %u uniform probes, %.1f MB"),
			Version >> 22, (Version >> 12) & 0x3FF, Version & 0xFFF, Frame.Size.X, Frame.Size.Y,
			Frame.bRayQuery ? TEXT("ray query") : TEXT("depth march"), Frame.SheetGrid, Stats.sheetTriangles, Stats.uniformProbes,
			(double)Stats.deviceMemoryBytes / (1024.0 * 1024.0));

		bFirstFrame = true;
		bRenderErrorLogged = false;
		return true;
	}

	struct FRetired
	{
		MicaGiContext Context;
		uint64 Frame;
	};

	MicaGiContext Context = nullptr;
	TArray<FRetired> Retired;
	FIntPoint ContextSize = FIntPoint::ZeroValue;
	bool bContextRayQuery = false;
	int32 ContextSheetGrid = 0;
	bool bCreateFailed = false;
	bool bFirstFrame = true;
	bool bRenderErrorLogged = false;
	uint64 FrameNumber = 0;
#endif // WITH_MICA_GI

	std::atomic<bool> bReady{ false };
};

static FMicaGIRunner GMicaGIRunner;

// =====================================================================================================
//  Scene view extension
// =====================================================================================================
class FMicaGIViewExtension : public FSceneViewExtensionBase
{
public:
	FMicaGIViewExtension(const FAutoRegister& AutoRegister)
		: FSceneViewExtensionBase(AutoRegister)
	{
	}

	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {}
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override {}
	virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override {}

	virtual void PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View, const FPostProcessingInputs& Inputs) override;

protected:
	virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override
	{
		return (WITH_MICA_GI && CVarMicaGIEnable.GetValueOnAnyThread() > 0) || CVarGITestShowGIOnly.GetValueOnAnyThread() > 0;
	}

private:
	uint64 LastRenderedFrame = 0;

	// ---- r.MicaGI.History (render thread) ----
	TRefCountPtr<IPooledRenderTarget> HeldGI;			// rgb kept GI, a view depth
	TRefCountPtr<IPooledRenderTarget> HoldStats0;		// 1x1
	TRefCountPtr<IPooledRenderTarget> HoldStats1;		// 1x1
	FIntPoint HeldSize = FIntPoint::ZeroValue;
	FVector HeldViewOrigin = FVector::ZeroVector;
	FVector HeldViewDirection = FVector::ForwardVector;
	double LastCameraMotionSeconds = 0.0;
};

void FMicaGIViewExtension::PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View, const FPostProcessingInputs& Inputs)
{
	// one context, one view: the first view of a regular (not captured) view family
	if (View.bIsSceneCapture || View.bIsReflectionCapture || View.bIsPlanarReflection || View.Family == nullptr || View.Family->Views.Num() == 0 || View.Family->Views[0] != &View)
	{
		return;
	}
	if (!Inputs.SceneTextures)
	{
		return;
	}

	const FIntRect ViewRect = UE::FXRenderingUtils::GetRawViewRectUnsafe(View);
	const FIntPoint Size = ViewRect.Size();
	if (Size.X < 64 || Size.Y < 64)
	{
		return;
	}

	FRDGTextureRef SceneColor = (*Inputs.SceneTextures)->SceneColorTexture;
	if (SceneColor == nullptr)
	{
		return;
	}

	const bool bShowGIOnly = CVarGITestShowGIOnly.GetValueOnRenderThread() > 0;
	const bool bMicaEnabled = WITH_MICA_GI && CVarMicaGIEnable.GetValueOnRenderThread() > 0 && GDynamicRHI != nullptr && GDynamicRHI->GetInterfaceType() == ERHIInterfaceType::Vulkan;

	if (!bMicaEnabled)
	{
		// ---- the engine's own GI (or none): show its indirect diffuse lighting alone ----
		if (bShowGIOnly)
		{
			const FDiffuseIndirectVisualizeData* Data = GraphBuilder.Blackboard.Get<FDiffuseIndirectVisualizeData>();
			const bool bHasLighting = Data != nullptr && Data->LumenDiffuseIndirect != nullptr;

			FGITestShowLumenGIPS::FParameters* Parameters = GraphBuilder.AllocParameters<FGITestShowLumenGIPS::FParameters>();
			Parameters->LumenDiffuseIndirect = bHasLighting ? Data->LumenDiffuseIndirect : GSystemTextures.GetDefaultTexture(GraphBuilder, ETextureDimension::Texture2DArray, PF_FloatRGBA, 0.0f);
			Parameters->bHasLumenDiffuseIndirect = bHasLighting ? 1 : 0;
			Parameters->RenderTargets[0] = FRenderTargetBinding(SceneColor, ERenderTargetLoadAction::ELoad);

			const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
			TShaderMapRef<FGITestShowLumenGIPS> PixelShader(ShaderMap);
			FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("GITest.ShowLumenGI"), PixelShader, Parameters, ViewRect, TStaticBlendState<CW_RGB>::GetRHI());
		}
		return;
	}

#if WITH_MICA_GI

	RDG_EVENT_SCOPE(GraphBuilder, "MicaGI %dx%d", Size.X, Size.Y);

	FMicaGIFrame Frame;
	BuildFrame(View, Size, Frame);
	// the history is stale after the effect was off for a while
	Frame.bReset |= (GFrameCounterRenderThread - LastRenderedFrame) > 1;
	LastRenderedFrame = GFrameCounterRenderThread;

	const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
	const ETextureCreateFlags TargetFlags = TexCreate_RenderTargetable | TexCreate_ShaderResource;

	FRDGTextureRef Depth = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_R32_FLOAT, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.Depth"));
	FRDGTextureRef Normal = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_A2B10G10R10, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.Normal"));
	FRDGTextureRef Radiance = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.Radiance"));
	FRDGTextureRef Albedo = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatR11G11B10, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.Albedo"));
	FRDGTextureRef Output = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("MicaGI.Output"));

	// ---- scene textures -> the library's inputs ----
	{
		FMicaGIPreparePS::FParameters* Parameters = GraphBuilder.AllocParameters<FMicaGIPreparePS::FParameters>();
		Parameters->View = View.ViewUniformBuffer;
		Parameters->SceneTextures = Inputs.SceneTextures;
		Parameters->ViewRectMin = ViewRect.Min;
		Parameters->RenderTargets[0] = FRenderTargetBinding(Depth, ERenderTargetLoadAction::ENoAction);
		Parameters->RenderTargets[1] = FRenderTargetBinding(Normal, ERenderTargetLoadAction::ENoAction);
		Parameters->RenderTargets[2] = FRenderTargetBinding(Radiance, ERenderTargetLoadAction::ENoAction);
		Parameters->RenderTargets[3] = FRenderTargetBinding(Albedo, ERenderTargetLoadAction::ENoAction);

		TShaderMapRef<FMicaGIPreparePS> PixelShader(ShaderMap);
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MicaGI.Prepare"), PixelShader, Parameters, FIntRect(FIntPoint::ZeroValue, Size));
	}

	// ---- the library's compute passes, recorded into the RHI's command buffer ----
	const bool bReady = GMicaGIRunner.IsReady();
	if (!bReady)
	{
		// until the first frame has been recorded the output image is whatever the pool handed out
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Output), FLinearColor::Black);
	}
	{
		FMicaGIRenderParameters* Parameters = GraphBuilder.AllocParameters<FMicaGIRenderParameters>();
		Parameters->Depth = Depth;
		Parameters->Normal = Normal;
		Parameters->Radiance = Radiance;
		Parameters->Output = Output;

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("MicaGI.Render"),
			Parameters,
			ERDGPassFlags::Compute | ERDGPassFlags::NeverCull | ERDGPassFlags::NeverParallel,
			[Parameters, Frame](FRHICommandListImmediate& RHICmdList)
			{
				FRHITexture* DepthRHI = Parameters->Depth->GetRHI();
				FRHITexture* NormalRHI = Parameters->Normal->GetRHI();
				FRHITexture* RadianceRHI = Parameters->Radiance->GetRHI();
				FRHITexture* OutputRHI = Parameters->Output->GetRHI();
				// The library talks to Vulkan directly, so it has to run where the RHI commands before it have
				// already been turned into Vulkan commands: on the RHI thread, in order.
				RHICmdList.EnqueueLambda([Frame, DepthRHI, NormalRHI, RadianceRHI, OutputRHI](FRHICommandListBase&)
				{
					GMicaGIRunner.Record(Frame, DepthRHI, NormalRHI, RadianceRHI, OutputRHI);
				});
			});
	}

	// ---- scene colour += GI x albedo ----
	if (bReady)
	{
		const int32 DebugMode = bShowGIOnly ? 1 : CVarMicaGIDebug.GetValueOnRenderThread();

		// ---- the indirect light kept from when its source was on screen ----
		FRDGTextureRef Held = nullptr;
		if (CVarMicaGIHistory.GetValueOnRenderThread() != 0)
		{
			const bool bHoldReset = Frame.bReset || !HeldGI.IsValid() || !HoldStats0.IsValid() || !HoldStats1.IsValid() || HeldSize != Size;

			// how far the camera travelled since the last frame, and whether it moved at all
			const FVector ViewOrigin = View.ViewMatrices.GetViewOrigin();
			const FVector ViewDirection = View.GetViewDirection();
			const float TravelMetres = bHoldReset ? 0.0f : (float)(FVector::Dist(ViewOrigin, HeldViewOrigin) / 100.0);
			const bool bCameraMoved = bHoldReset || TravelMetres > 0.001f || FVector::DotProduct(ViewDirection, HeldViewDirection) < 0.999999;
			const double NowSeconds = FPlatformTime::Seconds();
			if (bCameraMoved)
			{
				LastCameraMotionSeconds = NowSeconds;
			}
			HeldViewOrigin = ViewOrigin;
			HeldViewDirection = ViewDirection;
			// the library accumulates its result over up to a second or two; before that time has passed
			// a darker image may still be the answer to the last camera motion
			const bool bSettled = (NowSeconds - LastCameraMotionSeconds) > 3.0;
			const float HalfDistance = FMath::Max(CVarMicaGIHistoryHalfDistance.GetValueOnRenderThread(), 0.1f);
			const float Decay = FMath::Pow(0.5f, TravelMetres / HalfDistance);

			FRDGTextureRef BlackDummy = GSystemTextures.GetBlackDummy(GraphBuilder);
			FRDGTextureRef HeldPrev = bHoldReset ? BlackDummy : GraphBuilder.RegisterExternalTexture(HeldGI);
			FRDGTextureRef StatsPrev0 = bHoldReset ? BlackDummy : GraphBuilder.RegisterExternalTexture(HoldStats0);
			FRDGTextureRef StatsPrev1 = bHoldReset ? BlackDummy : GraphBuilder.RegisterExternalTexture(HoldStats1);

			Held = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.Held"));
			FRDGTextureRef HoldInfo = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.HoldInfo"));
			{
				FMicaGIHoldPS::FParameters* Parameters = GraphBuilder.AllocParameters<FMicaGIHoldPS::FParameters>();
				Parameters->View = View.ViewUniformBuffer;
				Parameters->MicaCurrentGI = Output;
				Parameters->MicaDepthTexture = Depth;
				Parameters->MicaHeldPrev = HeldPrev;
				Parameters->MicaStatsPrev0 = StatsPrev0;
				Parameters->MicaStatsPrev1 = StatsPrev1;
				Parameters->MicaHoldSize = FVector2f((float)Size.X, (float)Size.Y);
				Parameters->MicaHoldDecay = Decay;
				Parameters->MicaHoldReset = bHoldReset ? 1.0f : 0.0f;
				Parameters->RenderTargets[0] = FRenderTargetBinding(Held, ERenderTargetLoadAction::ENoAction);
				Parameters->RenderTargets[1] = FRenderTargetBinding(HoldInfo, ERenderTargetLoadAction::ENoAction);

				TShaderMapRef<FMicaGIHoldPS> PixelShader(ShaderMap);
				FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MicaGI.Hold"), PixelShader, Parameters, FIntRect(FIntPoint::ZeroValue, Size));
			}

			FRDGTextureRef Stats0 = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_FloatRGBA, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.HoldStats0"));
			FRDGTextureRef Stats1 = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_FloatRGBA, FClearValueBinding::Black, TargetFlags), TEXT("MicaGI.HoldStats1"));
			{
				FMicaGIHoldStatsPS::FParameters* Parameters = GraphBuilder.AllocParameters<FMicaGIHoldStatsPS::FParameters>();
				Parameters->MicaCurrentGI = Output;
				Parameters->MicaHoldInfo = HoldInfo;
				Parameters->MicaStatsPrev0 = StatsPrev0;
				Parameters->MicaStatsPrev1 = StatsPrev1;
				Parameters->MicaHoldSize = FVector2f((float)Size.X, (float)Size.Y);
				Parameters->MicaHoldDecay = Decay;
				Parameters->MicaHoldReset = bHoldReset ? 1.0f : 0.0f;
				Parameters->MicaHoldSettled = bSettled ? 1.0f : 0.0f;
				Parameters->RenderTargets[0] = FRenderTargetBinding(Stats0, ERenderTargetLoadAction::ENoAction);
				Parameters->RenderTargets[1] = FRenderTargetBinding(Stats1, ERenderTargetLoadAction::ENoAction);

				TShaderMapRef<FMicaGIHoldStatsPS> PixelShader(ShaderMap);
				FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MicaGI.HoldStats"), PixelShader, Parameters, FIntRect(0, 0, 1, 1));
			}

			GraphBuilder.QueueTextureExtraction(Held, &HeldGI);
			GraphBuilder.QueueTextureExtraction(Stats0, &HoldStats0);
			GraphBuilder.QueueTextureExtraction(Stats1, &HoldStats1);
			HeldSize = Size;
		}
		else
		{
			HeldGI.SafeRelease();
			HoldStats0.SafeRelease();
			HoldStats1.SafeRelease();
		}

		FMicaGICompositePS::FParameters* Parameters = GraphBuilder.AllocParameters<FMicaGICompositePS::FParameters>();
		Parameters->View = View.ViewUniformBuffer;
		Parameters->MicaGITexture = Output;
		Parameters->MicaAlbedoTexture = Albedo;
		Parameters->ViewRectMin = ViewRect.Min;
		Parameters->MicaIntensity = FMath::Max(CVarMicaGIIntensity.GetValueOnRenderThread(), 0.0f);
		Parameters->MicaAmbient = FMath::Max(CVarMicaGIAmbient.GetValueOnRenderThread(), 0.0f);
		Parameters->MicaDebugMode = DebugMode;
		Parameters->MicaHeldTexture = Held ? Held : Output;
		Parameters->MicaUseHeld = Held ? 1 : 0;
		Parameters->RenderTargets[0] = FRenderTargetBinding(SceneColor, ERenderTargetLoadAction::ELoad);

		TShaderMapRef<FMicaGICompositePS> PixelShader(ShaderMap);
		FRHIBlendState* BlendState = DebugMode == 1
			? TStaticBlendState<CW_RGB>::GetRHI()
			: TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One>::GetRHI();
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MicaGI.Composite"), PixelShader, Parameters, ViewRect, BlendState);
	}
#endif // WITH_MICA_GI
}

// =====================================================================================================
//  Module
// =====================================================================================================
class FMicaGIModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// The module loads at PostConfigInit so that its shaders are known before the global shader map is built.
		if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("OHOSRT")))
		{
			AddShaderSourceDirectoryMapping(TEXT("/Plugin/OHOSRT"), FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
		}

		// scene view extensions need the engine
		PostEngineInitHandle = FCoreDelegates::OnPostEngineInit.AddLambda([this]()
		{
			ViewExtension = FSceneViewExtensions::NewExtension<FMicaGIViewExtension>();
			UE_LOG(LogMicaGI, Log, TEXT("Mica GI view extension registered (library %s)"), WITH_MICA_GI ? TEXT("linked") : TEXT("not available on this platform"));
		});
	}

	virtual void ShutdownModule() override
	{
		FCoreDelegates::OnPostEngineInit.Remove(PostEngineInitHandle);
		ViewExtension.Reset();
	}

private:
	TSharedPtr<FMicaGIViewExtension, ESPMode::ThreadSafe> ViewExtension;
	FDelegateHandle PostEngineInitHandle;
};

IMPLEMENT_MODULE(FMicaGIModule, MicaGI)
