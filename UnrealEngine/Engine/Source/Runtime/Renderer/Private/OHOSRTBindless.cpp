// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] See OHOSRTBindless.h.

#include "OHOSRTBindless.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalRenderResources.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RendererModule.h"
#include "RenderResource.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "SceneRendering.h"
#include "SceneTextures.h"
#include "ScreenPass.h"
#include "ShaderParameterStruct.h"

#if PLATFORM_OPENHARMONY
#include "IVulkanDynamicRHI.h"
#endif

static TAutoConsoleVariable<int32> CVarOHOSRTBindlessTest(
	TEXT("r.OHOSRT.BindlessTest"),
	0,
	TEXT("1: overwrite the scene colour with the self-test of the Vulkan set-1 bindless table (OpenHarmony only).\n")
	TEXT("Top half green = buffer read through the table matches, red = mismatch; bottom half = white | black texture\n")
	TEXT("sampled through the table; magenta = a slot failed to register."),
	ECVF_RenderThreadSafe);

#if PLATFORM_OPENHARMONY

bool OHOSRTBindless::IsAvailable()
{
	return GDynamicRHI && GDynamicRHI->GetInterfaceType() == ERHIInterfaceType::Vulkan && GetIVulkanDynamicRHI()->RHIOHOSRTBindlessIsAvailable();
}

void OHOSRTBindless::BeginUpdate()
{
	if (IsAvailable())
	{
		GetIVulkanDynamicRHI()->RHIOHOSRTBindlessBeginUpdate();
	}
}

uint32 OHOSRTBindless::RegisterBuffer(FRHIBuffer* Buffer, uint32 ByteOffset, uint32 ByteSize)
{
	return IsAvailable() ? GetIVulkanDynamicRHI()->RHIOHOSRTBindlessRegisterBuffer(Buffer, ByteOffset, ByteSize) : InvalidSlot;
}

uint32 OHOSRTBindless::RegisterTexture(FRHITexture* Texture)
{
	return IsAvailable() ? GetIVulkanDynamicRHI()->RHIOHOSRTBindlessRegisterTexture(Texture) : InvalidSlot;
}

void OHOSRTBindless::EndUpdate()
{
	if (IsAvailable())
	{
		GetIVulkanDynamicRHI()->RHIOHOSRTBindlessEndUpdate();
	}
}

uint64 OHOSRTBindless::GetBufferDeviceAddress(FRHIBuffer* Buffer)
{
	return (Buffer && GDynamicRHI && GDynamicRHI->GetInterfaceType() == ERHIInterfaceType::Vulkan) ? GetIVulkanDynamicRHI()->RHIOHOSRTGetBufferDeviceAddress(Buffer) : 0;
}

#else // !PLATFORM_OPENHARMONY

bool OHOSRTBindless::IsAvailable() { return false; }
void OHOSRTBindless::BeginUpdate() {}
uint32 OHOSRTBindless::RegisterBuffer(FRHIBuffer*, uint32, uint32) { return InvalidSlot; }
uint32 OHOSRTBindless::RegisterTexture(FRHITexture*) { return InvalidSlot; }
uint64 OHOSRTBindless::GetBufferDeviceAddress(FRHIBuffer*) { return 0; }
void OHOSRTBindless::EndUpdate() {}

#endif // PLATFORM_OPENHARMONY

// ---------------------------------------------------------------------------------------------------------------------
// Self test (r.OHOSRT.BindlessTest), see OHOSRTBindlessTest.usf.

class FOHOSRTBindlessTestCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FOHOSRTBindlessTestCS)
	SHADER_USE_PARAMETER_STRUCT(FOHOSRTBindlessTestCS, FGlobalShader)

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER(uint32, BufferSlot)
		SHADER_PARAMETER(uint32, TextureSlotA)
		SHADER_PARAMETER(uint32, TextureSlotB)
		SHADER_PARAMETER(uint32, NumWords)
		SHADER_PARAMETER_SAMPLER(SamplerState, TestSampler)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, RWOutput)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsOpenHarmonyPlatform(Parameters.Platform) && IsVulkanPlatform(Parameters.Platform) && IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FOHOSRTBindlessTestCS, "/Engine/Private/RayTracing/OHOSRTBindlessTest.usf", "MainCS", SF_Compute);

namespace
{
	constexpr uint32 GOHOSRTBindlessTestNumWords = 256;

	/** Byte address buffer holding Word * 3 + 7; created on first use, released with the RHI. */
	class FOHOSRTBindlessTestBuffer : public FRenderResource
	{
	public:
		FBufferRHIRef Buffer;

		FRHIBuffer* GetOrCreate(FRHICommandListBase& RHICmdList)
		{
			if (!Buffer.IsValid())
			{
				TResourceArray<uint32> Pattern;
				Pattern.SetNumUninitialized(GOHOSRTBindlessTestNumWords);
				for (uint32 Word = 0; Word < GOHOSRTBindlessTestNumWords; ++Word)
				{
					Pattern[Word] = Word * 3u + 7u;
				}
				FRHIResourceCreateInfo CreateInfo(TEXT("OHOSRTBindlessTestBuffer"), &Pattern);
				Buffer = RHICmdList.CreateBuffer(
					GOHOSRTBindlessTestNumWords * sizeof(uint32),
					BUF_Static | BUF_ShaderResource | BUF_StructuredBuffer | BUF_ByteAddressBuffer,
					sizeof(uint32),
					ERHIAccess::SRVMask,
					CreateInfo);
			}
			return Buffer;
		}

		virtual void ReleaseRHI() override
		{
			Buffer.SafeRelease();
		}
	};

	TGlobalResource<FOHOSRTBindlessTestBuffer> GOHOSRTBindlessTestBuffer;
}

void OHOSRTBindless::AddSelfTestPasses(FRDGBuilder& GraphBuilder, TConstArrayView<FViewInfo> Views, const FSceneTextures& SceneTextures)
{
	if (CVarOHOSRTBindlessTest.GetValueOnRenderThread() == 0 || Views.Num() == 0 || !IsAvailable())
	{
		return;
	}

	FRHIBuffer* TestBuffer = GOHOSRTBindlessTestBuffer.GetOrCreate(GraphBuilder.RHICmdList);

	BeginUpdate();
	const uint32 BufferSlot = RegisterBuffer(TestBuffer);
	const uint32 TextureSlotA = RegisterTexture(GWhiteTexture->TextureRHI);
	const uint32 TextureSlotB = RegisterTexture(GBlackTexture->TextureRHI);
	EndUpdate();

	static uint32 LastLogged = 0xFFFFFFFEu;
	if (LastLogged != (BufferSlot ^ (TextureSlotA << 8) ^ (TextureSlotB << 16)))
	{
		LastLogged = BufferSlot ^ (TextureSlotA << 8) ^ (TextureSlotB << 16);
		UE_LOG(LogRenderer, Display, TEXT("[OHOSRT] bindless self-test slots: buffer=%u textureA=%u textureB=%u"), BufferSlot, TextureSlotA, TextureSlotB);
	}

	FRDGTextureRef SceneColor = SceneTextures.Color.Target;
	FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(
		FRDGTextureDesc::Create2D(SceneColor->Desc.Extent, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV),
		TEXT("OHOSRT.BindlessTest"));

	for (const FViewInfo& View : Views)
	{
		FOHOSRTBindlessTestCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FOHOSRTBindlessTestCS::FParameters>();
		PassParameters->View = View.ViewUniformBuffer;
		PassParameters->BufferSlot = BufferSlot;
		PassParameters->TextureSlotA = TextureSlotA;
		PassParameters->TextureSlotB = TextureSlotB;
		PassParameters->NumWords = GOHOSRTBindlessTestNumWords;
		PassParameters->TestSampler = TStaticSamplerState<SF_Point>::GetRHI();
		PassParameters->RWOutput = GraphBuilder.CreateUAV(OutputTexture);

		TShaderMapRef<FOHOSRTBindlessTestCS> ComputeShader(View.ShaderMap);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("OHOSRTBindlessTest"), ComputeShader, PassParameters,
			FComputeShaderUtils::GetGroupCount(View.ViewRect.Size(), 8));

		// Overwrite the scene colour with the test output. Later passes may draw on top; good enough for inspection.
		AddDrawTexturePass(GraphBuilder, View, OutputTexture, SceneColor, View.ViewRect.Min, View.ViewRect.Min, View.ViewRect.Size());
	}
}
