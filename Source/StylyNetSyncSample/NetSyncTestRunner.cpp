#include "NetSyncTestRunner.h"

#include "NetSyncAvatarComponent.h"
#include "NetSyncManager.h"
#include "NetSyncMovingFloorComponent.h"
#include "NetSyncObjectComponent.h"
#include "NetSyncTestActors.h"
#include "NetSyncTestLog.h"
#include "NetSyncTestPattern.h"

#include "Components/SceneComponent.h"
#include "EngineUtils.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/Pawn.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

namespace
{
	constexpr double SampleIntervalSeconds = 0.1;
	// The test object is logged faster: the ownership checks measure how quickly it follows a new owner.
	constexpr double ObjectSampleIntervalSeconds = 0.05;
}

ANetSyncTestRunner::ANetSyncTestRunner()
{
	PrimaryActorTick.bCanEverTick = true;
	// After the pawn / floor / object moved, before the NetSync components (TG_PostUpdateWork) send.
	PrimaryActorTick.TickGroup = TG_PostPhysics;
}

FString ANetSyncTestRunner::Hex(const FString& Text)
{
	// UTF-8 bytes as lower case hex: the log stays ASCII, so Japanese text and quotes can be compared byte exactly.
	FTCHARToUTF8 Utf8(*Text);
	FString Out;
	const uint8* Bytes = reinterpret_cast<const uint8*>(Utf8.Get());
	for (int32 Index = 0; Index < Utf8.Length(); ++Index)
	{
		Out += FString::Printf(TEXT("%02x"), Bytes[Index]);
	}
	return Out.IsEmpty() ? FString(TEXT("-")) : Out;
}

FString ANetSyncTestRunner::Vec(const FVector& V)
{
	return FString::Printf(TEXT("%.3f,%.3f,%.3f"), V.X, V.Y, V.Z);
}

void ANetSyncTestRunner::BeginPlay()
{
	Super::BeginPlay();

	const TCHAR* CommandLine = FCommandLine::Get();
	NetSyncTestPattern::GetAutoTestName(TestName);
	FParse::Value(CommandLine, TEXT("NetSyncTestDuration="), DurationSeconds);
	FParse::Value(CommandLine, TEXT("NetSyncTestPeers="), PeersRequired);

	FString RoleText;
	if (FParse::Value(CommandLine, TEXT("NetSyncTestRole="), RoleText))
	{
		Role = RoleText.Equals(TEXT("B"), ESearchCase::IgnoreCase) ? ERole::B
			: RoleText.Equals(TEXT("Offline"), ESearchCase::IgnoreCase) ? ERole::Offline : ERole::A;
	}
	else if (FParse::Param(CommandLine, TEXT("NetSyncOffline")))
	{
		Role = ERole::Offline;
	}
	else
	{
		Role = TestName.Equals(TEXT("A"), ESearchCase::IgnoreCase) ? ERole::A : ERole::B;
	}

	StartTime = NetSyncTestPattern::UnixNow();
	for (TActorIterator<ANetSyncTestFloor> It(GetWorld()); It; ++It)
	{
		Floor = *It;
		break;
	}
	for (TActorIterator<ANetSyncTestObject> It(GetWorld()); It; ++It)
	{
		TestObject = *It;
		break;
	}

	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=runner_begin name=%s role=%d peers=%d duration=%.1f t=%.3f"),
		*TestName, static_cast<int32>(Role), PeersRequired, DurationSeconds, NetSyncTestPattern::UnixNow());
}

bool ANetSyncTestRunner::TryBind()
{
	Manager = ANetSyncManager::GetNetSyncManager(this);
	if (Manager == nullptr)
	{
		for (TActorIterator<ANetSyncManager> It(GetWorld()); It; ++It)
		{
			Manager = *It;
			break;
		}
	}
	if (Manager == nullptr)
	{
		return false;
	}

	Manager->OnReady.AddDynamic(this, &ANetSyncTestRunner::HandleReady);
	Manager->OnAvatarConnected.AddDynamic(this, &ANetSyncTestRunner::HandleAvatarConnected);
	Manager->OnAvatarDisconnected.AddDynamic(this, &ANetSyncTestRunner::HandleAvatarDisconnected);
	Manager->OnRPCReceived.AddDynamic(this, &ANetSyncTestRunner::HandleRpc);
	Manager->OnGlobalVariableChanged.AddDynamic(this, &ANetSyncTestRunner::HandleGlobalVariable);
	Manager->OnClientVariableChanged.AddDynamic(this, &ANetSyncTestRunner::HandleClientVariable);
	if (TestObject != nullptr && TestObject->NetSyncObject != nullptr)
	{
		TestObject->NetSyncObject->OnOwnershipChanged.AddDynamic(this, &ANetSyncTestRunner::HandleOwnershipChanged);
		TestObject->NetSyncObject->OnOwnershipRejected.AddDynamic(this, &ANetSyncTestRunner::HandleOwnershipRejected);
	}
	if (Floor != nullptr && Floor->NetSyncFloor != nullptr)
	{
		Floor->NetSyncFloor->OnLocalAvatarBoarded.AddDynamic(this, &ANetSyncTestRunner::HandleBoarded);
		Floor->NetSyncFloor->OnLocalAvatarLeft.AddDynamic(this, &ANetSyncTestRunner::HandleLeft);
	}
	bBound = true;
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=bound device=%s t=%.3f"), *Manager->GetDeviceId(), NetSyncTestPattern::UnixNow());
	if (Manager->IsReady())
	{
		HandleReady();
	}
	return true;
}

void ANetSyncTestRunner::HandleReady()
{
	bReady = true;
	// Peers that connected before we bound are not seen as events; ready implies the room snapshot is known.
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=ready clientNo=%d device=%s room=%s offline=%d t=%.3f"),
		Manager->GetClientNo(), *Manager->GetDeviceId(), *Manager->GetRoomId(), Manager->IsOfflineMode() ? 1 : 0, NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleAvatarConnected(int32 ClientNo)
{
	RemoteClients.Add(ClientNo);
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=avatar_connected clientNo=%d device=%s t=%.3f"),
		ClientNo, *Manager->GetDeviceIdByClientNo(ClientNo), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleAvatarDisconnected(int32 ClientNo)
{
	RemoteClients.Remove(ClientNo);
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=avatar_disconnected clientNo=%d t=%.3f"), ClientNo, NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleRpc(int32 SenderClientNo, const FString& FunctionName, const TArray<FString>& Args)
{
	TArray<FString> HexArgs;
	for (const FString& Arg : Args)
	{
		HexArgs.Add(Hex(Arg));
	}
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=rpc sender=%d fn=%s argc=%d args_hex=%s t=%.3f"),
		SenderClientNo, *FunctionName, Args.Num(), *FString::Join(HexArgs, TEXT(",")), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleGlobalVariable(const FString& Name, const FString& OldValue, const FString& NewValue)
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=gvar name=%s old_hex=%s new_hex=%s t=%.3f"),
		*Name, *Hex(OldValue), *Hex(NewValue), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleClientVariable(int32 ClientNo, const FString& Name, const FString& OldValue, const FString& NewValue)
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=cvar client=%d name=%s old_hex=%s new_hex=%s t=%.3f"),
		ClientNo, *Name, *Hex(OldValue), *Hex(NewValue), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleOwnershipChanged(int32 NewOwner, int32 PreviousOwner)
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=ownership_changed new=%d prev=%d me=%d t=%.3f"),
		NewOwner, PreviousOwner, Manager != nullptr ? Manager->GetClientNo() : 0, NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleOwnershipRejected(int32 CurrentOwner, int32 ReasonCode)
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=ownership_rejected owner=%d reason=%d t=%.3f"),
		CurrentOwner, ReasonCode, NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleBoarded()
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=floor_boarded floorId=%d t=%.3f"), Floor->NetSyncFloor->GetFloorId(), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::HandleLeft()
{
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=floor_left t=%.3f"), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::DoBroadcasts()
{
	// Japanese text, double and single quotes, a backslash, a comma and a space: must survive the round trip unchanged.
	const FString Text = FString::Printf(TEXT("こんにちは \"世界\" it's a\\b, ok [%s]"), *TestName);
	TArray<FString> Args;
	Args.Add(Text);
	Args.Add(TestName);
	Args.Add(FString());
	Manager->Rpc(TEXT("ue_hello"), Args);

	const FString GlobalName = FString::Printf(TEXT("g_%s"), *TestName);
	const FString ClientName = FString::Printf(TEXT("c_%s"), *TestName);
	const FString GlobalValue = FString::Printf(TEXT("値-%s-\"q\""), *TestName);
	const FString ClientValue = FString::Printf(TEXT("クライアント-%s"), *TestName);
	Manager->SetGlobalVariable(GlobalName, GlobalValue);
	Manager->SetClientVariable(ClientName, ClientValue);
	UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=sent_broadcasts rpc_hex=%s global=%s global_hex=%s client=%s client_hex=%s t=%.3f"),
		*Hex(Text), *GlobalName, *Hex(GlobalValue), *ClientName, *Hex(ClientValue), NetSyncTestPattern::UnixNow());
}

void ANetSyncTestRunner::RunScript(double Now)
{
	if (!bReady)
	{
		return;
	}
	if (ArmedAt < 0.0)
	{
		// Offline needs no peers; the online roles wait for the other UE and the Python client.
		if (Role == ERole::Offline || RemoteClients.Num() >= PeersRequired)
		{
			ArmedAt = Now;
			UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=armed remotes=%d t=%.3f"), RemoteClients.Num(), NetSyncTestPattern::UnixNow());
		}
		return;
	}
	const double Settle = (Role == ERole::Offline) ? 1.0 : 3.0;
	if (T0 < 0.0)
	{
		if (Now - ArmedAt < Settle)
		{
			return;
		}
		T0 = Now;
		UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=script_start t=%.3f"), NetSyncTestPattern::UnixNow());
	}
	const double T = Now - T0;
	UNetSyncObjectComponent* Object = TestObject != nullptr ? TestObject->NetSyncObject.Get() : nullptr;

	if (!bDidBroadcasts)
	{
		bDidBroadcasts = true;
		DoBroadcasts();
	}

	if (Role == ERole::A || Role == ERole::Offline)
	{
		if (!bDidRequest && T >= 1.0 && Object != nullptr)
		{
			bDidRequest = true;
			UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_request t=%.3f"), NetSyncTestPattern::UnixNow());
			Object->RequestOwnership();
		}
		if (Role == ERole::A)
		{
			if (!bDidRelease && T >= 7.0 && Object != nullptr)
			{
				bDidRelease = true;
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_release t=%.3f"), NetSyncTestPattern::UnixNow());
				Object->ReleaseOwnership();
			}
			if (!bDidBoard && T >= 9.0 && Floor != nullptr)
			{
				bDidBoard = true;
				const bool bOk = Floor->NetSyncFloor->BoardLocalAvatar();
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=floor_board result=%d t=%.3f"), bOk ? 1 : 0, NetSyncTestPattern::UnixNow());
			}
			if (!bDidLeave && T >= 21.0 && Floor != nullptr)
			{
				bDidLeave = true;
				Floor->NetSyncFloor->LeaveLocalAvatar();
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=floor_leave t=%.3f"), NetSyncTestPattern::UnixNow());
			}
			if (!bDidRequest2 && T >= 22.0 && Object != nullptr)
			{
				bDidRequest2 = true;
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_request_again t=%.3f"), NetSyncTestPattern::UnixNow());
				Object->RequestOwnership();
			}
			if (!bDidDone && T >= 30.0)
			{
				bDidDone = true;
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=script_done t=%.3f"), NetSyncTestPattern::UnixNow());
			}
		}
		else if (!bDidDone && T >= 4.0)
		{
			bDidDone = true;
			UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=script_done t=%.3f"), NetSyncTestPattern::UnixNow());
		}
	}
	else if (Object != nullptr && Manager != nullptr)
	{
		// Role B: reacts to the ownership of A.
		const int32 Me = Manager->GetClientNo();
		const int32 ObjOwner = Object->GetOwnerClientNo();
		if (ObjOwner != 0 && ObjOwner != Me)
		{
			bSawOwnedByOther = true;
			FreeSince = -1.0;
			if (OwnedByOtherSince < 0.0)
			{
				OwnedByOtherSince = Now;
			}
			if (bReleasedMine && !bTriedWhileOwnedByOther && Now - OwnedByOtherSince >= 1.5)
			{
				bTriedWhileOwnedByOther = true;
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_request_while_owned owner=%d t=%.3f"), ObjOwner, NetSyncTestPattern::UnixNow());
				Object->RequestOwnership();
			}
		}
		else if (ObjOwner == 0)
		{
			OwnedByOtherSince = -1.0;
			if (FreeSince < 0.0)
			{
				FreeSince = Now;
			}
			if (bSawOwnedByOther && !bGotOwnership && Now - FreeSince >= 0.5)
			{
				bGotOwnership = true; // one attempt
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_request_after_release t=%.3f"), NetSyncTestPattern::UnixNow());
				Object->RequestOwnership();
			}
		}
		else if (ObjOwner == Me)
		{
			if (OwnedByMeSince < 0.0)
			{
				OwnedByMeSince = Now;
			}
			if (!bReleasedMine && Now - OwnedByMeSince >= 4.0)
			{
				bReleasedMine = true;
				UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object_release t=%.3f"), NetSyncTestPattern::UnixNow());
				Object->ReleaseOwnership();
			}
		}
	}
}

void ANetSyncTestRunner::LogSamples()
{
	UWorld* World = GetWorld();
	const double Unix = NetSyncTestPattern::UnixNow();

	// Local head.
	APlayerController* Controller = World->GetFirstPlayerController();
	APawn* Pawn = Controller != nullptr ? Controller->GetPawn() : nullptr;
	if (Pawn != nullptr)
	{
		UNetSyncAvatarComponent* Avatar = Pawn->FindComponentByClass<UNetSyncAvatarComponent>();
		USceneComponent* Head = Avatar != nullptr ? Avatar->GetHeadComponent() : nullptr;
		if (Head != nullptr)
		{
			const FTransform HeadWorld = Head->GetComponentTransform();
			FString FloorText = TEXT("-");
			FString FloorYawText = TEXT("0");
			int32 bOnFloor = 0;
			if (Floor != nullptr)
			{
				FloorText = Vec(Floor->GetActorLocation());
				FloorYawText = FString::Printf(TEXT("%.3f"), Floor->GetActorRotation().Yaw);
				bOnFloor = Floor->NetSyncFloor->IsLocalAvatarOnFloor() ? 1 : 0;
			}
			UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=self t=%.3f head=%s yaw=%.3f floor=%s fyaw=%s onfloor=%d"),
				Unix, *Vec(HeadWorld.GetLocation()), HeadWorld.Rotator().Yaw, *FloorText, *FloorYawText, bOnFloor);
		}
	}

	// Remote avatars (heads in the world space of this client).
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		UNetSyncAvatarComponent* Avatar = Actor->FindComponentByClass<UNetSyncAvatarComponent>();
		if (Avatar == nullptr || Avatar->IsLocalAvatar() || !Avatar->IsRemoteInitialized())
		{
			continue;
		}
		USceneComponent* Head = Avatar->GetHeadComponent();
		if (Head == nullptr)
		{
			continue;
		}
		const FTransform HeadWorld = Head->GetComponentTransform();
		const FRotator Rot = HeadWorld.Rotator();
		UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=remote client=%d t=%.3f applied=%d head=%s yaw=%.3f pitch=%.3f roll=%.3f floor=%s fyaw=%.3f"),
			Avatar->GetClientNo(), Unix, Avatar->HasAppliedRemotePose() ? 1 : 0, *Vec(HeadWorld.GetLocation()), Rot.Yaw, Rot.Pitch, Rot.Roll,
			Floor != nullptr ? *Vec(Floor->GetActorLocation()) : TEXT("-"), Floor != nullptr ? Floor->GetActorRotation().Yaw : 0.0);
	}
}

void ANetSyncTestRunner::LogObjectSample()
{
	if (TestObject != nullptr)
	{
		const double Unix = NetSyncTestPattern::UnixNow();
		UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=object t=%.3f owner=%d id=%d pos=%s"),
			Unix, TestObject->NetSyncObject->GetOwnerClientNo(), TestObject->NetSyncObject->GetObjectId(), *Vec(TestObject->GetActorLocation()));
	}
}

void ANetSyncTestRunner::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// Wall clock (not the world clock): the script timing must not depend on the engine time dilation / frame pacing.
	const double Now = NetSyncTestPattern::UnixNow();
	if (!bBound && !TryBind())
	{
		return;
	}

	RunScript(Now);

	if (Now - SampleAccumulator >= SampleIntervalSeconds)
	{
		SampleAccumulator = Now;
		LogSamples();
	}
	if (Now - ObjectSampleAccumulator >= ObjectSampleIntervalSeconds)
	{
		ObjectSampleAccumulator = Now;
		LogObjectSample();
	}

	if (!bExitRequested && Now - StartTime >= DurationSeconds)
	{
		bExitRequested = true;
		UE_LOG(LogStylyNetSyncTest, Display, TEXT("NSTEST event=exit t=%.3f"), NetSyncTestPattern::UnixNow());
		FPlatformMisc::RequestExit(false, TEXT("NetSyncAutoTest"));
	}
}



