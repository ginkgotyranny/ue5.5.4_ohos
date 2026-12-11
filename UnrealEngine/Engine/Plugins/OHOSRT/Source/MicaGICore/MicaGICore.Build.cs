// [OHOS-RT PORT] MicaGICore: the Mica GI library as an engine module (it used to ship as a prebuilt libmica_gi.so).
//
//   Private/mica_gi.cpp     the library: plain C++ on the Vulkan API, no engine types. Keep it that way.
//   Public/mica_gi.h        its C interface (the module MicaGI is the only caller)
//   Shaders/                its compute shaders (GLSL) and ShaderVariants.txt, the list of SPIR-V modules
//   Private/Generated/      the SPIR-V modules as C arrays, generated from Shaders/ and checked in
//
// Changing a shader: edit the file in Shaders/ and build the engine. This file compares a hash of the shader
// sources with the one recorded in Private/Generated/mica_gi_spv.h; when they differ it runs glslangValidator
// again, and when it cannot find one the build stops (it never compiles stale SPIR-V into the engine).
// A build with unchanged shaders needs no tool.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using UnrealBuildTool;

public class MicaGICore : ModuleRules
{
	// Part of the hash: change it when the way the SPIR-V is generated changes (arguments, file layout).
	private const string GeneratorVersion = "MicaGICore SPIR-V generator 1";
	private const string HashPrefix = "// source hash: ";

	private class FShaderVariant
	{
		public string Name;
		public string Source;
		public string Arguments;
	}

	public MicaGICore(ReadOnlyTargetRules Target) : base(Target)
	{
		// The library is not written against the engine's headers or its warning set.
		PCHUsage = PCHUsageMode.NoPCHs;
		bUseUnity = false;
		ShadowVariableWarningLevel = WarningLevel.Off;
		UndefinedIdentifierWarningLevel = WarningLevel.Off;

		PrivateDependencyModuleNames.Add("Core"); // IMPLEMENT_MODULE only

		// <vulkan/vulkan.h>. The library calls Vulkan through the function pointers it fetches from the caller's
		// vkGet*ProcAddr, never through the loader's prototypes.
		AddEngineThirdPartyPrivateStaticDependencies(Target, "Vulkan");
		PrivateDefinitions.Add("VK_NO_PROTOTYPES=1");
		PrivateDefinitions.Add("MICA_GI_BUILD=1");

		string ShaderDir = Path.Combine(ModuleDirectory, "Shaders");
		string GeneratedDir = Path.Combine(ModuleDirectory, "Private", "Generated");
		PrivateIncludePaths.Add(GeneratedDir);
		UpdateShaders(ShaderDir, GeneratedDir);
	}

	private void UpdateShaders(string ShaderDir, string GeneratedDir)
	{
		string VariantsFile = Path.Combine(ShaderDir, "ShaderVariants.txt");
		string IndexFile = Path.Combine(GeneratedDir, "mica_gi_spv.h");

		List<string> Sources = Directory.GetFiles(ShaderDir)
			.Where(F => F.EndsWith(".comp", StringComparison.OrdinalIgnoreCase) || F.EndsWith(".glsl", StringComparison.OrdinalIgnoreCase))
			.OrderBy(F => Path.GetFileName(F), StringComparer.Ordinal)
			.ToList();
		List<FShaderVariant> Variants = ReadVariants(VariantsFile);

		// UBT keeps its makefile (and does not run this file again) until one of these changes.
		ExternalDependencies.Add(VariantsFile);
		ExternalDependencies.AddRange(Sources);
		ExternalDependencies.Add(IndexFile);

		string Hash = HashSources(Variants, Sources);
		bool bUpToDate = File.Exists(IndexFile)
			&& File.ReadLines(IndexFile).FirstOrDefault() == HashPrefix + Hash
			&& Variants.All(V => File.Exists(Path.Combine(GeneratedDir, V.Name + ".h")));
		if (bUpToDate)
		{
			return;
		}

		string Glslang = FindGlslang();
		if (Glslang == null)
		{
			throw new BuildException("MicaGICore: the shaders in {0} changed (or {1} is missing) and the SPIR-V has to be generated again, "
				+ "but no glslangValidator was found. Set MICA_GI_GLSLANG to the executable or VULKAN_SDK to a Vulkan SDK "
				+ "(it must know Vulkan 1.2 and GL_EXT_ray_query; Engine/Binaries/ThirdParty/glslang is too old).", ShaderDir, IndexFile);
		}

		int ExitCode;
		string Version = RunProcess(Glslang, "--version", out ExitCode).Split('\n').FirstOrDefault(L => L.Trim().Length > 0);
		Version = (Version ?? "unknown version").Trim();
		Console.WriteLine("[OHOS-RT PORT] MicaGICore: generating {0} SPIR-V modules with {1} ({2})", Variants.Count, Glslang, Version);

		// Everything goes to a scratch directory first: a shader that does not compile leaves the checked-in set untouched.
		string TempDir = Path.Combine(Path.GetTempPath(), "MicaGICoreSpv_" + Process.GetCurrentProcess().Id);
		if (Directory.Exists(TempDir))
		{
			Directory.Delete(TempDir, true);
		}
		Directory.CreateDirectory(TempDir);
		try
		{
			foreach (FShaderVariant Variant in Variants)
			{
				string Arguments = String.Format("--target-env vulkan1.2 -V {0} \"-I{1}\" --vn {2} -o \"{3}\" \"{4}\"",
					Variant.Arguments, ShaderDir, Variant.Name, Path.Combine(TempDir, Variant.Name + ".h"), Path.Combine(ShaderDir, Variant.Source));
				string Output = RunProcess(Glslang, Arguments, out ExitCode);
				if (ExitCode != 0 || !File.Exists(Path.Combine(TempDir, Variant.Name + ".h")))
				{
					throw new BuildException("MicaGICore: glslangValidator failed on the SPIR-V module '{0}' ({1}):\n{2}", Variant.Name, Variant.Source, Output);
				}
			}

			StringBuilder Index = new StringBuilder();
			Index.Append(HashPrefix).Append(Hash).Append('\n');
			Index.Append("// Generated by MicaGICore.Build.cs from Shaders/ (see ShaderVariants.txt there). Do not edit: change the shader\n");
			Index.Append("// sources and build the engine. The first line is how the build knows that these files match the sources.\n");
			Index.Append("// ").Append(Version).Append('\n');
			Index.Append("#include <stdint.h>\n");
			foreach (FShaderVariant Variant in Variants)
			{
				Index.Append("#include \"").Append(Variant.Name).Append(".h\"\n");
			}

			Directory.CreateDirectory(GeneratedDir);
			foreach (string Stale in Directory.GetFiles(GeneratedDir, "*.h"))
			{
				File.Delete(Stale);
			}
			foreach (FShaderVariant Variant in Variants)
			{
				// "\n" line ends whatever the tool wrote, so that the files do not depend on the machine
				string Text = File.ReadAllText(Path.Combine(TempDir, Variant.Name + ".h")).Replace("\r\n", "\n");
				File.WriteAllText(Path.Combine(GeneratedDir, Variant.Name + ".h"), Text);
			}
			File.WriteAllText(IndexFile, Index.ToString()); // last: it carries the hash
		}
		finally
		{
			Directory.Delete(TempDir, true);
		}
	}

	private static List<FShaderVariant> ReadVariants(string VariantsFile)
	{
		List<FShaderVariant> Variants = new List<FShaderVariant>();
		foreach (string RawLine in File.ReadAllLines(VariantsFile))
		{
			string Line = RawLine.Trim();
			if (Line.Length == 0 || Line.StartsWith("#"))
			{
				continue;
			}
			string[] Parts = Line.Split('|');
			if (Parts.Length != 3 || Parts[0].Trim().Length == 0 || Parts[1].Trim().Length == 0)
			{
				throw new BuildException("MicaGICore: {0}: expected 'name | source | arguments', got '{1}'", VariantsFile, Line);
			}
			Variants.Add(new FShaderVariant
			{
				Name = Parts[0].Trim(),
				Source = Parts[1].Trim(),
				Arguments = String.Join(" ", Parts[2].Split(new char[] { ' ', '\t' }, StringSplitOptions.RemoveEmptyEntries))
			});
		}
		return Variants;
	}

	// The variant list as parsed and the text of every shader file, with "\n" line ends: comments in the list and the
	// line-end style of a checkout do not change it.
	private static string HashSources(List<FShaderVariant> Variants, List<string> Sources)
	{
		StringBuilder Text = new StringBuilder();
		Text.Append(GeneratorVersion).Append('\n');
		foreach (FShaderVariant Variant in Variants)
		{
			Text.Append(Variant.Name).Append('|').Append(Variant.Source).Append('|').Append(Variant.Arguments).Append('\n');
		}
		foreach (string Source in Sources)
		{
			Text.Append("==== ").Append(Path.GetFileName(Source)).Append('\n');
			Text.Append(File.ReadAllText(Source).Replace("\r\n", "\n")).Append('\n');
		}
		using (SHA256 Sha = SHA256.Create())
		{
			return String.Concat(Sha.ComputeHash(Encoding.UTF8.GetBytes(Text.ToString())).Select(B => B.ToString("x2")));
		}
	}

	private static string FindGlslang()
	{
		string ExeName = OperatingSystem.IsWindows() ? "glslangValidator.exe" : "glslangValidator";
		List<string> Candidates = new List<string>();

		string Explicit = Environment.GetEnvironmentVariable("MICA_GI_GLSLANG");
		if (!String.IsNullOrEmpty(Explicit))
		{
			Candidates.Add(Explicit);
		}
		string VulkanSdk = Environment.GetEnvironmentVariable("VULKAN_SDK");
		if (!String.IsNullOrEmpty(VulkanSdk))
		{
			Candidates.Add(Path.Combine(VulkanSdk, "Bin", ExeName));
			Candidates.Add(Path.Combine(VulkanSdk, "bin", ExeName));
		}
		foreach (string Dir in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(Path.PathSeparator))
		{
			if (Dir.Trim().Length > 0)
			{
				Candidates.Add(Path.Combine(Dir.Trim(), ExeName));
			}
		}
		return Candidates.FirstOrDefault(C => File.Exists(C));
	}

	private static string RunProcess(string FileName, string Arguments, out int ExitCode)
	{
		ProcessStartInfo StartInfo = new ProcessStartInfo(FileName, Arguments);
		StartInfo.UseShellExecute = false;
		StartInfo.CreateNoWindow = true;
		StartInfo.RedirectStandardOutput = true;
		StartInfo.RedirectStandardError = true;
		using (Process Proc = Process.Start(StartInfo))
		{
			// glslangValidator reports on stdout; read stderr on the side so that neither pipe can fill up
			System.Threading.Tasks.Task<string> Error = Proc.StandardError.ReadToEndAsync();
			string Output = Proc.StandardOutput.ReadToEnd();
			Proc.WaitForExit();
			ExitCode = Proc.ExitCode;
			return Output + Error.Result;
		}
	}
}
