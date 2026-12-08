// Copyright (c) STYLY NetSync UE port (unofficial). Licensed under Apache-2.0.
using System.IO;
using UnrealBuildTool;

public class StylyNetSync : ModuleRules
{
	public StylyNetSync(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		// Private/Core/*.cpp are engine independent (std only, C++17-clean).
		// Decision on PCH: we keep the module-wide default (explicit/shared PCH)
		// and do NOT disable PCH or use NoPCHs for Core. Reasons:
		//  * Core files include only <std> headers and their own headers, so a
		//    force-included PCH is harmless to them.
		//  * UE's Private directory is on the include path by default, but we add
		//    it explicitly so that "Core/Zmtp.h" resolves independent of that.
		//  * Core follows the rules in docs/DESIGN.md (no UE macro names, no
		//    shadowing, no exceptions/RTTI), which is what matters under UE's
		//    flags (/WX-style shadow errors, no EH/RTTI).
		// If a Core .cpp ever breaks because of UE macros, fix the Core code
		// rather than relaxing the build.
		// Kept (Private is normally already searched by UBT) so that includes like "Core/Zmtp.h" and
		// "UE/NetSyncStringUtil.h" resolve regardless of which file they are written in.
		PrivateIncludePaths.Add(ModuleDirectory + "/Private");

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"InputCore" // EControllerHand (used by the hand tracking events in the public headers)
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Sockets",           // FSocket, ISocketSubsystem
			"HeadMountedDisplay" // IXRTrackingSystem (HMD active check for the desktop hand fallback), UMotionControllerComponent, IHandTracker
		});

		// Mobile network permissions (Unity: Editor/iOSInfoPlistLocalNetwork.cs + the Android INTERNET permission).
		// The paths are relative to the engine directory; the UPL files sit next to this Build.cs.
		string UplDirectory = Utils.MakePathRelativeTo(ModuleDirectory, Target.RelativeEnginePath);
		// visionOS uses the same Info.plist keys as iOS. Compared by name so that the file also compiles against
		// engine versions that have no UnrealTargetPlatform.VisionOS member.
		bool bIsVisionOS = Target.Platform.ToString() == "VisionOS";
		if (Target.Platform == UnrealTargetPlatform.IOS || bIsVisionOS)
		{
			AdditionalPropertiesForReceipt.Add("IOSPlugin", Path.Combine(UplDirectory, "StylyNetSync_IOS_UPL.xml"));
		}
		else if (Target.Platform == UnrealTargetPlatform.Android)
		{
			AdditionalPropertiesForReceipt.Add("AndroidPlugin", Path.Combine(UplDirectory, "StylyNetSync_Android_UPL.xml"));
		}
	}
}
