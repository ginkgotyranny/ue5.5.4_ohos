// Copyright Epic Games, Inc. All Rights Reserved.

/*=============================================================================
	RayTracingReflections.cpp: standalone ray traced reflections.

	A single RayGen pass that traces reflection rays from the GBuffer through the
	full ray tracing pipeline (material closest hit shaders + ray traced lighting)
	and produces a reflection texture in the SSR convention (rgb = pre-exposed
	radiance, a = coverage) consumed by the reflection environment composite.
	It does not depend on Lumen; it is meant for platforms where Lumen is too
	expensive but hardware ray tracing is available (e.g. OpenHarmony / Maleoon).
=============================================================================*/

#include "RendererPrivate.h"
#include "GlobalShader.h"
#include "DeferredShadingRenderer.h"
#include "SceneTextureParameters.h"

#if RHI_RAYTRACING

#include "SceneRendering.h"
#include "ScenePrivate.h"
#include "FogRendering.h"
#include "ScreenSpaceDenoise.h"
#include "PostProcess/SceneRenderTargets.h"
#include "PostProcess/PostProcessing.h"
#include "PostProcess/TemporalAA.h"
#include "RayTracing/RaytracingOptions.h"
#include "RayTracing/RayTracingLighting.h"
#include "RayTracing/RayTracing.h"

static TAutoConsoleVariable<int32> CVarRayTracingReflections(
	TEXT("r.RayTracing.Reflections"),
	0,
	TEXT("Standalone ray traced reflections (RayGen + material closest hit shaders), independent of Lumen.\n")
	TEXT("Replaces SSR in the reflection environment composite when the reflection method is not Lumen.\n")
	TEXT(" 0: off (default)\n")
	TEXT(" 1: on"),
	ECVF_RenderThreadSafe | ECVF_Scalability);

static float GRayTracingReflectionsMaxRoughness = 0.6f;
static FAutoConsoleVariableRef CVarRayTracingReflectionsMaxRoughness(
	TEXT("r.RayTracing.Reflections.MaxRoughness"),
	GRayTracingReflectionsMaxRoughness,
	TEXT("Pixels rougher than this keep the reflection environment (captures / sky light) instead of tracing rays (default = 0.6)"),
	ECVF_RenderThreadSafe);

static float GRayTracingReflectionsRoughnessFade = 0.1f;
static FAutoConsoleVariableRef CVarRayTracingReflectionsRoughnessFade(
	TEXT("r.RayTracing.Reflections.RoughnessFade"),
	GRayTracingReflectionsRoughnessFade,
	TEXT("Roughness range below MaxRoughness over which the ray traced result fades into the reflection environment (default = 0.1)"),
	ECVF_RenderThreadSafe);

static int32 GRayTracingReflectionsSamplesPerPixel = 1;
static FAutoConsoleVariableRef CVarRayTracingReflectionsSamplesPerPixel(
	TEXT("r.RayTracing.Reflections.SamplesPerPixel"),
	GRayTracingReflectionsSamplesPerPixel,
	TEXT("Reflection rays per pixel (default = 1)"),
	ECVF_RenderThreadSafe);

static int32 GRayTracingReflectionsShadows = 1;
static FAutoConsoleVariableRef CVarRayTracingReflectionsShadows(
	TEXT("r.RayTracing.Reflections.Shadows"),
	GRayTracingReflectionsShadows,
	TEXT("Shadows at the reflection hit point\n")
	TEXT(" 0: disabled\n")
	TEXT(" 1: hard shadows (default)\n")
	TEXT(" 2: soft area shadows"),
	ECVF_RenderThreadSafe);

static int32 GRayTracingReflectionsDirectLighting = 1;
static FAutoConsoleVariableRef CVarRayTracingReflectionsDirectLighting(
	TEXT("r.RayTracing.Reflections.DirectLighting"),
	GRayTracingReflectionsDirectLighting,
	TEXT("Direct lighting at the reflection hit point (default = 1)"),
	ECVF_RenderThreadSafe);

static int32 GRayTracingReflectionsEmissiveAndIndirectLighting = 1;
static FAutoConsoleVariableRef CVarRayTracingReflectionsEmissiveAndIndirectLighting(
	TEXT("r.RayTracing.Reflections.EmissiveAndIndirectLighting"),
	GRayTracingReflectionsEmissiveAndIndirectLighting,
	TEXT("Emissive and precomputed indirect lighting at the reflection hit point (default = 1)"),
	ECVF_RenderThreadSafe);

static int32 GRayTracingReflectionsHeightFog = 1;
static FAutoConsoleVariableRef CVarRayTracingReflectionsHeightFog(
	TEXT("r.RayTracing.Reflections.HeightFog"),
	GRayTracingReflectionsHeightFog,
	TEXT("Apply height fog along reflection rays (default = 1)"),
	ECVF_RenderThreadSafe);

static float GRayTracingReflectionsMinRayDistance = -1.0f;
static FAutoConsoleVariableRef CVarRayTracingReflectionsMinRayDistance(
	TEXT("r.RayTracing.Reflections.MinRayDistance"),
	GRayTracingReflectionsMinRayDistance,
	TEXT("Ray length used at MaxRoughness when ray shortening is enabled; rays are Lerp(MaxRayDistance, MinRayDistance, Roughness) long (default = -1)"),
	ECVF_RenderThreadSafe);

static float GRayTracingReflectionsMaxRayDistance = -1.0f;
static FAutoConsoleVariableRef CVarRayTracingReflectionsMaxRayDistance(
	TEXT("r.RayTracing.Reflections.MaxRayDistance"),
	GRayTracingReflectionsMaxRayDistance,
	TEXT("Maximum reflection ray length. Negative = infinite rays that sample the sky light on miss; otherwise misses fall back to the reflection environment (default = -1)"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarRayTracingReflectionsDenoiser(
	TEXT("r.RayTracing.Reflections.Denoiser"),
	1,
	TEXT("Filtering applied to the ray traced reflections\n")
	TEXT(" 0: none\n")
	TEXT(" 1: temporal filter (same TAA pass as SSR) (default)\n")
	TEXT(" 2: screen space denoiser"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarRayTracingReflectionsDebug(
	TEXT("r.RayTracing.Reflections.Debug"),
	0,
	TEXT("Debug visualization written into the reflection texture\n")
	TEXT(" 0: off (default)\n")
	TEXT(" 1: r = coverage, g = roughness, b = traced\n")
	TEXT(" 2: r = hit distance / 10 m, g = sky miss"),
	ECVF_RenderThreadSafe);

DECLARE_GPU_STAT_NAMED(StandaloneRayTracingReflections, TEXT("Standalone Ray Tracing Reflections"));

bool ShouldRenderRayTracingReflections(const FViewInfo& View)
{
	const bool bEnabled = CVarRayTracingReflections.GetValueOnRenderThread() != 0;
	return ShouldRenderRayTracingEffect(bEnabled, ERayTracingPipelineCompatibilityFlags::FullPipeline, View);
}

class FRayTracingReflectionsRGS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FRayTracingReflectionsRGS)
	SHADER_USE_ROOT_PARAMETER_STRUCT(FRayTracingReflectionsRGS, FGlobalShader)

	class FEnableTwoSidedGeometryForShadowDim : SHADER_PERMUTATION_BOOL("ENABLE_TWO_SIDED_GEOMETRY");

	using FPermutationDomain = TShaderPermutationDomain<FEnableTwoSidedGeometryForShadowDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(int32, SamplesPerPixel)
		SHADER_PARAMETER(int32, HeightFog)
		SHADER_PARAMETER(int32, ReflectedShadowsType)
		SHADER_PARAMETER(int32, ShouldDoDirectLighting)
		SHADER_PARAMETER(int32, ShouldDoEmissiveAndIndirectLighting)
		SHADER_PARAMETER(int32, UpscaleFactor)
		SHADER_PARAMETER(float, MaxRoughness)
		SHADER_PARAMETER(float, RoughnessFade)
		SHADER_PARAMETER(float, MinRayDistance)
		SHADER_PARAMETER(float, MaxRayDistance)
		SHADER_PARAMETER(float, MaxNormalBias)
		SHADER_PARAMETER(int32, DebugMode)

		SHADER_PARAMETER_RDG_BUFFER_SRV(RaytracingAccelerationStructure, TLAS)

		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, ViewUniformBuffer)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FRayTracingLightGrid, LightGridPacked)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FReflectionUniformParameters, ReflectionStruct)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FFogUniformParameters, FogUniformParameters)

		SHADER_PARAMETER_STRUCT_INCLUDE(FSceneTextureParameters, SceneTextures)

		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, ColorOutput)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, RayHitDistanceOutput)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return ShouldCompileRayTracingShadersForProject(Parameters.Platform);
	}

	static ERayTracingPayloadType GetRayTracingPayloadType(const int32 PermutationId)
	{
		return ERayTracingPayloadType::RayTracingMaterial;
	}

	static const FShaderBindingLayout* GetShaderBindingLayout(const FShaderPermutationParameters& Parameters)
	{
		return RayTracing::GetShaderBindingLayout(Parameters.Platform);
	}
};

IMPLEMENT_GLOBAL_SHADER(FRayTracingReflectionsRGS, "/Engine/Private/RayTracing/RayTracingReflections.usf", "RayTracingReflectionsRGS", SF_RayGen);

void FDeferredShadingSceneRenderer::PrepareRayTracingReflections(const FViewInfo& View, TArray<FRHIRayTracingShader*>& OutRayGenShaders)
{
	if (!ShouldRenderRayTracingReflections(View))
	{
		return;
	}

	// Declare the RayGen shader that requires material closest hit shaders to be bound.
	FRayTracingReflectionsRGS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FRayTracingReflectionsRGS::FEnableTwoSidedGeometryForShadowDim>(EnableRayTracingShadowTwoSidedGeometry());

	auto RayGenShader = View.ShaderMap->GetShader<FRayTracingReflectionsRGS>(PermutationVector);
	OutRayGenShaders.Add(RayGenShader.GetRayTracingShader());
}

FRDGTextureRef FDeferredShadingSceneRenderer::RenderRayTracingReflectionsView(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	const FSceneTextures& SceneTextures)
{
	RDG_EVENT_SCOPE_STAT(GraphBuilder, StandaloneRayTracingReflections, "RayTracingReflections");
	RDG_GPU_STAT_SCOPE(GraphBuilder, StandaloneRayTracingReflections);

	const FSceneTextureParameters SceneTextureParameters = GetSceneTextureParameters(GraphBuilder, SceneTextures);

	// Traced at full resolution for now: the reflection environment composite samples the texture with the full-resolution buffer UV.
	const int32 UpscaleFactor = 1;
	const FIntPoint RayTracingResolution = View.ViewRect.Size();
	const int32 SamplesPerPixel = FMath::Max(GRayTracingReflectionsSamplesPerPixel, 1);

	IScreenSpaceDenoiser::FReflectionsInputs DenoiserInputs;
	{
		FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(
			SceneTextures.Config.Extent,
			PF_FloatRGBA,
			FClearValueBinding::Black,
			TexCreate_ShaderResource | TexCreate_RenderTargetable | TexCreate_UAV);
		DenoiserInputs.Color = GraphBuilder.CreateTexture(Desc, TEXT("RayTracingReflections"));

		Desc.Format = PF_R16F;
		DenoiserInputs.RayHitDistance = GraphBuilder.CreateTexture(Desc, TEXT("RayTracingReflectionsHitDistance"));
	}

	FRayTracingReflectionsRGS::FParameters* PassParameters = GraphBuilder.AllocParameters<FRayTracingReflectionsRGS::FParameters>();
	PassParameters->SamplesPerPixel = SamplesPerPixel;
	PassParameters->HeightFog = GRayTracingReflectionsHeightFog;
	PassParameters->ReflectedShadowsType = FMath::Clamp(GRayTracingReflectionsShadows, 0, 2);
	PassParameters->ShouldDoDirectLighting = GRayTracingReflectionsDirectLighting;
	PassParameters->ShouldDoEmissiveAndIndirectLighting = GRayTracingReflectionsEmissiveAndIndirectLighting;
	PassParameters->UpscaleFactor = UpscaleFactor;
	PassParameters->MaxRoughness = FMath::Clamp(GRayTracingReflectionsMaxRoughness, 0.01f, 1.0f);
	PassParameters->RoughnessFade = FMath::Max(GRayTracingReflectionsRoughnessFade, 0.001f);
	PassParameters->MinRayDistance = FMath::Min(GRayTracingReflectionsMinRayDistance, GRayTracingReflectionsMaxRayDistance);
	PassParameters->MaxRayDistance = GRayTracingReflectionsMaxRayDistance;
	PassParameters->MaxNormalBias = GetRaytracingMaxNormalBias();
	PassParameters->DebugMode = CVarRayTracingReflectionsDebug.GetValueOnRenderThread();

	static bool bLoggedOnce = false;
	if (!bLoggedOnce)
	{
		bLoggedOnce = true;
		UE_LOG(LogRenderer, Display, TEXT("RayTracingReflections: %dx%d MaxRoughness=%.2f Fade=%.3f SPP=%d Shadows=%d MaxRayDistance=%.1f Denoiser=%d Debug=%d"),
			RayTracingResolution.X, RayTracingResolution.Y, PassParameters->MaxRoughness, PassParameters->RoughnessFade, SamplesPerPixel,
			PassParameters->ReflectedShadowsType, PassParameters->MaxRayDistance, CVarRayTracingReflectionsDenoiser.GetValueOnRenderThread(), PassParameters->DebugMode);
	}
	PassParameters->TLAS = View.GetRayTracingSceneLayerViewChecked(ERayTracingSceneLayer::Base);
	PassParameters->ViewUniformBuffer = View.ViewUniformBuffer;
	PassParameters->LightGridPacked = View.RayTracingLightGridUniformBuffer;
	PassParameters->ReflectionStruct = CreateReflectionUniformBuffer(GraphBuilder, View);
	PassParameters->FogUniformParameters = CreateFogUniformBuffer(GraphBuilder, View);
	PassParameters->SceneTextures = SceneTextureParameters;
	PassParameters->ColorOutput = GraphBuilder.CreateUAV(DenoiserInputs.Color);
	PassParameters->RayHitDistanceOutput = GraphBuilder.CreateUAV(DenoiserInputs.RayHitDistance);

	FRayTracingReflectionsRGS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FRayTracingReflectionsRGS::FEnableTwoSidedGeometryForShadowDim>(EnableRayTracingShadowTwoSidedGeometry());
	auto RayGenShader = View.ShaderMap->GetShader<FRayTracingReflectionsRGS>(PermutationVector);

	ClearUnusedGraphResources(RayGenShader, PassParameters);

	FRHIUniformBuffer* SceneUniformBuffer = View.GetSceneUniforms().GetBufferRHI(GraphBuilder);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("RayTracingReflections(SamplesPerPixel=%d) %dx%d", SamplesPerPixel, RayTracingResolution.X, RayTracingResolution.Y),
		PassParameters,
		ERDGPassFlags::Compute,
		[PassParameters, this, &View, SceneUniformBuffer, RayGenShader, RayTracingResolution](FRDGAsyncTask, FRHICommandList& RHICmdList)
	{
		FRHIShaderBindingTable* SBT = View.RayTracingSBT;
		FRayTracingPipelineState* Pipeline = View.RayTracingMaterialPipeline;

		FRHIBatchedShaderParameters& GlobalResources = RHICmdList.GetScratchShaderParameters();
		SetShaderParameters(GlobalResources, RayGenShader, *PassParameters);
		TOptional<FScopedUniformBufferStaticBindings> StaticUniformBufferScope = RayTracing::BindStaticUniformBufferBindings(View, SceneUniformBuffer, RHICmdList);

		RHICmdList.RayTraceDispatch(Pipeline, RayGenShader.GetRayTracingShader(), SBT, GlobalResources, RayTracingResolution.X, RayTracingResolution.Y);
	});

	const int32 DenoiserMode = CVarRayTracingReflectionsDenoiser.GetValueOnRenderThread();

	if (DenoiserMode == 2)
	{
		const IScreenSpaceDenoiser* DefaultDenoiser = IScreenSpaceDenoiser::GetDefaultDenoiser();
		const IScreenSpaceDenoiser* DenoiserToUse = GScreenSpaceDenoiser ? GScreenSpaceDenoiser : DefaultDenoiser;

		RDG_EVENT_SCOPE(GraphBuilder, "%s%s(Reflections) %dx%d",
			DenoiserToUse != DefaultDenoiser ? TEXT("ThirdParty ") : TEXT(""),
			DenoiserToUse->GetDebugName(),
			View.ViewRect.Width(), View.ViewRect.Height());

		IScreenSpaceDenoiser::FReflectionsRayTracingConfig DenoiserConfig;
		DenoiserConfig.ResolutionFraction = 1.0f / UpscaleFactor;
		DenoiserConfig.RayCountPerPixel = SamplesPerPixel;

		IScreenSpaceDenoiser::FReflectionsOutputs DenoiserOutputs = DenoiserToUse->DenoiseReflections(
			GraphBuilder,
			View,
			&View.PrevViewInfo,
			SceneTextureParameters,
			DenoiserInputs,
			DenoiserConfig);

		return DenoiserOutputs.Color;
	}
	else if (DenoiserMode == 1 && View.ViewState && !View.bStatePrevViewInfoIsReadOnly)
	{
		// Reuse the SSR temporal filter and history; SSR is not running when this pass is.
		FTAAPassParameters TAASettings(View);
		TAASettings.Pass = ETAAPassConfig::ScreenSpaceReflections;
		TAASettings.SceneDepthTexture = SceneTextureParameters.SceneDepthTexture;
		TAASettings.SceneVelocityTexture = SceneTextureParameters.GBufferVelocityTexture;
		TAASettings.SceneColorInput = DenoiserInputs.Color;
		TAASettings.bOutputRenderTargetable = false;

		FTAAOutputs TAAOutputs = AddTemporalAAPass(
			GraphBuilder,
			View,
			TAASettings,
			View.PrevViewInfo.SSRHistory,
			&View.ViewState->PrevFrameViewInfo.SSRHistory);

		return TAAOutputs.SceneColor;
	}

	return DenoiserInputs.Color;
}

#endif // RHI_RAYTRACING
