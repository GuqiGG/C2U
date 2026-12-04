using UnrealBuildTool;

public class C2URendererTarget : TargetRules
{
	public C2URendererTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("C2URenderer");
	}
}
