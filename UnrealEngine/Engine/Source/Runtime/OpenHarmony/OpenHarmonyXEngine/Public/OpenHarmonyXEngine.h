// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] Vulkan-type-free entry points for the neural network global illumination (NNGI) of Huawei XEngine Kit
// (extension XEG_rtgi, xeg_vulkan_rtgi.h, HarmonyOS 6.0 / API 20).
//
// The SDK contract, in short (see xeg_vulkan_rtgi.h): HMS_XEG_CreateRTGI(XEG_NNGICreateInfo) makes a handle for given
// training / inference input / inference output sizes; every HMS_XEG_CmdRenderRTGI(XEG_NNGIDescription) trains the network
// with the training images (position, normal, base colour and GI radiance of path traced samples, seen through a training
// camera) and infers an indirect illumination image for the inference camera from its G-buffer (depth, normal, base
// colour); HMS_XEG_CmdSetSynchronization makes the commands recorded after it wait until that image is written.
//
// Cmd* functions record into the active Vulkan command buffer of the immediate context, so they must run on the RHI thread
// inside RHICmdList.EnqueueLambda(...) of an RDG pass that executes on the immediate command list (ERDGPassFlags::
// NeverParallel) and that declared the textures with RDG_TEXTURE_ACCESS: SRVCompute for the inputs, UAVCompute for the output.

#pragma once

#include "CoreMinimal.h"

class FRHITexture;

namespace XEngineNNGI
{
	struct FRenderArgs
	{
		// Inference (the frame's camera), all InferenceInputSize except the output.
		FRHITexture* InferenceDepth = nullptr;      // depth-stencil format, device Z of the G-buffer; its depth-aspect view is used
		FRHITexture* InferenceNormal = nullptr;     // rgb = world normal
		FRHITexture* InferenceBaseColor = nullptr;  // rgb = base colour, a = metallic (the SDK says the alpha is ignored)
		FRHITexture* InferenceOutput = nullptr;     // InferenceOutputSize, rgb = indirect illumination, written by XEG

		// Training (path traced samples), all TrainingSize.
		FRHITexture* TrainingPosition = nullptr;    // xyz = world position in XEG's units, inside the scene AABB (outside: GPU fault)
		FRHITexture* TrainingNormal = nullptr;      // xyz = world normal
		FRHITexture* TrainingBaseColor = nullptr;   // rgb = base colour
		FRHITexture* TrainingGI = nullptr;          // rgb = what XEG learns; it returns inference base colour / PI times it

		// Already packed with PackMatrix.
		float InferenceView[16] = {};
		float InferenceProjection[16] = {};
		float TrainingView[16] = {};
		float TrainingProjection[16] = {};

		float SceneAabbMin[3] = {};                 // XEG's units, like the positions
		float SceneAabbMax[3] = {};
		float SpatialScaleFactor = 0.0f;            // positions are multiplied by it: 1 / scene diagonal (0 collapses every position)

		FIntPoint TrainingSize = FIntPoint::ZeroValue;
		FIntPoint InferenceInputSize = FIntPoint::ZeroValue;
		FIntPoint InferenceOutputSize = FIntPoint::ZeroValue;
		int32 Quality = 0;                          // XEG_RTGIQualityMode: 0 quality, 1 balanced, 2 performance

		// the depth image is moved for the call and back after it to 1: SHADER_READ_ONLY_OPTIMAL (what XEG's VisibleMask assumes),
		// 2: DEPTH_STENCIL_READ_ONLY_OPTIMAL (Huawei's NNGI sample); 0: left as it is
		int32 DepthLayoutMode = 0;
	};

	/** The XEG code was compiled in (OpenHarmony with the HMS SDK). */
	OPENHARMONYXENGINE_API bool IsCompiledIn();

	/** The device advertises XEG_rtgi. Probed once the Vulkan device exists, then cached. Any thread. */
	OPENHARMONYXENGINE_API bool IsAvailable();

	/** Records HMS_XEG_CmdRenderRTGI; (re)creates the handle when a size or the quality changed. RHI thread, see above. */
	OPENHARMONYXENGINE_API bool CmdRender(const FRenderArgs& Args);

	/** Records HMS_XEG_CmdSetSynchronization for the handle of the last CmdRender. RHI thread, see above. */
	OPENHARMONYXENGINE_API bool CmdSynchronize();

	/** Destroys the handles. RHI thread, after the GPU went idle. */
	OPENHARMONYXENGINE_API void ReleaseHandles_RHIThread();

	/**
	 * Packs a matrix for the float[16] fields of XEG_NNGIDescription.
	 * Layout 0: the FMatrix memory as is (Out[r * 4 + c] = M[r][c]). XEG reads the array as a column-major matrix applied to
	 *           column vectors, which is then the transpose of M, i.e. the same transform as UE's row-vector "v * M".
	 *           Final state of the UE 4.26 OHOSRT kit (r.ohosrt.gi.nngi.columnmajor 0) and what the XEG reflection API needs.
	 * Layout 1: written column by column (Out[c * 4 + r] = M[r][c]); the kit's first version and the 5.5.4 SmartGI3 patch.
	 */
	OPENHARMONYXENGINE_API void PackMatrix(const FMatrix44f& M, int32 Layout, float Out[16]);
}
