// NetSyncServerCommand.h
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Ported from the ServerLaunchConfig class of STYLY-NetSync Editor/StartPythonServer.cs
// (Apache-2.0), modified: C# string building becomes FString, the quoting delegate becomes an enum.
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
//
// Pure functions only (no Slate, no UObject, no process launching) so that the command string can be
// unit tested and compared with the Unity implementation.
#pragma once

#include "CoreMinimal.h"

namespace StylyNetSyncEditor
{
	/** Server package version this plugin is compatible with (protocol v8). */
	inline const TCHAR* const CompatibleServerVersion = TEXT("0.17.5");

	inline constexpr int32 DefaultControlPort = 5555;
	inline constexpr int32 DefaultTransformPort = 5557;
	inline constexpr int32 DefaultPubPort = 5556;
	inline constexpr int32 DefaultServerDiscoveryPort = 49999;
	inline constexpr int32 DefaultRestApiPort = 8800;

	/** How values (paths, durations, ...) are quoted in the generated command. */
	enum class EShellQuote : uint8
	{
		Display,    // "value"   (Unity: command preview; never executed)
		PowerShell, // 'value'   with ' doubled
		Posix       // 'value'   with ' written as '\''
	};

	struct FNetSyncServerLaunchConfig
	{
		int32 ControlPort = DefaultControlPort;
		int32 TransformPort = DefaultTransformPort;
		int32 PubPort = DefaultPubPort;
		int32 ServerDiscoveryPort = DefaultServerDiscoveryPort;
		int32 RestApiPort = DefaultRestApiPort;
		bool bDisableServerDiscovery = false;
		FString ConfigFile;

		FString LogDir;
		FString LogRotation;
		FString LogRetention;
		bool bLogJsonConsole = false;
		FString LogLevelConsole; // "" = server default, otherwise TRACE / DEBUG / INFO / ...

		/**
		 * Build the uvx command line. Same string as ServerLaunchConfig.BuildCommand of the Unity package.
		 * ServerVersion is used as-is: pass it through SanitizeVersion first.
		 */
		FString BuildCommand(const FString& ServerVersion, EShellQuote Quote) const;
	};

	/** Quote one value according to Quote. */
	FString QuoteValue(const FString& Value, EShellQuote Quote);

	/** Keep only [A-Za-z0-9_.-] (prevents shell injection through the version field). Empty result becomes "latest". */
	FString SanitizeVersion(const FString& Version);

	/** Escape for use inside a bash single quoted string (' becomes '\''). */
	FString EscapeForBashSingleQuote(const FString& Value);

	/** Escape for use inside a PowerShell single quoted string (' becomes ''). */
	FString EscapeForPowerShellSingleQuote(const FString& Value);
} // namespace StylyNetSyncEditor
