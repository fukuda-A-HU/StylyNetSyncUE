#include "NetSyncTestGameMode.h"

#include "NetSyncManager.h"
#include "NetSyncTestActors.h"
#include "NetSyncTestPattern.h"
#include "NetSyncTestPawn.h"
#include "NetSyncTestRunner.h"
#include "NetSyncTestLog.h"

#include "EngineUtils.h"
#include "Engine/World.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

ANetSyncTestGameMode::ANetSyncTestGameMode()
{
	DefaultPawnClass = ANetSyncTestPawn::StaticClass();
}

void ANetSyncTestGameMode::StartPlay()
{
	UWorld* World = GetWorld();
	const TCHAR* CommandLine = FCommandLine::Get();

	if (World != nullptr)
	{
		// The manager first, so that it exists when the other actors begin play.
		bool bHasManager = false;
		for (TActorIterator<ANetSyncManager> It(World); It; ++It)
		{
			bHasManager = true;
			break;
		}
		if (!bHasManager)
		{
			ANetSyncManager* Manager = World->SpawnActorDeferred<ANetSyncManager>(ANetSyncManager::StaticClass(), FTransform::Identity);
			if (Manager != nullptr)
			{
				FString Value;
				if (FParse::Value(CommandLine, TEXT("NetSyncRoom="), Value) && !Value.IsEmpty())
				{
					Manager->RoomId = Value;
				}
				int32 Port = 0;
				if (FParse::Value(CommandLine, TEXT("NetSyncDiscoveryPort="), Port) && Port > 0)
				{
					Manager->ServerDiscoveryPort = Port;
				}
				if (FParse::Value(CommandLine, TEXT("NetSyncServerAddress="), Value))
				{
					Manager->ServerAddress = Value;
				}
				Manager->bOfflineMode = FParse::Param(CommandLine, TEXT("NetSyncOffline"));
				Manager->bEnableDebugLogs = FParse::Param(CommandLine, TEXT("NetSyncDebugLogs"));
				Manager->FinishSpawning(FTransform::Identity);
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=manager_spawned room=%s discoveryPort=%d offline=%d"),
					*Manager->RoomId, Manager->ServerDiscoveryPort, Manager->bOfflineMode ? 1 : 0);
			}
		}

		if (NetSyncTestPattern::IsAutoTest())
		{
			World->SpawnActor<ANetSyncTestFloor>(ANetSyncTestFloor::StaticClass(), FTransform::Identity);
			World->SpawnActor<ANetSyncTestObject>(ANetSyncTestObject::StaticClass(), FTransform::Identity);
			World->SpawnActor<ANetSyncTestRunner>(ANetSyncTestRunner::StaticClass(), FTransform::Identity);
		}
	}

	Super::StartPlay();
}

void ANetSyncTestGameMode::RestartPlayer(AController* NewPlayer)
{
	// No PlayerStart in the (empty) engine map: spawn at a fixed place with a per-instance Y offset.
	double Y = 0.0;
	FParse::Value(FCommandLine::Get(), TEXT("NetSyncTestY="), Y);
	RestartPlayerAtTransform(NewPlayer, FTransform(FRotator::ZeroRotator, FVector(0.0, Y, 0.0)));
}
