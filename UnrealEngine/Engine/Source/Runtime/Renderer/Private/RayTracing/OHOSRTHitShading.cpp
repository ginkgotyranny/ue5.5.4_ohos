// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] See OHOSRTHitShading.h. The table code is the UE 5.7.2 port's (RayQueryReflections.cpp, hit shading part)
// with the names of this fork. Not from that port: the alpha tested material flag (r.OHOSRT.HitShading.AlphaMask) and the
// comparison of FInstancedStaticMeshVertexFactory by name (its StaticType is not exported in this engine version).

#include "RayTracing/OHOSRTHitShading.h"
#include "OHOSRTBindless.h"
#include "RHI.h"
#include "RHIDefinitions.h"
#include "RenderGraphUtils.h"
#include "RenderGraphBuilder.h"
#include "ScenePrivate.h"
#include "SceneRendering.h"
#include "SystemTextures.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "RendererModule.h"
#include "GlobalRenderResources.h"
#include "LocalVertexFactory.h"
#include "Engine/InstancedStaticMesh.h"
#include "Engine/Texture.h"
#include "MaterialShared.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialInterface.h"
#include "MaterialCachedData.h" // [OHOS-RT PORT] base colour parameter names (GetBaseColorTint)
#include "RayTracingMeshDrawCommands.h"
#include "RayTracing/RayTracingMaterialHitShaders.h"
#include "RayTracing/RayTracingScene.h"

#if RHI_RAYTRACING

static TAutoConsoleVariable<int32> CVarOHOSRTHitShading(
	TEXT("r.OHOSRT.HitShading"),
	1,
	TEXT("OpenHarmony: per-SBT-segment vertex stream / material tables for shading ray query hits from mesh data.\n")
	TEXT("0: never build them. 1: build them in frames where a pass asked for them (default). 2: build them every frame."),
	ECVF_RenderThreadSafe);

// [OHOS-RT PORT] Without ray tracing shaders FRayTracingMeshCommand has no material shader and no bindings, so the hash that
// deduplicates SBT allocations is the same for every material: primitives that share a static mesh but whose materials
// differ, the gather keeps the bindings of whichever primitive comes first in a frame, and the hit-shading material table
// gets that primitive's material for all of them (wrong albedo, flicker when the gather order changes). With this on, the
// material proxy is folded into that hash (PrimitiveSceneInfo.cpp, CacheRayTracingMeshBatch).
static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingPerMaterialSBT(
	TEXT("r.OHOSRT.HitShading.PerMaterialSBT"),
	1,
	TEXT("OpenHarmony: primitives that share a static mesh but not its materials get their own SBT segments, so ray query hits are shaded with their own material (default 1). ")
	TEXT("Read when mesh commands are cached: set it from the command line (-dpcvars)."),
	ECVF_ReadOnly);

static TAutoConsoleVariable<float> CVarOHOSRTHitShadingMipBias(
	TEXT("r.OHOSRT.HitShading.MipBias"),
	0.0f,
	TEXT("Mip bias of the material textures sampled at ray query hits (scales the ray cone footprint by 2^bias)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingEmissive(
	TEXT("r.OHOSRT.HitShading.Emissive"),
	0,
	TEXT("1: hits return the emissive colour found in the material parameters (a guess from parameter names). 0: no emissive (default)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarOHOSRTHitShadingEmissiveScale(
	TEXT("r.OHOSRT.HitShading.EmissiveScale"),
	1.0f,
	TEXT("Scale of the emissive colour of ray query hits."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingAO(
	TEXT("r.OHOSRT.HitShading.AO"),
	1,
	TEXT("1: pick the material's ambient occlusion texture for ray query hits (default). 0: no material AO."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingAnisotropy(
	TEXT("r.OHOSRT.HitShading.Anisotropy"),
	8,
	TEXT("Max anisotropy of the sampler of the hit material textures (1 = trilinear)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingSbtFromTLAS(
	TEXT("r.OHOSRT.HitShading.SbtFromTLAS"),
	1,
	TEXT("Maleoon 955 workaround: read the SBT offset of a committed hit from the TLAS instance buffer instead of\n")
	TEXT("CommittedInstanceContributionToHitGroupIndex(), which goes stale once a ray query has presented a candidate (default 1)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarOHOSRTHitShadingTransparencyOpacityScale(
	TEXT("r.OHOSRT.HitShading.TransparencyOpacityScale"),
	1.2f,
	TEXT("Scale of the opacity stored for see-through material slots (Masked + scalar parameter DitherOpacity)."),
	ECVF_RenderThreadSafe);

// Not in the UE 5.7.2 port: added here for the ray query path tracing reference, where sunlight through foliage matters.
static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingAlphaMask(
	TEXT("r.OHOSRT.HitShading.AlphaMask"),
	1,
	TEXT("1: Masked materials are flagged in the material table with their opacity mask clip value, and passes may treat a hit\n")
	TEXT("whose albedo texture alpha is below it as a hole (default). The alpha of the albedo texture stands in for the opacity mask.\n")
	TEXT("0: Masked materials are opaque."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarOHOSRTHitShadingLog(
	TEXT("r.OHOSRT.HitShading.Log"),
	0,
	TEXT("1: log table statistics every 300 frames. 2: also log what was picked for every material, once."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarOHOSRTHitShadingFallbackAlbedo(
	TEXT("r.OHOSRT.HitShading.FallbackAlbedo"),
	0.3f,
	TEXT("Albedo of hits whose material gave neither a texture nor a base colour (default 0.3)."),
	ECVF_RenderThreadSafe);

namespace
{

// Set by the passes that shade ray query hits from mesh data (render thread), per frame.
bool ShouldBuildTables(const FSceneViewFamily& ViewFamily)
{
	const int32 Mode = CVarOHOSRTHitShading.GetValueOnRenderThread();
	return Mode >= 2 || (Mode == 1 && OHOSRTHitShading::IsRequested(ViewFamily));
}

// [OHOS-RT PORT] Hit-shading tables. Layouts must match FOHOSRTSegment / FOHOSRTMaterial in OHOSRTHitShading.ush.
struct FOHOSRTSegmentGPU
{
	uint32 TexCoordAddress[2] = { 0, 0 };
	uint32 TangentAddress[2] = { 0, 0 };
	uint32 VertexConfig = 0;
	uint32 MaterialIndex = 0xFFFFFFFFu;
	uint32 TexCoordVertexCount = 0;
	uint32 TangentVertexCount = 0;
};
static_assert(sizeof(FOHOSRTSegmentGPU) == 32, "FOHOSRTSegment layout");

struct FOHOSRTMaterialGPU
{
	FVector4f BaseColor = FVector4f(1, 1, 1, 1);
	uint32 AlbedoSlot = OHOSRTBindless::InvalidSlot;
	uint32 Flags = 0;
	uint32 EmissiveSlot = OHOSRTBindless::InvalidSlot;
	uint32 AOSlot = OHOSRTBindless::InvalidSlot; // [OHOS-RT PORT] material AO texture (r.OHOSRT.HitShading.AO)
	FVector4f EmissiveColor = FVector4f(0, 0, 0, 0);
};
static_assert(sizeof(FOHOSRTMaterialGPU) == 48, "FOHOSRTMaterial layout");

static constexpr uint32 OHOSRTMaterialFlagUnlit = 1u;
static constexpr uint32 OHOSRTMaterialFlagTransparent = 2u; // [OHOS-RT PORT] see-through slot, opacity in BaseColor.W
static constexpr uint32 OHOSRTMaterialFlagMasked = 4u;      // alpha tested (r.OHOSRT.HitShading.AlphaMask), opacity mask clip value in BaseColor.W

// Picks the texture that most likely is the base colour: sRGB colour textures only (hard filter), then keywords in the
// parameter / texture name. Same idea as ExtractMaterial in the UE 4.26 OHOSRT port, minus its game-specific cases.
const UTexture* PickAlbedoTexture(const FMaterialRenderProxy& Proxy, const FMaterial& Material, FString* OutDescription)
{
	const FMaterialShaderMap* ShaderMap = Material.GetRenderingThreadShaderMap();
	if (!ShaderMap)
	{
		return nullptr;
	}
	const FUniformExpressionSet& ExpressionSet = ShaderMap->GetUniformExpressionSet();
	const FMaterialRenderContext Context(&Proxy, Material, nullptr);

	static const TCHAR* GoodKeys[] = { TEXT("basecolor"), TEXT("base color"), TEXT("albedo"), TEXT("diffuse"), TEXT("_bc"), TEXT("_d"), TEXT("_alb"), TEXT("color"), TEXT("_col") };
	static const TCHAR* BadKeys[] = { TEXT("detail"), TEXT("noise"), TEXT("mask"), TEXT("grunge"), TEXT("dirt"), TEXT("emiss"), TEXT("lut"), TEXT("ramp"),
		TEXT("normal"), TEXT("_n"), TEXT("rough"), TEXT("orm"), TEXT("height"), TEXT("_ao"), TEXT("macro"), TEXT("variation"), TEXT("default"), TEXT("blank") };

	const UTexture* Best = nullptr;
	int32 BestScore = 0;
	const int32 NumTextures = ExpressionSet.GetNumTextures(EMaterialTextureParameterType::Standard2D);
	for (int32 Index = 0; Index < NumTextures; ++Index)
	{
		const UTexture* Texture = nullptr;
		ExpressionSet.GetTextureValue(EMaterialTextureParameterType::Standard2D, Index, Context, Material, Texture);
		if (!Texture || !Texture->SRGB || !Texture->GetResource() || !Texture->GetResource()->TextureRHI)
		{
			continue;
		}
		const TextureCompressionSettings Compression = Texture->CompressionSettings;
		if (Compression != TC_Default && Compression != TC_BC7 && Compression != TC_EditorIcon)
		{
			continue;
		}
		FRHITexture* TextureRHI = Texture->GetResource()->TextureRHI;
		if (TextureRHI->GetDesc().Dimension != ETextureDimension::Texture2D)
		{
			continue;
		}

		const FString Name = (ExpressionSet.GetTextureParameter(EMaterialTextureParameterType::Standard2D, Index).GetParameterName().ToString() + TEXT(" ") + Texture->GetName()).ToLower();
		int32 Score = 2;
		for (const TCHAR* Key : GoodKeys)
		{
			if (Name.Contains(Key)) { Score += 4; break; }
		}
		for (const TCHAR* Key : BadKeys)
		{
			if (Name.Contains(Key)) { Score -= 3; break; }
		}
		const FIntVector Size = TextureRHI->GetSizeXYZ();
		if (Size.X < 16 || Size.Y < 16)
		{
			Score -= 4; // engine placeholders (1x1 white/black) and tiny ramps
		}
		if (Score > BestScore)
		{
			BestScore = Score;
			Best = Texture;
			if (OutDescription)
			{
				*OutDescription = FString::Printf(TEXT("'%s' score=%d %dx%d"), *Name, Score, Size.X, Size.Y);
			}
		}
	}
	return Best;
}

// [OHOS-RT PORT] 2026-11-17: the material's ambient occlusion texture, applied to the sky light of mesh-shaded hits
// (r.OHOSRT.HitShading.AO). Brick / tile albedos carry little contrast; the grout lines the main view shows come mostly from
// the AO map (most visible in shade, where only the sky lights the ground). Linear (non-sRGB) single-channel textures whose
// parameter or texture name has an "ao" token (AO, AO_1, T_..._ao) or says occlusion; packed ORM / ARM masks are skipped (their
// channel order is not known here), as are detail / blend / noise layers and engine placeholders. The red channel is sampled.
const UTexture* PickAOTexture(const FMaterialRenderProxy& Proxy, const FMaterial& Material, FString* OutDescription)
{
	const FMaterialShaderMap* ShaderMap = Material.GetRenderingThreadShaderMap();
	if (!ShaderMap)
	{
		return nullptr;
	}
	const FUniformExpressionSet& ExpressionSet = ShaderMap->GetUniformExpressionSet();
	const FMaterialRenderContext Context(&Proxy, Material, nullptr);

	auto Tokenize = [](const FString& Name)
	{
		TArray<FString> Tokens;
		Name.Replace(TEXT(" "), TEXT("_")).Replace(TEXT("."), TEXT("_")).ParseIntoArray(Tokens, TEXT("_"), true);
		return Tokens;
	};
	auto HasAOToken = [](const FString& Name, const TArray<FString>& Tokens)
	{
		if (Name.Contains(TEXT("occlusion")))
		{
			return true;
		}
		for (const FString& Token : Tokens)
		{
			if (Token == TEXT("ao") || (Token.StartsWith(TEXT("ao")) && Token.Len() > 2 && FChar::IsDigit(Token[2])))
			{
				return true;
			}
		}
		return false;
	};
	// Packed-mask markers are whole tokens (T_x_ORM), the rest substrings.
	static const TCHAR* PackedTokens[] = { TEXT("orm"), TEXT("arm"), TEXT("rma"), TEXT("mra") };
	static const TCHAR* BadKeys[] = { TEXT("detail"), TEXT("blend"), TEXT("noise"), TEXT("white"), TEXT("black"), TEXT("default"), TEXT("blank"),
		TEXT("dirt"), TEXT("grunge") };

	const UTexture* Best = nullptr;
	int32 BestScore = 3;
	const int32 NumTextures = ExpressionSet.GetNumTextures(EMaterialTextureParameterType::Standard2D);
	for (int32 Index = 0; Index < NumTextures; ++Index)
	{
		const UTexture* Texture = nullptr;
		ExpressionSet.GetTextureValue(EMaterialTextureParameterType::Standard2D, Index, Context, Material, Texture);
		if (!Texture || Texture->SRGB || !Texture->GetResource() || !Texture->GetResource()->TextureRHI)
		{
			continue;
		}
		const TextureCompressionSettings Compression = Texture->CompressionSettings;
		if (Compression != TC_Grayscale && Compression != TC_Alpha && Compression != TC_Default)
		{
			continue;
		}
		FRHITexture* TextureRHI = Texture->GetResource()->TextureRHI;
		if (TextureRHI->GetDesc().Dimension != ETextureDimension::Texture2D)
		{
			continue;
		}
		const FString ParameterName = ExpressionSet.GetTextureParameter(EMaterialTextureParameterType::Standard2D, Index).GetParameterName().ToString().ToLower();
		const FString TextureName = Texture->GetName().ToLower();
		const TArray<FString> ParameterTokens = Tokenize(ParameterName);
		const TArray<FString> TextureTokens = Tokenize(TextureName);
		int32 Score = (HasAOToken(ParameterName, ParameterTokens) ? 4 : 0) + (HasAOToken(TextureName, TextureTokens) ? 4 : 0);
		bool bBad = false;
		for (const TCHAR* Key : BadKeys)
		{
			bBad |= ParameterName.Contains(Key) || TextureName.Contains(Key);
		}
		for (const TCHAR* Key : PackedTokens)
		{
			bBad |= ParameterTokens.Contains(Key) || TextureTokens.Contains(Key);
		}
		if (bBad)
		{
			Score -= 6;
		}
		if (ParameterName.EndsWith(TEXT("2")))
		{
			Score -= 1; // second texture set (Albedo_2 / AO_2): the hit albedo is the first set's
		}
		const FIntVector Size = TextureRHI->GetSizeXYZ();
		if (Size.X < 16 || Size.Y < 16)
		{
			Score -= 4;
		}
		if (Score > BestScore)
		{
			BestScore = Score;
			Best = Texture;
			if (OutDescription)
			{
				*OutDescription = FString::Printf(TEXT("'%s %s' score=%d"), *ParameterName, *TextureName, Score);
			}
		}
	}
	return Best;
}

// [OHOS-RT PORT] Sampler of the hit material textures: SampleGrad with the ray-cone footprint, anisotropic per
// r.OHOSRT.HitShading.Anisotropy (1 = trilinear, the long footprint axis picks the mip).
FRHISamplerState* GetHitMaterialSampler(int32 MaxAnisotropy)
{
	if (MaxAnisotropy >= 16) { return TStaticSamplerState<SF_AnisotropicLinear, AM_Wrap, AM_Wrap, AM_Wrap, 0, 16>::GetRHI(); }
	if (MaxAnisotropy >= 8)  { return TStaticSamplerState<SF_AnisotropicLinear, AM_Wrap, AM_Wrap, AM_Wrap, 0, 8>::GetRHI(); }
	if (MaxAnisotropy >= 4)  { return TStaticSamplerState<SF_AnisotropicLinear, AM_Wrap, AM_Wrap, AM_Wrap, 0, 4>::GetRHI(); }
	if (MaxAnisotropy >= 2)  { return TStaticSamplerState<SF_AnisotropicLinear, AM_Wrap, AM_Wrap, AM_Wrap, 0, 2>::GetRHI(); }
	return TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
}

// [OHOS-RT PORT] Base colour constant, port of the vector channel of the 4.26 ExtractMaterial (r.ohosrt.reflection.shademode 3
// shows BaseColor x albedo texture): every vector parameter whose name mentions basecolor / albedo / diffuse / color is a
// candidate, emissive / interior / refraction ones are not. The 4.26 loop kept the last match; Downtown_West's masters also carry
// Puddle_Color, Detail_ColorOverlay, Albedo_2_ColorOverlay, Subsurface_Color ..., so here the best-ranked candidate wins
// (basecolor > albedo / diffuse > color / colour / tint) and layer-2 / detail / puddle / subsurface / mask names are skipped.
// An albedo brightness scalar (Albedo_Brightness) multiplies the result. The names come from the material's cached expression
// data (built at load, immutable at runtime), the values from the render proxy (material instance overrides included).
// bFlatColour (lit material, no albedo texture picked): when no name matches, a single vector parameter that is neither excluded
// nor named like data (distortion amount, UV offset, direction ...) is taken as the base colour. Masters built as
// "VectorParameter -> BaseColor" often keep the default name "Param" (the CR character pack's M_Master / M_MasterMetal);
// textured and unlit materials (the sky sphere's only vector parameter is "Distortion amount") keep the named rule only.
bool GetBaseColorTint(const FMaterialRenderProxy& Proxy, const FMaterial& Material, bool bFlatColour, FLinearColor& OutTint, FString* OutDescription)
{
	static const TCHAR* ExcludeKeys[] = { TEXT("emiss"), TEXT("interior"), TEXT("refract"), TEXT("subsurface"), TEXT("sss"), TEXT("puddle"),
		TEXT("detail"), TEXT("albedo2"), TEXT("albedo_2"), TEXT("_2_"), TEXT("mask"), TEXT("noise"), TEXT("add"), TEXT("vertcolor"),
		TEXT("fresnel"), TEXT("rim"), TEXT("spec"), TEXT("reflect"), TEXT("fog"), TEXT("edge"), TEXT("shadow"), TEXT("flowingdir") };
	auto IsExcluded = [](const FString& Name)
	{
		for (const TCHAR* Key : ExcludeKeys)
		{
			if (Name.Contains(Key))
			{
				return true;
			}
		}
		return false;
	};
	auto Rank = [&IsExcluded](const FString& Name) -> int32
	{
		if (IsExcluded(Name))
		{
			return 0;
		}
		if (Name.Contains(TEXT("basecolor")) || Name.Contains(TEXT("base color")) || Name.Contains(TEXT("base_color")))
		{
			return 3;
		}
		if (Name.Contains(TEXT("albedo")) || Name.Contains(TEXT("diffuse")))
		{
			return 2;
		}
		return (Name.Contains(TEXT("color")) || Name.Contains(TEXT("colour")) || Name.Contains(TEXT("tint"))) ? 1 : 0;
	};

	const FMaterialCachedExpressionData& Cached = Material.GetCachedExpressionData();
	const FMaterialRenderContext Context(&Proxy, Material, nullptr);

	int32 BestRank = 0;
	FName BestName;
	FLinearColor Tint = FLinearColor::White;
	const TSet<FMaterialParameterInfo>& VectorParameters = Cached.GetParameterTypeEntry(EMaterialParameterType::Vector).ParameterInfoSet;
	for (const FMaterialParameterInfo& Info : VectorParameters)
	{
		const int32 ParamRank = Rank(Info.Name.ToString().ToLower());
		FLinearColor Value;
		if (ParamRank > BestRank && Proxy.GetVectorValue(FHashedMaterialParameterInfo(Info), &Value, Context))
		{
			BestRank = ParamRank;
			BestName = Info.Name;
			Tint = Value;
		}
	}
	bool bOnlyVectorParameter = false;
	if (BestRank == 0 && bFlatColour && VectorParameters.Num() == 1)
	{
		static const TCHAR* DataKeys[] = { TEXT("distort"), TEXT("amount"), TEXT("scale"), TEXT("offset"), TEXT("tiling"), TEXT("speed"),
			TEXT("uv"), TEXT("dir"), TEXT("position"), TEXT("size"), TEXT("wind"), TEXT("pan"), TEXT("axis"), TEXT("center"), TEXT("bound"), TEXT("normal") };
		const FMaterialParameterInfo& Info = *VectorParameters.CreateConstIterator();
		const FString Name = Info.Name.ToString().ToLower();
		bool bDataName = false;
		for (const TCHAR* Key : DataKeys)
		{
			bDataName |= Name.Contains(Key);
		}
		FLinearColor Value;
		bool bHasValue = Proxy.GetVectorValue(FHashedMaterialParameterInfo(Info), &Value, Context);
		if (!bHasValue)
		{
			// An instance that keeps the parent's value has no override, and a base material's render proxy answers no parameter
			// queries (FDefaultMaterialInstance::GetParameterValue): take the default from the cached expression data (e.g. the CR
			// pack's MI_Metal_001_1, which inherits M_MasterMetal's Param).
			FMaterialParameterMetadata Default;
			if (Cached.GetParameterValue(EMaterialParameterType::Vector, FMemoryImageMaterialParameterInfo(Info), Default))
			{
				Value = Default.Value.AsLinearColor();
				bHasValue = true;
			}
		}
		if (!bDataName && !IsExcluded(Name) && bHasValue)
		{
			bOnlyVectorParameter = true;
			BestName = Info.Name;
			Tint = Value;
		}
	}

	bool bHasBrightness = false;
	float Brightness = 1.0f;
	FName BrightnessName;
	for (const FMaterialParameterInfo& Info : Cached.GetParameterTypeEntry(EMaterialParameterType::Scalar).ParameterInfoSet)
	{
		const FString Name = Info.Name.ToString().ToLower();
		if ((Name.Contains(TEXT("albedo")) || Name.Contains(TEXT("basecolor"))) && Name.Contains(TEXT("bright")) && !IsExcluded(Name)
			&& Proxy.GetScalarValue(FHashedMaterialParameterInfo(Info), &Brightness, Context))
		{
			bHasBrightness = true;
			BrightnessName = Info.Name;
			break;
		}
	}

	if (BestRank == 0 && !bOnlyVectorParameter && !bHasBrightness)
	{
		return false;
	}
	OutTint = FLinearColor(Tint.R * Brightness, Tint.G * Brightness, Tint.B * Brightness, 1.0f);
	if (OutDescription)
	{
		*OutDescription = FString::Printf(TEXT("%s=%s%s"), (BestRank > 0 || bOnlyVectorParameter) ? *BestName.ToString() : TEXT("<none>"), *Tint.ToString(),
			bOnlyVectorParameter ? TEXT(" (only vector parameter)") : TEXT(""));
		if (bHasBrightness)
		{
			*OutDescription += FString::Printf(TEXT(" x %s=%.3f"), *BrightnessName.ToString(), Brightness);
		}
	}
	return true;
}

// Emissive (port of the 4.26 ExtractMaterial emissive channel, minus its game-specific screen/interior cases): colour from a
// vector parameter, intensity from a scalar parameter, optional texture whose parameter/texture name mentions "emiss".
bool GetEmissive(const FMaterialRenderProxy& Proxy, const FMaterial& Material, FLinearColor& OutColor, const UTexture*& OutTexture)
{
	const FMaterialRenderContext Context(&Proxy, Material, nullptr);
	static const FName ColorNames[] = { FName(TEXT("EmissiveColor")), FName(TEXT("Emissive Color")), FName(TEXT("Emissive")), FName(TEXT("EmissiveTint")) };
	static const FName IntensityNames[] = { FName(TEXT("EmissiveIntensity")), FName(TEXT("Emissive Intensity")), FName(TEXT("EmissiveStrength")), FName(TEXT("Emissive Strength")) };
	bool bFound = false;
	FLinearColor Color = FLinearColor::White;
	for (const FName& Name : ColorNames)
	{
		if (Proxy.GetVectorValue(FHashedMaterialParameterInfo(Name), &Color, Context))
		{
			bFound = true;
			break;
		}
	}
	float Intensity = 1.0f;
	for (const FName& Name : IntensityNames)
	{
		if (Proxy.GetScalarValue(FHashedMaterialParameterInfo(Name), &Intensity, Context))
		{
			bFound = true;
			break;
		}
	}

	OutTexture = nullptr;
	if (const FMaterialShaderMap* ShaderMap = Material.GetRenderingThreadShaderMap())
	{
		const FUniformExpressionSet& ExpressionSet = ShaderMap->GetUniformExpressionSet();
		const int32 NumTextures = ExpressionSet.GetNumTextures(EMaterialTextureParameterType::Standard2D);
		for (int32 Index = 0; Index < NumTextures && !OutTexture; ++Index)
		{
			const UTexture* Texture = nullptr;
			ExpressionSet.GetTextureValue(EMaterialTextureParameterType::Standard2D, Index, Context, Material, Texture);
			if (!Texture || !Texture->GetResource() || !Texture->GetResource()->TextureRHI || Texture->CompressionSettings == TC_Normalmap)
			{
				continue;
			}
			const FString Name = (ExpressionSet.GetTextureParameter(EMaterialTextureParameterType::Standard2D, Index).GetParameterName().ToString() + TEXT(" ") + Texture->GetName()).ToLower();
			if (Name.Contains(TEXT("emiss")) && Texture->GetResource()->TextureRHI->GetDesc().Dimension == ETextureDimension::Texture2D)
			{
				OutTexture = Texture;
			}
		}
	}
	OutColor = Color * Intensity;
	return (bFound || OutTexture != nullptr) && (OutColor.R > 0 || OutColor.G > 0 || OutColor.B > 0);
}

} // namespace

void OHOSRTSetupMeshCommandHitShadingData(FRayTracingMeshCommand& Command, const FMeshBatch& MeshBatch, const FMaterialRenderProxy& MaterialRenderProxy)
{
	Command.OHOSRTMaterialProxy = &MaterialRenderProxy;

	const FVertexFactory* VertexFactory = MeshBatch.VertexFactory;
	if (!VertexFactory || !OHOSRTBindless::IsAvailable())
	{
		return;
	}
	const FVertexFactoryType* Type = VertexFactory->GetType();
	// Skinned meshes reach ray tracing through the GPU skin cache's FGPUSkinPassthroughVertexFactory, which reports
	// FLocalVertexFactory's type: its UV0 stream is the skeletal mesh's static UV buffer and is read like a static mesh's.
	// (FInstancedStaticMeshVertexFactory::StaticType is not exported from the Engine module in this engine version: compare by name.)
	static const FName InstancedStaticMeshVertexFactoryName(TEXT("FInstancedStaticMeshVertexFactory"));
	if (Type != &FLocalVertexFactory::StaticType && Type->GetFName() != InstancedStaticMeshVertexFactoryName)
	{
		return; // spline / landscape / skinning without the skin cache etc.: shade with the face normal, no texture
	}
	const FStaticMeshDataType& Data = static_cast<const FLocalVertexFactory*>(VertexFactory)->GetStaticMeshDataForOHOSRT();

	// Read the vertex stream components (always present), not the SRVs (absent on platforms without manual vertex fetch).
	uint32 Config = 0;
	if (Data.TextureCoordinates.Num() > 0)
	{
		const FVertexStreamComponent& UV = Data.TextureCoordinates[0]; // UV0 (and UV1) of the interleaved UV stream
		const bool bHalf = UV.Type == VET_Half2 || UV.Type == VET_Half4;
		const bool bFloat = UV.Type == VET_Float2 || UV.Type == VET_Float4;
		if (UV.VertexBuffer && UV.Stride > 0 && (bHalf || bFloat))
		{
			Command.OHOSRTTexCoordBuffer = UV.VertexBuffer;
			Command.OHOSRTTexCoordOffset = UV.StreamOffset + UV.Offset;
			Config |= OHOSRTVertexConfig::HasTexCoords | (bFloat ? OHOSRTVertexConfig::TexCoordFloat32 : 0u) | (uint32(UV.Stride) << OHOSRTVertexConfig::TexCoordStrideShift);
		}
	}
	const FVertexStreamComponent& TangentZ = Data.TangentBasisComponents[1];
	// [OHOS-RT PORT] An Overridden tangent stream (skin cache passthrough) is fed from the skin cache output at draw time; the
	// FVertexBuffer kept here still holds the bind-pose tangents, so those hits use the face normal of the skinned triangle.
	const bool bTangentsOverridden = EnumHasAnyFlags(TangentZ.VertexStreamUsage, EVertexStreamUsage::Overridden);
	if (!bTangentsOverridden && TangentZ.VertexBuffer && TangentZ.Stride > 0 && (TangentZ.Type == VET_PackedNormal || TangentZ.Type == VET_Short4N))
	{
		Command.OHOSRTTangentBuffer = TangentZ.VertexBuffer;
		Command.OHOSRTTangentOffset = TangentZ.StreamOffset + TangentZ.Offset;
		Config |= OHOSRTVertexConfig::HasTangents | (TangentZ.Type == VET_Short4N ? OHOSRTVertexConfig::Tangent16Bit : 0u) | (uint32(TangentZ.Stride) << OHOSRTVertexConfig::TangentStrideShift);
	}
	Command.OHOSRTVertexConfig = Config;
}

bool OHOSRTHitShading::GetTransparentSlotOpacity(const FMaterialRenderProxy& Proxy, const FMaterial& Material, float& OutOpacity)
{
	// [OHOS-RT PORT] The project convention for a see-through slot: Masked + scalar parameter "DitherOpacity" (see
	// M_Master_DitherMasked: DitherOpacity -> DitherTemporalAA -> OpacityMask). The name comes from the cached expression data,
	// the value from the render proxy (instance and dynamic-instance overrides, e.g. ohosrt.DitherOpacity), else the default.
	static const FName DitherOpacityName(TEXT("DitherOpacity"));
	if (Material.GetBlendMode() != BLEND_Masked)
	{
		return false;
	}
	const FMaterialCachedExpressionData& Cached = Material.GetCachedExpressionData();
	for (const FMaterialParameterInfo& Info : Cached.GetParameterTypeEntry(EMaterialParameterType::Scalar).ParameterInfoSet)
	{
		if (Info.Name != DitherOpacityName)
		{
			continue;
		}
		const FMaterialRenderContext Context(&Proxy, Material, nullptr);
		float Value = 1.0f;
		if (!Proxy.GetScalarValue(FHashedMaterialParameterInfo(Info), &Value, Context))
		{
			FMaterialParameterMetadata Default;
			if (!Cached.GetParameterValue(EMaterialParameterType::Scalar, FMemoryImageMaterialParameterInfo(Info), Default))
			{
				return false;
			}
			Value = Default.Value.AsScalar();
		}
		OutOpacity = Value;
		return true;
	}
	return false;
}

void OHOSRTHitShading::SetupHitShadingData(FRDGBuilder& GraphBuilder, FScene& Scene, TArrayView<FViewInfo> Views, TConstArrayView<FRayTracingShaderBindingData> VisibleBindings)
{
	if (Views.Num() == 0 || !OHOSRTBindless::IsAvailable() || !ShouldBuildTables(*Views[0].Family))
	{
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(OHOSRTHitShading::SetupHitShadingData);

	const uint32 NumSegments = FMath::Max(Scene.RayTracingSBT.GetNumGeometrySegments(), 1u);
	TArray<FOHOSRTSegmentGPU, SceneRenderingAllocator>& Segments = *GraphBuilder.AllocObject<TArray<FOHOSRTSegmentGPU, SceneRenderingAllocator>>();
	Segments.SetNum(NumSegments); // default-constructed: no streams, invalid material
	TArray<FOHOSRTMaterialGPU, SceneRenderingAllocator>& Materials = *GraphBuilder.AllocObject<TArray<FOHOSRTMaterialGPU, SceneRenderingAllocator>>();
	TMap<const FMaterialRenderProxy*, uint32, SceneRenderingSetAllocator> MaterialToIndex;

	const int32 HitShadingLogLevel = CVarOHOSRTHitShadingLog.GetValueOnRenderThread();
	static TSet<FString> LoggedMaterials;
	const ERHIFeatureLevel::Type FeatureLevel = Scene.GetFeatureLevel();

	static TMap<uint32, TPair<const FRHIRayTracingGeometry*, const FMaterialRenderProxy*>> SegmentMaterialHistory; // [OHOS-RT PORT] PerMaterialSBT diagnostics
	static uint64 MaterialChangesSinceLog = 0;
	uint32 NumMaterialChanges = 0;

	OHOSRTBindless::BeginUpdate();
	const bool bPickAO = CVarOHOSRTHitShadingAO.GetValueOnRenderThread() != 0; // [OHOS-RT PORT]
	const bool bAlphaMask = CVarOHOSRTHitShadingAlphaMask.GetValueOnRenderThread() != 0;
	uint32 NumWithAO = 0;
	const float OpacityScale = FMath::Max(CVarOHOSRTHitShadingTransparencyOpacityScale.GetValueOnRenderThread(), 0.0f); // [OHOS-RT PORT]
	uint32 NumTransparent = 0;
	uint32 NumWithStreams = 0;
	uint32 NumWithTexture = 0;
	uint32 NumUVConfigured = 0;
	uint32 NumUVNoRHI = 0;
	uint32 NumUVNoAddress = 0;
	uint32 NumUVTooSmall = 0;
	for (const FRayTracingShaderBindingData& Binding : VisibleBindings)
	{
		const FRayTracingMeshCommand& MeshCommand = *Binding.RayTracingMeshCommand;
		const uint32 SegmentIndex = Binding.SBTRecordIndex / RAY_TRACING_NUM_SHADER_SLOTS;
		if (SegmentIndex >= NumSegments)
		{
			continue;
		}
		FOHOSRTSegmentGPU& Segment = Segments[SegmentIndex];

		// Resolve the RHI buffers every frame (LOD streaming may swap them); vertex counts bound the shader's reads.
		auto ResolveStream = [](const FVertexBuffer* VertexBuffer, uint32 Offset, uint32 Stride, uint32 ElementSize, uint32 OutAddress[2], uint32& OutVertexCount, uint32* FailReason) -> bool
		{
			FRHIBuffer* Buffer = VertexBuffer ? VertexBuffer->VertexBufferRHI.GetReference() : nullptr;
			const uint64 Address = Buffer ? OHOSRTBindless::GetBufferDeviceAddress(Buffer) : 0;
			const uint32 BufferSize = Buffer ? Buffer->GetSize() : 0;
			if (!Buffer || Address == 0 || Stride == 0 || BufferSize < Offset + ElementSize)
			{
				if (FailReason)
				{
					*FailReason = !Buffer ? 1u : (Address == 0 ? 2u : 3u);
				}
				return false;
			}
			const uint64 StreamAddress = Address + Offset;
			OutAddress[0] = uint32(StreamAddress);
			OutAddress[1] = uint32(StreamAddress >> 32);
			OutVertexCount = (BufferSize - Offset - ElementSize) / Stride + 1;
			return true;
		};
		const uint32 Config = MeshCommand.OHOSRTVertexConfig;
		if (Config & OHOSRTVertexConfig::HasTexCoords)
		{
			const uint32 Stride = (Config >> OHOSRTVertexConfig::TexCoordStrideShift) & 0xFFu;
			const uint32 ElementSize = (Config & OHOSRTVertexConfig::TexCoordFloat32) ? 8u : 4u;
			++NumUVConfigured;
			uint32 FailReason = 0;
			if (ResolveStream(MeshCommand.OHOSRTTexCoordBuffer, MeshCommand.OHOSRTTexCoordOffset, Stride, ElementSize, Segment.TexCoordAddress, Segment.TexCoordVertexCount, &FailReason))
			{
				Segment.VertexConfig |= Config & (OHOSRTVertexConfig::HasTexCoords | OHOSRTVertexConfig::TexCoordFloat32 | (0xFFu << OHOSRTVertexConfig::TexCoordStrideShift));
				++NumWithStreams;
			}
			else
			{
				NumUVNoRHI += FailReason == 1 ? 1 : 0;
				NumUVNoAddress += FailReason == 2 ? 1 : 0;
				NumUVTooSmall += FailReason == 3 ? 1 : 0;
			}
		}
		if (Config & OHOSRTVertexConfig::HasTangents)
		{
			const uint32 Stride = (Config >> OHOSRTVertexConfig::TangentStrideShift) & 0xFFu;
			const uint32 ElementSize = (Config & OHOSRTVertexConfig::Tangent16Bit) ? 8u : 4u;
			if (ResolveStream(MeshCommand.OHOSRTTangentBuffer, MeshCommand.OHOSRTTangentOffset, Stride, ElementSize, Segment.TangentAddress, Segment.TangentVertexCount, nullptr))
			{
				Segment.VertexConfig |= Config & (OHOSRTVertexConfig::HasTangents | OHOSRTVertexConfig::Tangent16Bit | (0xFFu << OHOSRTVertexConfig::TangentStrideShift));
			}
		}

		const FMaterialRenderProxy* Proxy = MeshCommand.OHOSRTMaterialProxy;
		if (!Proxy)
		{
			continue;
		}
		// [OHOS-RT PORT] Diagnostics for r.OHOSRT.HitShading.PerMaterialSBT: segments that hold the same geometry as in the previous
		// frame but another material (only the pointers are compared, never dereferenced). Every binding counts: without hit shaders
		// no command is cacheable, so all bindings are Transient here.
		if (HitShadingLogLevel >= 1)
		{
			TPair<const FRHIRayTracingGeometry*, const FMaterialRenderProxy*>& Previous =
				SegmentMaterialHistory.FindOrAdd(SegmentIndex, TPair<const FRHIRayTracingGeometry*, const FMaterialRenderProxy*>(Binding.RayTracingGeometry, Proxy));
			if (Previous.Key == Binding.RayTracingGeometry && Previous.Value != Proxy)
			{
				++NumMaterialChanges;
			}
			Previous = TPair<const FRHIRayTracingGeometry*, const FMaterialRenderProxy*>(Binding.RayTracingGeometry, Proxy);
		}
		if (const uint32* Existing = MaterialToIndex.Find(Proxy))
		{
			Segment.MaterialIndex = *Existing;
			continue;
		}

		FOHOSRTMaterialGPU MaterialGPU;
		const FMaterial* Material = Proxy->GetMaterialNoFallback(FeatureLevel);
		if (Material && Material->GetRenderingThreadShaderMap())
		{
			FString Description;
			const UTexture* Albedo = PickAlbedoTexture(*Proxy, *Material, HitShadingLogLevel >= 2 ? &Description : nullptr);
			FLinearColor Tint;
			FString TintDescription;
			const bool bFlatColour = Albedo == nullptr && !Material->GetShadingModels().IsUnlit();
			const bool bHasTint = GetBaseColorTint(*Proxy, *Material, bFlatColour, Tint, HitShadingLogLevel >= 2 ? &TintDescription : nullptr);
			if (Albedo)
			{
				MaterialGPU.AlbedoSlot = OHOSRTBindless::RegisterTexture(Albedo->GetResource()->TextureRHI);
				NumWithTexture += MaterialGPU.AlbedoSlot != OHOSRTBindless::InvalidSlot ? 1 : 0;
			}
			// [OHOS-RT PORT] Material AO texture (r.OHOSRT.HitShading.AO); only lit materials with an albedo texture (the AO
			// is sampled with the albedo's UV0).
			FString AODescription;
			const UTexture* AO = (bPickAO && Albedo && !Material->GetShadingModels().IsUnlit())
				? PickAOTexture(*Proxy, *Material, HitShadingLogLevel >= 2 ? &AODescription : nullptr) : nullptr;
			if (AO)
			{
				MaterialGPU.AOSlot = OHOSRTBindless::RegisterTexture(AO->GetResource()->TextureRHI);
				NumWithAO += MaterialGPU.AOSlot != OHOSRTBindless::InvalidSlot ? 1 : 0;
			}
			if (bHasTint)
			{
				MaterialGPU.BaseColor = FVector4f(Tint.R, Tint.G, Tint.B, 1.0f);
			}
			else if (!Albedo)
			{
				const float Fallback = CVarOHOSRTHitShadingFallbackAlbedo.GetValueOnRenderThread();
				MaterialGPU.BaseColor = FVector4f(Fallback, Fallback, Fallback, 1.0f);
			}
			MaterialGPU.Flags |= Material->GetShadingModels().IsUnlit() ? OHOSRTMaterialFlagUnlit : 0u;
			// [OHOS-RT PORT] See-through slot (r.OHOSRT.HitShading.Transparency): opacity into BaseColor.W.
			float SlotOpacity = 1.0f;
			const bool bTransparentSlot = OHOSRTHitShading::GetTransparentSlotOpacity(*Proxy, *Material, SlotOpacity);
			if (bTransparentSlot)
			{
				MaterialGPU.BaseColor.W = FMath::Clamp(SlotOpacity * OpacityScale, 0.0f, 1.0f);
				MaterialGPU.Flags |= OHOSRTMaterialFlagTransparent;
				++NumTransparent;
			}
			else if (bAlphaMask && Albedo && Material->GetBlendMode() == BLEND_Masked)
			{
				// Alpha tested material: the clip value into BaseColor.W, the shader compares the albedo texture's alpha with it.
				MaterialGPU.BaseColor.W = Material->GetOpacityMaskClipValue();
				MaterialGPU.Flags |= OHOSRTMaterialFlagMasked;
			}

			FLinearColor EmissiveColor;
			const UTexture* EmissiveTexture = nullptr;
			if (GetEmissive(*Proxy, *Material, EmissiveColor, EmissiveTexture))
			{
				MaterialGPU.EmissiveColor = FVector4f(EmissiveColor.R, EmissiveColor.G, EmissiveColor.B, 1.0f);
				MaterialGPU.EmissiveSlot = EmissiveTexture ? OHOSRTBindless::RegisterTexture(EmissiveTexture->GetResource()->TextureRHI) : OHOSRTBindless::InvalidSlot;
			}

			if (HitShadingLogLevel >= 2)
			{
				const UMaterialInterface* MaterialInterface = Proxy->GetMaterialInterface();
				const FString MaterialName = MaterialInterface ? MaterialInterface->GetName() : Material->GetFriendlyName();
				if (!LoggedMaterials.Contains(MaterialName))
				{
					LoggedMaterials.Add(MaterialName);
					UE_LOG(LogRenderer, Display, TEXT("[OHOSRT] hit material '%s' (%s): albedo %s slot=%u base colour %s unlit=%d ao %s slot=%u transparent=%d masked=%d opacity=%.3f"), *MaterialName, *Material->GetFriendlyName(),
						Albedo ? *Description : TEXT("<none>"), MaterialGPU.AlbedoSlot, bHasTint ? *TintDescription : TEXT("<none>"), (MaterialGPU.Flags & OHOSRTMaterialFlagUnlit) ? 1 : 0,
						AO ? *AODescription : TEXT("<none>"), MaterialGPU.AOSlot, bTransparentSlot ? 1 : 0, (MaterialGPU.Flags & OHOSRTMaterialFlagMasked) ? 1 : 0, MaterialGPU.BaseColor.W);
				}
			}
		}
		const uint32 MaterialIndex = Materials.Add(MaterialGPU);
		MaterialToIndex.Add(Proxy, MaterialIndex);
		Segment.MaterialIndex = MaterialIndex;
	}
	OHOSRTBindless::EndUpdate();

	if (Materials.Num() == 0)
	{
		Materials.AddDefaulted();
	}

	static uint32 FrameCounter = 0;
	MaterialChangesSinceLog += NumMaterialChanges;
	if (HitShadingLogLevel >= 1 && (FrameCounter++ % 300) == 0)
	{
		UE_LOG(LogRenderer, Display, TEXT("[OHOSRT] hit shading tables: %u SBT segments, %d visible bindings, UV configured %u -> resolved %u (no RHI buffer %u, no device address %u, too small %u), %d materials, %u albedo textures, %u AO textures, %u see-through (opacity scale %.2f)"),
			NumSegments, VisibleBindings.Num(), NumUVConfigured, NumWithStreams, NumUVNoRHI, NumUVNoAddress, NumUVTooSmall, Materials.Num(), NumWithTexture, NumWithAO, NumTransparent, OpacityScale);
		UE_LOG(LogRenderer, Display, TEXT("[OHOSRT] hit shading materials: %llu segments changed material (same geometry) over the last 300 frames (%u this frame), PerMaterialSBT=%d"),
			MaterialChangesSinceLog, NumMaterialChanges, OHOSRTHitShading::UsePerMaterialSBT() ? 1 : 0);
		MaterialChangesSinceLog = 0;
	}

	FRDGBufferRef SegmentBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("OHOSRT.HitSegments"), sizeof(FOHOSRTSegmentGPU), Segments.Num(),
		Segments.GetData(), Segments.Num() * sizeof(FOHOSRTSegmentGPU), ERDGInitialDataFlags::NoCopy);
	FRDGBufferRef MaterialBuffer = CreateStructuredBuffer(GraphBuilder, TEXT("OHOSRT.HitMaterials"), sizeof(FOHOSRTMaterialGPU), Materials.Num(),
		Materials.GetData(), Materials.Num() * sizeof(FOHOSRTMaterialGPU), ERDGInitialDataFlags::NoCopy);

	for (FViewInfo& View : Views)
	{
		View.OHOSRTHitSegmentBuffer = SegmentBuffer;
		View.OHOSRTHitMaterialBuffer = MaterialBuffer;
		View.OHOSRTNumHitSegments = uint32(Segments.Num());
		View.OHOSRTNumHitMaterials = uint32(Materials.Num());
	}
}

bool OHOSRTHitShading::UsePerMaterialSBT()
{
#if PLATFORM_OPENHARMONY
	return !GRHISupportsRayTracingShaders && CVarOHOSRTHitShadingPerMaterialSBT.GetValueOnAnyThread() != 0;
#else
	return false;
#endif
}

bool OHOSRTHitShading::SetupParameters(FRDGBuilder& GraphBuilder, const FScene* Scene, const FViewInfo& View, FOHOSRTHitShadingParameters& OutParameters)
{
	FRDGBufferRef TLASInstanceBuffer = Scene ? Scene->RayTracingScene.GetInstanceBuffer(ERayTracingSceneLayer::Base) : nullptr;
	// (the instance buffer is allocated but never written in a frame whose ray tracing scene is still empty)
	const bool bAvailable = View.OHOSRTHitSegmentBuffer && View.OHOSRTHitMaterialBuffer && TLASInstanceBuffer && TLASInstanceBuffer->HasBeenProduced();

	OutParameters.HitMipBias = CVarOHOSRTHitShadingMipBias.GetValueOnRenderThread();
	OutParameters.bHitEmissive = CVarOHOSRTHitShadingEmissive.GetValueOnRenderThread() != 0 ? 1u : 0u;
	OutParameters.HitEmissiveScale = CVarOHOSRTHitShadingEmissiveScale.GetValueOnRenderThread();
	OutParameters.bHitAO = CVarOHOSRTHitShadingAO.GetValueOnRenderThread() != 0 ? 1u : 0u;
	OutParameters.bHitSbtFromTLAS = CVarOHOSRTHitShadingSbtFromTLAS.GetValueOnRenderThread() != 0 ? 1u : 0u;
	OutParameters.FallbackAlbedo = FMath::Clamp(CVarOHOSRTHitShadingFallbackAlbedo.GetValueOnRenderThread(), 0.0f, 1.0f);
	OutParameters.OHOSRTMaterialSampler = GetHitMaterialSampler(CVarOHOSRTHitShadingAnisotropy.GetValueOnRenderThread());

	if (bAvailable)
	{
		OutParameters.OHOSRTSegments = GraphBuilder.CreateSRV(View.OHOSRTHitSegmentBuffer);
		OutParameters.OHOSRTMaterials = GraphBuilder.CreateSRV(View.OHOSRTHitMaterialBuffer);
		OutParameters.TLASInstances = GraphBuilder.CreateSRV(TLASInstanceBuffer);
		OutParameters.OHOSRTNumSegments = View.OHOSRTNumHitSegments;
		OutParameters.OHOSRTNumMaterials = View.OHOSRTNumHitMaterials;
		OutParameters.NumTLASInstances = TLASInstanceBuffer->Desc.NumElements;
	}
	else
	{
		// Nothing is read with the counts at zero; the SRVs only have to be valid.
		OutParameters.OHOSRTSegments = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FOHOSRTSegmentGPU)));
		OutParameters.OHOSRTMaterials = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, sizeof(FOHOSRTMaterialGPU)));
		OutParameters.TLASInstances = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultStructuredBuffer(GraphBuilder, 64u));
		OutParameters.OHOSRTNumSegments = 0;
		OutParameters.OHOSRTNumMaterials = 0;
		OutParameters.NumTLASInstances = 0;
	}
	return bAvailable;
}

#else // !RHI_RAYTRACING

bool OHOSRTHitShading::UsePerMaterialSBT() { return false; }
bool OHOSRTHitShading::GetTransparentSlotOpacity(const FMaterialRenderProxy&, const FMaterial&, float&) { return false; }

#endif // RHI_RAYTRACING
