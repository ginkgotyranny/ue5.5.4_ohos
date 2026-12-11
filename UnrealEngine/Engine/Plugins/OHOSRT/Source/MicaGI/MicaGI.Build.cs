// [OHOS-RT PORT] MicaGI: Mica GI in the deferred renderer (scene view extension, render graph passes, r.MicaGI.*).
// The GI itself is computed by the module MicaGICore, which records its work into the Vulkan RHI's command buffer.

using System.IO;
using UnrealBuildTool;

public class MicaGI : ModuleRules
{
	public MicaGI(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"Projects",
			"RenderCore",
			"Renderer",
			"RHI",
		});

		// FPostProcessingInputs (the argument of the pre-post-process scene view extension hook)
		PrivateIncludePaths.Add(Path.Combine(EngineDirectory, "Source", "Runtime", "Renderer", "Internal"));

		// MicaGICore is only built for OpenHarmony. On every other platform (the editor that cooks the shaders
		// included) this module still builds, registers its shaders and console variables, and renders nothing.
		bool bHasLibrary = Target.Platform == UnrealTargetPlatform.OpenHarmony;
		if (bHasLibrary)
		{
			PrivateDependencyModuleNames.Add("MicaGICore");

			// IVulkanDynamicRHI: the instance / device handles, the active command buffer, image views
			PrivateDependencyModuleNames.Add("VulkanRHI");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "Vulkan");
		}
		PrivateDefinitions.Add("WITH_MICA_GI=" + (bHasLibrary ? "1" : "0"));
	}
}
