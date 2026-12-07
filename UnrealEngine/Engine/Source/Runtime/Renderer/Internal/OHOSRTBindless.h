// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] Renderer-side access to the Vulkan RHI's set-1 bindless table.

#pragma once

#include "CoreMinimal.h"
#include "RHIFwd.h"
#include "RenderGraphFwd.h"

class FViewInfo;
struct FSceneTextures;

/**
 * Vulkan-free access to the Vulkan RHI's per-shader set-1 bindless table (FVulkanOHOSRTBindlessTable), the scheme of the
 * UE 4.26 OHOSRT port. A compute shader declares
 *     [[vk::binding(0, 1)]] ByteAddressBuffer OHOSRTBindlessBuffers[];
 *     [[vk::binding(1, 1)]] Texture2D         OHOSRTBindlessTextures[];
 * and indexes them (always through NonUniformResourceIndex) with slots returned here. Rendering thread only.
 * Per update: BeginUpdate(); Register*() every resource still in use; EndUpdate(). Unregistered slots retire after a
 * safety delay of 8 updates. Only available with the Vulkan RHI on OpenHarmony.
 *
 * In the UE 5.7 port this namespace lives in the OpenHarmonyXEngine module; this fork has no XEG module, so the
 * renderer hosts it.
 */
namespace OHOSRTBindless
{
	static constexpr uint32 InvalidSlot = 0xFFFFFFFFu;

	RENDERER_API bool IsAvailable();
	RENDERER_API void BeginUpdate();
	RENDERER_API uint32 RegisterBuffer(FRHIBuffer* Buffer, uint32 ByteOffset = 0, uint32 ByteSize = 0);
	RENDERER_API uint32 RegisterTexture(FRHITexture* Texture);
	RENDERER_API void EndUpdate();

	/** Vulkan device address of a buffer for vk::RawBufferLoad in shaders (all buffers have it with ray tracing on). 0 if unavailable. Any thread. */
	RENDERER_API uint64 GetBufferDeviceAddress(FRHIBuffer* Buffer);

	/**
	 * r.OHOSRT.BindlessTest 1: end-to-end test of the table (see OHOSRTBindlessTest.usf). Overwrites the scene colour of
	 * every view: top half green where a buffer read through the table matches the uploaded pattern (red otherwise),
	 * bottom half a white and a black texture sampled through the table, magenta when a slot failed to register.
	 * Does nothing when the test is off or the table is unavailable.
	 */
	void AddSelfTestPasses(FRDGBuilder& GraphBuilder, TConstArrayView<FViewInfo> Views, const FSceneTextures& SceneTextures);
}
