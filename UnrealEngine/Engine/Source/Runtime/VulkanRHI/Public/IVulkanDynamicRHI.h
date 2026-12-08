// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "RHI.h"
#include "VulkanThirdParty.h"

struct FVulkanRHIAllocationInfo
{
	VkDeviceMemory Handle{};
	uint64 Offset{};
	uint64 Size{};
};

struct FVulkanRHIImageViewInfo
{
	VkImageView ImageView;
	VkImage Image;
	VkImageSubresourceRange SubresourceRange;
	VkFormat Format;
	uint32 Width;
	uint32 Height;
	uint32 Depth;
	ETextureCreateFlags UEFlags;
};

struct FVulkanRHIExternalImageDeleteCallbackInfo
{
	void* UserData;
	void (*Function)(void* UserData);
};

struct IVulkanDynamicRHI : public FDynamicRHI
{
	virtual ERHIInterfaceType GetInterfaceType() const override { return ERHIInterfaceType::Vulkan; }

	virtual uint32           RHIGetVulkanVersion() const = 0;
	virtual VkInstance       RHIGetVkInstance() const = 0;
	virtual VkDevice         RHIGetVkDevice() const = 0;
	virtual const uint8*     RHIGetVulkanDeviceUUID() const = 0;
	virtual VkPhysicalDevice RHIGetVkPhysicalDevice() const = 0;
	virtual const VkAllocationCallbacks* RHIGetVkAllocationCallbacks() = 0;

	virtual VkQueue          RHIGetGraphicsVkQueue() const = 0;
	virtual uint32           RHIGetGraphicsQueueIndex() const = 0;
	virtual uint32           RHIGetGraphicsQueueFamilyIndex() const = 0;

	virtual VkCommandBuffer  RHIGetActiveVkCommandBuffer() = 0;

	virtual uint64           RHIGetGraphicsAdapterLUID(VkPhysicalDevice InPhysicalDevice) const = 0;
	virtual bool             RHIDoesAdapterMatchDevice(const void* InAdapterId) const = 0;
	virtual void*            RHIGetVkDeviceProcAddr(const char* InName) const = 0;
	virtual void*            RHIGetVkInstanceProcAddr(const char* InName) const = 0;
	virtual VkFormat         RHIGetSwapChainVkFormat(EPixelFormat InFormat) const = 0;
	virtual bool             RHISupportsEXTFragmentDensityMap2() const = 0;

	virtual TArray<VkExtensionProperties> RHIGetAllInstanceExtensions() const = 0;
	virtual TArray<VkExtensionProperties> RHIGetAllDeviceExtensions(VkPhysicalDevice InPhysicalDevice) const = 0;
	virtual TArray<FAnsiString> RHIGetLoadedDeviceExtensions() const = 0;

	virtual FTextureRHIRef   RHICreateTexture2DFromResource(EPixelFormat Format, uint32 SizeX, uint32 SizeY, uint32 NumMips, uint32 NumSamples, VkImage Resource, ETextureCreateFlags Flags, const FClearValueBinding& ClearValueBinding = FClearValueBinding::Transparent, const FVulkanRHIExternalImageDeleteCallbackInfo& ExternalImageDeleteCallbackInfo = {}) = 0;
#if PLATFORM_ANDROID
	virtual FTextureRHIRef   RHICreateTexture2DFromAndroidHardwareBuffer(AHardwareBuffer* HardwareBuffer) = 0;
#endif
	virtual FTextureRHIRef   RHICreateTexture2DArrayFromResource(EPixelFormat Format, uint32 SizeX, uint32 SizeY, uint32 ArraySize, uint32 NumMips, uint32 NumSamples, VkImage Resource, ETextureCreateFlags Flags, const FClearValueBinding& ClearValueBinding = FClearValueBinding::Transparent) = 0;
	virtual FTextureRHIRef   RHICreateTextureCubeFromResource(EPixelFormat Format, uint32 Size, bool bArray, uint32 ArraySize, uint32 NumMips, VkImage Resource, ETextureCreateFlags Flags, const FClearValueBinding& ClearValueBinding = FClearValueBinding::Transparent) = 0;

	virtual VkImage                  RHIGetVkImage(FRHITexture* InTexture) const = 0;
	virtual VkFormat                 RHIGetViewVkFormat(FRHITexture* InTexture) const = 0;
	virtual FVulkanRHIAllocationInfo RHIGetAllocationInfo(FRHITexture* InTexture) const = 0;
	virtual FVulkanRHIImageViewInfo  RHIGetImageViewInfo(FRHITexture* InTexture) const = 0;
	virtual FVulkanRHIAllocationInfo RHIGetAllocationInfo(FRHIBuffer* InBuffer) const = 0;

	virtual void           RHISetImageLayout(VkImage Image, VkImageLayout OldLayout, VkImageLayout NewLayout, const VkImageSubresourceRange& SubresourceRange) = 0;
	virtual void           RHISetUploadImageLayout(VkImage Image, VkImageLayout OldLayout, VkImageLayout NewLayout, const VkImageSubresourceRange& SubresourceRange) = 0;

	virtual void           RHIFinishExternalComputeWork(VkCommandBuffer InCommandBuffer) = 0;
	virtual void           RHIRegisterWork(uint32 NumPrimitives) = 0;
	virtual void           RHISubmitUploadCommandBuffer() = 0;

	virtual void           RHIVerifyResult(VkResult Result, const ANSICHAR* VkFuntion, const ANSICHAR* Filename, uint32 Line) = 0;

	// [OHOS-RT PORT] Set-1 bindless table (rendering thread). Register* return the slot to index
	// OHOSRTBindlessBuffers[] / OHOSRTBindlessTextures[] with, or 0xFFFFFFFF. Per update: Begin, Register*, End.
	virtual bool   RHIOHOSRTBindlessIsAvailable() const = 0;
	virtual void   RHIOHOSRTBindlessBeginUpdate() = 0;
	virtual uint32 RHIOHOSRTBindlessRegisterBuffer(FRHIBuffer* Buffer, uint32 ByteOffset, uint32 ByteSize) = 0; // ByteSize 0 = rest of the buffer
	virtual uint32 RHIOHOSRTBindlessRegisterTexture(FRHITexture* Texture) = 0;
	virtual void   RHIOHOSRTBindlessEndUpdate() = 0;
	// Vulkan device address of a buffer (every buffer carries SHADER_DEVICE_ADDRESS usage when ray tracing is enabled); 0 if unknown.
	virtual uint64 RHIOHOSRTGetBufferDeviceAddress(FRHIBuffer* Buffer) const = 0;

	// [OHOS-RT PORT] Everything an external Vulkan library (Huawei XEngine Kit) needs to use a UE texture inside an RDG pass:
	// the image, the default view, a depth-aspect-only view (= the default view for colour textures), the full aspect mask
	// and the image layout this RHI uses for the given access (what RDG left the texture in).
	struct FOHOSRTImageBridgeInfo
	{
		VkImage            Image = VK_NULL_HANDLE;
		VkImageView        View = VK_NULL_HANDLE;
		VkImageView        DepthOnlyView = VK_NULL_HANDLE;
		VkImageAspectFlags AspectMask = 0;
		VkImageLayout      Layout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkFormat           ViewFormat = VK_FORMAT_UNDEFINED;
		uint32             NumMips = 1;
		uint32             NumLayers = 1;
	};
	virtual bool RHIOHOSRTGetImageBridgeInfo(FRHITexture* Texture, ERHIAccess Access, FOHOSRTImageBridgeInfo& OutInfo) const = 0;

	// [OHOS-RT PORT] Like RHIFinishExternalComputeWork, and also forgets the pipeline, viewport, scissor and stencil reference
	// cached on the command buffer: an external library may have bound pipelines and set dynamic state.
	virtual void RHIFinishExternalWork(VkCommandBuffer InCommandBuffer) = 0;

	// [OHOS-RT PORT] Records a layout transition of the whole texture into the command buffer, after all earlier commands and
	// before all later ones (an external library may expect other layouts than the ones RDG left). UE's layout tracking is
	// not told: the caller must transition back to the layout UE expects before handing the command buffer back.
	virtual void RHIOHOSRTImageLayoutBarrier(VkCommandBuffer InCommandBuffer, FRHITexture* Texture, VkImageLayout OldLayout, VkImageLayout NewLayout) = 0;

	static VULKANRHI_API void AddEnabledInstanceExtensionsAndLayers(TArrayView<const ANSICHAR* const> InInstanceExtensions, TArrayView<const ANSICHAR* const> InInstanceLayers);
	static VULKANRHI_API void AddEnabledDeviceExtensionsAndLayers(TArrayView<const ANSICHAR* const> InDeviceExtensions, TArrayView<const ANSICHAR* const> InDeviceLayers);
};

inline IVulkanDynamicRHI* GetIVulkanDynamicRHI()
{
	checkf(GDynamicRHI, TEXT("Tried to fetch RHI too early"));
	check(GDynamicRHI->GetInterfaceType() == ERHIInterfaceType::Vulkan);
	return GetDynamicRHI<IVulkanDynamicRHI>();
}

#define VERIFYVULKANRESULT_EXTERNAL(VkFunction) { const VkResult ScopedResult = VkFunction; if (ScopedResult != VK_SUCCESS) { GetIVulkanDynamicRHI()->RHIVerifyResult(ScopedResult, #VkFunction, __FILE__, __LINE__); }}
