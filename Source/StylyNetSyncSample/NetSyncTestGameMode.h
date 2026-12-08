#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"

#include "NetSyncTestGameMode.generated.h"

/**
 * Sample / E2E game mode. Spawns an ANetSyncManager when the level has none and configures it from the command line:
 *   -NetSyncRoom=<id>             room id (default: the manager default)
 *   -NetSyncDiscoveryPort=<port>  server discovery UDP port (ServerAddress stays empty = auto discovery)
 *   -NetSyncServerAddress=<ip>    fixed server address instead of discovery
 *   -NetSyncOffline               offline mode
 *   -NetSyncDebugLogs             manager debug logs
 *   -NetSyncTestY=<cm>            Y position of the pawn (per instance offset)
 * With -NetSyncAutoTest=<name> it also spawns the test floor, the test object and the test runner.
 */
UCLASS()
class ANetSyncTestGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ANetSyncTestGameMode();

	virtual void StartPlay() override;
	virtual void RestartPlayer(AController* NewPlayer) override;
};
