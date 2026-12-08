// Copyright Epic Games, Inc. All Rights Reserved.

/*=============================================================================
	LumenReferenceGather.cpp

	Brute force per pixel final gather with inline hardware ray tracing (r.Lumen.ReferenceGather), meant as
	a reference to compare other diffuse GI methods against. It replaces the screen probe gather: every pixel
	traces its own cosine distributed rays against the ray tracing scene and the result is averaged over all
	the frames since the camera last moved.

	Two ways to light what the rays hit (r.Lumen.ReferenceGather.Mode):
	  0  from the Lumen surface cache (one bounce traced, further bounces are whatever the surface cache holds);
	  1  ray query path tracing: the hit's normal and albedo come from mesh data (OHOSRTHitShading), its direct
	     lighting from shadow rays to the lights, and the path goes on for r.Lumen.ReferenceGather.MaxBounces
	     bounces; a ray that leaves the scene takes the sky light. Nothing of Lumen's lighting is used.
	     OpenHarmony Vulkan only (needs the set-1 bindless table); elsewhere mode 0 is used.
=============================================================================*/

#include "RendererPrivate.h"
#include "ScenePrivate.h"
#include "SceneUtils.h"
#include "PipelineStateCache.h"
#include "ShaderParameterStruct.h"
#include "PixelShaderUtils.h"
#include "ReflectionEnvironment.h"
#include "ScreenSpaceDenoise.h"
#include "LumenSceneLighting.h"
#include "LumenTracingUtils.h"
#include "LumenHardwareRayTracingCommon.h"
#include "OHOSRTBindless.h"
#include "RayTracing/OHOSRTHitShading.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "LightSceneProxy.h"

static TAutoConsoleVariable<int32> CVarLumenReferenceGather(
	TEXT("r.Lumen.ReferenceGather"),
	0,
	TEXT("1: replace the Lumen screen probe gather by a brute force per pixel final gather (inline hardware ray tracing, accumulated while the camera stands still). Reference for comparisons, not for shipping."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherMode(
	TEXT("r.Lumen.ReferenceGather.Mode"),
	1,
	TEXT("How the reference gather lights the hits of its rays.\n")
	TEXT("0: from the Lumen surface cache.\n")
	TEXT("1: ray query path tracing (default): normal and albedo of a hit from mesh data, direct lighting by shadow rays, several bounces. OpenHarmony Vulkan only, falls back to 0 elsewhere."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherMaxBounces(
	TEXT("r.Lumen.ReferenceGather.MaxBounces"),
	6,
	TEXT("Mode 1: number of surfaces a path may hit (1 = a single bounce of indirect light)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherPathSamplesPerPixel(
	TEXT("r.Lumen.ReferenceGather.PathSamplesPerPixel"),
	1,
	TEXT("Mode 1: paths traced per frame for each pixel that is traced in that frame."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherPixelStride(
	TEXT("r.Lumen.ReferenceGather.PixelStride"),
	2,
	TEXT("Mode 1: a frame traces one pixel out of stride x stride (1..4), the others keep their average. Keeps one compute\n")
	TEXT("dispatch short: a dispatch that runs for seconds makes the Maleoon driver report a lost device."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherShadowCulling(
	TEXT("r.Lumen.ReferenceGather.ShadowCulling"),
	1,
	TEXT("Mode 1, shadow rays: 1 = only faces that look at the light cast a shadow, as in a shadow map (default; two sided materials always do). 0 = every face."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherDebug(
	TEXT("r.Lumen.ReferenceGather.Debug"),
	0,
	TEXT("Mode 1: show what a ray from the camera through each pixel hits, in place of the indirect lighting (look at it with the GI only view).\n")
	TEXT("1: albedo. 2: shading normal. 3: state (blue miss, red no mesh data, yellow geometry only, green material, white material with texture).\n")
	TEXT("4: albedo x direct lighting + emissive. 5: UV0. 6: geometric normal. 7: alpha of the albedo texture (red tint = alpha tested material). 8: as 4, directional lights only. 9: as 4, local lights only."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherSamplesPerPixel(
	TEXT("r.Lumen.ReferenceGather.SamplesPerPixel"),
	4,
	TEXT("Rays traced per pixel per frame by the reference gather."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherMaxFrames(
	TEXT("r.Lumen.ReferenceGather.MaxFrames"),
	4096,
	TEXT("Number of frames the reference gather averages. Once reached, newer frames replace the oldest ones gradually."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarLumenReferenceGatherMaxRayIntensity(
	TEXT("r.Lumen.ReferenceGather.MaxRayIntensity"),
	0.0f,
	TEXT("Clamp for the radiance of one reference gather ray, relative to exposure. 0: no clamp (unbiased, fireflies take longer to average out)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarLumenReferenceGatherReset(
	TEXT("r.Lumen.ReferenceGather.Reset"),
	0,
	TEXT("Change the value to restart the accumulation of the reference gather (e.g. after a light changed)."),
	ECVF_RenderThreadSafe);

namespace Lumen
{
	bool UseReferenceGather(const FSceneViewFamily& ViewFamily)
	{
#if RHI_RAYTRACING
		return CVarLumenReferenceGather.GetValueOnRenderThread() != 0
			&& IsRayTracingEnabled()
			&& Lumen::UseHardwareRayTracing(ViewFamily)
			&& Lumen::UseHardwareInlineRayTracing(ViewFamily);
#else
		return false;
#endif
	}

	/** Mode 1 of the reference gather, where the platform can do it. */
	bool UseReferenceGatherPathTracing(const FSceneViewFamily& ViewFamily)
	{
		return UseReferenceGather(ViewFamily)
			&& CVarLumenReferenceGatherMode.GetValueOnRenderThread() != 0
			&& OHOSRTBindless::IsAvailable();
	}
}

namespace Lumen
{
	extern bool UseNNGI(const FSceneViewFamily& ViewFamily);
}

// The passes that shade ray query hits from mesh data (see OHOSRTHitShading.h): the reference gather in its path tracing
// mode and the training samples of the XEngine NNGI (LumenNNGI.cpp).
bool OHOSRTHitShading::IsRequested(const FSceneViewFamily& ViewFamily)
{
	return Lumen::UseReferenceGatherPathTracing(ViewFamily) || Lumen::UseNNGI(ViewFamily);
}

#if RHI_RAYTRACING

class FLumenReferenceGatherHardwareRayTracing : public FLumenHardwareRayTracingShaderBase
{
	DECLARE_LUMEN_RAYTRACING_SHADER(FLumenReferenceGatherHardwareRayTracing)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenHardwareRayTracingShaderBase::FSharedParameters, SharedParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FOHOSRTHitShadingParameters, HitShading)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, ReferenceAccumHistory)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWReferenceAccum)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float4>, RWDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float4>, RWBlackIndirect)
		SHADER_PARAMETER(FIntPoint, ReferenceViewSize)
		SHADER_PARAMETER(uint32, ReferenceNumSamples)
		SHADER_PARAMETER(uint32, ReferenceFrameIndex)
		SHADER_PARAMETER(float, ReferenceHistoryFrames)
		SHADER_PARAMETER(float, MinTraceDistance)
		SHADER_PARAMETER(float, MaxTraceDistance)
		SHADER_PARAMETER(float, SurfaceBias)
		SHADER_PARAMETER(float, MaxRayIntensity)
		SHADER_PARAMETER(uint32, ReferenceMaxBounces)
		SHADER_PARAMETER(uint32, ReferenceDebugMode)
		SHADER_PARAMETER(uint32, ReferencePixelStride)
		SHADER_PARAMETER(float, ReferenceMaxHistoryFrames)
		SHADER_PARAMETER(uint32, ReferenceShadowCulling)
	END_SHADER_PARAMETER_STRUCT()

	class FAvoidSelfIntersectionsMode : SHADER_PERMUTATION_ENUM_CLASS("AVOID_SELF_INTERSECTIONS_MODE", LumenHardwareRayTracing::EAvoidSelfIntersectionsMode);
	class FSurfaceCacheAlphaMasking : SHADER_PERMUTATION_BOOL("SURFACE_CACHE_ALPHA_MASKING");
	class FPathTracing : SHADER_PERMUTATION_BOOL("REFERENCE_GATHER_PATH_TRACING");
	using FPermutationDomain = TShaderPermutationDomain<FLumenHardwareRayTracingShaderBase::FBasePermutationDomain, FAvoidSelfIntersectionsMode, FSurfaceCacheAlphaMasking, FPathTracing>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters, Lumen::ERayTracingShaderDispatchType ShaderDispatchType)
	{
		FPermutationDomain PermutationVector(Parameters.PermutationId);
		// the path tracing variant declares the set-1 bindless table, which only the OpenHarmony Vulkan RHI provides
		if (PermutationVector.Get<FPathTracing>() && !(IsOpenHarmonyPlatform(Parameters.Platform) && IsVulkanPlatform(Parameters.Platform)))
		{
			return false;
		}
		return FLumenHardwareRayTracingShaderBase::ShouldCompilePermutation(Parameters, ShaderDispatchType);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, Lumen::ERayTracingShaderDispatchType ShaderDispatchType, FShaderCompilerEnvironment& OutEnvironment)
	{
		FLumenHardwareRayTracingShaderBase::ModifyCompilationEnvironment(Parameters, ShaderDispatchType, Lumen::ESurfaceCacheSampling::HighResPages, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("ENABLE_DYNAMIC_SKY_LIGHT"), 1);
	}

	static ERayTracingPayloadType GetRayTracingPayloadType(const int32 PermutationId)
	{
		return ERayTracingPayloadType::LumenMinimal;
	}
};

// Inline (compute) only: the reference gather has no ray generation shader version.
IMPLEMENT_LUMEN_COMPUTE_RAYTRACING_SHADER(FLumenReferenceGatherHardwareRayTracing)
IMPLEMENT_GLOBAL_SHADER(FLumenReferenceGatherHardwareRayTracingCS, "/Engine/Private/Lumen/LumenReferenceGather.usf", "LumenReferenceGatherHardwareRayTracingCS", SF_Compute);

// The running average lives across frames. The reference gather is a debugging tool for one view, so its
// history is kept here instead of in the view state. Render thread only.
struct FLumenReferenceGatherHistory
{
	TRefCountPtr<IPooledRenderTarget> AccumRT;
	FIntPoint ViewSize = FIntPoint::ZeroValue;
	FMatrix ViewMatrix = FMatrix::Identity;
	FMatrix ProjectionMatrix = FMatrix::Identity;
	uint32 ViewKey = 0;
	uint32 NumFramesAccumulated = 0;
	uint32 LastFrameNumber = 0;
	uint32 RandomIndex = 0;
	int32 ResetCounter = 0;
	uint32 SettingsKey = 0;
};

static FLumenReferenceGatherHistory GLumenReferenceGatherHistory;

#endif // RHI_RAYTRACING

FSSDSignalTextures RenderLumenReferenceGather(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	FViewInfo& View,
	ERDGPassFlags ComputePassFlags)
{
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
	FSSDSignalTextures DenoiserOutputs;

#if RHI_RAYTRACING
	RDG_EVENT_SCOPE(GraphBuilder, "LumenReferenceGather");

	const FIntPoint ViewSize = View.ViewRect.Size();
	const uint32 ViewKey = View.ViewState ? View.ViewState->UniqueID : 0;
	const int32 MaxFrames = FMath::Clamp(CVarLumenReferenceGatherMaxFrames.GetValueOnRenderThread(), 1, 1 << 20);

	// ---- does the running average still describe this view? ----
	FLumenReferenceGatherHistory& History = GLumenReferenceGatherHistory;
	const FMatrix ViewMatrix = View.ViewMatrices.GetViewMatrix();
	const FMatrix ProjectionMatrix = View.ViewMatrices.GetProjectionNoAAMatrix();
	const int32 ResetCounter = CVarLumenReferenceGatherReset.GetValueOnRenderThread();

	// ---- how the hits are lit ----
	FOHOSRTHitShadingParameters HitShadingParameters;
	const bool bHitShadingAvailable = OHOSRTHitShading::SetupParameters(GraphBuilder, Scene, View, HitShadingParameters);
	const bool bPathTracing = bHitShadingAvailable && Lumen::UseReferenceGatherPathTracing(*View.Family);
	const uint32 MaxBounces = (uint32)FMath::Clamp(CVarLumenReferenceGatherMaxBounces.GetValueOnRenderThread(), 1, 32);
	const uint32 DebugMode = bPathTracing ? (uint32)FMath::Max(CVarLumenReferenceGatherDebug.GetValueOnRenderThread(), 0) : 0u;
	// anything that changes what a frame of the average means restarts the average
	// the surface cache mode and the debug views trace every pixel every frame
	const uint32 PixelStride = (bPathTracing && DebugMode == 0) ? (uint32)FMath::Clamp(CVarLumenReferenceGatherPixelStride.GetValueOnRenderThread(), 1, 4) : 1u;
	const uint32 ShadowCulling = CVarLumenReferenceGatherShadowCulling.GetValueOnRenderThread() != 0 ? 1u : 0u;
	const uint32 SettingsKey = (bPathTracing ? 1u : 0u) | (MaxBounces << 1) | (DebugMode << 8) | (PixelStride << 16) | (ShadowCulling << 20);

	const bool bHistoryValid = History.AccumRT.IsValid()
		&& View.ViewState != nullptr
		&& History.ViewKey == ViewKey
		&& History.ViewSize == ViewSize
		&& History.ResetCounter == ResetCounter
		&& History.SettingsKey == SettingsKey
		&& GFrameNumberRenderThread - History.LastFrameNumber <= 1
		&& !View.bCameraCut
		&& History.ViewMatrix.Equals(ViewMatrix, 1.e-5f)
		&& History.ProjectionMatrix.Equals(ProjectionMatrix, 1.e-6f);

	if (!bHistoryValid)
	{
		History.NumFramesAccumulated = 0;
	}

	// ---- textures ----
	const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);
	const FIntPoint EffectiveResolution = Substrate::GetSubstrateTextureResolution(View, SceneTextures.Config.Extent);
	const FRDGTextureDesc IndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
	FRDGTextureRef DiffuseIndirect = GraphBuilder.CreateTexture(IndirectDesc, TEXT("Lumen.ReferenceGather.DiffuseIndirect"));
	FRDGTextureRef BlackIndirect = GraphBuilder.CreateTexture(IndirectDesc, TEXT("Lumen.ReferenceGather.BlackIndirect"));

	// pixels outside the view rect are never written by the trace pass
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(DiffuseIndirect), FLinearColor::Black, ComputePassFlags);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BlackIndirect), FLinearColor::Black, ComputePassFlags);

	const FRDGTextureDesc AccumDesc = FRDGTextureDesc::Create2D(ViewSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV);
	FRDGTextureRef NewAccum = GraphBuilder.CreateTexture(AccumDesc, TEXT("Lumen.ReferenceGather.Accum"));
	FRDGTextureRef AccumHistory = History.NumFramesAccumulated > 0 ? GraphBuilder.RegisterExternalTexture(History.AccumRT) : SystemTextures.Black;

	// ---- one thread per pixel ----
	FLumenCardTracingParameters TracingParameters;
	GetLumenCardTracingParameters(GraphBuilder, View, *Scene->GetLumenSceneData(View), FrameTemporaries, /*bSurfaceCacheFeedback*/ false, TracingParameters);

	FLumenReferenceGatherHardwareRayTracing::FParameters* PassParameters = GraphBuilder.AllocParameters<FLumenReferenceGatherHardwareRayTracing::FParameters>();
	SetLumenHardwareRayTracingSharedParameters(
		GraphBuilder,
		GetSceneTextureParameters(GraphBuilder, SceneTextures.UniformBuffer),
		View,
		TracingParameters,
		&PassParameters->SharedParameters);

	const int32 NumSamples = bPathTracing
		? FMath::Clamp(CVarLumenReferenceGatherPathSamplesPerPixel.GetValueOnRenderThread(), 1, 16)
		: FMath::Clamp(CVarLumenReferenceGatherSamplesPerPixel.GetValueOnRenderThread(), 1, 64);

	PassParameters->ReferenceAccumHistory = AccumHistory;
	PassParameters->RWReferenceAccum = GraphBuilder.CreateUAV(NewAccum);
	PassParameters->RWDiffuseIndirect = GraphBuilder.CreateUAV(DiffuseIndirect);
	PassParameters->RWBlackIndirect = GraphBuilder.CreateUAV(BlackIndirect);
	PassParameters->ReferenceViewSize = ViewSize;
	PassParameters->ReferenceNumSamples = (uint32)NumSamples;
	PassParameters->ReferenceFrameIndex = History.RandomIndex;
	// 0: there is no history to read. The number of frames in a pixel's average is kept per pixel, next to the average.
	PassParameters->ReferenceHistoryFrames = (float)FMath::Min<uint32>(History.NumFramesAccumulated, (uint32)MaxFrames - 1);
	PassParameters->ReferenceMaxHistoryFrames = (float)(MaxFrames - 1);
	PassParameters->ReferencePixelStride = PixelStride;
	PassParameters->ReferenceShadowCulling = ShadowCulling;
	PassParameters->MinTraceDistance = 0.0f;
	PassParameters->MaxTraceDistance = Lumen::GetMaxTraceDistance(View);
	PassParameters->SurfaceBias = Lumen::GetHardwareRayTracingPullbackBias();
	PassParameters->MaxRayIntensity = FMath::Max(CVarLumenReferenceGatherMaxRayIntensity.GetValueOnRenderThread(), 0.0f);
	PassParameters->HitShading = HitShadingParameters;
	PassParameters->ReferenceMaxBounces = MaxBounces;
	PassParameters->ReferenceDebugMode = DebugMode;

	{
		static uint32 LoggedSettingsKey = ~0u;
		if (LoggedSettingsKey != SettingsKey)
		{
			LoggedSettingsKey = SettingsKey;
			UE_LOG(LogRenderer, Display, TEXT("[LumenReferenceGather] %s, %d spp, pixel stride %u, max bounces %u, debug %u (hit shading tables %s: %u segments, %u materials)"),
				bPathTracing ? TEXT("ray query path tracing") : TEXT("surface cache"), NumSamples, PixelStride, MaxBounces, DebugMode,
				bHitShadingAvailable ? TEXT("available") : TEXT("unavailable"), View.OHOSRTNumHitSegments, View.OHOSRTNumHitMaterials);

			// The lights of the scene, logged once per change of settings, to tell what the path tracing mode leaves out: light
			// functions are not evaluated, and lights with valid static lighting or without "affect reflection" are not in the
			// ray tracing light list it samples.
			if (bPathTracing && Scene != nullptr)
			{
				int32 LightNumber = 0;
				for (const FLightSceneInfoCompact& Light : Scene->Lights)
				{
					const FLightSceneProxy* Proxy = Light.LightSceneInfo->Proxy;
					const FLinearColor Color = Proxy->GetColor();
					const FVector Origin = Proxy->GetOrigin();
					const FVector Direction = Proxy->GetDirection();
					UE_LOG(LogRenderer, Display, TEXT("[LumenReferenceGather] light %d '%s' type %d colour (%.3f %.3f %.3f) origin (%.0f %.0f %.0f) direction (%.2f %.2f %.2f) radius %.0f static %d shadow %d reflection %d lightfunction %d indirect scale %.2f"),
						LightNumber++, *Proxy->GetOwnerNameOrLabel(), (int32)Proxy->GetLightType(), Color.R, Color.G, Color.B, Origin.X, Origin.Y, Origin.Z,
						Direction.X, Direction.Y, Direction.Z, Proxy->GetLightType() == LightType_Directional ? 0.0f : Proxy->GetRadius(),
						Proxy->HasStaticLighting() ? 1 : 0, Proxy->CastsDynamicShadow() ? 1 : 0, Proxy->AffectReflection() ? 1 : 0,
						Proxy->GetLightFunctionMaterial() != nullptr ? 1 : 0, Proxy->GetIndirectLightingScale());
				}
			}
		}
	}

	FLumenReferenceGatherHardwareRayTracing::FPermutationDomain PermutationVector;
	PermutationVector.Set<FLumenReferenceGatherHardwareRayTracing::FAvoidSelfIntersectionsMode>(LumenHardwareRayTracing::GetAvoidSelfIntersectionsMode());
	PermutationVector.Set<FLumenReferenceGatherHardwareRayTracing::FSurfaceCacheAlphaMasking>(LumenHardwareRayTracing::UseSurfaceCacheAlphaMasking());
	PermutationVector.Set<FLumenReferenceGatherHardwareRayTracing::FPathTracing>(bPathTracing);

	const FIntPoint GroupSize = FLumenReferenceGatherHardwareRayTracingCS::GetThreadGroupSize(View.GetShaderPlatform());
	const FIntVector GroupCount(FMath::DivideAndRoundUp(ViewSize.X, GroupSize.X), FMath::DivideAndRoundUp(ViewSize.Y, GroupSize.Y), 1);

	FLumenReferenceGatherHardwareRayTracingCS::AddLumenRayTracingDispatch(
		GraphBuilder,
		RDG_EVENT_NAME("ReferenceGatherCS %ux%u %d spp, %s, %u frames accumulated", ViewSize.X, ViewSize.Y, NumSamples,
			bPathTracing ? TEXT("path tracing") : TEXT("surface cache"), History.NumFramesAccumulated),
		View,
		PermutationVector,
		PassParameters,
		GroupCount,
		ComputePassFlags);

	// ---- keep the running average for the next frame ----
	if (View.ViewState)
	{
		GraphBuilder.QueueTextureExtraction(NewAccum, &History.AccumRT);
		History.ViewKey = ViewKey;
		History.ViewSize = ViewSize;
		History.ViewMatrix = ViewMatrix;
		History.ProjectionMatrix = ProjectionMatrix;
		History.ResetCounter = ResetCounter;
		History.SettingsKey = SettingsKey;
		History.LastFrameNumber = GFrameNumberRenderThread;
		History.NumFramesAccumulated = FMath::Min<uint32>(History.NumFramesAccumulated + 1, (uint32)MaxFrames);
		History.RandomIndex++;
	}

	DenoiserOutputs.Textures[0] = DiffuseIndirect;
	DenoiserOutputs.Textures[1] = BlackIndirect;
	DenoiserOutputs.Textures[2] = BlackIndirect;
#else
	DenoiserOutputs.Textures[0] = SystemTextures.Black;
	DenoiserOutputs.Textures[1] = SystemTextures.Black;
	DenoiserOutputs.Textures[2] = SystemTextures.Black;
#endif

	return DenoiserOutputs;
}
