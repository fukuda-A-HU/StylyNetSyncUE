using UnrealBuildTool;
using System.Collections.Generic;

public class StylyNetSyncSampleTarget : TargetRules
{
	public StylyNetSyncSampleTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("StylyNetSyncSample");
	}
}
