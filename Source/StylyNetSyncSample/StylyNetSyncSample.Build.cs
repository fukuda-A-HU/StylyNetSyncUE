using UnrealBuildTool;

public class StylyNetSyncSample : ModuleRules
{
	public StylyNetSyncSample(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "InputCore", "StylyNetSync" });
	}
}
