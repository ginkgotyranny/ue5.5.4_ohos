// Copyright Epic Games, Inc. All Rights Reserved.

/*=============================================================================
	LumenNNGI.cpp

	[OHOS-RT PORT] Neural network global illumination (NNGI) of Huawei XEngine Kit (XEG_rtgi) as a Lumen final gather,
	r.Lumen.NNGI 1. Port of the UE 4.26 OHOSRT GI kit (OHOSRT_GI_Porting_Kit: OHOSRTGI.cpp, OHOSRTGINNGIDriver.cpp,
	OHOSRTGI_PathTracing.usf) onto this renderer. Every frame, in the slot of the screen probe gather:

	  1. Training samples (LumenNNGI.usf): TrainingSize rays from the training camera; at the surface each one finds,
	     ray query path tracing (the tracer of the RT reference) estimates the indirect light. Inline ray tracing with
	     hit surfaces from mesh data, so it needs the OpenHarmony set-1 bindless table (OHOSRTHitShading).
	  2. Inference inputs (LumenNNGIComposite.usf): device Z into a depth image, world normal and base colour, all of
	     the size of the view rect.
	  3. HMS_XEG_CmdRenderRTGI: XEG trains its network with the samples and infers an indirect illumination image
	     (OutputSize) for the view from the inference inputs.
	  4. HMS_XEG_CmdSetSynchronization, then the command buffer is submitted (the kit found that Maleoon misbehaves with
	     engine commands recorded after the sync into the same command buffer).
	  5. Resolve: the output is upsampled into the texture the Lumen composite multiplies with the diffuse colour.

	The output therefore goes through exactly the composite of Lumen and of the RT reference, and the GI-only view of
	the test projects shows it too. The kit pipelined the steps over two frames to overlap the inference with the
	lighting; here everything happens in one place and the GPU waits for the inference at step 4.

	The XEG contract as measured on the Mate 80 Pro (r.NNGI.Stats fit statistics, r.NNGI.TrainingDebugTarget contract test)
	and read from Huawei's NNGI sample and the driver's shaders in the MRRC reference repo; the kit got several of these
	wrong, which collapsed its inference positions and left flat, per wall GI:
	  - matrices: glm::perspectiveRH_ZO style (right-handed, standard Z, finite far plane 100 m, Vulkan y flip), packed
	    as the FMatrix memory; metres; spatialScaleFactor = 1 / scene diagonal (0 collapses every position);
	  - depth image in DEPTH_STENCIL_READ_ONLY_OPTIMAL during the call (other layouts read 0);
	  - training: world positions, alpha channels of the sample (octahedral normal), target = irradiance E (XEG returns
	    the inference base colour / PI times what it learnt), every position inside sceneAabb (outside: GPU fault);
	  - the result arrives asynchronously: the output image is kept across frames.
	Everything is still a console variable (r.NNGI.*) for A/B tests.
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
#include "RHIGPUReadback.h"
#include "OpenHarmonyXEngine.h"

static TAutoConsoleVariable<int32> CVarLumenNNGI(
	TEXT("r.Lumen.NNGI"),
	0,
	TEXT("1: replace the Lumen screen probe gather by the neural network GI of Huawei XEngine Kit (XEG_rtgi, OpenHarmony with an XEG RTGI capable GPU).\n")
	TEXT("Training samples are path traced with ray queries; XEG infers the indirect lighting of the view from the G-buffer. No GI where XEG is unavailable."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingSizeX(TEXT("r.NNGI.TrainingSize.X"), 64, TEXT("Width of the training images (16..256). XEG recommends 64 x 32."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarNNGITrainingSizeY(TEXT("r.NNGI.TrainingSize.Y"), 32, TEXT("Height of the training images (16..256)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarNNGIOutputSizeX(TEXT("r.NNGI.OutputSize.X"), 640, TEXT("Width of the inferred GI image. XEG recommends 640 x 368."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarNNGIOutputSizeY(TEXT("r.NNGI.OutputSize.Y"), 368, TEXT("Height of the inferred GI image."), ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIQuality(
	TEXT("r.NNGI.Quality"), 0,
	TEXT("XEG_RTGIQualityMode: 0 quality (default, the kit's choice), 1 balanced, 2 performance."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingBounces(
	TEXT("r.NNGI.TrainingBounces"), 2,
	TEXT("Surfaces a training path may hit after the sample's own surface. 2 = the kit's r.ohosrt.gi.maxbounces 3, which counted the camera ray."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingSamples(
	TEXT("r.NNGI.TrainingSamples"), 4,
	TEXT("Paths averaged per training sample and frame (1..16). The kit traced 1; 4 roughly doubles how well XEG's result follows the\n")
	TEXT("targets (r.NNGI.Stats fit correlation) for a few hundred microseconds of tracing."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingJitter(
	TEXT("r.NNGI.TrainingJitter"), 0,
	TEXT("0: the training rays go through the centres of the training pixels, the same points every frame while the camera stands still (kit).\n")
	TEXT("1: a random point of the pixel every frame."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingCamera(
	TEXT("r.NNGI.TrainingCamera"), 0,
	TEXT("0: rays from the view's camera, XEG is given the extrapolated training camera (kit: position delta x 20, rotation delta x 10, FOV + 40 degrees).\n")
	TEXT("1: rays from the extrapolated training camera that XEG is given.\n")
	TEXT("2: no extrapolation, the training camera is the view's camera."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingTarget(
	TEXT("r.NNGI.TrainingTarget"), 2,
	TEXT("What the training samples hold. XEG returns the inference base colour / PI times what it learnt (measured on the Mate 80 Pro with\n")
	TEXT("r.NNGI.Stats: it does not divide the targets by the training base colour).\n")
	TEXT("2 (default): the indirect irradiance E, so XEG returns the reflected radiance base colour x E / PI.\n")
	TEXT("1: E / PI. 0: base colour x E / PI, the UE 4.26 OHOSRT kit's choice, which comes back as base colour^2 x E / PI^2.\n")
	TEXT("The resolve turns each into E / PI for the Lumen composite."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingDebugTarget(
	TEXT("r.NNGI.TrainingDebugTarget"), 0,
	TEXT("Contract test (use with r.NNGI.TrainingTarget 2): 1 trains PI x frac(world position / 1 m), so the GI only view shows where XEG\n")
	TEXT("believes each pixel is; r.NNGI.Debug 5 shows the same function of the training positions for comparison."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIInferenceWhiteBaseColor(
	TEXT("r.NNGI.InferenceWhiteBaseColor"), 0,
	TEXT("1: XEG gets base colour 1 for the inference, so it returns E / PI itself and the resolve needs no division by the base colour\n")
	TEXT("(which XEG applied at its output resolution: dividing by the full resolution base colour can leave halos at texture edges)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGIInferenceDepthOverride(
	TEXT("r.NNGI.InferenceDepthOverride"), -1.0f,
	TEXT("Diagnosis: >= 0 gives every inference pixel this device Z (does XEG's result depend on the depth?). -1: the scene depth."),
	ECVF_RenderThreadSafe);

// XEG's inference input shader (NeuralInputNHWC of the driver, see the MRRC reference repo) linearises the depth as
// -proj[3][2] / (proj[2][2] + depth), i.e. for a right-handed projection, and gets the view directions from
// inverse(proj) * (uv * 2 - 1, 0, 1): with UE's infinite reversed projection NDC z 0 is at infinity and every position
// collapses. Its output pass also linearises the depth with a hard-coded near 0.1 / far 100 (metres). Hence the defaults:
// standard Z with a finite far plane of 100 m, right-handed matrices, metres.
static TAutoConsoleVariable<int32> CVarNNGIInferenceDepthMode(
	TEXT("r.NNGI.InferenceDepthMode"), 2,
	TEXT("2 (default): standard Z (0 near, 1 far) with the finite far plane r.NNGI.InferenceFarPlane, the convention of Huawei's NNGI sample\n")
	TEXT("(glm::perspectiveRH_ZO). 0: UE's reversed device Z and projection (infinite far plane: XEG's positions collapse). 1: standard Z\n")
	TEXT("with an infinite far plane (collapse too). 3: reversed Z with the finite far plane. The projection matrices XEG gets match each mode."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGIInferenceFarPlane(
	TEXT("r.NNGI.InferenceFarPlane"), 10000.0f,
	TEXT("Far plane (cm) of r.NNGI.InferenceDepthMode 2 and 3. Default 100 m: XEG's output pass assumes near 0.1 / far 100 (sample camera).\n")
	TEXT("0: twice the distance from the camera to the farthest corner of the scene bounds."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIProjectionMode(
	TEXT("r.NNGI.ProjectionMode"), -1,
	TEXT("-1: the projection matrices XEG gets follow r.NNGI.InferenceDepthMode. 0..3: they use that convention whatever the depth values\n")
	TEXT("are (contract tests)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGIWorldScale(
	TEXT("r.NNGI.WorldScale"), 0.01f,
	TEXT("Units XEG gets per UE centimetre: positions, scene bounds, the view translation and the projection's depth term are scaled by it\n")
	TEXT("(the depth image is unit free). 0.01 (default): metres, the units of Huawei's NNGI sample, which XEG's output pass assumes. 1: cm."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIRightHanded(
	TEXT("r.NNGI.RightHanded"), 1,
	TEXT("1 (default): the view and projection matrices XEG gets use a right-handed view space (z backwards, glm::lookAt / glm::perspectiveRH,\n")
	TEXT("what XEG's depth linearisation assumes); the overall transform stays the same. 0: UE's left-handed view space (z forwards)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIDepthLayout(
	TEXT("r.NNGI.DepthLayout"), 2,
	TEXT("Layout of the inference depth image during HMS_XEG_CmdRenderRTGI (moved back after it). 2 (default): DEPTH_STENCIL_READ_ONLY_OPTIMAL,\n")
	TEXT("what Huawei's NNGI sample leaves its G-buffer depth in; in other layouts XEG reads 0 on the Mate 80 Pro. 0: the read-only layout\n")
	TEXT("RDG left it in (READ_ONLY_OPTIMAL with synchronization2). 1: SHADER_READ_ONLY_OPTIMAL (what XEG's VisibleMask assumes)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGIOutputScale(
	TEXT("r.NNGI.OutputScale"), 1.0f,
	TEXT("Multiplier of the NNGI indirect lighting (calibration against the RT reference)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGITrainingScale(
	TEXT("r.NNGI.TrainingScale"), 1.0f,
	TEXT("Training radiance is written times the view's pre-exposure times this; the resolve divides by this. Moves the values into the range of the output format."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGITrainingPrimaryTMin(
	TEXT("r.NNGI.TrainingPrimaryTMin"), 0.0f,
	TEXT("Start distance of the training camera rays (cm). The kit used 40 to skip the default pawn's sphere; back faces are culled here."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGITrainingAlphaBaseColor(TEXT("r.NNGI.TrainingAlpha.BaseColor"), 1.0f, TEXT("Alpha of the training base colour image (kit: 1)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGITrainingAlphaGI(TEXT("r.NNGI.TrainingAlpha.GI"), 10.0f, TEXT("Alpha of the training GI image (kit: 10, copied from Huawei's reference)."), ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIInferenceBaseColorAlpha(
	TEXT("r.NNGI.InferenceBaseColorAlpha"), 0,
	TEXT("Alpha of the inference base colour image: 0 metallic (the image is called baseColorMetallic), 1 constant 1. The SDK says it is ignored."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIMatrixLayout(
	TEXT("r.NNGI.MatrixLayout"), 0,
	TEXT("0: FMatrix memory as is (kit final state; XEG reads it as a column-major matrix applied to column vectors, the transpose of the FMatrix).\n")
	TEXT("1: written column by column (kit first version, 5.5.4 SmartGI3 patch)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIProjectionYFlip(
	TEXT("r.NNGI.ProjectionYFlip"), 1,
	TEXT("1: negate M[1][1] of the projection matrices given to XEG (kit: Vulkan clip space has y down)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIOutputFormat(
	TEXT("r.NNGI.OutputFormat"), 2,
	TEXT("Format of the image XEG writes: 0 R8G8B8A8_UNORM (kit), 1 R8G8B8A8 with an sRGB view (Huawei's sample), 2 R16G16B16A16_SFLOAT (default:\n")
	TEXT("the indirect lighting of dark scenes is far below one step of an 8 bit linear image)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIPersistentOutput(
	TEXT("r.NNGI.PersistentOutput"), 1,
	TEXT("1: XEG writes into an image kept across frames and cleared only when created, so the resolve shows the newest result XEG\n")
	TEXT("delivered (it arrives asynchronously, after the passes that follow the synchronization). 0: a new image cleared every frame."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIClampToAABB(
	TEXT("r.NNGI.ClampToAABB"), 1,
	TEXT("1: keep every position XEG sees inside its scene bounds: training positions are clamped, inference depths whose point lies\n")
	TEXT("outside are moved onto the bounds along the camera ray (sky included). XEG faults the GPU on positions outside them (Mate 80 Pro)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGIDebugScale(
	TEXT("r.NNGI.DebugScale"), 1.0f,
	TEXT("Brightness multiplier of the r.NNGI.Debug views."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIOutputDecode(
	TEXT("r.NNGI.OutputDecode"), 0,
	TEXT("1: the values XEG writes are sRGB encoded and are decoded by the resolve (5.5.4 SmartGI3 patch default)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGISceneAABBMode(
	TEXT("r.NNGI.SceneAABB.Mode"), 0,
	TEXT("0: bounds of the ray traced primitives smaller than r.NNGI.SceneAABB.MaxPrimitiveRadius (sky domes excluded).\n")
	TEXT("1: the cube r.NNGI.SceneAABB.Center* +- r.NNGI.SceneAABB.HalfExtent (kit: +-2000 around the origin).\n")
	TEXT("2: a cube of r.NNGI.SceneAABB.HalfExtent around the camera, placed when NNGI starts and moved only when the camera\n")
	TEXT("   gets closer than a quarter of the extent to a face (each move restarts what XEG learnt for the old positions)."),
	ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGISceneAABBCenterX(TEXT("r.NNGI.SceneAABB.CenterX"), 0.0f, TEXT("Centre X of the fixed scene bounds (cm)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGISceneAABBCenterY(TEXT("r.NNGI.SceneAABB.CenterY"), 0.0f, TEXT("Centre Y of the fixed scene bounds (cm)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGISceneAABBCenterZ(TEXT("r.NNGI.SceneAABB.CenterZ"), 0.0f, TEXT("Centre Z of the fixed scene bounds (cm)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGISceneAABBHalfExtent(TEXT("r.NNGI.SceneAABB.HalfExtent"), 2000.0f, TEXT("Half extent of the scene bounds of r.NNGI.SceneAABB.Mode 1 and 2 (cm)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarNNGISceneAABBMaxPrimitiveRadius(TEXT("r.NNGI.SceneAABB.MaxPrimitiveRadius"), 25000.0f, TEXT("Primitives with a larger bounding sphere are left out of the automatic scene bounds (cm)."), ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarNNGISpatialScale(
	TEXT("r.NNGI.SpatialScale"), -1.0f,
	TEXT("XEG_NNGIDescription::spatialScaleFactor. < 0 (default): 1 / length of the scene bounds' diagonal, what Huawei's NNGI sample passes.\n")
	TEXT("0: what the header says XEG derives itself for bounded scenes (the UE 4.26 kit's choice). > 0: this value."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGITrainingAlphaLayout(
	TEXT("r.NNGI.TrainingAlphaLayout"), 1,
	TEXT("Alpha channels of the training images. 1 (default): Huawei's NNGI sample, position.w / base colour.w = octahedral encoded\n")
	TEXT("normal x / y, normal.w = 1, GI.w = 0. 0: the UE 4.26 kit, position.w = normal.w = 0, base colour.w / GI.w = r.NNGI.TrainingAlpha.*."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGISync(
	TEXT("r.NNGI.Sync"), 0,
	TEXT("0: the command buffer is submitted after HMS_XEG_CmdRenderRTGI and again after HMS_XEG_CmdSetSynchronization (kit).\n")
	TEXT("1: synchronization without the submits. 2: no synchronization, submit after the render (diagnosis)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIDebug(
	TEXT("r.NNGI.Debug"), 0,
	TEXT("Shown instead of the indirect lighting (look at it with the GI only view): 1 the XEG output as it is, 2 inference normal, 3 inference base colour,\n")
	TEXT("4 training GI (stretched over the view), 5 training positions (normalised into the scene AABB, as r.NNGI.TrainingDebugTarget learns them)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarNNGIStats(
	TEXT("r.NNGI.Stats"), 120,
	TEXT("Every that many frames read back the training GI and the XEG output and log their statistics (0 = never)."),
	ECVF_RenderThreadSafe);

DEFINE_LOG_CATEGORY_STATIC(LogLumenNNGI, Log, All);

namespace Lumen
{
	bool UseNNGI(const FSceneViewFamily& ViewFamily)
	{
#if RHI_RAYTRACING
		return CVarLumenNNGI.GetValueOnRenderThread() != 0
			&& IsRayTracingEnabled()
			&& Lumen::UseHardwareRayTracing(ViewFamily)
			&& Lumen::UseHardwareInlineRayTracing(ViewFamily)
			&& OHOSRTBindless::IsAvailable();
#else
		return false;
#endif
	}
}

#if RHI_RAYTRACING

class FLumenNNGITrainingHardwareRayTracing : public FLumenHardwareRayTracingShaderBase
{
	DECLARE_LUMEN_RAYTRACING_SHADER(FLumenNNGITrainingHardwareRayTracing)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FLumenHardwareRayTracingShaderBase::FSharedParameters, SharedParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FOHOSRTHitShadingParameters, HitShading)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWTrainingPosition)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWTrainingNormal)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWTrainingBaseColor)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWTrainingGI)
		SHADER_PARAMETER(FUintVector2, TrainingSize)
		SHADER_PARAMETER(FMatrix44f, TrainingClipToTranslatedWorld)
		SHADER_PARAMETER(FVector3f, TrainingTranslatedCameraOrigin)
		SHADER_PARAMETER(FVector3f, TrainingPreViewTranslation)
		SHADER_PARAMETER(uint32, TrainingFrameIndex)
		SHADER_PARAMETER(uint32, TrainingSamples)
		SHADER_PARAMETER(uint32, TrainingJitter)
		SHADER_PARAMETER(uint32, TrainingTarget)
		SHADER_PARAMETER(float, TrainingScale)
		SHADER_PARAMETER(float, TrainingPrimaryTMin)
		SHADER_PARAMETER(FVector2f, TrainingAlpha)
		SHADER_PARAMETER(FVector3f, TrainingAabbMin)
		SHADER_PARAMETER(FVector3f, TrainingAabbMax)
		SHADER_PARAMETER(uint32, TrainingDebugTarget)
		SHADER_PARAMETER(FVector3f, DebugAabbMin)
		SHADER_PARAMETER(FVector3f, DebugAabbSize)
		SHADER_PARAMETER(uint32, TrainingAlphaLayout)
		SHADER_PARAMETER(float, TrainingWorldScale)
		SHADER_PARAMETER(float, SurfaceBias)
		SHADER_PARAMETER(float, MaxTraceDistance)
		SHADER_PARAMETER(uint32, ReferenceMaxBounces)
		SHADER_PARAMETER(uint32, ReferenceShadowCulling)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters, Lumen::ERayTracingShaderDispatchType ShaderDispatchType)
	{
		// declares the set-1 bindless table, which only the OpenHarmony Vulkan RHI provides
		return IsOpenHarmonyPlatform(Parameters.Platform) && IsVulkanPlatform(Parameters.Platform)
			&& FLumenHardwareRayTracingShaderBase::ShouldCompilePermutation(Parameters, ShaderDispatchType);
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

// Inline (compute) only.
IMPLEMENT_LUMEN_COMPUTE_RAYTRACING_SHADER(FLumenNNGITrainingHardwareRayTracing)
IMPLEMENT_GLOBAL_SHADER(FLumenNNGITrainingHardwareRayTracingCS, "/Engine/Private/Lumen/LumenNNGI.usf", "LumenNNGITrainingHardwareRayTracingCS", SF_Compute);

static bool ShouldCompileNNGIShaders(const FGlobalShaderPermutationParameters& Parameters)
{
	return IsOpenHarmonyPlatform(Parameters.Platform) && IsVulkanPlatform(Parameters.Platform) && IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
}

class FNNGIInferenceInputsPS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNNGIInferenceInputsPS);
	SHADER_USE_PARAMETER_STRUCT(FNNGIInferenceInputsPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTexturesStruct)
		SHADER_PARAMETER(FIntPoint, InferenceViewRectMin)
		SHADER_PARAMETER(uint32, InferenceBaseColorAlphaMode)
		SHADER_PARAMETER(uint32, InferenceClampDepth)
		SHADER_PARAMETER(uint32, InferenceWhiteBaseColor)
		SHADER_PARAMETER(float, InferenceDepthOverride)
		SHADER_PARAMETER(uint32, InferenceDepthMode)
		SHADER_PARAMETER(float, InferenceNear)
		SHADER_PARAMETER(float, InferenceFar)
		SHADER_PARAMETER(FVector3f, InferenceAabbMin)
		SHADER_PARAMETER(FVector3f, InferenceAabbMax)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return ShouldCompileNNGIShaders(Parameters);
	}
};
IMPLEMENT_GLOBAL_SHADER(FNNGIInferenceInputsPS, "/Engine/Private/Lumen/LumenNNGIComposite.usf", "NNGIInferenceInputsPS", SF_Pixel);

class FNNGIResolveCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNNGIResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FNNGIResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NNGIOutput)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NNGIInferenceNormal)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NNGIInferenceBaseColor)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NNGITrainingGI)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NNGITrainingPosition)
		SHADER_PARAMETER_SAMPLER(SamplerState, BilinearClampSampler)
		SHADER_PARAMETER_SAMPLER(SamplerState, PointClampSampler)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float4>, RWDiffuseIndirect)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float4>, RWBlackIndirect)
		SHADER_PARAMETER(FIntPoint, ResolveViewSize)
		SHADER_PARAMETER(FIntPoint, ResolveViewRectMin)
		SHADER_PARAMETER(FVector2f, NNGIOutputSize)
		SHADER_PARAMETER(uint32, OutputDecode)
		SHADER_PARAMETER(float, OutputScale)
		SHADER_PARAMETER(uint32, TrainingTarget)
		SHADER_PARAMETER(uint32, InferenceWhiteBaseColor)
		SHADER_PARAMETER(float, MinBaseColor)
		SHADER_PARAMETER(uint32, DebugMode)
		SHADER_PARAMETER(float, DebugScale)
		SHADER_PARAMETER(FVector3f, DebugAabbMin)
		SHADER_PARAMETER(FVector3f, DebugAabbSize)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return ShouldCompileNNGIShaders(Parameters);
	}
};
IMPLEMENT_GLOBAL_SHADER(FNNGIResolveCS, "/Engine/Private/Lumen/LumenNNGIComposite.usf", "NNGIResolveCS", SF_Compute);

BEGIN_SHADER_PARAMETER_STRUCT(FNNGIVendorParameters, )
	RDG_TEXTURE_ACCESS(InferenceDepth, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(InferenceNormal, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(InferenceBaseColor, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(InferenceOutput, ERHIAccess::UAVCompute)
	RDG_TEXTURE_ACCESS(TrainingPosition, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(TrainingNormal, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(TrainingBaseColor, ERHIAccess::SRVCompute)
	RDG_TEXTURE_ACCESS(TrainingGI, ERHIAccess::SRVCompute)
END_SHADER_PARAMETER_STRUCT()

namespace
{
	// The previous camera of the (single) view, for the training camera extrapolation. Render thread only.
	struct FNNGICameraHistory
	{
		FVector Position = FVector::ZeroVector;
		FRotator Rotation = FRotator::ZeroRotator;
		bool bValid = false;
	};
	FNNGICameraHistory GNNGICameraHistory;

	// Every image XEG sees is extracted, so none of them lives in transient memory another pass could alias while the
	// inference reads it; the references are kept for one frame.
	TRefCountPtr<IPooledRenderTarget> GNNGIKeepAlive[8];

	// r.NNGI.PersistentOutput: the image XEG writes its result into, kept across frames. Render thread only.
	TRefCountPtr<IPooledRenderTarget> GNNGIPersistentOutput;
	int32 GNNGIPersistentOutputFormatMode = -1;

	// Statistics read back from the GPU (r.NNGI.Stats). Render thread only.
	struct FNNGIStatsReadback
	{
		TUniquePtr<FRHIGPUTextureReadback> Readback;
		EPixelFormat Format = PF_Unknown;
		FIntPoint Size = FIntPoint::ZeroValue;
		uint32 Frame = 0;
		bool bPending = false;
		bool bSamplesInView = false;      // training: the samples are rays from the view's camera through a regular grid
		bool bWhiteBaseColor = false;     // output: the inference had base colour 1 (r.NNGI.InferenceWhiteBaseColor)
		// the last image read back (rgb as stored, i.e. raw) and the frame it belongs to
		TArray<FVector3f> Pixels;
		FIntPoint PixelsSize = FIntPoint::ZeroValue;
		uint32 PixelsFrame = ~0u;
		bool bPixelsSamplesInView = false;
		bool bPixelsWhiteBaseColor = false;
	};
	FNNGIStatsReadback GNNGITrainingStats;
	FNNGIStatsReadback GNNGIOutputStats;
	FNNGIStatsReadback GNNGIBaseColorStats;   // training base colour, for the fit against base colour x target

	float HalfToFloat(uint16 Value)
	{
		FFloat16 Half;
		Half.Encoded = Value;
		return Half.GetFloat();
	}

	float NNGILuminance(const FVector3f& RGB)
	{
		return 0.2126f * RGB.X + 0.7152f * RGB.Y + 0.0722f * RGB.Z;
	}

	// Copies a finished readback into Stats.Pixels and logs its statistics (values times Scale). True if new data arrived.
	bool PollStats(FNNGIStatsReadback& Stats, const TCHAR* Name, float Scale)
	{
		if (!Stats.bPending || !Stats.Readback.IsValid() || !Stats.Readback->IsReady())
		{
			return false;
		}
		Stats.bPending = false;
		int32 RowPitchInPixels = 0;
		const uint8* Data = static_cast<const uint8*>(Stats.Readback->Lock(RowPitchInPixels));
		if (!Data)
		{
			return false;
		}
		const int32 BytesPerPixel = GPixelFormats[Stats.Format].BlockBytes;
		Stats.Pixels.SetNumUninitialized(Stats.Size.X * Stats.Size.Y);
		Stats.PixelsSize = Stats.Size;
		Stats.PixelsFrame = Stats.Frame;
		Stats.bPixelsSamplesInView = Stats.bSamplesInView;
		Stats.bPixelsWhiteBaseColor = Stats.bWhiteBaseColor;
		double Sum[3] = { 0.0, 0.0, 0.0 };
		float Max = 0.0f;
		int32 NumNonZero = 0;
		int32 NumAboveOne = 0;
		for (int32 Y = 0; Y < Stats.Size.Y; ++Y)
		{
			for (int32 X = 0; X < Stats.Size.X; ++X)
			{
				const uint8* Pixel = Data + ((int64)Y * RowPitchInPixels + X) * BytesPerPixel;
				FVector3f RGB;
				for (int32 Channel = 0; Channel < 3; ++Channel)
				{
					if (Stats.Format == PF_A32B32G32R32F)
					{
						RGB[Channel] = reinterpret_cast<const float*>(Pixel)[Channel];
					}
					else if (Stats.Format == PF_FloatRGBA)
					{
						RGB[Channel] = HalfToFloat(reinterpret_cast<const uint16*>(Pixel)[Channel]);
					}
					else
					{
						RGB[Channel] = Pixel[Channel] / 255.0f;
					}
				}
				Stats.Pixels[Y * Stats.Size.X + X] = RGB;
				const FVector3f Scaled = RGB * Scale;
				Sum[0] += Scaled.X;
				Sum[1] += Scaled.Y;
				Sum[2] += Scaled.Z;
				const float PixelMax = Scaled.GetMax();
				Max = FMath::Max(Max, PixelMax);
				NumNonZero += PixelMax > 0.0f ? 1 : 0;
				NumAboveOne += PixelMax > 1.0f ? 1 : 0;
			}
		}
		Stats.Readback->Unlock();
		const double Count = FMath::Max(1, Stats.Size.X * Stats.Size.Y);
		UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] %s frame %u: mean (%.4f %.4f %.4f) max %.4f, %.1f%% non zero, %.1f%% above 1"),
			Name, Stats.Frame, Sum[0] / Count, Sum[1] / Count, Sum[2] / Count, Max, 100.0 * NumNonZero / Count, 100.0 * NumAboveOne / Count);
		return true;
	}

	// How well the network reproduces its own training targets: the XEG output where the training rays went through the
	// view, against the targets (luminance, both raw). The ray of training sample (i, j) goes through the view at
	// ((i + 0.5) / width, (j + 0.5) / height) when the rays leave from the view's camera without jitter. The targets are
	// one path each, so the correlation stays well below 1 even for a perfect fit; the means should agree.
	void LogFitStats()
	{
		const FNNGIStatsReadback& Training = GNNGITrainingStats;
		const FNNGIStatsReadback& Output = GNNGIOutputStats;
		if (Training.PixelsFrame != Output.PixelsFrame || !Training.bPixelsSamplesInView || Training.Pixels.Num() == 0 || Output.Pixels.Num() == 0)
		{
			return;
		}
		const FIntPoint TS = Training.PixelsSize;
		const FIntPoint OS = Output.PixelsSize;
		// the training base colour of the same frame, if it was read back too
		const FNNGIStatsReadback& BaseColor = GNNGIBaseColorStats;
		const bool bWithBaseColor = BaseColor.PixelsFrame == Training.PixelsFrame && BaseColor.PixelsSize == TS && BaseColor.Pixels.Num() == TS.X * TS.Y;

		struct FCorrelation
		{
			double SumA = 0.0, SumB = 0.0, SumAA = 0.0, SumBB = 0.0, SumAB = 0.0;
			void Add(double A, double B) { SumA += A; SumB += B; SumAA += A * A; SumBB += B * B; SumAB += A * B; }
			double Get(double N) const
			{
				const double MeanA = SumA / N, MeanB = SumB / N;
				const double VarA = SumAA / N - MeanA * MeanA, VarB = SumBB / N - MeanB * MeanB;
				return (VarA > 0.0 && VarB > 0.0) ? (SumAB / N - MeanA * MeanB) / FMath::Sqrt(VarA * VarB) : 0.0;
			}
		};
		FCorrelation TargetFit;        // target vs output
		FCorrelation ModulatedFit;     // model vs output: XEG returns the inference base colour / PI times the target it learnt
		const bool bWhite = Output.bPixelsWhiteBaseColor;
		double SumAlbedo = 0.0;
		int32 NumZeroTargets = 0;
		for (int32 J = 0; J < TS.Y; ++J)
		{
			for (int32 I = 0; I < TS.X; ++I)
			{
				const FVector3f& TargetRGB = Training.Pixels[J * TS.X + I];
				const int32 OX = FMath::Min((int32)((I + 0.5) / TS.X * OS.X), OS.X - 1);
				const int32 OY = FMath::Min((int32)((J + 0.5) / TS.Y * OS.Y), OS.Y - 1);
				const double O = NNGILuminance(Output.Pixels[OY * OS.X + OX]);
				const double T = NNGILuminance(TargetRGB);
				TargetFit.Add(T, O);
				NumZeroTargets += T <= 0.0 ? 1 : 0;
				if (bWithBaseColor)
				{
					// the training base colour stands in for the inference one at the same point
					const FVector3f Albedo = bWhite ? FVector3f(1.0f) : BaseColor.Pixels[J * TS.X + I];
					ModulatedFit.Add(NNGILuminance(Albedo * TargetRGB) / UE_PI, O);
					SumAlbedo += NNGILuminance(BaseColor.Pixels[J * TS.X + I]);
				}
			}
		}
		const double N = FMath::Max(1, TS.X * TS.Y);
		const double MeanT = TargetFit.SumA / N;
		const double MeanO = TargetFit.SumB / N;
		UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] fit frame %u: target luminance mean %.5f (%.1f%% zero), XEG output at the samples %.5f (ratio %.3f), correlation %.3f"),
			Training.PixelsFrame, MeanT, 100.0 * NumZeroTargets / N, MeanO, MeanT > 0.0 ? MeanO / MeanT : 0.0, TargetFit.Get(N));
		if (bWithBaseColor)
		{
			const double MeanM = ModulatedFit.SumA / N;
			UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] fit frame %u: base colour luminance mean %.3f; model (%s x target / PI) mean %.5f, output / model %.3f, correlation %.3f"),
				Training.PixelsFrame, SumAlbedo / N, bWhite ? TEXT("1") : TEXT("base colour"), MeanM, MeanM > 0.0 ? MeanO / MeanM : 0.0, ModulatedFit.Get(N));
		}
	}

	void RequestStats(FRDGBuilder& GraphBuilder, FNNGIStatsReadback& Stats, FRDGTextureRef Texture, const TCHAR* Name, bool bSamplesInView)
	{
		if (Stats.bPending)
		{
			return;
		}
		if (!Stats.Readback.IsValid())
		{
			Stats.Readback = MakeUnique<FRHIGPUTextureReadback>(Name);
		}
		Stats.Format = Texture->Desc.Format;
		Stats.Size = Texture->Desc.Extent;
		Stats.Frame = GFrameNumberRenderThread;
		Stats.bSamplesInView = bSamplesInView;
		Stats.bPending = true;
		AddEnqueueCopyPass(GraphBuilder, Stats.Readback.Get(), Texture);
	}

	// The kit's training camera (OHOSRTGI.cpp ComputeTrainingCamera, after Huawei's SetTrainCamera()): the view's camera
	// moved 20 times its last frame motion ahead, turned 10 times its last frame rotation ahead and with a vertical FOV
	// 40 degrees wider, so that the network trains a bit of what the camera is about to see.
	void ComputeTrainingCamera(const FViewInfo& View, const FMatrix& InferenceProjection, FMatrix& OutView, FMatrix& OutProjection, FVector& OutPosition)
	{
		constexpr double FovIncreaseDegrees = 40.0;
		constexpr double PositionScale = 20.0;
		constexpr double RotationScale = 10.0;
		constexpr double MaxMovePerFrame = 1000.0;	// teleport / first frame guard (cm)

		// UE view matrix axes: world (X forward, Y right, Z up) -> view (X right, Y up, Z forward)
		const FMatrix AxisSwap(
			FPlane(0, 0, 1, 0),
			FPlane(1, 0, 0, 0),
			FPlane(0, 1, 0, 0),
			FPlane(0, 0, 0, 1));

		FMatrix InverseViewRotation = View.ViewMatrices.GetInvViewMatrix();
		InverseViewRotation.M[3][0] = InverseViewRotation.M[3][1] = InverseViewRotation.M[3][2] = 0.0;
		const FRotator CurrentRotation = (AxisSwap * InverseViewRotation).Rotator();
		const FVector CurrentPosition = View.ViewMatrices.GetViewOrigin();

		FVector PositionOffset = FVector::ZeroVector;
		FRotator RotationOffset = FRotator::ZeroRotator;
		if (GNNGICameraHistory.bValid)
		{
			const FVector Delta = CurrentPosition - GNNGICameraHistory.Position;
			if (Delta.SizeSquared() < FMath::Square(MaxMovePerFrame))
			{
				PositionOffset = PositionScale * Delta;
				RotationOffset.Pitch = RotationScale * FMath::FindDeltaAngleDegrees(GNNGICameraHistory.Rotation.Pitch, CurrentRotation.Pitch);
				RotationOffset.Yaw = RotationScale * FMath::FindDeltaAngleDegrees(GNNGICameraHistory.Rotation.Yaw, CurrentRotation.Yaw);
				RotationOffset.Roll = RotationScale * FMath::FindDeltaAngleDegrees(GNNGICameraHistory.Rotation.Roll, CurrentRotation.Roll);
			}
		}
		GNNGICameraHistory.Position = CurrentPosition;
		GNNGICameraHistory.Rotation = CurrentRotation;
		GNNGICameraHistory.bValid = true;

		OutPosition = CurrentPosition + PositionOffset;
		const FRotator TrainingRotation = CurrentRotation + RotationOffset;
		OutView = FTranslationMatrix(-OutPosition) * (FInverseRotationMatrix(TrainingRotation) * AxisSwap);

		// wider FOV: scale [0][0] and [1][1] only, keeping the sign of [1][1] and the reversed Z terms
		const double CurrentTanHalf = 1.0 / FMath::Abs(InferenceProjection.M[1][1]);
		const double TrainingFov = 2.0 * FMath::Atan(CurrentTanHalf) + FMath::DegreesToRadians(FovIncreaseDegrees);
		const double Scale = FMath::Tan(FMath::Min(TrainingFov, FMath::DegreesToRadians(170.0)) * 0.5) / CurrentTanHalf;
		OutProjection = InferenceProjection;
		OutProjection.M[0][0] = InferenceProjection.M[0][0] / Scale;
		OutProjection.M[1][1] = InferenceProjection.M[1][1] / Scale;
	}

	FBox GetNNGISceneBounds(const FScene* Scene, const FVector& CameraPosition)
	{
		const int32 Mode = CVarNNGISceneAABBMode.GetValueOnRenderThread();
		const double HalfExtent = FMath::Max(1.0f, CVarNNGISceneAABBHalfExtent.GetValueOnRenderThread());
		if (Mode == 1)
		{
			const FVector Center(CVarNNGISceneAABBCenterX.GetValueOnRenderThread(), CVarNNGISceneAABBCenterY.GetValueOnRenderThread(), CVarNNGISceneAABBCenterZ.GetValueOnRenderThread());
			return FBox(Center - FVector(HalfExtent), Center + FVector(HalfExtent));
		}
		if (Mode == 2)
		{
			static FVector Center = FVector::ZeroVector;
			static double CenterHalfExtent = -1.0;
			const FVector Offset = CameraPosition - Center;
			const double MaxOffset = 0.5 * HalfExtent;
			if (CenterHalfExtent != HalfExtent || FMath::Abs(Offset.X) > MaxOffset || FMath::Abs(Offset.Y) > MaxOffset || FMath::Abs(Offset.Z) > MaxOffset)
			{
				Center = CameraPosition;
				CenterHalfExtent = HalfExtent;
				UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] scene bounds: cube +-%.0f around the camera at (%.0f %.0f %.0f)"), HalfExtent, Center.X, Center.Y, Center.Z);
			}
			return FBox(Center - FVector(HalfExtent), Center + FVector(HalfExtent));
		}

		static FBox CachedBounds(ForceInit);
		static int32 CachedNumPrimitives = -1;
		static float CachedMaxRadius = -1.0f;
		const float MaxRadius = CVarNNGISceneAABBMaxPrimitiveRadius.GetValueOnRenderThread();
		const int32 NumPrimitives = Scene->PrimitiveSceneProxies.Num();
		if (NumPrimitives != CachedNumPrimitives || MaxRadius != CachedMaxRadius)
		{
			FBox Bounds(ForceInit);
			int32 NumUsed = 0;
			int32 NumTooLarge = 0;
			for (int32 Index = 0; Index < NumPrimitives; ++Index)
			{
				const FPrimitiveSceneProxy* Proxy = Scene->PrimitiveSceneProxies[Index];
				if (!Proxy || !Proxy->IsRayTracingRelevant())
				{
					continue;
				}
				const FBoxSphereBounds& PrimitiveBounds = Scene->PrimitiveBounds[Index].BoxSphereBounds;
				if (PrimitiveBounds.SphereRadius > MaxRadius)
				{
					++NumTooLarge;
					continue;
				}
				Bounds += PrimitiveBounds.GetBox();
				++NumUsed;
			}
			CachedBounds = Bounds.IsValid ? Bounds.ExpandBy(50.0) : FBox(FVector(-2000.0), FVector(2000.0));
			CachedNumPrimitives = NumPrimitives;
			CachedMaxRadius = MaxRadius;
			UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] scene bounds (%.0f %.0f %.0f) - (%.0f %.0f %.0f) from %d ray traced primitives (%d larger than %.0f left out)"),
				CachedBounds.Min.X, CachedBounds.Min.Y, CachedBounds.Min.Z, CachedBounds.Max.X, CachedBounds.Max.Y, CachedBounds.Max.Z, NumUsed, NumTooLarge, MaxRadius);
		}
		return CachedBounds;
	}
}

#endif // RHI_RAYTRACING

FSSDSignalTextures RenderLumenNNGI(
	FRDGBuilder& GraphBuilder,
	const FScene* Scene,
	const FSceneTextures& SceneTextures,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	FViewInfo& View,
	ERDGPassFlags ComputePassFlags)
{
	// What the composite reads: indirect diffuse lighting (pre-exposed) in slice 0 of the first output, black elsewhere.
	const uint32 ClosureCount = Substrate::GetSubstrateMaxClosureCount(View);
	const FIntPoint EffectiveResolution = Substrate::GetSubstrateTextureResolution(View, SceneTextures.Config.Extent);
	const FRDGTextureDesc IndirectDesc = FRDGTextureDesc::Create2DArray(EffectiveResolution, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, ClosureCount);
	FRDGTextureRef DiffuseIndirect = GraphBuilder.CreateTexture(IndirectDesc, TEXT("Lumen.NNGI.DiffuseIndirect"));
	FRDGTextureRef BlackIndirect = GraphBuilder.CreateTexture(IndirectDesc, TEXT("Lumen.NNGI.BlackIndirect"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(DiffuseIndirect), FLinearColor::Black);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BlackIndirect), FLinearColor::Black);

	FSSDSignalTextures Outputs;
	Outputs.Textures[0] = DiffuseIndirect;
	Outputs.Textures[1] = BlackIndirect;
	Outputs.Textures[2] = BlackIndirect;

#if RHI_RAYTRACING
	RDG_EVENT_SCOPE(GraphBuilder, "LumenNNGI");

	if (!XEngineNNGI::IsAvailable())
	{
		static bool bLogged = false;
		if (!bLogged)
		{
			bLogged = true;
			UE_LOG(LogLumenNNGI, Warning, TEXT("[NNGI] XEngine NNGI is not available (compiled in: %d); no indirect lighting"), XEngineNNGI::IsCompiledIn() ? 1 : 0);
		}
		return Outputs;
	}

	FOHOSRTHitShadingParameters HitShadingParameters;
	if (!OHOSRTHitShading::SetupParameters(GraphBuilder, Scene, View, HitShadingParameters))
	{
		static uint32 NumLogged = 0;
		if (NumLogged++ < 5)
		{
			UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] hit shading tables not ready this frame; no indirect lighting"));
		}
		return Outputs;
	}

	const bool bNewTrainingStats = PollStats(GNNGITrainingStats, TEXT("training GI (scene colour units)"), 1.0f / FMath::Max(CVarNNGITrainingScale.GetValueOnRenderThread(), 1.e-6f));
	const bool bNewOutputStats = PollStats(GNNGIOutputStats, TEXT("XEG output (raw)"), 1.0f);
	const bool bNewBaseColorStats = PollStats(GNNGIBaseColorStats, TEXT("training base colour"), 1.0f);
	if (bNewTrainingStats || bNewOutputStats || bNewBaseColorStats)
	{
		LogFitStats();
	}

	// ---- sizes and settings ----
	const FIntPoint TrainingSize(
		FMath::Clamp(CVarNNGITrainingSizeX.GetValueOnRenderThread(), 16, 256),
		FMath::Clamp(CVarNNGITrainingSizeY.GetValueOnRenderThread(), 16, 256));
	const FIntPoint OutputSize(
		FMath::Clamp(CVarNNGIOutputSizeX.GetValueOnRenderThread(), 16, 4096),
		FMath::Clamp(CVarNNGIOutputSizeY.GetValueOnRenderThread(), 16, 4096));
	const FIntPoint InferenceSize = View.ViewRect.Size();
	const int32 TrainingCameraMode = FMath::Clamp(CVarNNGITrainingCamera.GetValueOnRenderThread(), 0, 2);
	const uint32 TrainingTarget = (uint32)FMath::Clamp(CVarNNGITrainingTarget.GetValueOnRenderThread(), 0, 2);
	const uint32 InferenceWhiteBaseColor = CVarNNGIInferenceWhiteBaseColor.GetValueOnRenderThread() != 0 ? 1u : 0u;
	const uint32 InferenceDepthMode = (uint32)FMath::Clamp(CVarNNGIInferenceDepthMode.GetValueOnRenderThread(), 0, 3);
	const float UserScale = FMath::Max(CVarNNGITrainingScale.GetValueOnRenderThread(), 1.e-6f);
	const int32 MatrixLayout = CVarNNGIMatrixLayout.GetValueOnRenderThread() != 0 ? 1 : 0;
	const bool bProjectionYFlip = CVarNNGIProjectionYFlip.GetValueOnRenderThread() != 0;
	const int32 OutputFormatMode = FMath::Clamp(CVarNNGIOutputFormat.GetValueOnRenderThread(), 0, 2);
	const uint32 DebugMode = (uint32)FMath::Clamp(CVarNNGIDebug.GetValueOnRenderThread(), 0, 5);

	// ---- cameras: the view's (inference) and the extrapolated training camera ----
	const FViewMatrices& ViewMatrices = View.ViewMatrices;
	const FMatrix InferenceView = ViewMatrices.GetViewMatrix();
	FMatrix InferenceProjection = ViewMatrices.GetProjectionMatrix();	// with the TAA jitter the depth was rendered with
	if (bProjectionYFlip)
	{
		InferenceProjection.M[1][1] *= -1.0;
	}
	FMatrix TrainingView = InferenceView;
	FMatrix TrainingProjection = InferenceProjection;
	FVector TrainingPosition = ViewMatrices.GetViewOrigin();
	if (TrainingCameraMode != 2)
	{
		ComputeTrainingCamera(View, InferenceProjection, TrainingView, TrainingProjection, TrainingPosition);
	}

	// the camera the training rays leave from
	FMatrix RayClipToWorld = ViewMatrices.GetInvViewProjectionMatrix();
	FVector RayOrigin = ViewMatrices.GetViewOrigin();
	if (TrainingCameraMode == 1)
	{
		FMatrix UEProjection = TrainingProjection;
		if (bProjectionYFlip)
		{
			UEProjection.M[1][1] *= -1.0;
		}
		RayClipToWorld = (TrainingView * UEProjection).Inverse();
		RayOrigin = TrainingPosition;
	}
	const FVector PreViewTranslation = ViewMatrices.GetPreViewTranslation();
	const FMatrix44f RayClipToTranslatedWorld(RayClipToWorld * FTranslationMatrix(PreViewTranslation));

	const FBox SceneBounds = GetNNGISceneBounds(Scene, ViewMatrices.GetViewOrigin());
	// what XEG gets is kept a little inside its bounds (1 cm, or 0.1 % of the extent)
	const bool bClampToAABB = CVarNNGIClampToAABB.GetValueOnRenderThread() != 0;
	const FVector ClampMargin = FVector::Max(FVector(1.0), SceneBounds.GetExtent() * 0.001);
	const FBox ClampBounds(SceneBounds.Min + ClampMargin, SceneBounds.Max - ClampMargin);

	const float WorldScale = FMath::Max(CVarNNGIWorldScale.GetValueOnRenderThread(), 1.e-6f);

	// near / far plane of r.NNGI.InferenceDepthMode 2 and 3 (UE's own projection has no far plane)
	const float InferenceNear = FMath::Max(View.NearClippingDistance, 0.01f);
	float InferenceFar = CVarNNGIInferenceFarPlane.GetValueOnRenderThread();
	if (InferenceFar <= InferenceNear)
	{
		double MaxDistance = 0.0;
		for (int32 Corner = 0; Corner < 8; ++Corner)
		{
			const FVector P((Corner & 1) ? SceneBounds.Max.X : SceneBounds.Min.X, (Corner & 2) ? SceneBounds.Max.Y : SceneBounds.Min.Y, (Corner & 4) ? SceneBounds.Max.Z : SceneBounds.Min.Z);
			MaxDistance = FMath::Max(MaxDistance, FVector::Distance(P, ViewMatrices.GetViewOrigin()));
		}
		InferenceFar = (float)FMath::Max(2.0 * MaxDistance, 2.0 * InferenceNear);
	}

	// ---- textures ----
	const auto CreateTrainingTexture = [&GraphBuilder, &TrainingSize](const TCHAR* Name)
	{
		return GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(TrainingSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), Name);
	};
	FRDGTextureRef TrainingPositionTexture = CreateTrainingTexture(TEXT("Lumen.NNGI.TrainingPosition"));
	FRDGTextureRef TrainingNormalTexture = CreateTrainingTexture(TEXT("Lumen.NNGI.TrainingNormal"));
	FRDGTextureRef TrainingBaseColorTexture = CreateTrainingTexture(TEXT("Lumen.NNGI.TrainingBaseColor"));
	FRDGTextureRef TrainingGITexture = CreateTrainingTexture(TEXT("Lumen.NNGI.TrainingGI"));

	FRDGTextureRef InferenceDepth = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(InferenceSize, PF_DepthStencil, FClearValueBinding::DepthFar, TexCreate_DepthStencilTargetable | TexCreate_ShaderResource),
		TEXT("Lumen.NNGI.InferenceDepth"));
	// UAV usage too: the kit wrote these with a compute shader, so XEG may read them as storage images
	FRDGTextureRef InferenceNormal = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(InferenceSize, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_RenderTargetable | TexCreate_ShaderResource | TexCreate_UAV),
		TEXT("Lumen.NNGI.InferenceNormal"));
	FRDGTextureRef InferenceBaseColor = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(InferenceSize, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_RenderTargetable | TexCreate_ShaderResource | TexCreate_UAV),
		TEXT("Lumen.NNGI.InferenceBaseColor"));
	const EPixelFormat OutputFormat = OutputFormatMode == 2 ? PF_FloatRGBA : PF_R8G8B8A8;
	const FRDGTextureDesc OutputDesc = FRDGTextureDesc::Create2D(OutputSize, OutputFormat, FClearValueBinding::Black,
		TexCreate_ShaderResource | TexCreate_UAV | TexCreate_RenderTargetable | (OutputFormatMode == 1 ? TexCreate_SRGB : TexCreate_None));
	// XEG delivers its result asynchronously: it lands in the image after the passes that follow the synchronization
	// read it (device test: a per frame cleared image is still black at the resolve, but holds the result at the end of the
	// frame). A persistent image, cleared only when created, shows the newest delivered result instead (kit behaviour).
	const bool bPersistentOutput = CVarNNGIPersistentOutput.GetValueOnRenderThread() != 0;
	bool bClearOutput = true;
	FRDGTextureRef InferenceOutput = nullptr;
	if (bPersistentOutput && GNNGIPersistentOutput.IsValid() && GNNGIPersistentOutput->GetDesc().Extent == OutputDesc.Extent
		&& GNNGIPersistentOutput->GetDesc().Format == OutputDesc.Format && GNNGIPersistentOutputFormatMode == OutputFormatMode)
	{
		InferenceOutput = GraphBuilder.RegisterExternalTexture(GNNGIPersistentOutput, TEXT("Lumen.NNGI.Output"));
		bClearOutput = false;
	}
	else
	{
		InferenceOutput = GraphBuilder.CreateTexture(OutputDesc, TEXT("Lumen.NNGI.Output"));
		GNNGIPersistentOutputFormatMode = OutputFormatMode;
	}
	if (!bPersistentOutput)
	{
		GNNGIPersistentOutput.SafeRelease();
	}

	// ---- 1. training samples ----
	{
		FLumenCardTracingParameters TracingParameters;
		GetLumenCardTracingParameters(GraphBuilder, View, *Scene->GetLumenSceneData(View), FrameTemporaries, /*bSurfaceCacheFeedback*/ false, TracingParameters);

		FLumenNNGITrainingHardwareRayTracing::FParameters* PassParameters = GraphBuilder.AllocParameters<FLumenNNGITrainingHardwareRayTracing::FParameters>();
		SetLumenHardwareRayTracingSharedParameters(
			GraphBuilder,
			GetSceneTextureParameters(GraphBuilder, SceneTextures.UniformBuffer),
			View,
			TracingParameters,
			&PassParameters->SharedParameters);
		PassParameters->HitShading = HitShadingParameters;
		PassParameters->RWTrainingPosition = GraphBuilder.CreateUAV(TrainingPositionTexture);
		PassParameters->RWTrainingNormal = GraphBuilder.CreateUAV(TrainingNormalTexture);
		PassParameters->RWTrainingBaseColor = GraphBuilder.CreateUAV(TrainingBaseColorTexture);
		PassParameters->RWTrainingGI = GraphBuilder.CreateUAV(TrainingGITexture);
		PassParameters->TrainingSize = FUintVector2((uint32)TrainingSize.X, (uint32)TrainingSize.Y);
		PassParameters->TrainingClipToTranslatedWorld = RayClipToTranslatedWorld;
		PassParameters->TrainingTranslatedCameraOrigin = FVector3f(RayOrigin + PreViewTranslation);
		PassParameters->TrainingPreViewTranslation = FVector3f(PreViewTranslation);
		PassParameters->TrainingFrameIndex = GFrameNumberRenderThread;
		PassParameters->TrainingSamples = (uint32)FMath::Clamp(CVarNNGITrainingSamples.GetValueOnRenderThread(), 1, 16);
		PassParameters->TrainingJitter = CVarNNGITrainingJitter.GetValueOnRenderThread() != 0 ? 1u : 0u;
		PassParameters->TrainingTarget = TrainingTarget;
		PassParameters->TrainingScale = View.PreExposure * UserScale;
		PassParameters->TrainingPrimaryTMin = FMath::Max(CVarNNGITrainingPrimaryTMin.GetValueOnRenderThread(), 0.0f);
		PassParameters->TrainingAlpha = FVector2f(CVarNNGITrainingAlphaBaseColor.GetValueOnRenderThread(), CVarNNGITrainingAlphaGI.GetValueOnRenderThread());
		PassParameters->TrainingAabbMin = bClampToAABB ? FVector3f(ClampBounds.Min) : FVector3f(-UE_BIG_NUMBER);
		PassParameters->TrainingAabbMax = bClampToAABB ? FVector3f(ClampBounds.Max) : FVector3f(UE_BIG_NUMBER);
		PassParameters->TrainingDebugTarget = CVarNNGITrainingDebugTarget.GetValueOnRenderThread() != 0 ? 1u : 0u;
		PassParameters->DebugAabbMin = FVector3f(SceneBounds.Min);
		PassParameters->DebugAabbSize = FVector3f(FVector::Max(SceneBounds.GetSize(), FVector(1.0)));
		PassParameters->TrainingAlphaLayout = CVarNNGITrainingAlphaLayout.GetValueOnRenderThread() != 0 ? 1u : 0u;
		PassParameters->TrainingWorldScale = WorldScale;
		PassParameters->SurfaceBias = Lumen::GetHardwareRayTracingPullbackBias();
		PassParameters->MaxTraceDistance = Lumen::GetMaxTraceDistance(View);
		PassParameters->ReferenceMaxBounces = (uint32)FMath::Clamp(CVarNNGITrainingBounces.GetValueOnRenderThread(), 1, 16);
		PassParameters->ReferenceShadowCulling = 1;

		FLumenNNGITrainingHardwareRayTracing::FPermutationDomain PermutationVector;
		const FIntPoint GroupSize = FLumenNNGITrainingHardwareRayTracingCS::GetThreadGroupSize(View.GetShaderPlatform());
		const FIntVector GroupCount(FMath::DivideAndRoundUp(TrainingSize.X, GroupSize.X), FMath::DivideAndRoundUp(TrainingSize.Y, GroupSize.Y), 1);
		FLumenNNGITrainingHardwareRayTracingCS::AddLumenRayTracingDispatch(
			GraphBuilder,
			RDG_EVENT_NAME("NNGI.Training %ux%u", TrainingSize.X, TrainingSize.Y),
			View,
			PermutationVector,
			PassParameters,
			GroupCount,
			ERDGPassFlags::Compute);
	}

	// ---- 2. inference inputs ----
	{
		FNNGIInferenceInputsPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNNGIInferenceInputsPS::FParameters>();
		PassParameters->View = View.ViewUniformBuffer;
		PassParameters->SceneTexturesStruct = SceneTextures.UniformBuffer;
		PassParameters->InferenceViewRectMin = View.ViewRect.Min;
		PassParameters->InferenceBaseColorAlphaMode = CVarNNGIInferenceBaseColorAlpha.GetValueOnRenderThread() != 0 ? 1u : 0u;
		PassParameters->InferenceClampDepth = bClampToAABB ? 1u : 0u;
		PassParameters->InferenceWhiteBaseColor = InferenceWhiteBaseColor;
		PassParameters->InferenceDepthOverride = CVarNNGIInferenceDepthOverride.GetValueOnRenderThread();
		PassParameters->InferenceDepthMode = InferenceDepthMode;
		PassParameters->InferenceNear = InferenceNear;
		PassParameters->InferenceFar = InferenceFar;
		PassParameters->InferenceAabbMin = FVector3f(ClampBounds.Min + PreViewTranslation);
		PassParameters->InferenceAabbMax = FVector3f(ClampBounds.Max + PreViewTranslation);
		PassParameters->RenderTargets[0] = FRenderTargetBinding(InferenceNormal, ERenderTargetLoadAction::ENoAction);
		PassParameters->RenderTargets[1] = FRenderTargetBinding(InferenceBaseColor, ERenderTargetLoadAction::ENoAction);
		PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(InferenceDepth, ERenderTargetLoadAction::EClear, ERenderTargetLoadAction::EClear, FExclusiveDepthStencil::DepthWrite_StencilWrite);

		TShaderMapRef<FNNGIInferenceInputsPS> PixelShader(View.ShaderMap);
		FPixelShaderUtils::AddFullscreenPass(
			GraphBuilder,
			View.ShaderMap,
			RDG_EVENT_NAME("NNGI.InferenceInputs %ux%u", InferenceSize.X, InferenceSize.Y),
			PixelShader,
			PassParameters,
			FIntRect(FIntPoint::ZeroValue, InferenceSize),
			nullptr,
			nullptr,
			TStaticDepthStencilState<true, CF_Always>::GetRHI());
	}

	// the output stays black where XEG did not write
	if (bClearOutput)
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(InferenceOutput), FLinearColor::Black);
	}

	// ---- 3. XEG training + inference ----
	const int32 SyncMode = FMath::Clamp(CVarNNGISync.GetValueOnRenderThread(), 0, 2);
	XEngineNNGI::FRenderArgs Args;
	// The projection matrices XEG gets follow the depth convention of r.NNGI.InferenceDepthMode (row vectors, clip = v * M,
	// clip.w = view depth): 1 standard Z, clip z' = w - z, i.e. third column = fourth column - third column; 2 standard Z and
	// 3 reversed Z with the finite far plane: third column (0, 0, A, B) with depth = A + B / view depth.
	// r.NNGI.ProjectionMode >= 0 gives the matrices another convention than the depth values (contract tests)
	const int32 ProjectionModeCVar = CVarNNGIProjectionMode.GetValueOnRenderThread();
	const uint32 ProjectionMode = ProjectionModeCVar >= 0 ? (uint32)FMath::Min(ProjectionModeCVar, 3) : InferenceDepthMode;
	const auto ToXEGProjection = [ProjectionMode, InferenceNear, InferenceFar](FMatrix Projection)
	{
		if (ProjectionMode == 1)
		{
			for (int32 Row = 0; Row < 4; ++Row)
			{
				Projection.M[Row][2] = Projection.M[Row][3] - Projection.M[Row][2];
			}
		}
		else if (ProjectionMode >= 2)
		{
			const double N = InferenceNear;
			const double F = InferenceFar;
			Projection.M[0][2] = 0.0;
			Projection.M[1][2] = 0.0;
			Projection.M[2][2] = ProjectionMode == 2 ? F / (F - N) : -N / (F - N);
			Projection.M[3][2] = ProjectionMode == 2 ? -N * F / (F - N) : N * F / (F - N);
		}
		return Projection;
	};
	// r.NNGI.RightHanded: view space with z pointing backwards (glm::lookAt / glm::perspective style), the same transform as a
	// whole: V' = V x S and P' = S x P with S = diag(1, 1, -1, 1), i.e. third column of V and third row of P negated.
	const bool bRightHanded = CVarNNGIRightHanded.GetValueOnRenderThread() != 0;
	// r.NNGI.WorldScale: world and view space in XEG's units: the view's translation row and the projection's depth term
	// (clip z = A z + B, B in length units) scale with them; rotations, x / y and the depth values do not change.
	const auto ToXEGView = [bRightHanded, WorldScale](FMatrix ViewMatrix)
	{
		for (int32 Column = 0; Column < 3; ++Column)
		{
			ViewMatrix.M[3][Column] *= WorldScale;
		}
		if (bRightHanded)
		{
			for (int32 Row = 0; Row < 4; ++Row)
			{
				ViewMatrix.M[Row][2] = -ViewMatrix.M[Row][2];
			}
		}
		return ViewMatrix;
	};
	const auto ToXEGProjectionHanded = [bRightHanded, WorldScale, &ToXEGProjection](const FMatrix& Projection)
	{
		FMatrix Result = ToXEGProjection(Projection);
		Result.M[3][2] *= WorldScale;
		if (bRightHanded)
		{
			for (int32 Column = 0; Column < 4; ++Column)
			{
				Result.M[2][Column] = -Result.M[2][Column];
			}
		}
		return Result;
	};
	XEngineNNGI::PackMatrix(FMatrix44f(ToXEGView(InferenceView)), MatrixLayout, Args.InferenceView);
	XEngineNNGI::PackMatrix(FMatrix44f(ToXEGProjectionHanded(InferenceProjection)), MatrixLayout, Args.InferenceProjection);
	XEngineNNGI::PackMatrix(FMatrix44f(ToXEGView(TrainingView)), MatrixLayout, Args.TrainingView);
	XEngineNNGI::PackMatrix(FMatrix44f(ToXEGProjectionHanded(TrainingProjection)), MatrixLayout, Args.TrainingProjection);
	Args.SceneAabbMin[0] = (float)SceneBounds.Min.X * WorldScale;
	Args.SceneAabbMin[1] = (float)SceneBounds.Min.Y * WorldScale;
	Args.SceneAabbMin[2] = (float)SceneBounds.Min.Z * WorldScale;
	Args.SceneAabbMax[0] = (float)SceneBounds.Max.X * WorldScale;
	Args.SceneAabbMax[1] = (float)SceneBounds.Max.Y * WorldScale;
	Args.SceneAabbMax[2] = (float)SceneBounds.Max.Z * WorldScale;
	{
		const float SpatialScale = CVarNNGISpatialScale.GetValueOnRenderThread();
		Args.SpatialScaleFactor = SpatialScale < 0.0f ? (float)(1.0 / FMath::Max(SceneBounds.GetSize().Size() * WorldScale, 1.e-3)) : SpatialScale;
	}
	Args.TrainingSize = TrainingSize;
	Args.InferenceInputSize = InferenceSize;
	Args.InferenceOutputSize = OutputSize;
	Args.Quality = FMath::Clamp(CVarNNGIQuality.GetValueOnRenderThread(), 0, 2);
	Args.DepthLayoutMode = FMath::Clamp(CVarNNGIDepthLayout.GetValueOnRenderThread(), 0, 2);

	{
		FNNGIVendorParameters* PassParameters = GraphBuilder.AllocParameters<FNNGIVendorParameters>();
		PassParameters->InferenceDepth = InferenceDepth;
		PassParameters->InferenceNormal = InferenceNormal;
		PassParameters->InferenceBaseColor = InferenceBaseColor;
		PassParameters->InferenceOutput = InferenceOutput;
		PassParameters->TrainingPosition = TrainingPositionTexture;
		PassParameters->TrainingNormal = TrainingNormalTexture;
		PassParameters->TrainingBaseColor = TrainingBaseColorTexture;
		PassParameters->TrainingGI = TrainingGITexture;

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("NNGI.Render %ux%u -> %ux%u", InferenceSize.X, InferenceSize.Y, OutputSize.X, OutputSize.Y),
			PassParameters,
			ERDGPassFlags::Compute | ERDGPassFlags::NeverCull | ERDGPassFlags::NeverParallel,
			[PassParameters, Args](FRHICommandListImmediate& RHICmdList)
			{
				XEngineNNGI::FRenderArgs PassArgs = Args;
				TStaticArray<FTextureRHIRef, 8> References;
				References[0] = PassArgs.InferenceDepth = PassParameters->InferenceDepth->GetRHI();
				References[1] = PassArgs.InferenceNormal = PassParameters->InferenceNormal->GetRHI();
				References[2] = PassArgs.InferenceBaseColor = PassParameters->InferenceBaseColor->GetRHI();
				References[3] = PassArgs.InferenceOutput = PassParameters->InferenceOutput->GetRHI();
				References[4] = PassArgs.TrainingPosition = PassParameters->TrainingPosition->GetRHI();
				References[5] = PassArgs.TrainingNormal = PassParameters->TrainingNormal->GetRHI();
				References[6] = PassArgs.TrainingBaseColor = PassParameters->TrainingBaseColor->GetRHI();
				References[7] = PassArgs.TrainingGI = PassParameters->TrainingGI->GetRHI();
				RHICmdList.EnqueueLambda([PassArgs, References](FRHICommandListBase&)
				{
					XEngineNNGI::CmdRender(PassArgs);
				});
			});
		if (SyncMode != 1)
		{
			// RDG dispatches the command list to the RHI thread right after this pass, which submits the command buffer
			// holding what XEG recorded before the synchronization (that may wait for it on the CPU; kit)
			GraphBuilder.AddDispatchHint();
		}
	}

	// ---- 4. wait for the inference ----
	if (SyncMode != 2)
	{
		// no resources: no pipeline flag allowed (RDG validation), and without NeverCull RDG culls it
		GraphBuilder.AddPass(
			RDG_EVENT_NAME("NNGI.Synchronize"),
			ERDGPassFlags::NeverCull | ERDGPassFlags::NeverParallel,
			[](FRHICommandListImmediate& RHICmdList)
			{
				RHICmdList.EnqueueLambda([](FRHICommandListBase&)
				{
					XEngineNNGI::CmdSynchronize();
				});
			});
		if (SyncMode == 0)
		{
			// the command buffer holding the sync is submitted; the following passes go into a new one (kit)
			GraphBuilder.AddDispatchHint();
		}
	}

	// ---- 5. resolve into the diffuse indirect lighting ----
	{
		FNNGIResolveCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNNGIResolveCS::FParameters>();
		PassParameters->NNGIOutput = InferenceOutput;
		PassParameters->NNGIInferenceNormal = InferenceNormal;
		PassParameters->NNGIInferenceBaseColor = InferenceBaseColor;
		PassParameters->NNGITrainingGI = TrainingGITexture;
		PassParameters->NNGITrainingPosition = TrainingPositionTexture;
		PassParameters->BilinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		PassParameters->PointClampSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		PassParameters->RWDiffuseIndirect = GraphBuilder.CreateUAV(DiffuseIndirect);
		PassParameters->RWBlackIndirect = GraphBuilder.CreateUAV(BlackIndirect);
		PassParameters->ResolveViewSize = InferenceSize;
		PassParameters->ResolveViewRectMin = View.ViewRect.Min;
		PassParameters->NNGIOutputSize = FVector2f(OutputSize.X, OutputSize.Y);
		PassParameters->OutputDecode = CVarNNGIOutputDecode.GetValueOnRenderThread() != 0 ? 1u : 0u;
		PassParameters->OutputScale = FMath::Max(CVarNNGIOutputScale.GetValueOnRenderThread(), 0.0f) / UserScale;
		PassParameters->TrainingTarget = TrainingTarget;
		PassParameters->InferenceWhiteBaseColor = InferenceWhiteBaseColor;
		PassParameters->MinBaseColor = 0.02f;
		PassParameters->DebugMode = DebugMode;
		PassParameters->DebugScale = FMath::Max(CVarNNGIDebugScale.GetValueOnRenderThread(), 0.0f);
		PassParameters->DebugAabbMin = FVector3f(SceneBounds.Min * WorldScale);
		PassParameters->DebugAabbSize = FVector3f(FVector::Max(SceneBounds.GetSize(), FVector(1.0)) * WorldScale);

		TShaderMapRef<FNNGIResolveCS> ComputeShader(View.ShaderMap);
		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("NNGI.Resolve %ux%u", InferenceSize.X, InferenceSize.Y),
			ComputeShader,
			PassParameters,
			FComputeShaderUtils::GetGroupCount(InferenceSize, 8));
	}

	// ---- keep everything XEG sees out of transient memory, statistics ----
	FRDGTextureRef VendorTextures[8] = { InferenceDepth, InferenceNormal, InferenceBaseColor, InferenceOutput,
		TrainingPositionTexture, TrainingNormalTexture, TrainingBaseColorTexture, TrainingGITexture };
	for (int32 Index = 0; Index < 8; ++Index)
	{
		if (VendorTextures[Index] == InferenceOutput && bPersistentOutput)
		{
			GraphBuilder.QueueTextureExtraction(InferenceOutput, &GNNGIPersistentOutput);
			GNNGIKeepAlive[Index].SafeRelease();
			continue;
		}
		GraphBuilder.QueueTextureExtraction(VendorTextures[Index], &GNNGIKeepAlive[Index]);
	}

	const int32 StatsInterval = CVarNNGIStats.GetValueOnRenderThread();
	if (StatsInterval > 0 && (GFrameNumberRenderThread % (uint32)StatsInterval) == 0)
	{
		const bool bSamplesInView = TrainingCameraMode != 1 && CVarNNGITrainingJitter.GetValueOnRenderThread() == 0;
		RequestStats(GraphBuilder, GNNGITrainingStats, TrainingGITexture, TEXT("NNGI.TrainingGIStats"), bSamplesInView);
		RequestStats(GraphBuilder, GNNGIOutputStats, InferenceOutput, TEXT("NNGI.OutputStats"), bSamplesInView);
		GNNGIOutputStats.bWhiteBaseColor = InferenceWhiteBaseColor != 0;
		RequestStats(GraphBuilder, GNNGIBaseColorStats, TrainingBaseColorTexture, TEXT("NNGI.BaseColorStats"), bSamplesInView);
	}

	{
		// logged whenever a setting changes (the pre-exposure is left out, it changes with the exposure)
		static FString LoggedSettings;
		const FString Settings = FString::Printf(TEXT("training %dx%d (camera mode %d, target %u, scale %.3f, bounces %d, samples %d, jitter %d), inference %dx%d -> %dx%d (format %d, decode %d), matrices layout %d y-flip %d, quality %d, sync %d, AABB (%.0f %.0f %.0f)-(%.0f %.0f %.0f) spatial scale %g, clamp %d, white base colour %u, output scale %.3f, depth mode %u projection %d (near %.1f far %.0f) layout %d override %.3f, right-handed %d, world scale %g, debug %u"),
			TrainingSize.X, TrainingSize.Y, TrainingCameraMode, TrainingTarget, UserScale, CVarNNGITrainingBounces.GetValueOnRenderThread(),
			CVarNNGITrainingSamples.GetValueOnRenderThread(), CVarNNGITrainingJitter.GetValueOnRenderThread(), InferenceSize.X, InferenceSize.Y,
			OutputSize.X, OutputSize.Y, OutputFormatMode, CVarNNGIOutputDecode.GetValueOnRenderThread(), MatrixLayout, bProjectionYFlip ? 1 : 0, Args.Quality, SyncMode,
			SceneBounds.Min.X, SceneBounds.Min.Y, SceneBounds.Min.Z, SceneBounds.Max.X, SceneBounds.Max.Y, SceneBounds.Max.Z, Args.SpatialScaleFactor, bClampToAABB ? 1 : 0, InferenceWhiteBaseColor, CVarNNGIOutputScale.GetValueOnRenderThread(),
			InferenceDepthMode, CVarNNGIProjectionMode.GetValueOnRenderThread(), InferenceNear, InferenceFar, Args.DepthLayoutMode, CVarNNGIInferenceDepthOverride.GetValueOnRenderThread(),
			CVarNNGIRightHanded.GetValueOnRenderThread(), WorldScale, DebugMode);
		if (LoggedSettings != Settings)
		{
			LoggedSettings = Settings;
			UE_LOG(LogLumenNNGI, Display, TEXT("[NNGI] %s, pre-exposure %.4f"), *Settings, View.PreExposure);
		}
	}
#endif // RHI_RAYTRACING

	return Outputs;
}
