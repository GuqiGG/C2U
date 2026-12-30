using System.IO;
using UnrealBuildTool;

public class DearImGui : ModuleRules
{
	public DearImGui(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.NoPCHs;
		bUseUnity = false;
		PrivateDependencyModuleNames.Add("Core");
		PublicSystemIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "ThirdParty", "DearImGui"));
		PublicDefinitions.Add("IMGUI_API=DEARIMGUI_API");
	}
}
