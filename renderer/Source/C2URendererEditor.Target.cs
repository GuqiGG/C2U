using UnrealBuildTool;

public class C2URendererEditorTarget : TargetRules
{
	public C2URendererEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("C2URenderer");
	}
}
