// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] Thin wrapper around the neural network global illumination (NNGI) of Huawei XEngine Kit (XEG_rtgi).
// Compiles on every platform; the XEG code is only built on OpenHarmony when the HMS SDK of DevEco Studio
// ("sdk/default/hms/native/sysroot", HarmonyOS 6.0 / API 20) is present. OHOS_WITH_XENGINE_RTGI tells dependents which.
// Same layout as the OpenHarmonyXEngine module of the UE 5.7.2 OpenHarmony fork (XEG reflections / shadows there).

using System;
using System.IO;
using UnrealBuildTool;

public class OpenHarmonyXEngine : ModuleRules
{
	public OpenHarmonyXEngine(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[] { "Core", "RHI" });
		PrivateDependencyModuleNames.AddRange(new string[] { "RenderCore" });

		bool bWithXEngine = false;
		if (Target.Platform == UnrealTargetPlatform.OpenHarmony)
		{
			string DevEcoPath = Environment.GetEnvironmentVariable("DEVECO_PATH");
			if (!string.IsNullOrEmpty(DevEcoPath))
			{
				string HmsUsr = Path.Combine(DevEcoPath, "sdk", "default", "hms", "native", "sysroot", "usr");
				string IncludeDir = Path.Combine(HmsUsr, "include");
				string LibPath = Path.Combine(HmsUsr, "lib", "aarch64-linux-ohos", "libxengine.so");
				bool bHeaders = File.Exists(Path.Combine(IncludeDir, "xengine", "xeg_vulkan_common.h"))
					&& File.Exists(Path.Combine(IncludeDir, "xengine", "xeg_vulkan_extension.h"))
					&& File.Exists(Path.Combine(IncludeDir, "xengine", "xeg_vulkan_rtgi.h"));
				if (bHeaders && File.Exists(LibPath))
				{
					PublicSystemIncludePaths.Add(IncludeDir);
					// libxengine.so of the SDK is a link stub; the HAP does not package it, the device's system copy is loaded.
					PublicAdditionalLibraries.Add(LibPath);
					bWithXEngine = true;
				}
				else
				{
					Console.WriteLine("[OHOS-RT PORT] XEngine RTGI headers/lib not found under " + IncludeDir + " -- NNGI disabled");
				}
			}
			else
			{
				Console.WriteLine("[OHOS-RT PORT] DEVECO_PATH not set -- XEngine NNGI disabled");
			}

			if (bWithXEngine)
			{
				// Include-only: IVulkanDynamicRHI is pure virtual and GetIVulkanDynamicRHI() is inline, so no link
				// dependency is needed. Linking VulkanRHI would be circular (VulkanRHI -> HeadMountedDisplay -> Renderer -> this).
				PrivateIncludePathModuleNames.Add("VulkanRHI");
				AddEngineThirdPartyPrivateStaticDependencies(Target, "Vulkan");
			}
		}

		PublicDefinitions.Add("OHOS_WITH_XENGINE_RTGI=" + (bWithXEngine ? "1" : "0"));
	}
}
