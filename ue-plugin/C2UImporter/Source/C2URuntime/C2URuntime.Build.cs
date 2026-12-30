using UnrealBuildTool;

public class C2URuntime : ModuleRules
{
	public C2URuntime(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
		});

		// Loads exported CS2 maps (glTF) at runtime.
		PrivateDependencyModuleNames.Add("glTFRuntime");

		// Engine-native rain (Niagara system spawned by the sky actor).
		PrivateDependencyModuleNames.Add("Niagara");

		// Render-snapshot automation tests (FlushRenderingCommands).
		PrivateDependencyModuleNames.AddRange(new string[] { "RenderCore", "RHI", "ImageCore" });

		// Viewer keys (EKeys) and the viewer's control panel.
		PrivateDependencyModuleNames.AddRange(new string[] { "InputCore", "Slate", "SlateCore", "DearImGui" });

		// Native file picker is available in packaged Windows builds.
		if (Target.Platform.IsInGroup(UnrealPlatformGroup.Windows))
		{
			PublicSystemLibraries.Add("comdlg32.lib");
		}

		// Map light fixtures (<map>_lights.json).
		PrivateDependencyModuleNames.Add("Json");
		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.AddRange(new string[] { "MeshDescription", "StaticMeshDescription", "UnrealEd" });
			// Generators for the replay's Niagara effects (rain) with the engine's external edit API.
			PrivateDependencyModuleNames.AddRange(new string[] { "NiagaraEditor", "JsonUtilities" });
		}
	}
}
