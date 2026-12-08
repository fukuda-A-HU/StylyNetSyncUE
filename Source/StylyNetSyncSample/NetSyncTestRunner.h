#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"

#include "NetSyncTestRunner.generated.h"

class ANetSyncManager;
class ANetSyncTestFloor;
class ANetSyncTestObject;
class UNetSyncAvatarComponent;

/**
 * Drives the scripted E2E scenario and writes the structured log (lines "NSTEST event=..."). Spawned by
 * ANetSyncTestGameMode only when -NetSyncAutoTest=<name> is on the command line.
 *
 * Command line:
 *   -NetSyncTestRole=A|B|Offline  script role (default: Offline with -NetSyncOffline, else A for name "A", else B)
 *   -NetSyncTestPeers=<n>         number of remote clients (the other UE and the Python client) to wait for before the script starts
 *   -NetSyncTestDuration=<sec>    exit the process after this many seconds (default 120)
 *
 * Script (T0 = Ready and the peers are known, plus 3 s; offline: Ready plus 1 s):
 *   all roles: broadcast an RPC with Japanese text and quotes, set a Global and a Client variable
 *   A: T0+1 request the object, T0+7 release it, T0+9 board the moving floor, T0+21 leave it, T0+22 request the object
 *      again, T0+30 script_done
 *   B: waits until A released the object, requests it, owns it for 4 s, releases it; when A owns it again, B requests it
 *      once more while A owns it (the server grants the takeover)
 *   Offline: also requests the object (has no effect offline)
 */
UCLASS()
class ANetSyncTestRunner : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncTestRunner();

	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	enum class ERole : uint8
	{
		A,
		B,
		Offline
	};

	UFUNCTION()
	void HandleReady();
	UFUNCTION()
	void HandleAvatarConnected(int32 ClientNo);
	UFUNCTION()
	void HandleAvatarDisconnected(int32 ClientNo);
	UFUNCTION()
	void HandleRpc(int32 SenderClientNo, const FString& FunctionName, const TArray<FString>& Args);
	UFUNCTION()
	void HandleGlobalVariable(const FString& Name, const FString& OldValue, const FString& NewValue);
	UFUNCTION()
	void HandleClientVariable(int32 ClientNo, const FString& Name, const FString& OldValue, const FString& NewValue);
	UFUNCTION()
	void HandleOwnershipChanged(int32 NewOwner, int32 PreviousOwner);
	UFUNCTION()
	void HandleOwnershipRejected(int32 CurrentOwner, int32 ReasonCode);
	UFUNCTION()
	void HandleBoarded();
	UFUNCTION()
	void HandleLeft();

	bool TryBind();
	void RunScript(double Now);
	void LogSamples();
	void LogObjectSample();
	void DoBroadcasts();
	static FString Hex(const FString& Text);
	static FString Vec(const FVector& V);

	UPROPERTY(Transient)
	TObjectPtr<ANetSyncManager> Manager;
	UPROPERTY(Transient)
	TObjectPtr<ANetSyncTestFloor> Floor;
	UPROPERTY(Transient)
	TObjectPtr<ANetSyncTestObject> TestObject;

	FString TestName;
	ERole Role = ERole::A;
	double DurationSeconds = 120.0;
	int32 PeersRequired = 0;

	bool bBound = false;
	bool bReady = false;
	double ArmedAt = -1.0;
	double T0 = -1.0;
	TSet<int32> RemoteClients;

	double SampleAccumulator = 0.0;
	double ObjectSampleAccumulator = 0.0;
	double StartTime = 0.0;

	// Script state
	bool bDidBroadcasts = false;
	bool bDidRequest = false;
	bool bDidRequest2 = false;
	bool bDidRelease = false;
	bool bDidBoard = false;
	bool bDidLeave = false;
	bool bDidDone = false;
	bool bTriedWhileOwnedByOther = false;
	bool bSawOwnedByOther = false;
	bool bGotOwnership = false;
	bool bReleasedMine = false;
	double OwnedByOtherSince = -1.0;
	double FreeSince = -1.0;
	double OwnedByMeSince = -1.0;
	bool bExitRequested = false;
};

