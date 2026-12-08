// Copyright (c) STYLY NetSync UE port (unofficial). Licensed under Apache-2.0.
using UnrealBuildTool;

// Editor-only module: "STYLY NetSync" submenu under Tools (Start Python Server window,
// Add NetSync Manager to Level). Port of the Editor/ folder of the Unity package
// (StartPythonServer.cs, StartPythonServerWindow.cs, AddNetSyncManager.cs).
public class StylyNetSyncEditor : ModuleRules
{
	public StylyNetSyncEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine"
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"StylyNetSync",      // ANetSyncManager (Add NetSync Manager to Level, discovery port of the level's manager)
			"DeveloperSettings", // UDeveloperSettings base of the persisted launcher settings
			"Slate",             // SMultiLineEditableTextBox, SButton, ...
			"SlateCore",         // FAppStyle, SCompoundWidget, SDockTab
			"UnrealEd",          // GEditor, FScopedTransaction
			"ToolMenus",         // Tools menu extension (UToolMenus)
			"PropertyEditor",    // IDetailsView used for the settings panel of the window
			"ApplicationCore"    // FPlatformApplicationMisc::ClipboardCopy
		});
	}
}
