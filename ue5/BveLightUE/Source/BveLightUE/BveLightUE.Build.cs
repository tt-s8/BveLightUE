using System.IO;
using UnrealBuildTool;

public class BveLightUE : ModuleRules
{
	public BveLightUE(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "InputCore" });
		PrivateDependencyModuleNames.AddRange(new string[] {
			"MeshDescription", "StaticMeshDescription", "RenderCore", "RHI", "Renderer", "Slate", "SlateCore", "D3D12RHI",
			// VR display (BveVr.cpp, docs/VR.md): UHeadMountedDisplayFunctionLibrary, in the
			// XRBase module since UE 5.3. The OpenXR plug-in itself is enabled in the .uproject;
			// it is only used with -BveVR.
			"XRBase",
			// VR controller driving (BveVr.cpp): the code-built Enhanced Input mapping context
			// the Quest controllers are read through.
			"EnhancedInput" });
		// NVIDIA DLSS plug-in (Plugins/DLSS, docs/DLSS.md), when the project has it. The application for
		// distribution is built from a copy of the project without NVIDIA's two plug-ins (tools/ue5/package.ps1
		// -NoDLSS, docs/DISTRIBUTION.md): there the module is built without it (BVE_WITH_DLSS=0).
		bool bDlss = Target.ProjectFile != null &&
			File.Exists(Path.Combine(Target.ProjectFile.Directory.FullName, "Plugins", "DLSS", "DLSS.uplugin"));
		if (bDlss) { PrivateDependencyModuleNames.Add("DLSSBlueprint"); }
		PrivateDefinitions.Add("BVE_WITH_DLSS=" + (bDlss ? "1" : "0"));
		// DLSS from DLLs the user installed (Plugins/BveDLSS, our own code with the MIT-licensed Streamline
		// headers): in every build, the one for distribution included
		PrivateDependencyModuleNames.Add("BveDLSS");
		// the application's own global shaders (object motion for frame generation)
		PrivateDependencyModuleNames.Add("BveLightUEShaders");
		AddEngineThirdPartyPrivateStaticDependencies(Target, "DX12");

		// blformat.h: the data layout shared with the BVE side (d3d9.dll), in <repo>\src\BveLightUE\src.
		// Looked for upwards, because the copy for distribution lies deeper (Saved\NoDLSS\BveLightUE).
		string Dir = ModuleDirectory;
		string Shared = null;
		while (Dir != null)
		{
			string Candidate = Path.Combine(Dir, "src", "BveLightUE", "src");
			if (File.Exists(Path.Combine(Candidate, "blformat.h"))) { Shared = Candidate; break; }
			Dir = Path.GetDirectoryName(Dir);
		}
		if (Shared == null) { throw new BuildException("blformat.h (src/BveLightUE/src) not found above " + ModuleDirectory); }
		PublicIncludePaths.Add(Path.GetFullPath(Shared));
	}
}
