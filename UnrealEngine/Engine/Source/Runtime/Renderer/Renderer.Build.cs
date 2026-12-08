// Copyright Epic Games, Inc. All Rights Reserved.

using UnrealBuildTool;

public class Renderer : ModuleRules
{
	public Renderer(ReadOnlyTargetRules Target) : base(Target)
	{
		PrivateIncludePaths.AddRange(
			new string[] {
				EngineDirectory + "/Shaders/Private", // For HaltonUtilities.ush
			}
		);

		PrivateIncludePathModuleNames.Add("Shaders");

		PublicDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"Engine",
			}
		);

        if (Target.bBuildEditor == true)
        {
			PrivateDependencyModuleNames.AddRange(
				new string[] {
					"TargetPlatform",
					"GeometryCore",
					"NaniteUtilities",
				}
			);
        }

        // Renderer module builds faster without unity
        // Non-unity also provides faster iteration
		// Not enabled by default as it might harm full rebuild times without XGE
        //bFasterWithoutUnity = true;

        MinFilesUsingPrecompiledHeaderOverride = 4;

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"CoreUObject",
				"ApplicationCore",
				"RenderCore",
				"ImageWriteQueue",
				"RHI",
				"MaterialShaderQualitySettings",
				"TraceLog",
				"OpenHarmonyXEngine", // [OHOS-RT PORT] Huawei XEngine Kit NNGI (r.Lumen.NNGI); stub off OpenHarmony
			}
		);

        PrivateIncludePathModuleNames.AddRange(new string[] { "HeadMountedDisplay" });
        DynamicallyLoadedModuleNames.AddRange(new string[] { "HeadMountedDisplay" });
		PrivateIncludePathModuleNames.AddRange(new string[] { "EyeTracker" });
		DynamicallyLoadedModuleNames.AddRange(new string[] { "EyeTracker" });

		RuntimeDependencies.Add("$(EngineDir)/Content/Renderer/TessellationTable.bin");

		// [OHOS-RT PORT] OHOSRTBindless reaches the Vulkan RHI's set-1 bindless table through IVulkanDynamicRHI.
		// Include-only: the interface is pure virtual and GetIVulkanDynamicRHI() is inline, so no link dependency is
		// needed (linking VulkanRHI would be circular: VulkanRHI -> HeadMountedDisplay -> Renderer).
		if (Target.Platform == UnrealTargetPlatform.OpenHarmony)
		{
			PrivateIncludePathModuleNames.Add("VulkanRHI");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "Vulkan");
		}
	}
}
