using UnrealBuildTool;
using System.Collections.Generic;

public class StylyNetSyncSampleEditorTarget : TargetRules
{
	public StylyNetSyncSampleEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("StylyNetSyncSample");
	}
}
