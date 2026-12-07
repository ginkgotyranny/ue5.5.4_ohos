// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] Shading ray query hits from mesh data on platforms without hit shaders (OpenHarmony Vulkan).

#pragma once

#include "CoreMinimal.h"
#include "RenderGraphFwd.h"
#include "ShaderParameterMacros.h"

class FScene;
class FViewInfo;
class FSceneViewFamily;
class FMaterialRenderProxy;
class FMaterial;
class FRayTracingShaderBindingData;

/**
 * Inline ray tracing has no hit shaders, so a ray query returns only where it hit (instance, geometry segment,
 * triangle, barycentrics), never a material. This is the UE 5.7.2 port's answer, brought over as is:
 *
 *  - every cached / dynamic ray tracing mesh command records the UV0 and TangentZ vertex streams of its mesh and its
 *    material render proxy (OHOSRTSetupMeshCommandHitShadingData, RayTracingMaterialHitShaders.h);
 *  - once per frame SetupHitShadingData turns the visible SBT bindings into two structured buffers: one record per SBT
 *    geometry segment (device addresses of the two streams, their layout, a material index) and one record per material
 *    (base colour, slots of its albedo / AO / emissive textures in the set-1 bindless table, see OHOSRTBindless.h);
 *  - a compute shader that includes /Engine/Private/RayTracing/OHOSRTHitShading.ush calls OHOSRTGetHitSurface to get
 *    position, normals, UV, albedo and emissive of a hit. Its pipeline gets the bindless table bound automatically.
 *
 * The material data is a heuristic (the texture and the vector parameter that look most like a base colour), not an
 * evaluation of the material graph.
 */

// FRayTracingMeshCommand::OHOSRTVertexConfig bits (mirrored as OHOSRT_VTX_* in OHOSRTHitShading.ush).
namespace OHOSRTVertexConfig
{
	static constexpr uint32 HasTexCoords    = 1u << 0;
	static constexpr uint32 TexCoordFloat32 = 1u << 1;
	static constexpr uint32 Tangent16Bit    = 1u << 2;
	static constexpr uint32 HasTangents     = 1u << 3;
	static constexpr uint32 TexCoordStrideShift = 8;  // 8 bits, bytes per vertex of the UV stream
	static constexpr uint32 TangentStrideShift  = 16; // 8 bits, bytes per vertex of the tangent stream
}

/** Parameters of OHOSRTHitShading.ush. Include with SHADER_PARAMETER_STRUCT_INCLUDE and fill with SetupParameters. */
BEGIN_SHADER_PARAMETER_STRUCT(FOHOSRTHitShadingParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FOHOSRTSegment>, OHOSRTSegments)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FOHOSRTMaterial>, OHOSRTMaterials)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FOHOSRTInstanceDesc>, TLASInstances)
	SHADER_PARAMETER(uint32, OHOSRTNumSegments)
	SHADER_PARAMETER(uint32, OHOSRTNumMaterials)
	SHADER_PARAMETER(uint32, NumTLASInstances)
	SHADER_PARAMETER(float, HitMipBias)
	SHADER_PARAMETER(uint32, bHitEmissive)
	SHADER_PARAMETER(float, HitEmissiveScale)
	SHADER_PARAMETER(uint32, bHitAO)
	SHADER_PARAMETER(uint32, bHitSbtFromTLAS)
	SHADER_PARAMETER(float, FallbackAlbedo)
	SHADER_PARAMETER_SAMPLER(SamplerState, OHOSRTMaterialSampler)
END_SHADER_PARAMETER_STRUCT()

namespace OHOSRTHitShading
{
	/**
	 * True when a pass of this frame shades ray query hits from mesh data, so the tables have to be built
	 * (r.OHOSRT.HitShading 1). Defined next to the passes that use the tables (LumenReferenceGather.cpp).
	 */
	bool IsRequested(const FSceneViewFamily& ViewFamily);

	/**
	 * OpenHarmony only (r.OHOSRT.HitShading.PerMaterialSBT): cached ray tracing mesh commands fold their material into the
	 * hash that deduplicates SBT allocations, so primitives sharing a mesh but not its materials keep separate SBT segments.
	 */
	bool UsePerMaterialSBT();

	/**
	 * True + the material's opacity parameter when the material is a see-through slot, i.e. Masked blend mode with a
	 * scalar parameter named DitherOpacity (convention of the 5.7.2 port's demo). Everything else counts as opaque.
	 */
	bool GetTransparentSlotOpacity(const FMaterialRenderProxy& Proxy, const FMaterial& Material, float& OutOpacity);

	/**
	 * Builds the per-SBT-segment vertex stream records and the material table, registers the material textures in the
	 * set-1 bindless table and stores the buffers on every view. No-op unless the tables are wanted this frame and the
	 * platform has the bindless table. Called once per frame after the visible SBT bindings are gathered.
	 */
	void SetupHitShadingData(FRDGBuilder& GraphBuilder, FScene& Scene, TArrayView<FViewInfo> Views, TConstArrayView<FRayTracingShaderBindingData> VisibleBindings);

	/**
	 * Fills the parameters of OHOSRTHitShading.ush for a view. Returns false when the tables are not available this frame;
	 * the parameters are then valid but empty (every hit comes back with State 0).
	 */
	bool SetupParameters(FRDGBuilder& GraphBuilder, const FScene* Scene, const FViewInfo& View, FOHOSRTHitShadingParameters& OutParameters);
}
