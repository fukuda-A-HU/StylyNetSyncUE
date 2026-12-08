// NetSyncServerSettings.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module). See the header.
#include "NetSyncServerSettings.h"

#include "NetSyncEditorLevelUtils.h"

#include "Misc/Paths.h"

UNetSyncServerSettings::UNetSyncServerSettings()
{
	CategoryName = TEXT("Plugins");
}

StylyNetSyncEditor::FNetSyncServerLaunchConfig UNetSyncServerSettings::ToLaunchConfig() const
{
	StylyNetSyncEditor::FNetSyncServerLaunchConfig Config;
	Config.ControlPort = ControlPort;
	Config.TransformPort = TransformPort;
	Config.PubPort = PubPort;
	Config.ServerDiscoveryPort = ServerDiscoveryPort;
	Config.RestApiPort = RestApiPort;
	Config.bDisableServerDiscovery = bDisableServerDiscovery;
	// The pickers may store project relative paths. The server terminal starts in the project root, so resolve against
	// it and hand an absolute path to the server.
	const FString ProjectRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	Config.ConfigFile = ConfigFile.FilePath.IsEmpty() ? FString() : FPaths::ConvertRelativePathToFull(ProjectRoot, ConfigFile.FilePath);
	Config.LogDir = LogDir.Path.IsEmpty() ? FString() : FPaths::ConvertRelativePathToFull(ProjectRoot, LogDir.Path);
	Config.LogRotation = LogRotation;
	Config.LogRetention = LogRetention;
	Config.bLogJsonConsole = bLogJsonConsole;

	// Same strings as LogLevelOptions of the Unity window; "" for (default).
	switch (LogLevelConsole)
	{
	case ENetSyncServerLogLevel::Trace:    Config.LogLevelConsole = TEXT("TRACE"); break;
	case ENetSyncServerLogLevel::Debug:    Config.LogLevelConsole = TEXT("DEBUG"); break;
	case ENetSyncServerLogLevel::Info:     Config.LogLevelConsole = TEXT("INFO"); break;
	case ENetSyncServerLogLevel::Warning:  Config.LogLevelConsole = TEXT("WARNING"); break;
	case ENetSyncServerLogLevel::Error:    Config.LogLevelConsole = TEXT("ERROR"); break;
	case ENetSyncServerLogLevel::Critical: Config.LogLevelConsole = TEXT("CRITICAL"); break;
	case ENetSyncServerLogLevel::Default:
	default:
		break;
	}
	return Config;
}

FString UNetSyncServerSettings::GetSanitizedServerVersion() const
{
	return StylyNetSyncEditor::SanitizeVersion(ServerVersion);
}

void UNetSyncServerSettings::ResetToDefaults()
{
	ServerVersion = StylyNetSyncEditor::CompatibleServerVersion;
	ControlPort = StylyNetSyncEditor::DefaultControlPort;
	TransformPort = StylyNetSyncEditor::DefaultTransformPort;
	PubPort = StylyNetSyncEditor::DefaultPubPort;
	RestApiPort = StylyNetSyncEditor::DefaultRestApiPort;
	bDisableServerDiscovery = false;
	ConfigFile.FilePath.Reset();
	LogDir.Path.Reset();
	LogRotation.Reset();
	LogRetention.Reset();
	LogLevelConsole = ENetSyncServerLogLevel::Default;
	bLogJsonConsole = false;

	// Unity: GetDefaultServerDiscoveryPort() prefers the manager of the open scene.
	int32 LevelPort = StylyNetSyncEditor::DefaultServerDiscoveryPort;
	StylyNetSyncEditor::TryGetServerDiscoveryPortFromLevel(LevelPort);
	ServerDiscoveryPort = LevelPort;
}
