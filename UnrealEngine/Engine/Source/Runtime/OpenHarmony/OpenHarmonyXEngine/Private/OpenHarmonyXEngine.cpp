// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] See OpenHarmonyXEngine.h.

#include "OpenHarmonyXEngine.h"
#include "Modules/ModuleManager.h"
#include "Misc/CoreDelegates.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "RHIResources.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogXEngineNNGI, Log, All);

void XEngineNNGI::PackMatrix(const FMatrix44f& M, int32 Layout, float Out[16])
{
	for (int32 Row = 0; Row < 4; ++Row)
	{
		for (int32 Column = 0; Column < 4; ++Column)
		{
			Out[Layout == 1 ? (Column * 4 + Row) : (Row * 4 + Column)] = M.M[Row][Column];
		}
	}
}

class FOpenHarmonyXEngineModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		PreExitHandle = FCoreDelegates::OnEnginePreExit.AddStatic(&FOpenHarmonyXEngineModule::ReleaseAtExit);
	}

	virtual void ShutdownModule() override
	{
		FCoreDelegates::OnEnginePreExit.Remove(PreExitHandle);
	}

private:
	// XEG handles own Vulkan objects: destroy them while the device is alive and after the GPU went idle.
	static void ReleaseAtExit()
	{
		if (!GIsRHIInitialized || !XEngineNNGI::IsCompiledIn())
		{
			return;
		}
		ENQUEUE_RENDER_COMMAND(XEGNNGIReleaseAtExit)([](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.BlockUntilGPUIdle();
			RHICmdList.EnqueueLambda(TEXT("XEGNNGIReleaseAtExit"), [](FRHICommandListBase&)
			{
				XEngineNNGI::ReleaseHandles_RHIThread();
			});
			RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);
		});
		FlushRenderingCommands();
	}

	FDelegateHandle PreExitHandle;
};

IMPLEMENT_MODULE(FOpenHarmonyXEngineModule, OpenHarmonyXEngine);

#if OHOS_WITH_XENGINE_RTGI

#include "IVulkanDynamicRHI.h"

// The SDK marks the RTGI entry points available from API 20; this engine is built against an older API level and the
// caller checks the XEG_rtgi extension at run time (what the SDK asks for) before using them.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability"
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#pragma clang diagnostic ignored "-Wtautological-pointer-compare"
#pragma clang diagnostic ignored "-Wpointer-bool-conversion"
#endif

#include <xengine/xeg_extension_defs.h>
#include <xengine/xeg_vulkan_common.h>
#include <xengine/xeg_vulkan_extension.h>
#include <xengine/xeg_vulkan_rtgi.h>

namespace
{
	// -1 = not probed yet, 0 = no, 1 = yes.
	std::atomic<int32> GAvailable { -1 };

	struct FHandleKey
	{
		FIntPoint TrainingSize = FIntPoint::ZeroValue;
		FIntPoint InferenceInputSize = FIntPoint::ZeroValue;
		FIntPoint InferenceOutputSize = FIntPoint::ZeroValue;
		int32 Quality = -1;

		bool operator==(const FHandleKey& Other) const
		{
			return TrainingSize == Other.TrainingSize && InferenceInputSize == Other.InferenceInputSize
				&& InferenceOutputSize == Other.InferenceOutputSize && Quality == Other.Quality;
		}
	};

	// RHI thread only.
	XEG_RTGI GHandle = VK_NULL_HANDLE;
	FHandleKey GHandleKey;
	uint64 GRenderCount = 0;
	// A replaced handle may still be referenced by command buffers in flight: destroyed this many renders later.
	constexpr uint64 RetireDelay = 8;
	TArray<TPair<XEG_RTGI, uint64>> GRetiredHandles;
	bool GLoggedImages = false;
	bool GLoggedFirstRender = false;
	bool GLoggedFirstSync = false;
	uint32 GRenderFailures = 0;

	const TCHAR* LayoutName(VkImageLayout Layout)
	{
		switch (Layout)
		{
		case VK_IMAGE_LAYOUT_UNDEFINED: return TEXT("UNDEFINED");
		case VK_IMAGE_LAYOUT_GENERAL: return TEXT("GENERAL");
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return TEXT("COLOR_ATTACHMENT");
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return TEXT("DEPTH_STENCIL_ATTACHMENT");
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return TEXT("DEPTH_STENCIL_READ_ONLY");
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return TEXT("SHADER_READ_ONLY");
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return TEXT("TRANSFER_SRC");
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return TEXT("TRANSFER_DST");
		case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL: return TEXT("DEPTH_READ_ONLY_STENCIL_ATTACHMENT");
		case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL: return TEXT("DEPTH_ATTACHMENT_STENCIL_READ_ONLY");
		case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL: return TEXT("DEPTH_READ_ONLY");
		case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL: return TEXT("STENCIL_READ_ONLY");
		case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL: return TEXT("READ_ONLY");
		case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL: return TEXT("ATTACHMENT");
		default: return TEXT("OTHER");
		}
	}

	void Probe()
	{
		if (GAvailable.load() >= 0)
		{
			return;
		}
		if (!GDynamicRHI || GDynamicRHI->GetInterfaceType() != ERHIInterfaceType::Vulkan)
		{
			return; // not cached: probe again later
		}
		const VkPhysicalDevice PhysicalDevice = GetIVulkanDynamicRHI()->RHIGetVkPhysicalDevice();
		if (PhysicalDevice == VK_NULL_HANDLE)
		{
			return;
		}

		// Clang makes the entry points the SDK marks as introduced after the build's API level weak references, which
		// are null on an older system (RTGI: API 20).
		if (HMS_XEG_EnumerateDeviceExtensionProperties == nullptr || HMS_XEG_CreateRTGI == nullptr || HMS_XEG_DestroyRTGI == nullptr
			|| HMS_XEG_CmdRenderRTGI == nullptr || HMS_XEG_CmdSetSynchronization == nullptr)
		{
			UE_LOG(LogXEngineNNGI, Warning, TEXT("[XEG] NNGI unavailable: the system's libxengine.so lacks the RTGI entry points (API 20)"));
			GAvailable.store(0);
			return;
		}

		uint32_t Count = 0;
		const VkResult CountResult = HMS_XEG_EnumerateDeviceExtensionProperties(PhysicalDevice, &Count, nullptr);
		TArray<XEG_ExtensionProperties> Properties;
		Properties.SetNumZeroed((int32)Count);
		const VkResult ListResult = Count > 0 ? HMS_XEG_EnumerateDeviceExtensionProperties(PhysicalDevice, &Count, Properties.GetData()) : CountResult;

		bool bRTGI = false;
		uint32 RTGIVersion = 0;
		FString Names;
		for (uint32 Index = 0; Index < Count && Index < (uint32)Properties.Num(); ++Index)
		{
			Names += FString::Printf(TEXT("%s%s(v%u)"), Index ? TEXT(" ") : TEXT(""), ANSI_TO_TCHAR(Properties[Index].extensionName), Properties[Index].version);
			if (FCStringAnsi::Strcmp(Properties[Index].extensionName, XEG_RTGI_EXTENSION_NAME) == 0)
			{
				bRTGI = true;
				RTGIVersion = Properties[Index].version;
			}
		}
		UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] %u extensions (results %d/%d): %s"), Count, (int32)CountResult, (int32)ListResult, *Names);
		if (bRTGI)
		{
			UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] NNGI available: %s v%u"), ANSI_TO_TCHAR(XEG_RTGI_EXTENSION_NAME), RTGIVersion);
		}
		else
		{
			UE_LOG(LogXEngineNNGI, Warning, TEXT("[XEG] NNGI unavailable: %s not advertised"), ANSI_TO_TCHAR(XEG_RTGI_EXTENSION_NAME));
		}
		GAvailable.store(bRTGI ? 1 : 0);
	}

	void DestroyRetired(bool bAll)
	{
		for (int32 Index = GRetiredHandles.Num() - 1; Index >= 0; --Index)
		{
			if (bAll || GRetiredHandles[Index].Value + RetireDelay <= GRenderCount)
			{
				HMS_XEG_DestroyRTGI(GRetiredHandles[Index].Key);
				GRetiredHandles.RemoveAtSwap(Index);
			}
		}
	}

	bool EnsureHandle(VkDevice Device, const XEngineNNGI::FRenderArgs& Args)
	{
		FHandleKey Key;
		Key.TrainingSize = Args.TrainingSize;
		Key.InferenceInputSize = Args.InferenceInputSize;
		Key.InferenceOutputSize = Args.InferenceOutputSize;
		Key.Quality = FMath::Clamp(Args.Quality, 0, 2);
		if (GHandle != VK_NULL_HANDLE && GHandleKey == Key)
		{
			return true;
		}
		if (GHandle != VK_NULL_HANDLE)
		{
			GRetiredHandles.Add(TPair<XEG_RTGI, uint64>(GHandle, GRenderCount));
			GHandle = VK_NULL_HANDLE;
		}

		XEG_NNGICreateInfo CreateInfo;
		FMemory::Memzero(CreateInfo);
		CreateInfo.sType = XEG_STRUCTURE_TYPE_NNGI_CREATE_INFO;
		CreateInfo.pNext = nullptr;
		CreateInfo.qualityMode = (XEG_RTGIQualityMode)Key.Quality;
		CreateInfo.inferenceInputSize = { (uint32_t)Key.InferenceInputSize.X, (uint32_t)Key.InferenceInputSize.Y };
		CreateInfo.inferenceOutputSize = { (uint32_t)Key.InferenceOutputSize.X, (uint32_t)Key.InferenceOutputSize.Y };
		CreateInfo.trainingSize = { (uint32_t)Key.TrainingSize.X, (uint32_t)Key.TrainingSize.Y };

		XEG_RTGI Handle = VK_NULL_HANDLE;
		const VkResult Result = HMS_XEG_CreateRTGI(Device, &CreateInfo, &Handle);
		if (Result != VK_SUCCESS || Handle == VK_NULL_HANDLE)
		{
			static uint32 Failures = 0;
			if (Failures++ < 5)
			{
				UE_LOG(LogXEngineNNGI, Warning, TEXT("[XEG] HMS_XEG_CreateRTGI failed: VkResult=%d (training %dx%d, inference %dx%d -> %dx%d, quality %d)"),
					(int32)Result, Key.TrainingSize.X, Key.TrainingSize.Y, Key.InferenceInputSize.X, Key.InferenceInputSize.Y,
					Key.InferenceOutputSize.X, Key.InferenceOutputSize.Y, Key.Quality);
			}
			return false;
		}
		GHandle = Handle;
		GHandleKey = Key;
		UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] NNGI handle created: training %dx%d, inference %dx%d -> %dx%d, quality %d"),
			Key.TrainingSize.X, Key.TrainingSize.Y, Key.InferenceInputSize.X, Key.InferenceInputSize.Y,
			Key.InferenceOutputSize.X, Key.InferenceOutputSize.Y, Key.Quality);
		return true;
	}
}

bool XEngineNNGI::IsCompiledIn()
{
	return true;
}

bool XEngineNNGI::IsAvailable()
{
	Probe();
	return GAvailable.load() == 1;
}

bool XEngineNNGI::CmdRender(const FRenderArgs& Args)
{
	if (!IsAvailable())
	{
		return false;
	}
	IVulkanDynamicRHI* VulkanRHI = GetIVulkanDynamicRHI();
	const VkCommandBuffer CommandBuffer = VulkanRHI->RHIGetActiveVkCommandBuffer();
	const VkDevice Device = VulkanRHI->RHIGetVkDevice();
	if (CommandBuffer == VK_NULL_HANDLE || Device == VK_NULL_HANDLE)
	{
		return false;
	}

	struct FBinding
	{
		const TCHAR* Name;
		FRHITexture* Texture;
		ERHIAccess Access;
		bool bDepth;
	};
	const FBinding Bindings[8] =
	{
		{ TEXT("InferenceDepth"), Args.InferenceDepth, ERHIAccess::SRVCompute, true },
		{ TEXT("InferenceNormal"), Args.InferenceNormal, ERHIAccess::SRVCompute, false },
		{ TEXT("InferenceBaseColor"), Args.InferenceBaseColor, ERHIAccess::SRVCompute, false },
		{ TEXT("InferenceOutput"), Args.InferenceOutput, ERHIAccess::UAVCompute, false },
		{ TEXT("TrainingPosition"), Args.TrainingPosition, ERHIAccess::SRVCompute, false },
		{ TEXT("TrainingNormal"), Args.TrainingNormal, ERHIAccess::SRVCompute, false },
		{ TEXT("TrainingBaseColor"), Args.TrainingBaseColor, ERHIAccess::SRVCompute, false },
		{ TEXT("TrainingGI"), Args.TrainingGI, ERHIAccess::SRVCompute, false },
	};
	VkImageView Views[8] = {};
	VkImageLayout Layouts[8] = {};
	for (int32 Index = 0; Index < 8; ++Index)
	{
		IVulkanDynamicRHI::FOHOSRTImageBridgeInfo Info;
		if (!Bindings[Index].Texture || !VulkanRHI->RHIOHOSRTGetImageBridgeInfo(Bindings[Index].Texture, Bindings[Index].Access, Info))
		{
			UE_LOG(LogXEngineNNGI, Warning, TEXT("[XEG] NNGI: no image for %s"), Bindings[Index].Name);
			return false;
		}
		Views[Index] = Bindings[Index].bDepth ? Info.DepthOnlyView : Info.View;
		Layouts[Index] = Info.Layout;
		if (!GLoggedImages)
		{
			const FIntVector Size = Bindings[Index].Texture->GetSizeXYZ();
			UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] NNGI image %s: %dx%d VkFormat=%d aspect=0x%x layout=%s view=%p"),
				Bindings[Index].Name, Size.X, Size.Y, (int32)Info.ViewFormat, (uint32)Info.AspectMask, LayoutName(Info.Layout), (void*)Views[Index]);
		}
	}
	GLoggedImages = true;

	++GRenderCount;
	DestroyRetired(false);
	if (!EnsureHandle(Device, Args))
	{
		return false;
	}

	XEG_NNGIDescription Description;
	FMemory::Memzero(Description);
	Description.sType = XEG_STRUCTURE_TYPE_NNGI_DESCRIPTION;
	Description.pNext = nullptr;
	FMemory::Memcpy(Description.inferenceCameraViewMatrix, Args.InferenceView, sizeof(Description.inferenceCameraViewMatrix));
	FMemory::Memcpy(Description.inferenceCameraProjectionMatrix, Args.InferenceProjection, sizeof(Description.inferenceCameraProjectionMatrix));
	FMemory::Memcpy(Description.trainingCameraViewMatrix, Args.TrainingView, sizeof(Description.trainingCameraViewMatrix));
	FMemory::Memcpy(Description.trainingCameraProjectionMatrix, Args.TrainingProjection, sizeof(Description.trainingCameraProjectionMatrix));
	Description.inferenceInputDepthImage = Views[0];
	Description.inferenceInputNormalImage = Views[1];
	Description.inferenceInputBaseColorMetallicImage = Views[2];
	Description.inferenceOutputGIImage = Views[3];
	Description.trainingInputPositionImage = Views[4];
	Description.trainingInputNormalImage = Views[5];
	Description.trainingInputBaseColorMetallicImage = Views[6];
	Description.trainingInputGIImage = Views[7];
	Description.sceneAabb.minX = Args.SceneAabbMin[0];
	Description.sceneAabb.minY = Args.SceneAabbMin[1];
	Description.sceneAabb.minZ = Args.SceneAabbMin[2];
	Description.sceneAabb.maxX = Args.SceneAabbMax[0];
	Description.sceneAabb.maxY = Args.SceneAabbMax[1];
	Description.sceneAabb.maxZ = Args.SceneAabbMax[2];
	Description.isSceneUnbounded = false;   // the only mode the SDK supports
	Description.spatialScaleFactor = Args.SpatialScaleFactor;

	// 1: SHADER_READ_ONLY_OPTIMAL (XEG VisibleMask's assumption), 2: DEPTH_STENCIL_READ_ONLY_OPTIMAL (Huawei's NNGI sample)
	const VkImageLayout XEGDepthLayout = Args.DepthLayoutMode == 2 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	const bool bDepthToShaderReadOnly = Args.DepthLayoutMode != 0 && Layouts[0] != XEGDepthLayout;
	if (bDepthToShaderReadOnly)
	{
		VulkanRHI->RHIOHOSRTImageLayoutBarrier(CommandBuffer, Args.InferenceDepth, Layouts[0], XEGDepthLayout);
	}
	const VkResult Result = HMS_XEG_CmdRenderRTGI(CommandBuffer, GHandle, &Description);
	if (bDepthToShaderReadOnly)
	{
		// XEG may leave the depth in another layout (VisibleMask: TRANSFER_SRC after copying it); its content is not needed
		// any more, so it comes back from UNDEFINED to the layout UE tracks
		VulkanRHI->RHIOHOSRTImageLayoutBarrier(CommandBuffer, Args.InferenceDepth, VK_IMAGE_LAYOUT_UNDEFINED, Layouts[0]);
	}
	VulkanRHI->RHIFinishExternalWork(CommandBuffer);

	if (Result != VK_SUCCESS)
	{
		if (GRenderFailures++ < 10)
		{
			UE_LOG(LogXEngineNNGI, Warning, TEXT("[XEG] HMS_XEG_CmdRenderRTGI failed: VkResult=%d"), (int32)Result);
		}
		return false;
	}
	if (!GLoggedFirstRender)
	{
		GLoggedFirstRender = true;
		UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] HMS_XEG_CmdRenderRTGI recorded (AABB (%.0f %.0f %.0f)-(%.0f %.0f %.0f), spatial scale %g)"),
			Args.SceneAabbMin[0], Args.SceneAabbMin[1], Args.SceneAabbMin[2], Args.SceneAabbMax[0], Args.SceneAabbMax[1], Args.SceneAabbMax[2],
			Args.SpatialScaleFactor);
	}
	return true;
}

bool XEngineNNGI::CmdSynchronize()
{
	if (GHandle == VK_NULL_HANDLE)
	{
		return false;
	}
	IVulkanDynamicRHI* VulkanRHI = GetIVulkanDynamicRHI();
	const VkCommandBuffer CommandBuffer = VulkanRHI->RHIGetActiveVkCommandBuffer();
	if (CommandBuffer == VK_NULL_HANDLE)
	{
		return false;
	}
	const VkResult Result = HMS_XEG_CmdSetSynchronization(CommandBuffer, (const void*)GHandle);
	VulkanRHI->RHIFinishExternalWork(CommandBuffer);
	if (!GLoggedFirstSync || Result != VK_SUCCESS)
	{
		GLoggedFirstSync = true;
		static uint32 Logged = 0;
		if (Logged++ < 10)
		{
			UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] HMS_XEG_CmdSetSynchronization: VkResult=%d"), (int32)Result);
		}
	}
	return Result == VK_SUCCESS;
}

void XEngineNNGI::ReleaseHandles_RHIThread()
{
	DestroyRetired(true);
	if (GHandle != VK_NULL_HANDLE)
	{
		HMS_XEG_DestroyRTGI(GHandle);
		GHandle = VK_NULL_HANDLE;
		GHandleKey = FHandleKey();
		UE_LOG(LogXEngineNNGI, Display, TEXT("[XEG] NNGI handle destroyed"));
	}
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#else // !OHOS_WITH_XENGINE_RTGI

bool XEngineNNGI::IsCompiledIn() { return false; }
bool XEngineNNGI::IsAvailable() { return false; }
bool XEngineNNGI::CmdRender(const FRenderArgs&) { return false; }
bool XEngineNNGI::CmdSynchronize() { return false; }
void XEngineNNGI::ReleaseHandles_RHIThread() {}

#endif // OHOS_WITH_XENGINE_RTGI
