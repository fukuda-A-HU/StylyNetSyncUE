// NetSyncServerLauncher.h
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Ported from the launch part of STYLY-NetSync Editor/StartPythonServer.cs (Apache-2.0), modified:
// System.Diagnostics.Process becomes FPlatformProcess, EditorUtility.DisplayDialog becomes
// FMessageDialog, the temp script handling is kept (scripts stay on disk so the user can stop and
// restart the server from the same terminal; scripts older than 24 h are swept).
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
#pragma once

#include "CoreMinimal.h"
#include "ServerLaunch/NetSyncServerCommand.h"

namespace StylyNetSyncEditor
{
	/** Script text builders (pure, platform independent). UvxCommand must already be quoted for the target shell. */
	FString BuildWindowsScript(const FString& UvxCommand);
	FString BuildPosixScript(const FString& UvxCommand, bool bMac);

	struct FLaunchResult
	{
		bool bStarted = false;
		/** Human readable outcome (shown in the window and logged). */
		FString Message;
		/** The command that was handed to the shell (platform quoting), for display. */
		FString ExecutedCommand;
	};

	/**
	 * Open an external terminal (PowerShell on Windows, Terminal.app on macOS, gnome-terminal / konsole /
	 * xterm / x-terminal-emulator on Linux) and run the server in it. Never installs anything by itself:
	 * if uv is missing the script only explains how to install it and asks the user first.
	 */
	FLaunchResult LaunchServer(const FNetSyncServerLaunchConfig& Config, const FString& ServerVersion);

	/** Delete temp launch scripts older than 24 hours. Call once at editor startup. */
	void SweepStaleTempScripts();
} // namespace StylyNetSyncEditor
