// NetSyncServerSettings.h
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Replaces the EditorPrefs storage of STYLY-NetSync Editor/StartPythonServerWindow.cs (Apache-2.0):
// the per-user launcher settings live in a UDeveloperSettings object stored in
// EditorPerProjectUserSettings.ini (Saved/Config/<Platform>/), shown in Editor Preferences and in the
// "Start Python Server" window.
#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "Engine/EngineTypes.h" // FDirectoryPath, FFilePath
#include "ServerLaunch/NetSyncServerCommand.h"

#include "NetSyncServerSettings.generated.h"

/** Console log level of the server ("(default)" = do not pass the option). */
UENUM()
enum class ENetSyncServerLogLevel : uint8
{
	Default UMETA(DisplayName = "(default)"),
	Trace UMETA(DisplayName = "TRACE"),
	Debug UMETA(DisplayName = "DEBUG"),
	Info UMETA(DisplayName = "INFO"),
	Warning UMETA(DisplayName = "WARNING"),
	Error UMETA(DisplayName = "ERROR"),
	Critical UMETA(DisplayName = "CRITICAL")
};

UCLASS(config = EditorPerProjectUserSettings, meta = (DisplayName = "STYLY NetSync Server"))
class UNetSyncServerSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UNetSyncServerSettings();

	/**
	 * UDeveloperSettings shows its objects in Project Settings by default. These are per-user launcher options (stored in
	 * EditorPerProjectUserSettings.ini), so register them under Editor Preferences: Plugins > STYLY NetSync Server.
	 */
	virtual FName GetContainerName() const override { return TEXT("Editor"); }

	// ----- Server package -----

	/** Version of the styly-netsync-server package passed to uvx (styly-netsync-server@<version>). 0.17.5 is the version this plugin was ported against (protocol v8). */
	UPROPERTY(config, EditAnywhere, Category = "Server")
	FString ServerVersion = StylyNetSyncEditor::CompatibleServerVersion;

	// ----- Ports -----

	/** UDP port used for server discovery. Initialised from the NetSync Manager in the open level when the window opens. */
	UPROPERTY(config, EditAnywhere, Category = "Server", meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1", UIMax = "65535"))
	int32 ServerDiscoveryPort = StylyNetSyncEditor::DefaultServerDiscoveryPort;

	/** Do not start the discovery responder (--no-server-discovery). Clients then need an explicit server address. */
	UPROPERTY(config, EditAnywhere, Category = "Server", AdvancedDisplay)
	bool bDisableServerDiscovery = false;

	/** Control (ROUTER) port (--control-port). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Ports", AdvancedDisplay, meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1", UIMax = "65535"))
	int32 ControlPort = StylyNetSyncEditor::DefaultControlPort;

	/** Transform port (--transform-port). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Ports", AdvancedDisplay, meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1", UIMax = "65535"))
	int32 TransformPort = StylyNetSyncEditor::DefaultTransformPort;

	/** PUB port (--pub-port). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Ports", AdvancedDisplay, meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1", UIMax = "65535"))
	int32 PubPort = StylyNetSyncEditor::DefaultPubPort;

	/** REST API port (--rest-api-port). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Ports", AdvancedDisplay, meta = (ClampMin = "1", ClampMax = "65535", UIMin = "1", UIMax = "65535"))
	int32 RestApiPort = StylyNetSyncEditor::DefaultRestApiPort;

	/**
	 * TOML config file loaded as the base configuration (--config). The options of this window override
	 * the corresponding values of the file (priority: this window > config file > server defaults).
	 */
	UPROPERTY(config, EditAnywhere, Category = "Server", AdvancedDisplay, meta = (FilePathFilter = "toml"))
	FFilePath ConfigFile;

	// ----- Logging -----

	/** Directory for log files (--log-dir). Empty = server default. */
	UPROPERTY(config, EditAnywhere, Category = "Server|Logging", AdvancedDisplay)
	FDirectoryPath LogDir;

	/** e.g. "10 MB", "1 day", "12:00" (--log-rotation). Empty = server default. */
	UPROPERTY(config, EditAnywhere, Category = "Server|Logging", AdvancedDisplay)
	FString LogRotation;

	/** e.g. "5", "1 week", "keep 10 files" (--log-retention). Empty = server default. */
	UPROPERTY(config, EditAnywhere, Category = "Server|Logging", AdvancedDisplay)
	FString LogRetention;

	/** Console log level (--log-level-console). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Logging", AdvancedDisplay)
	ENetSyncServerLogLevel LogLevelConsole = ENetSyncServerLogLevel::Default;

	/** Write the console log as JSON (--log-json-console). */
	UPROPERTY(config, EditAnywhere, Category = "Server|Logging", AdvancedDisplay)
	bool bLogJsonConsole = false;

	/** Snapshot of the settings as a launch config (the version is separate: see GetSanitizedServerVersion). */
	StylyNetSyncEditor::FNetSyncServerLaunchConfig ToLaunchConfig() const;

	/** ServerVersion without characters that could break a shell script ("latest" when empty). */
	FString GetSanitizedServerVersion() const;

	/** Restore every value to its default, except that the discovery port is taken from the open level when possible. */
	void ResetToDefaults();
};
