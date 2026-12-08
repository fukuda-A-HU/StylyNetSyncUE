// NetSyncServerCommand.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module).
// Ported from STYLY-NetSync Editor/StartPythonServer.cs (Apache-2.0), modified. See the header.
#include "ServerLaunch/NetSyncServerCommand.h"

namespace StylyNetSyncEditor
{
	FString EscapeForBashSingleQuote(const FString& Value)
	{
		return Value.Replace(TEXT("'"), TEXT("'\\''"));
	}

	FString EscapeForPowerShellSingleQuote(const FString& Value)
	{
		return Value.Replace(TEXT("'"), TEXT("''"));
	}

	FString QuoteValue(const FString& Value, EShellQuote Quote)
	{
		switch (Quote)
		{
		case EShellQuote::PowerShell:
			return TEXT("'") + EscapeForPowerShellSingleQuote(Value) + TEXT("'");
		case EShellQuote::Posix:
			return TEXT("'") + EscapeForBashSingleQuote(Value) + TEXT("'");
		case EShellQuote::Display:
		default:
			return TEXT("\"") + Value + TEXT("\"");
		}
	}

	FString SanitizeVersion(const FString& Version)
	{
		FString Result;
		Result.Reserve(Version.Len());
		for (const TCHAR Ch : Version)
		{
			const bool bAllowed = (Ch >= TEXT('0') && Ch <= TEXT('9')) || (Ch >= TEXT('a') && Ch <= TEXT('z')) ||
				(Ch >= TEXT('A') && Ch <= TEXT('Z')) || Ch == TEXT('_') || Ch == TEXT('.') || Ch == TEXT('-');
			if (bAllowed)
			{
				Result.AppendChar(Ch);
			}
		}
		return Result.IsEmpty() ? FString(TEXT("latest")) : Result;
	}

	FString FNetSyncServerLaunchConfig::BuildCommand(const FString& ServerVersion, EShellQuote Quote) const
	{
		FString Cmd = FString::Printf(
			TEXT("uvx --exclude-newer %s --exclude-newer-package %s styly-netsync-server@%s"),
			*QuoteValue(TEXT("5 days"), Quote),
			*QuoteValue(TEXT("styly-netsync-server=2999-12-31"), Quote),
			*ServerVersion);

		if (!ConfigFile.IsEmpty())
		{
			Cmd += FString::Printf(TEXT(" --config %s"), *QuoteValue(ConfigFile, Quote));
		}

		if (ControlPort != DefaultControlPort)
		{
			Cmd += FString::Printf(TEXT(" --control-port %d"), ControlPort);
		}

		if (TransformPort != DefaultTransformPort)
		{
			Cmd += FString::Printf(TEXT(" --transform-port %d"), TransformPort);
		}

		if (PubPort != DefaultPubPort)
		{
			Cmd += FString::Printf(TEXT(" --pub-port %d"), PubPort);
		}

		if (bDisableServerDiscovery)
		{
			Cmd += TEXT(" --no-server-discovery");
		}
		else if (ServerDiscoveryPort != DefaultServerDiscoveryPort)
		{
			Cmd += FString::Printf(TEXT(" --server-discovery-port %d"), ServerDiscoveryPort);
		}

		if (RestApiPort != DefaultRestApiPort)
		{
			Cmd += FString::Printf(TEXT(" --rest-api-port %d"), RestApiPort);
		}

		if (!LogDir.IsEmpty())
		{
			Cmd += FString::Printf(TEXT(" --log-dir %s"), *QuoteValue(LogDir, Quote));
		}

		if (!LogRotation.IsEmpty())
		{
			Cmd += FString::Printf(TEXT(" --log-rotation %s"), *QuoteValue(LogRotation, Quote));
		}

		if (!LogRetention.IsEmpty())
		{
			Cmd += FString::Printf(TEXT(" --log-retention %s"), *QuoteValue(LogRetention, Quote));
		}

		if (bLogJsonConsole)
		{
			Cmd += TEXT(" --log-json-console");
		}

		if (!LogLevelConsole.IsEmpty())
		{
			Cmd += FString::Printf(TEXT(" --log-level-console %s"), *QuoteValue(LogLevelConsole, Quote));
		}

		return Cmd;
	}
} // namespace StylyNetSyncEditor
