// NetSyncManager.cpp
// Part of the STYLY-NetSync Unreal Engine port.
// Ported from STYLY-NetSync NetSyncManager.cs, AvatarManager.cs, MovingFloorManager.cs and
// OfflineConnectionManager.cs (Apache-2.0), modified for Unreal Engine (see the header).
#include "NetSyncManager.h"

#include "NetSyncAvatarComponent.h"
#include "NetSyncDefaultRemoteAvatar.h"
#include "NetSyncMovingFloorComponent.h"
#include "NetSyncObjectComponent.h"
#include "StylyNetSyncLog.h"

#include "Core/NetSyncClientCore.h"
#include "Core/NetSyncDiscovery.h"
#include "Core/NetSyncSmoothing.h"
#include "Core/NetSyncWire.h"
#include "UE/NetSyncCoordinatesInternal.h"
#include "UE/NetSyncDeviceId.h"
#include "UE/NetSyncMovingFloorInternal.h"
#include "UE/NetSyncNetworkThread.h"
#include "UE/NetSyncStringUtil.h"
#include "UE/NetSyncUESockets.h"

#include "Components/SceneComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"

#include <algorithm>
#include <atomic>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/WindowsHWrapper.h"

namespace
{
	/**
	 * Battery percentage (0..100) from GetSystemPowerStatus, or -1 when there is no battery / the value is unknown.
	 * FPlatformMisc::GetBatteryLevel() can report -1 on Windows although the machine has a battery.
	 */
	int32 NetSyncManagerReadWindowsBatteryPercent()
	{
		SYSTEM_POWER_STATUS Status;
		if (!::GetSystemPowerStatus(&Status))
		{
			return -1;
		}
		// BatteryFlag 128 = no system battery, 255 = status unknown. BatteryLifePercent 255 = unknown.
		if (Status.BatteryFlag == 128 || Status.BatteryFlag == 255 || Status.BatteryLifePercent > 100)
		{
			return -1;
		}
		return static_cast<int32>(Status.BatteryLifePercent);
	}
}

#include "Windows/HideWindowsPlatformTypes.h"
#endif

/** Core call scope (see ANetSyncManager::EnterCoreCall). */
struct FNetSyncCoreCallScope
{
	explicit FNetSyncCoreCallScope(ANetSyncManager* InManager)
		: Manager(InManager)
	{
		Manager->EnterCoreCall();
	}

	~FNetSyncCoreCallScope()
	{
		Manager->LeaveCoreCall();
	}

	FNetSyncCoreCallScope(const FNetSyncCoreCallScope&) = delete;
	FNetSyncCoreCallScope& operator=(const FNetSyncCoreCallScope&) = delete;

	ANetSyncManager* Manager;
};

// ---------------------------------------------------------------------------------------------
// Private state (types of Private/Core are not visible from the public header)
// ---------------------------------------------------------------------------------------------

/** Interpolation state of one Human Presence (Unity: the NetSyncTransformApplier of HumanPresenceManager). */
struct FNetSyncHumanPresenceState
{
	/** Single channel interpolator fed with the physical pose of the client. */
	StylyNetSync::Core::RemotePoseInterpolator Interpolator;
	/** The actor is shown after the first pose was applied. */
	bool bRevealed = false;
};

struct FNetSyncManagerImpl
{
	FNetSyncManagerImpl()
		: ClientCore(FNetSyncUESocketFactories::MakeStreamSocketFactory())
	{
	}

	StylyNetSync::Core::NetSyncClientCore ClientCore;
	/** One per connection, fed with every room broadcast (Unity: NetSyncManager._timeEstimator). */
	StylyNetSync::Core::NetSyncTimeEstimator TimeEstimator;
	TUniquePtr<StylyNetSync::Core::ServerDiscovery> Discovery;
	TUniquePtr<FNetSyncNetworkThread> NetThread;
	/** Per remote client with a Human Presence actor. Game thread only. */
	TMap<int32, TUniquePtr<FNetSyncHumanPresenceState>> HumanPresenceStates;
	/** Read by the log callback, which may run on the network thread. */
	std::atomic<bool> bDebugLogs{false};
	bool bDiscoveredPending = false;
	StylyNetSync::Core::DiscoveredServer Discovered;
};

namespace
{
	/** One manager per game world. Game thread only. */
	TMap<const UWorld*, ANetSyncManager*> NetSyncManagerRegistry;

	void NetSyncManagerRemoveFromRegistry(const ANetSyncManager* Manager)
	{
		for (auto It = NetSyncManagerRegistry.CreateIterator(); It; ++It)
		{
			if (It.Value() == Manager)
			{
				It.RemoveCurrent();
			}
		}
	}

	/** Log callback of the core / discovery. Thread safe: UE_LOG may be called from any thread. */
	StylyNetSync::Net::LogCallback NetSyncManagerMakeLogCallback(const std::atomic<bool>* bDebugLogs)
	{
		return [bDebugLogs](int Level, const std::string& Message)
		{
			const FString Text = NetSyncStr::FromStd(Message);
			switch (Level)
			{
			case StylyNetSync::Net::LogDebug:
				if (bDebugLogs->load())
				{
					UE_LOG(LogStylyNetSync, Log, TEXT("%s"), *Text);
				}
				break;
			case StylyNetSync::Net::LogInfo:
				UE_LOG(LogStylyNetSync, Log, TEXT("%s"), *Text);
				break;
			case StylyNetSync::Net::LogWarning:
				UE_LOG(LogStylyNetSync, Warning, TEXT("%s"), *Text);
				break;
			default:
				UE_LOG(LogStylyNetSync, Error, TEXT("%s"), *Text);
				break;
			}
		};
	}

	FString NetSyncManagerCachedIpPath()
	{
		return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("StylyNetSync"), TEXT("ServerIp.txt"));
	}

	/** PIE instance index parsed from the world package name ("UEDPIE_<n>_Map"), INDEX_NONE outside PIE. */
	int32 NetSyncManagerGetPieInstanceIndex(const UWorld* World)
	{
		if (World == nullptr || World->WorldType != EWorldType::PIE)
		{
			return INDEX_NONE;
		}
		const FString PackageName = World->GetPackage()->GetName();
		const int32 Position = PackageName.Find(TEXT("UEDPIE_"), ESearchCase::CaseSensitive);
		if (Position == INDEX_NONE)
		{
			return INDEX_NONE;
		}
		int32 Index = Position + 7;
		int32 Value = 0;
		bool bAnyDigit = false;
		while (Index < PackageName.Len() && FChar::IsDigit(PackageName[Index]))
		{
			Value = Value * 10 + (PackageName[Index] - TEXT('0'));
			bAnyDigit = true;
			++Index;
		}
		return bAnyDigit ? Value : INDEX_NONE;
	}

	/**
	 * Device id of this world's client.
	 *
	 * PIE with several players in ONE process (Editor Preferences > Play > "Run Under One Process") shares the
	 * persisted GUID of FNetSyncDeviceId (one process, one Saved directory). Two clients with the same device id
	 * would be treated as one client by the server, so the PIE instance index (parsed from the world package
	 * name "UEDPIE_<n>_", which the engine assigns per PIE world and which is known before BeginPlay, unlike
	 * GPlayInEditorID that is only valid while a PIE world is being ticked) is appended: "<guid>-pie<n>".
	 *
	 * Separate processes (multi-process PIE, standalone clients launched on one machine) also share the Saved
	 * directory. A -MultiprocessId=<n> argument adds "-mp<n>"; otherwise use the command line options  -NetSyncDeviceId=<id>  (full override) or  -NetSyncDeviceSuffix=<text>.
	 */
	FString NetSyncManagerBuildDeviceId(const UWorld* World)
	{
		FString Override;
		if (FParse::Value(FCommandLine::Get(), TEXT("NetSyncDeviceId="), Override) && !Override.IsEmpty())
		{
			return Override;
		}

		FString Result = FNetSyncDeviceId::Resolve();
		const int32 PieIndex = NetSyncManagerGetPieInstanceIndex(World);
		if (PieIndex != INDEX_NONE)
		{
			Result += FString::Printf(TEXT("-pie%d"), PieIndex);
		}
		else if (World != nullptr && World->WorldType == EWorldType::PIE)
		{
			Result += FString::Printf(TEXT("-pie-w%u"), World->GetUniqueID());
		}

		// Multi-process PIE ("Run Under One Process" off) and several standalone launches started by the editor
		// each get their own -MultiprocessId=<n> argument (the exact argument name could not be verified against
		// the official docs, so the manual options below still work).
		int32 MultiprocessId = 0;
		if (FParse::Value(FCommandLine::Get(), TEXT("MultiprocessId="), MultiprocessId))
		{
			Result += FString::Printf(TEXT("-mp%d"), MultiprocessId);
		}

		FString Suffix;
		if (FParse::Value(FCommandLine::Get(), TEXT("NetSyncDeviceSuffix="), Suffix) && !Suffix.IsEmpty())
		{
			Result += TEXT("-") + Suffix;
		}
		return Result;
	}

	FString NetSyncManagerSanitizeAddress(const FString& InAddress)
	{
		FString Address = InAddress;
		Address.TrimStartAndEndInline();
		Address.RemoveFromStart(TEXT("tcp://"));
		return Address;
	}

	/** Same limits as the core (names 1..64, values 0..1024 UTF-16 code units): reject obvious garbage before queueing. */
	bool NetSyncManagerIsVariableValid(const FString& Name, const FString& Value)
	{
		return Name.Len() >= 1 && Name.Len() <= 64 && Value.Len() <= 1024;
	}

	constexpr int32 NetSyncManagerMaxPendingOwnershipRequests = 100;
	constexpr int32 NetSyncManagerMaxPreStartVariables = 100;

	constexpr double NetSyncManagerLocalAvatarGraceSeconds = 1.0;
	constexpr double NetSyncManagerDiscoveryRetrySeconds = 5.0; // Unity: DiscoveryRetryDelay
	constexpr int32 NetSyncManagerMaxPreStartOperations = 100;
	constexpr double NetSyncManagerBatteryUpdateIntervalSeconds = 60.0; // Unity: _batteryUpdateInterval
}

// ---------------------------------------------------------------------------------------------
// Construction / lifecycle
// ---------------------------------------------------------------------------------------------

ANetSyncManager::ANetSyncManager()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	// Latest tick group: camera, motion controllers and physics are done, so the avatar pose we send is
	// the final pose of the frame.
	PrimaryActorTick.TickGroup = TG_PostUpdateWork;
	// Keep the connection (heartbeat poses / HELLO, receive, RPC) alive while the game is paused.
	PrimaryActorTick.bTickEvenWhenPaused = true;

	USceneComponent* SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	RootComponent = SceneRoot;

	RemoteAvatarClass = ANetSyncDefaultRemoteAvatar::StaticClass();
}

void ANetSyncManager::PostInitializeComponents()
{
	Super::PostInitializeComponents();

	// Editor viewport worlds and dedicated servers get no networking. The registry entry is made here (not in
	// BeginPlay) so that components can find the manager in their own BeginPlay regardless of actor order.
	UWorld* World = GetWorld();
	// PIE "Play As Client" also creates a dedicated server world inside the editor process: no networking there.
	if (World == nullptr || !World->IsGameWorld() || IsRunningDedicatedServer() || World->GetNetMode() == NM_DedicatedServer)
	{
		return;
	}

	ANetSyncManager** Existing = NetSyncManagerRegistry.Find(World);
	if (Existing != nullptr && *Existing != this && IsValid(*Existing))
	{
		bIsDuplicateInstance = true;
		UE_LOG(LogStylyNetSync, Warning, TEXT("Duplicate NetSyncManager '%s' ignored; the active instance is '%s'. Keep only one NetSyncManager per world."),
			*GetName(), *GetNameSafe(*Existing));
		return;
	}
	NetSyncManagerRegistry.Add(World, this);

	Impl = new FNetSyncManagerImpl();
	Impl->ClientCore.SetLogCallback(NetSyncManagerMakeLogCallback(&Impl->bDebugLogs));
	BindCoreCallbacks();
}

void ANetSyncManager::BeginPlay()
{
	Super::BeginPlay();

	if (bIsDuplicateInstance)
	{
		Destroy();
		return;
	}
	if (Impl == nullptr)
	{
		return;
	}

	BeginPlayTime = FPlatformTime::Seconds();
	Impl->bDebugLogs.store(bEnableDebugLogs);

	DeviceId = NetSyncManagerBuildDeviceId(GetWorld());
	UE_LOG(LogStylyNetSync, Log, TEXT("STYLY-NetSync version %s, device id %s"), *GetVersion(), *DeviceId);

	ConnectState = EConnectState::WaitingForStart;

	// Moving floors: remote avatars re-project their floor-local samples once more after every actor ticked
	// (Unity: MovingFloorLateApplier, LateUpdate order 10000).
	if (!PostActorTickHandle.IsValid())
	{
		PostActorTickHandle = FWorldDelegates::OnWorldPostActorTick.AddUObject(this, &ANetSyncManager::HandleWorldPostActorTick);
	}
}

void ANetSyncManager::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// Order: stop the network thread -> stop the core -> destroy the remote avatars.
	if (PostActorTickHandle.IsValid())
	{
		FWorldDelegates::OnWorldPostActorTick.Remove(PostActorTickHandle);
		PostActorTickHandle.Reset();
	}
	ShutdownNetwork();
	ShutdownScene();
	NetSyncManagerRemoveFromRegistry(this);

	Super::EndPlay(EndPlayReason);
}

void ANetSyncManager::BeginDestroy()
{
	// Safety net when EndPlay did not run (e.g. garbage collected without BeginPlay). Touches no other UObject.
	if (PostActorTickHandle.IsValid())
	{
		FWorldDelegates::OnWorldPostActorTick.Remove(PostActorTickHandle);
		PostActorTickHandle.Reset();
	}
	ShutdownNetwork();
	NetSyncManagerRemoveFromRegistry(this);

	Super::BeginDestroy();
}

void ANetSyncManager::ShutdownNetwork()
{
	if (Impl == nullptr)
	{
		return;
	}
	bShuttingDown = true;

	if (Impl->NetThread.IsValid())
	{
		Impl->NetThread->StopAndJoin();
		Impl->NetThread.Reset();
	}
	if (Impl->Discovery.IsValid())
	{
		Impl->Discovery->Stop();
		Impl->Discovery.Reset();
	}
	PreStartOperations.Reset();
	PreStartVariableKeys.Reset();
	PendingOwnershipRequests.Reset();

	if (CoreCallDepth > 0)
	{
		// Destroyed from inside a core callback: the core is still executing a call (Tick, a variable setter, ...) that
		// uses it. Stop and delete it right after the outermost call returned (LeaveCoreCall).
		bDeferredImplDestroy = true;
		return;
	}
	Impl->ClientCore.Stop();
	DestroyImpl();
}

void ANetSyncManager::EnterCoreCall()
{
	++CoreCallDepth;
}

void ANetSyncManager::LeaveCoreCall()
{
	if (--CoreCallDepth > 0)
	{
		return;
	}
	CoreCallDepth = 0;

	if (bDeferredImplDestroy)
	{
		// The manager was destroyed from inside a callback (see ShutdownNetwork).
		bDeferredImplDestroy = false;
		bHasPendingRoomChange = false;
		if (Impl != nullptr)
		{
			Impl->ClientCore.Stop();
			DestroyImpl();
		}
		return;
	}

	if (bHasPendingRoomChange && !bShuttingDown && Impl != nullptr)
	{
		// SetRoomId was called from inside a callback: apply it now that the outermost core call has returned.
		bHasPendingRoomChange = false;
		const FString RequestedRoom = PendingRoomId;
		PendingRoomId.Reset();
		SetRoomId(RequestedRoom);
	}
}

void ANetSyncManager::DestroyImpl()
{
	delete Impl;
	Impl = nullptr;
}

void ANetSyncManager::ShutdownScene()
{
	DestroyAllRemoteAvatars();
	DestroyAllHumanPresences();

	const TArray<TWeakObjectPtr<UNetSyncAvatarComponent>> Avatars = AvatarComponents;
	AvatarComponents.Reset();
	RemoteAvatarComponents.Reset();
	LocalAvatar.Reset();
	for (const TWeakObjectPtr<UNetSyncAvatarComponent>& Avatar : Avatars)
	{
		if (UNetSyncAvatarComponent* AvatarComponent = Avatar.Get())
		{
			AvatarComponent->OnManagerShutdownInternal();
		}
	}

	TArray<TWeakObjectPtr<UNetSyncObjectComponent>> Objects;
	ObjectComponents.GenerateValueArray(Objects);
	ObjectComponents.Reset();
	for (const TWeakObjectPtr<UNetSyncObjectComponent>& Object : Objects)
	{
		if (UNetSyncObjectComponent* ObjectComponent = Object.Get())
		{
			ObjectComponent->OnManagerShutdownInternal();
		}
	}

	const TArray<TWeakObjectPtr<UNetSyncMovingFloorComponent>> Floors = MovingFloorComponents;
	MovingFloorComponents.Reset();
	for (const TWeakObjectPtr<UNetSyncMovingFloorComponent>& Floor : Floors)
	{
		if (UNetSyncMovingFloorComponent* FloorComponent = Floor.Get())
		{
			FloorComponent->OnManagerShutdownInternal();
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Tick / connection state machine
// ---------------------------------------------------------------------------------------------

bool ANetSyncManager::CanStartCoreNow(double Now) const
{
	// Unity decides stealth from the local avatar prefab at Awake. Here the local avatar component registers
	// itself on its first tick, so give it a moment before connecting as an (automatic) stealth client.
	if (bStealthMode || LocalAvatar.IsValid())
	{
		return true;
	}
	return (Now - BeginPlayTime) >= NetSyncManagerLocalAvatarGraceSeconds;
}

void ANetSyncManager::BeginDiscovery(double Now)
{
	namespace Core = StylyNetSync::Core;

	Core::DiscoveryDependencies Deps;
	Deps.StreamFactory = FNetSyncUESocketFactories::MakeStreamSocketFactory();
	Deps.DatagramFactory = FNetSyncUESocketFactories::MakeDatagramSocketFactory();
	Deps.LocalAddresses = FNetSyncUESocketFactories::MakeLocalAddressProvider();
	// Cached server ip: a small file under ProjectSavedDir (Unity: PlayerPrefs).
	Deps.LoadCachedIp = []() -> std::string
	{
		FString Text;
		if (FFileHelper::LoadFileToString(Text, *NetSyncManagerCachedIpPath()))
		{
			Text.TrimStartAndEndInline();
			return NetSyncStr::ToStd(Text);
		}
		return std::string();
	};
	Deps.SaveCachedIp = [](const std::string& Ip)
	{
		const FString Path = NetSyncManagerCachedIpPath();
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
		FFileHelper::SaveStringToFile(NetSyncStr::FromStd(Ip), *Path);
	};
	Deps.ClearCachedIp = []()
	{
		IFileManager::Get().Delete(*NetSyncManagerCachedIpPath(), false, false, true);
	};
	Deps.Log = NetSyncManagerMakeLogCallback(&Impl->bDebugLogs);
	FNetSyncManagerImpl* ImplPointer = Impl;
	Deps.OnServerDiscovered = [ImplPointer](const Core::DiscoveredServer& Server)
	{
		// Called from inside Poll(); the result is consumed by Tick() after Poll() returned.
		ImplPointer->Discovered = Server;
		ImplPointer->bDiscoveredPending = true;
	};

	Impl->Discovery = MakeUnique<Core::ServerDiscovery>(MoveTemp(Deps));
	Impl->Discovery->Config.ServerDiscoveryPort = static_cast<uint16_t>(FMath::Clamp(ServerDiscoveryPort, 1, 65535));
	Impl->Discovery->Config.EnableDebugLogs = bEnableDebugLogs;
#if PLATFORM_IOS
	// Same as the original: UDP broadcast needs a special entitlement on iOS, use the TCP subnet scan.
	Impl->Discovery->Config.Mode = Core::DiscoveryMode::TcpSubnetScan;
#endif
	Impl->bDiscoveredPending = false;
	NextDiscoveryAttemptTime = 0.0;
	Impl->Discovery->Start(Now);
	ConnectState = EConnectState::Discovering;
	UE_LOG(LogStylyNetSync, Log, TEXT("ServerAddress is empty: discovering the NetSync server on the local network (UDP port %d)"), ServerDiscoveryPort);
}

bool ANetSyncManager::StartCore(const FString& Host, int32 ControlPort, int32 TransformPort, int32 PubPort)
{
	namespace Core = StylyNetSync::Core;

	Core::NetSyncClientConfig Config;
	Config.ServerHost = NetSyncStr::ToStd(Host);
	Config.ControlPort = static_cast<uint16_t>(ControlPort);
	Config.TransformPort = static_cast<uint16_t>(TransformPort);
	Config.PubPort = static_cast<uint16_t>(PubPort);
	Config.RoomId = NetSyncStr::ToStd(RoomId);
	Config.DeviceId = NetSyncStr::ToStd(DeviceId);
	Config.bStealthMode = ComputeDesiredStealth();
	Config.TransformSendRate = TransformSendRate;
	Config.bClearClientVariablesOnStart = bClearClientVariablesOnStart;
	Config.bLogNetworkTraffic = bLogNetworkTraffic;
	// Offline mode: no sockets are ever created (host / ports are ignored) and no network thread is needed.
	Config.bOfflineMode = bOfflineMode;
	Config.RpcLimit = ConfiguredRpcLimit;
	Config.RpcWindowSeconds = ConfiguredRpcWindow;
	Config.RpcWarnCooldownSeconds = ConfiguredRpcWarnCooldown;

	if (!Impl->ClientCore.Start(Config))
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("Could not start NetSync (room '%s'): invalid room id or device id"), *RoomId);
		ConnectState = EConnectState::Failed;
		return false;
	}

	// Moving floor: the core dropped the local boarding state in Start(). A boarding made before the connection
	// existed is applied again (the variable is queued until the handshake).
	if (PendingBoardFloorId != 0u)
	{
		const uint32 BoardFloorId = PendingBoardFloorId;
		PendingBoardFloorId = 0u;
		FNetSyncCoreCallScope Scope(this);
		Impl->ClientCore.BoardLocalAvatarOnMovingFloor(BoardFloorId);
	}
	if (Impl == nullptr || bShuttingDown)
	{
		return false;
	}

	// The core clock (CurrentTime) stays 0 until the first Tick / PumpNetwork. Operations replayed below would
	// stamp their queue entries with EnqueuedAt = 0 and expire (RPC TTL, control TTL) at once, so advance the
	// clock first.
	if (Config.bOfflineMode)
	{
		// Offline mode, Unity order: what the game set before the connection existed (variables, RPCs, ownership,
		// boarding) is written first and its events fire BEFORE OnReady, because the connection is only made in
		// the first Tick. PumpNetwork creates no sockets offline, it only advances the core clock.
		Impl->ClientCore.PumpNetwork(FPlatformTime::Seconds());
		ConnectState = EConnectState::Running;
		UE_LOG(LogStylyNetSync, Log, TEXT("Offline mode: no server connection is made (client number 1, RPCs and variables stay local)"));

		ReplayPreStartOperations();
		if (Impl == nullptr || bShuttingDown)
		{
			return false;
		}

		// The first Tick "connects" (clientNo 1, queued self operations flushed, OnReady), so callbacks fire.
		{
			FNetSyncCoreCallScope Scope(this);
			Impl->ClientCore.Tick(FPlatformTime::Seconds());
		}
		return Impl != nullptr && !bShuttingDown;
	}

	// Online no callbacks can fire yet (nothing was received).
	{
		FNetSyncCoreCallScope Scope(this);
		Impl->ClientCore.Tick(FPlatformTime::Seconds());
	}
	if (Impl == nullptr || bShuttingDown)
	{
		// The manager was destroyed from inside a callback (see ShutdownNetwork).
		return false;
	}

	// Network thread: PumpNetwork() keeps running while it did work, and the thread sleeps ~1 ms after every
	// burst (the burst is bounded so that StopAndJoin() is never delayed for long).
	Core::NetSyncClientCore* CorePointer = &Impl->ClientCore;
	Impl->NetThread = MakeUnique<FNetSyncNetworkThread>(
		[CorePointer]()
		{
			int32 Passes = 0;
			while (CorePointer->PumpNetwork(FPlatformTime::Seconds()) && ++Passes < 32)
			{
			}
		},
		TEXT("StylyNetSyncNetwork"), 0.001f);
	if (!Impl->NetThread->Start())
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("Could not create the NetSync network thread"));
		Impl->NetThread.Reset();
		Impl->ClientCore.Stop();
		ConnectState = EConnectState::Failed;
		return false;
	}

	ConnectState = EConnectState::Running;

	// Replay what the game issued before the connection existed (RPC, variables).
	ReplayPreStartOperations();
	return Impl != nullptr && !bShuttingDown;
}

void ANetSyncManager::ReplayPreStartOperations()
{
	TArray<TFunction<void()>> Operations = MoveTemp(PreStartOperations);
	PreStartOperations.Reset();
	PreStartVariableKeys.Reset();
	// One scope around the whole replay: an operation can fire callbacks (offline variables) that destroy the manager or
	// switch the room; both are handled when the scope ends.
	FNetSyncCoreCallScope Scope(this);
	for (const TFunction<void()>& Operation : Operations)
	{
		if (Impl == nullptr || bShuttingDown)
		{
			break;
		}
		Operation();
	}
}

void ANetSyncManager::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	if (Impl == nullptr || bShuttingDown || !HasActorBegunPlay())
	{
		return;
	}

	namespace Core = StylyNetSync::Core;
	const double Now = FPlatformTime::Seconds();
	Impl->bDebugLogs.store(bEnableDebugLogs);

	// Moving floors: the rig carry already ran in the floor components (TG_PostPhysics). Raise the boarding events that
	// were caused by the manager API / a room change.
	TickMovingFloors();
	if (Impl == nullptr || bShuttingDown)
	{
		// A boarding event handler destroyed this manager.
		return;
	}

	switch (ConnectState)
	{
	case EConnectState::WaitingForStart:
	{
		if (bOfflineMode)
		{
			// Offline mode: neither discovery nor sockets, and no local avatar grace period (nothing is sent anywhere).
			StartCore(FString(), 0, 0, 0);
			break;
		}
		const FString Address = NetSyncManagerSanitizeAddress(ServerAddress);
		if (!Address.IsEmpty())
		{
			if (CanStartCoreNow(Now))
			{
				StartCore(Address, 5555, 5557, 5556); // Unity: fixed default ports for an explicit address.
			}
		}
		else
		{
			BeginDiscovery(Now);
		}
		break;
	}

	case EConnectState::Discovering:
	{
		if (Impl->Discovery.IsValid())
		{
			Impl->Discovery->Poll(Now);
		}
		if (Impl->bDiscoveredPending)
		{
			if (CanStartCoreNow(Now))
			{
				const Core::DiscoveredServer Server = Impl->Discovered;
				Impl->bDiscoveredPending = false;
				Impl->Discovery.Reset();
				UE_LOG(LogStylyNetSync, Log, TEXT("Server discovered: %s (control:%d, transform:%d, pub:%d, rest:%d, name:%s)"),
					*NetSyncStr::FromStd(Server.Ip), Server.ControlPort, Server.TransformPort, Server.PubPort, Server.RestApiPort,
					*NetSyncStr::FromStd(Server.ServerName));
				StartCore(NetSyncStr::FromStd(Server.Ip), Server.ControlPort, Server.TransformPort, Server.PubPort);
			}
		}
		else if (Impl->Discovery.IsValid() && Impl->Discovery->GetState() == Core::DiscoveryState::Failed)
		{
			// Nothing found / no usable socket: retry every few seconds (Unity: DiscoveryRetryDelay).
			if (NextDiscoveryAttemptTime <= 0.0)
			{
				NextDiscoveryAttemptTime = Now + NetSyncManagerDiscoveryRetrySeconds;
			}
			else if (Now >= NextDiscoveryAttemptTime)
			{
				NextDiscoveryAttemptTime = 0.0;
				Impl->Discovery->Start(Now);
			}
		}
		break;
	}

	case EConnectState::Running:
	{
		// All core callbacks (avatars, RPC, variables, ownership, ...) fire inside this call. When the scope ends the
		// deferred work runs: freeing the core of a manager that was destroyed from a callback, and a SetRoomId that was
		// requested from a callback.
		{
			FNetSyncCoreCallScope Scope(this);
			Impl->ClientCore.Tick(Now);
		}
		if (Impl == nullptr || bShuttingDown)
		{
			break;
		}

		ClientNo = Impl->ClientCore.GetClientNo();
		RefreshStealth();
		ResendMovingFloorIfNeeded();
		CleanupDestroyedRemoteAvatars();
		FlushPendingOwnershipRequests();
		TickHumanPresences(DeltaSeconds, Now);
		UpdateBatteryLevel(Now);
		break;
	}

	case EConnectState::Failed:
	default:
		break;
	}
}

bool ANetSyncManager::ComputeDesiredStealth() const
{
	// Offline there is no server (no heartbeat, nobody sees the poses): stealth is only the visible flag, decided by
	// bStealthMode alone. Otherwise the first tick(s) before the local avatar registers would count as stealth.
	if (bOfflineMode)
	{
		return bStealthMode;
	}
	// No local avatar means stealth (Unity: no local avatar prefab). Without it the client would send neither
	// poses nor the stealth HELLO heartbeat and the server would drop it after 5 s.
	return bStealthMode || !LocalAvatar.IsValid();
}

void ANetSyncManager::RefreshStealth()
{
	if (Impl == nullptr)
	{
		return;
	}
	const bool bDesired = ComputeDesiredStealth();
	if (Impl->ClientCore.IsStealthMode() != bDesired)
	{
		// A HELLO with the new flag is sent immediately (also covers the local avatar appearing late).
		Impl->ClientCore.SetStealthMode(bDesired);
		UE_LOG(LogStylyNetSync, Log, TEXT("Stealth mode %s"), bDesired ? TEXT("enabled") : TEXT("disabled"));
	}
}

// ---------------------------------------------------------------------------------------------
// Core callbacks
// ---------------------------------------------------------------------------------------------

void ANetSyncManager::BindCoreCallbacks()
{
	namespace Core = StylyNetSync::Core;
	Core::NetSyncCallbacks& Callbacks = Impl->ClientCore.Callbacks;

	// The core is owned by this manager and only calls back from inside Tick(), which the manager itself
	// drives, so capturing "this" is safe (nothing fires after the core is stopped / destroyed).
	Callbacks.OnAvatarConnected = [this](int NewClientNo)
	{
		if (bShuttingDown)
		{
			return;
		}
		SpawnRemoteAvatar(NewClientNo);
		SpawnHumanPresence(NewClientNo);
		OnAvatarConnected.Broadcast(NewClientNo);
	};

	Callbacks.OnAvatarDisconnected = [this](int GoneClientNo)
	{
		if (bShuttingDown)
		{
			return;
		}
		RemoveRemoteAvatar(GoneClientNo);
		RemoveHumanPresence(GoneClientNo);
		OnAvatarDisconnected.Broadcast(GoneClientNo);
	};

	Callbacks.OnRpcReceived = [this](int SenderClientNo, const std::string& FunctionName, const std::vector<std::string>& Args)
	{
		if (bShuttingDown)
		{
			return;
		}
		OnRPCReceived.Broadcast(SenderClientNo, NetSyncStr::FromStd(FunctionName), NetSyncStr::FromStdVector(Args));
	};

	Callbacks.OnGlobalVariableChanged = [this](const std::string& Name, const std::optional<std::string>& OldValue,
		const std::optional<std::string>& NewValue)
	{
		if (bShuttingDown)
		{
			return;
		}
		OnGlobalVariableChanged.Broadcast(NetSyncStr::FromStd(Name), OldValue.has_value() ? NetSyncStr::FromStd(*OldValue) : FString(),
			NewValue.has_value() ? NetSyncStr::FromStd(*NewValue) : FString());
	};

	Callbacks.OnClientVariableChanged = [this](int VariableClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
		const std::optional<std::string>& NewValue)
	{
		if (bShuttingDown)
		{
			return;
		}
		const FString NameText = NetSyncStr::FromStd(Name);
		const FString OldText = OldValue.has_value() ? NetSyncStr::FromStd(*OldValue) : FString();
		const FString NewText = NewValue.has_value() ? NetSyncStr::FromStd(*NewValue) : FString();
		OnClientVariableChanged.Broadcast(VariableClientNo, NameText, OldText, NewText);

		// Per-avatar event (Unity NetSyncAvatar.HandleClientVariableChanged). Iterate a copy: handlers may
		// destroy avatars.
		const TArray<TWeakObjectPtr<UNetSyncAvatarComponent>> Snapshot = AvatarComponents;
		for (const TWeakObjectPtr<UNetSyncAvatarComponent>& Avatar : Snapshot)
		{
			UNetSyncAvatarComponent* AvatarComponent = Avatar.Get();
			if (AvatarComponent != nullptr && AvatarComponent->GetClientNo() == VariableClientNo)
			{
				AvatarComponent->NotifyClientVariableChangedInternal(NameText, OldText, NewText);
			}
		}
	};

	Callbacks.OnReady = [this]()
	{
		if (bShuttingDown)
		{
			return;
		}
		UE_LOG(LogStylyNetSync, Log, TEXT("NetSync is ready (connected, handshaken and network variables synced)"));
		// Unity: the battery level is published right after the connection (the variable is set from Tick, not from
		// inside this core callback).
		bBatteryUpdateDue = true;
		// The server forgot the floor variable of the old session: send it again from Tick while on a floor.
		bMovingFloorResendDue = true;
		OnReady.Broadcast();
	};

	Callbacks.OnVersionMismatch = [this](const std::string& ServerVersion, const std::string& ClientVersion)
	{
		if (bShuttingDown)
		{
			return;
		}
		UE_LOG(LogStylyNetSync, Error, TEXT("Version mismatch: server %s, client %s. Networking stopped."),
			*NetSyncStr::FromStd(ServerVersion), *NetSyncStr::FromStd(ClientVersion));
		OnVersionMismatch.Broadcast(NetSyncStr::FromStd(ServerVersion), NetSyncStr::FromStd(ClientVersion));
	};

	Callbacks.OnLocalClientNoAssigned = [this](int AssignedClientNo)
	{
		ClientNo = AssignedClientNo;
		UE_LOG(LogStylyNetSync, Log, TEXT("Local client number assigned: %d"), AssignedClientNo);
	};

	Callbacks.OnConnectionStateChanged = [this](bool bConnected)
	{
		UE_LOG(LogStylyNetSync, Log, TEXT("NetSync server connection %s"), bConnected ? TEXT("established") : TEXT("lost"));
		if (!bConnected && !bShuttingDown)
		{
			// Session lost: the pose sequence of every owner restarts after the reconnect, so old interpolation
			// history would make the new poses look "old".
			ResetObjectSyncStatesInternal();
		}
	};

	// Room poses: feed the time estimator (once per broadcast, like MessageProcessor.cs) and the snapshots
	// of the remote avatars. OnAvatarConnected has already fired for new clients, so their avatar exists.
	Callbacks.OnRoomPoseUpdate = [this](const Core::RemoteRoomPoseUpdate& Update)
	{
		if (bShuttingDown || Impl == nullptr)
		{
			return;
		}
		Impl->TimeEstimator.OnRoomBroadcast(Update.BroadcastTime, Update.ReceiveTime);
		const double Now = FPlatformTime::Seconds();
		for (const StylyNetSync::Wire::ClientTransformData& Client : Update.Clients)
		{
			const TWeakObjectPtr<UNetSyncAvatarComponent>* Found = RemoteAvatarComponents.Find(Client.ClientNo);
			UNetSyncAvatarComponent* AvatarComponent = Found != nullptr ? Found->Get() : nullptr;
			if (AvatarComponent != nullptr)
			{
				AvatarComponent->ReceiveRemotePoseInternal(Client, Now);
			}

			// Human Presence (Unity MessageProcessor: UpdateHumanPresenceTransform). Fed with the physical pose that was
			// reconstructed from the head pose and the XR origin delta; only yaw is used.
			// Moving floor: Unity does NOT feed presence from floor-local poses (PoseFlags.MovingFloorLocal; the physical
			// slot of such a pose is the real HMD pose, but it is not reconstructed from the xr origin delta). The presence
			// of a floor rider is set from the smoothed physical sample of the remote avatar instead
			// (UpdateBoundHumanPresenceFromPhysical): UNetSyncAvatarComponent::ApplyRemoteOutput calls
			// SetHumanPresenceTransformImmediateInternal with RemotePoseOutput::HumanPresence while the floor is applied.
			const TUniquePtr<FNetSyncHumanPresenceState>* PresenceState = Impl->HumanPresenceStates.Find(Client.ClientNo);
			const bool bMovingFloorLocal = (Client.Flags & StylyNetSync::Wire::PoseFlags::MovingFloorLocal) != 0;
			const bool bPhysicalValid = (Client.Flags & StylyNetSync::Wire::PoseFlags::PhysicalValid) != 0;
			if (PresenceState != nullptr && PresenceState->IsValid() && !bMovingFloorLocal && bPhysicalValid)
			{
				const float YawDegrees = StylyNetSync::Wire::QuaternionToYawDegrees(Client.Physical.Rotation);
				(*PresenceState)->Interpolator.AddSingleSnapshot(Client.PoseTime, Client.PoseSeq, Client.Physical.Position,
					StylyNetSync::Wire::QuaternionFromYawDegrees(YawDegrees), Update.BroadcastTime, Now);
			}
		}
	};

	Callbacks.OnObjectStateUpdate = [this](const Core::ObjectStateUpdate& Update)
	{
		if (bShuttingDown)
		{
			return;
		}
		const TWeakObjectPtr<UNetSyncObjectComponent>* Found = ObjectComponents.Find(Update.State.ObjectId);
		UNetSyncObjectComponent* ObjectComponent = Found != nullptr ? Found->Get() : nullptr;
		if (ObjectComponent != nullptr)
		{
			ObjectComponent->ReceiveObjectStateInternal(Update, FPlatformTime::Seconds());
		}
	};

	Callbacks.OnObjectOwnershipChanged = [this](uint32_t ChangedObjectId, int NewOwnerClientNo, int PreviousOwnerClientNo)
	{
		if (bShuttingDown)
		{
			return;
		}
		const TWeakObjectPtr<UNetSyncObjectComponent>* Found = ObjectComponents.Find(ChangedObjectId);
		UNetSyncObjectComponent* ObjectComponent = Found != nullptr ? Found->Get() : nullptr;
		if (ObjectComponent != nullptr)
		{
			ObjectComponent->HandleOwnershipChangedInternal(NewOwnerClientNo, PreviousOwnerClientNo);
		}
	};

	Callbacks.OnObjectOwnershipRejected = [this](uint32_t RejectedObjectId, int CurrentOwnerClientNo, uint8_t ReasonCode)
	{
		if (bShuttingDown)
		{
			return;
		}
		UE_LOG(LogStylyNetSync, Log, TEXT("Ownership rejected: object 0x%08X (owner=%d, reason=%d)"), RejectedObjectId, CurrentOwnerClientNo, static_cast<int32>(ReasonCode));
		const TWeakObjectPtr<UNetSyncObjectComponent>* Found = ObjectComponents.Find(RejectedObjectId);
		UNetSyncObjectComponent* ObjectComponent = Found != nullptr ? Found->Get() : nullptr;
		if (ObjectComponent != nullptr)
		{
			ObjectComponent->HandleOwnershipRejectedInternal(CurrentOwnerClientNo, static_cast<int32>(ReasonCode));
		}
	};
}

// ---------------------------------------------------------------------------------------------
// Remote avatars
// ---------------------------------------------------------------------------------------------

void ANetSyncManager::SpawnRemoteAvatar(int32 InClientNo)
{
	UClass* AvatarClass = RemoteAvatarClass.Get();
	if (AvatarClass == nullptr)
	{
		return;
	}
	if (const TObjectPtr<AActor>* Existing = RemoteAvatars.Find(InClientNo))
	{
		if (IsValid(Existing->Get()))
		{
			return;
		}
		// The game destroyed the avatar: drop the stale entry and spawn a new one.
		RemoteAvatars.Remove(InClientNo);
		RemoteAvatarComponents.Remove(InClientNo);
	}
	UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return;
	}
	const FString RemoteDeviceId = GetDeviceIdByClientNo(InClientNo);
	if (RemoteDeviceId.IsEmpty())
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("Cannot spawn remote avatar %d without device id"), InClientNo);
		return;
	}

	// The manager is the owner of the spawned actor: that is how UNetSyncAvatarComponent::BeginPlay (which
	// runs inside SpawnActor) knows it is a remote avatar. A plain SpawnActor (not deferred) is used because
	// components added in a Blueprint are only created at the end of the deferred spawn.
	FActorSpawnParameters SpawnParameters;
	SpawnParameters.Owner = this;
	SpawnParameters.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	// The avatar component reads the identity in its BeginPlay (inside SpawnActor).
	PendingRemoteClientNo = InClientNo;
	PendingRemoteDeviceId = RemoteDeviceId;
	bHasPendingRemoteInit = true;
	AActor* Avatar = World->SpawnActor<AActor>(AvatarClass, FTransform::Identity, SpawnParameters);
	bHasPendingRemoteInit = false;
	PendingRemoteDeviceId.Reset();
	if (Avatar == nullptr)
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("Could not spawn remote avatar %d (class '%s')"), InClientNo, *AvatarClass->GetName());
		return;
	}

	UNetSyncAvatarComponent* AvatarComponent = Avatar->FindComponentByClass<UNetSyncAvatarComponent>();
	if (AvatarComponent == nullptr)
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("RemoteAvatarClass '%s' requires a NetSyncAvatarComponent"), *AvatarClass->GetName());
		Avatar->Destroy();
		return;
	}

	AvatarComponent->InitializeRemoteInternal(this, InClientNo, RemoteDeviceId);
	RemoteAvatars.Add(InClientNo, Avatar);
	RemoteAvatarComponents.Add(InClientNo, AvatarComponent);
	UE_LOG(LogStylyNetSync, Log, TEXT("Remote avatar spawned: clientNo=%d, deviceId=%s"), InClientNo, *RemoteDeviceId);
}

void ANetSyncManager::CleanupDestroyedRemoteAvatars()
{
	TArray<int32> Removed;
	for (auto It = RemoteAvatars.CreateIterator(); It; ++It)
	{
		if (!IsValid(It.Value().Get()))
		{
			Removed.Add(It.Key());
			It.RemoveCurrent();
		}
	}
	if (Removed.Num() == 0)
	{
		return;
	}
	for (const int32 RemovedClientNo : Removed)
	{
		RemoteAvatarComponents.Remove(RemovedClientNo);
	}
	if (Impl == nullptr)
	{
		return;
	}
	// A user-destroyed avatar of a client that is still connected is spawned again.
	const std::vector<int> Alive = Impl->ClientCore.GetAliveClients(false);
	for (const int32 RemovedClientNo : Removed)
	{
		if (RemovedClientNo != ClientNo && std::find(Alive.begin(), Alive.end(), static_cast<int>(RemovedClientNo)) != Alive.end())
		{
			SpawnRemoteAvatar(RemovedClientNo);
		}
	}
}

void ANetSyncManager::RemoveRemoteAvatar(int32 InClientNo)
{
	RemoteAvatarComponents.Remove(InClientNo);
	TObjectPtr<AActor> Avatar;
	if (RemoteAvatars.RemoveAndCopyValue(InClientNo, Avatar))
	{
		if (Avatar != nullptr)
		{
			Avatar->Destroy();
		}
		UE_LOG(LogStylyNetSync, Log, TEXT("Remote avatar removed: clientNo=%d"), InClientNo);
	}
}

void ANetSyncManager::DestroyAllRemoteAvatars()
{
	TArray<TObjectPtr<AActor>> Avatars;
	RemoteAvatars.GenerateValueArray(Avatars);
	RemoteAvatars.Reset();
	RemoteAvatarComponents.Reset();
	for (const TObjectPtr<AActor>& Avatar : Avatars)
	{
		if (Avatar != nullptr)
		{
			Avatar->Destroy();
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Human Presence (Unity HumanPresenceManager)
// ---------------------------------------------------------------------------------------------

void ANetSyncManager::SpawnHumanPresence(int32 InClientNo)
{
	namespace Core = StylyNetSync::Core;

	// No class set: the feature is disabled (Unity: no Human Presence prefab).
	UClass* PresenceClass = HumanPresenceClass.Get();
	if (PresenceClass == nullptr || Impl == nullptr)
	{
		return;
	}
	// Not the local user, and no stealth clients (they are not displayed).
	if (InClientNo == Impl->ClientCore.GetClientNo() || Impl->ClientCore.IsClientStealthMode(static_cast<int>(InClientNo)))
	{
		return;
	}
	if (const TObjectPtr<AActor>* Existing = HumanPresences.Find(InClientNo))
	{
		if (IsValid(Existing->Get()))
		{
			return;
		}
		HumanPresences.Remove(InClientNo);
		Impl->HumanPresenceStates.Remove(InClientNo);
	}
	UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return;
	}

	FActorSpawnParameters SpawnParameters;
	SpawnParameters.Owner = this;
	SpawnParameters.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	AActor* Presence = World->SpawnActor<AActor>(PresenceClass, FTransform::Identity, SpawnParameters);
	if (Presence == nullptr)
	{
		UE_LOG(LogStylyNetSync, Error, TEXT("Could not spawn Human Presence %d (class '%s')"), InClientNo, *PresenceClass->GetName());
		return;
	}
	// Hidden until the first pose arrives (Unity would show it at the world origin until then).
	Presence->SetActorHiddenInGame(true);
	HumanPresences.Add(InClientNo, Presence);

	TUniquePtr<FNetSyncHumanPresenceState> State = MakeUnique<FNetSyncHumanPresenceState>();
	State->Interpolator.InitializeForSingle(&Impl->TimeEstimator, Core::NetSyncSmoothingSettings(), Impl->ClientCore.GetTransformSendRate());
	Impl->HumanPresenceStates.Add(InClientNo, MoveTemp(State));
	if (bEnableDebugLogs)
	{
		UE_LOG(LogStylyNetSync, Log, TEXT("Spawned Human Presence for client %d"), InClientNo);
	}
}

void ANetSyncManager::RemoveHumanPresence(int32 InClientNo)
{
	if (Impl != nullptr)
	{
		Impl->HumanPresenceStates.Remove(InClientNo);
	}
	TObjectPtr<AActor> Presence;
	if (HumanPresences.RemoveAndCopyValue(InClientNo, Presence))
	{
		if (Presence != nullptr)
		{
			Presence->Destroy();
		}
		if (bEnableDebugLogs)
		{
			UE_LOG(LogStylyNetSync, Log, TEXT("Destroyed Human Presence for client %d"), InClientNo);
		}
	}
}

void ANetSyncManager::DestroyAllHumanPresences()
{
	if (Impl != nullptr)
	{
		Impl->HumanPresenceStates.Reset();
	}
	TArray<TObjectPtr<AActor>> Presences;
	HumanPresences.GenerateValueArray(Presences);
	HumanPresences.Reset();
	for (const TObjectPtr<AActor>& Presence : Presences)
	{
		if (Presence != nullptr)
		{
			Presence->Destroy();
		}
	}
}

void ANetSyncManager::TickHumanPresences(float DeltaSeconds, double Now)
{
	if (Impl == nullptr || Impl->HumanPresenceStates.Num() == 0)
	{
		return;
	}

	TArray<int32> Stale;
	for (TPair<int32, TUniquePtr<FNetSyncHumanPresenceState>>& Pair : Impl->HumanPresenceStates)
	{
		const TObjectPtr<AActor>* PresenceEntry = HumanPresences.Find(Pair.Key);
		AActor* Presence = PresenceEntry != nullptr ? PresenceEntry->Get() : nullptr;
		if (!IsValid(Presence) || !Pair.Value.IsValid())
		{
			// Destroyed by the game: not spawned again (Unity does not respawn presences either).
			Stale.Add(Pair.Key);
			continue;
		}

		FNetSyncHumanPresenceState& State = *Pair.Value;
		// Skip while there is no snapshot (an empty channel samples as the origin).
		if (!State.Interpolator.HasAnySnapshot() || !State.Interpolator.Tick(DeltaSeconds, Now))
		{
			continue;
		}
		const StylyNetSync::Core::RemoteChannelOutput& Output = State.Interpolator.Output().Single;
		if (!Output.HasPose)
		{
			continue;
		}
		FQuat Rotation = FNetSyncCoordinatesInternal::FromWire(Output.Pose.Rotation);
		Rotation.Normalize();
		Presence->SetActorLocationAndRotation(FNetSyncCoordinatesInternal::FromWire(Output.Pose.Position), Rotation, false, nullptr, ETeleportType::TeleportPhysics);
		if (!State.bRevealed)
		{
			State.bRevealed = true;
			Presence->SetActorHiddenInGame(false);
		}
	}
	for (const int32 StaleClientNo : Stale)
	{
		Impl->HumanPresenceStates.Remove(StaleClientNo);
		HumanPresences.Remove(StaleClientNo);
	}
}

void ANetSyncManager::SetHumanPresenceTransformImmediateInternal(int32 TargetClientNo, const FVector& Location, const FQuat& Rotation)
{
	if (Impl == nullptr)
	{
		return;
	}
	TUniquePtr<FNetSyncHumanPresenceState>* State = Impl->HumanPresenceStates.Find(TargetClientNo);
	const TObjectPtr<AActor>* PresenceEntry = HumanPresences.Find(TargetClientNo);
	AActor* Presence = PresenceEntry != nullptr ? PresenceEntry->Get() : nullptr;
	if (State == nullptr || !State->IsValid() || !IsValid(Presence))
	{
		return;
	}
	// Drop the snapshots so that Tick does not pull the actor back to an older pose.
	(*State)->Interpolator.Clear();
	Presence->SetActorLocationAndRotation(Location, Rotation, false, nullptr, ETeleportType::TeleportPhysics);
	if (!(*State)->bRevealed)
	{
		(*State)->bRevealed = true;
		Presence->SetActorHiddenInGame(false);
	}
}

// ---------------------------------------------------------------------------------------------
// Battery level (Unity NetSyncManager.UpdateBatteryLevel)
// ---------------------------------------------------------------------------------------------

void ANetSyncManager::UpdateBatteryLevel(double Now)
{
	if (!bSyncBatteryLevel || Impl == nullptr || !Impl->ClientCore.IsRunning() || !Impl->ClientCore.IsReady())
	{
		return;
	}
	if (!bBatteryUpdateDue && Now < NextBatteryUpdateTime)
	{
		return;
	}
	bBatteryUpdateDue = false;
	NextBatteryUpdateTime = Now + NetSyncManagerBatteryUpdateIntervalSeconds;

	// FPlatformMisc::GetBatteryLevel: 0..100, or -1 when the platform has no battery information.
	int32 BatteryPercent = static_cast<int32>(FPlatformMisc::GetBatteryLevel());
#if PLATFORM_WINDOWS
	if (BatteryPercent < 0)
	{
		// FPlatformMisc::GetBatteryLevel() can return -1 on Windows although there is a battery.
		BatteryPercent = NetSyncManagerReadWindowsBatteryPercent();
	}
#endif
	FString BatteryText;
	if (BatteryPercent < 0)
	{
		BatteryText = TEXT("N/A");
	}
	else
	{
		// Same format as the Unity version: 0..1 with two decimals ("0.85").
		BatteryText = FString::Printf(TEXT("%.2f"), static_cast<double>(FMath::Clamp(BatteryPercent, 0, 100)) / 100.0);
	}
	SetClientVariable(TEXT("BatteryLevel"), BatteryText);
	if (bEnableDebugLogs)
	{
		UE_LOG(LogStylyNetSync, Log, TEXT("Battery level updated: %s"), *BatteryText);
	}
}

// ---------------------------------------------------------------------------------------------
// Static access / status
// ---------------------------------------------------------------------------------------------

ANetSyncManager* ANetSyncManager::GetNetSyncManager(const UObject* WorldContextObject)
{
	const UWorld* World = GEngine != nullptr ? GEngine->GetWorldFromContextObject(WorldContextObject, EGetWorldErrorMode::ReturnNull) : nullptr;
	if (World == nullptr)
	{
		return nullptr;
	}
	ANetSyncManager** Found = NetSyncManagerRegistry.Find(World);
	return Found != nullptr ? *Found : nullptr;
}

bool ANetSyncManager::IsReady() const
{
	return Impl != nullptr && Impl->ClientCore.IsRunning() && Impl->ClientCore.IsReady();
}

bool ANetSyncManager::IsOfflineMode() const
{
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		return Impl->ClientCore.IsOfflineMode();
	}
	return bOfflineMode;
}

bool ANetSyncManager::HasServerConnection() const
{
	return Impl != nullptr && Impl->ClientCore.IsRunning() && Impl->ClientCore.HasServerConnection();
}

bool ANetSyncManager::HasHandshake() const
{
	return Impl != nullptr && Impl->ClientCore.IsRunning() && Impl->ClientCore.HasHandshake();
}

int32 ANetSyncManager::GetClientNo() const
{
	return Impl != nullptr ? Impl->ClientCore.GetClientNo() : 0;
}

FString ANetSyncManager::GetDeviceId() const
{
	return DeviceId;
}

FString ANetSyncManager::GetRoomId() const
{
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		return NetSyncStr::FromStd(Impl->ClientCore.GetRoomId());
	}
	return RoomId;
}

FString ANetSyncManager::GetVersion() const
{
	if (Impl != nullptr)
	{
		return NetSyncStr::FromStd(Impl->ClientCore.GetClientVersion());
	}
	// No core (dedicated server / editor world): the default client version of the config.
	const StylyNetSync::Core::NetSyncClientConfig DefaultConfig;
	return NetSyncStr::FromStd(DefaultConfig.ClientVersion);
}

bool ANetSyncManager::IsStealthMode() const
{
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		return Impl->ClientCore.IsStealthMode();
	}
	return ComputeDesiredStealth();
}

void ANetSyncManager::SetStealthMode(bool bNewStealth)
{
	bStealthMode = bNewStealth;
	RefreshStealth();
}

void ANetSyncManager::SetRoomId(const FString& NewRoomId)
{
	if (NewRoomId.IsEmpty())
	{
		return;
	}
	if (CoreCallDepth > 0)
	{
		// Called from inside a core callback (any core call, also a nested one): switching now would reset the core
		// while it is still delivering the rest of the same broadcast (callbacks would then fire with data of the old
		// room). Apply it right after the outermost core call returned (LeaveCoreCall).
		PendingRoomId = NewRoomId;
		bHasPendingRoomChange = true;
		return;
	}
	if (NewRoomId == RoomId)
	{
		return;
	}
	ApplyRoomIdNow(NewRoomId);
}

void ANetSyncManager::ApplyRoomIdNow(const FString& NewRoomId)
{
	UE_LOG(LogStylyNetSync, Log, TEXT("Switching from room '%s' to '%s'"), *RoomId, *NewRoomId);
	RoomId = NewRoomId;
	if (Impl == nullptr)
	{
		return;
	}

	// Hard room switch: room scoped state is dropped (Unity: ClearRoomScopedState, estimator reset, remote
	// avatars cleaned up). Before the core started, only the property changes.
	PreStartOperations.Reset();
	PreStartVariableKeys.Reset();
	PendingOwnershipRequests.Reset();
	if (PendingBoardFloorId != 0u && !Impl->ClientCore.IsRunning())
	{
		// Unity: the room switch clears the local boarding (the running core does it itself in SetRoomId).
		FNetSyncCoreCallScope Scope(this);
		Impl->ClientCore.LeaveLocalAvatarFromMovingFloor();
	}
	PendingBoardFloorId = 0u;
	Impl->TimeEstimator.Reset();
	DestroyAllRemoteAvatars();
	DestroyAllHumanPresences();
	ResetObjectSyncStatesInternal();
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		FNetSyncCoreCallScope Scope(this);
		Impl->ClientCore.SetRoomId(NetSyncStr::ToStd(NewRoomId));
	}
}

void ANetSyncManager::SetTransformSendRate(float NewSendRateHz)
{
	TransformSendRate = FMath::Clamp(NewSendRateHz, 0.5f, 60.0f);
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		Impl->ClientCore.SetTransformSendRate(TransformSendRate);
	}
}

// ---------------------------------------------------------------------------------------------
// RPC
// ---------------------------------------------------------------------------------------------

bool ANetSyncManager::QueuePreStartOperation(TFunction<void()> Operation)
{
	if (Impl == nullptr || bShuttingDown)
	{
		return false;
	}
	if (PreStartOperations.Num() >= NetSyncManagerMaxPreStartOperations)
	{
		PreStartOperations.RemoveAt(0);
	}
	PreStartOperations.Add(MoveTemp(Operation));
	return true;
}

void ANetSyncManager::Rpc(const FString& FunctionName, const TArray<FString>& Args)
{
	RpcToClients(FunctionName, Args, TArray<int32>());
}

void ANetSyncManager::RpcToClient(const FString& FunctionName, const TArray<FString>& Args, int32 TargetClientNo)
{
	TArray<int32> Targets;
	Targets.Add(TargetClientNo);
	RpcToClients(FunctionName, Args, Targets);
}

void ANetSyncManager::RpcToClients(const FString& FunctionName, const TArray<FString>& Args, const TArray<int32>& TargetClientNos)
{
	if (Impl == nullptr)
	{
		return;
	}
	const std::string Function = NetSyncStr::ToStd(FunctionName);
	const std::vector<std::string> ArgList = NetSyncStr::ToStdVector(Args);
	std::vector<int> Targets;
	Targets.reserve(static_cast<size_t>(TargetClientNos.Num()));
	for (const int32 Target : TargetClientNos)
	{
		Targets.push_back(static_cast<int>(Target));
	}

	if (!Impl->ClientCore.IsRunning())
	{
		QueuePreStartOperation([this, Function, ArgList, Targets]()
		{
			if (Impl != nullptr)
			{
				Impl->ClientCore.RpcTo(Function, ArgList, Targets);
			}
		});
		return;
	}
	Impl->ClientCore.RpcTo(Function, ArgList, Targets);
}

void ANetSyncManager::ConfigureRpcLimit(int32 RpcLimitCount, float WindowSeconds, float WarnCooldownSeconds)
{
	ConfiguredRpcLimit = RpcLimitCount;
	ConfiguredRpcWindow = WindowSeconds;
	ConfiguredRpcWarnCooldown = WarnCooldownSeconds;
	// Before the core started the values are applied by StartCore (Unity: _pendingRpcLimit).
	if (Impl != nullptr && Impl->ClientCore.IsRunning())
	{
		Impl->ClientCore.ConfigureRpcLimit(RpcLimitCount, static_cast<double>(WindowSeconds), static_cast<double>(WarnCooldownSeconds));
	}
}

// ---------------------------------------------------------------------------------------------
// Network variables
// ---------------------------------------------------------------------------------------------

bool ANetSyncManager::AcceptPreStartVariable(const FString& Key)
{
	if (PreStartVariableKeys.Contains(Key))
	{
		return true;
	}
	if (PreStartVariableKeys.Num() >= NetSyncManagerMaxPreStartVariables)
	{
		return false;
	}
	PreStartVariableKeys.Add(Key);
	return true;
}

bool ANetSyncManager::SetGlobalVariable(const FString& Name, const FString& Value)
{
	if (Impl == nullptr || !NetSyncManagerIsVariableValid(Name, Value))
	{
		return false;
	}
	const std::string NameText = NetSyncStr::ToStd(Name);
	const std::string ValueText = NetSyncStr::ToStd(Value);
	if (!Impl->ClientCore.IsRunning())
	{
		if (!AcceptPreStartVariable(TEXT("G:") + Name))
		{
			return false;
		}
		return QueuePreStartOperation([this, NameText, ValueText]()
		{
			if (Impl != nullptr)
			{
				Impl->ClientCore.SetGlobalVariable(NameText, ValueText);
			}
		});
	}
	// Offline the change event fires synchronously from inside this call.
	bool bResult = false;
	{
		FNetSyncCoreCallScope Scope(this);
		bResult = Impl->ClientCore.SetGlobalVariable(NameText, ValueText);
	}
	return bResult;
}

FString ANetSyncManager::GetGlobalVariable(const FString& Name, const FString& DefaultValue) const
{
	if (Impl == nullptr)
	{
		return DefaultValue;
	}
	bool bFound = false;
	const std::string Value = Impl->ClientCore.GetGlobalVariable(NetSyncStr::ToStd(Name), std::string(), &bFound);
	return bFound ? NetSyncStr::FromStd(Value) : DefaultValue;
}

bool ANetSyncManager::SetClientVariable(const FString& Name, const FString& Value)
{
	if (Impl == nullptr || !NetSyncManagerIsVariableValid(Name, Value))
	{
		return false;
	}
	const std::string NameText = NetSyncStr::ToStd(Name);
	const std::string ValueText = NetSyncStr::ToStd(Value);
	if (!Impl->ClientCore.IsRunning())
	{
		if (!AcceptPreStartVariable(TEXT("C:self:") + Name))
		{
			return false;
		}
		return QueuePreStartOperation([this, NameText, ValueText]()
		{
			if (Impl != nullptr)
			{
				Impl->ClientCore.SetClientVariable(NameText, ValueText);
			}
		});
	}
	// Queued inside the core until the handshake when the client number is not known yet.
	bool bResult = false;
	{
		FNetSyncCoreCallScope Scope(this);
		bResult = Impl->ClientCore.SetClientVariable(NameText, ValueText);
	}
	return bResult;
}

bool ANetSyncManager::SetClientVariableForClient(const FString& Name, const FString& Value, int32 TargetClientNo)
{
	if (Impl == nullptr || !NetSyncManagerIsVariableValid(Name, Value))
	{
		return false;
	}
	const std::string NameText = NetSyncStr::ToStd(Name);
	const std::string ValueText = NetSyncStr::ToStd(Value);
	if (!Impl->ClientCore.IsRunning())
	{
		if (!AcceptPreStartVariable(FString::Printf(TEXT("C:%d:"), TargetClientNo) + Name))
		{
			return false;
		}
		return QueuePreStartOperation([this, NameText, ValueText, TargetClientNo]()
		{
			if (Impl != nullptr)
			{
				Impl->ClientCore.SetClientVariable(NameText, ValueText, static_cast<int>(TargetClientNo));
			}
		});
	}
	bool bResult = false;
	{
		FNetSyncCoreCallScope Scope(this);
		bResult = Impl->ClientCore.SetClientVariable(NameText, ValueText, static_cast<int>(TargetClientNo));
	}
	return bResult;
}

bool ANetSyncManager::ClearMyClientVariables()
{
	if (Impl == nullptr)
	{
		return false;
	}
	if (!Impl->ClientCore.IsRunning())
	{
		return QueuePreStartOperation([this]()
		{
			if (Impl != nullptr)
			{
				Impl->ClientCore.ClearMyClientVariables();
			}
		});
	}
	bool bResult = false;
	{
		FNetSyncCoreCallScope Scope(this);
		bResult = Impl->ClientCore.ClearMyClientVariables();
	}
	return bResult;
}

FString ANetSyncManager::GetClientVariable(const FString& Name, const FString& DefaultValue) const
{
	if (Impl == nullptr)
	{
		return DefaultValue;
	}
	bool bFound = false;
	const std::string Value = Impl->ClientCore.GetClientVariable(NetSyncStr::ToStd(Name), std::string(), &bFound);
	return bFound ? NetSyncStr::FromStd(Value) : DefaultValue;
}

FString ANetSyncManager::GetClientVariableForClient(const FString& Name, int32 TargetClientNo, const FString& DefaultValue) const
{
	if (Impl == nullptr)
	{
		return DefaultValue;
	}
	bool bFound = false;
	const std::string Value = Impl->ClientCore.GetClientVariable(NetSyncStr::ToStd(Name), static_cast<int>(TargetClientNo), std::string(), &bFound);
	return bFound ? NetSyncStr::FromStd(Value) : DefaultValue;
}

TMap<FString, FString> ANetSyncManager::GetAllGlobalVariables() const
{
	TMap<FString, FString> Result;
	if (Impl != nullptr)
	{
		for (const auto& Pair : Impl->ClientCore.GetAllGlobalVariables())
		{
			Result.Add(NetSyncStr::FromStd(Pair.first), NetSyncStr::FromStd(Pair.second));
		}
	}
	return Result;
}

TMap<FString, FString> ANetSyncManager::GetAllClientVariables(int32 TargetClientNo) const
{
	TMap<FString, FString> Result;
	if (Impl != nullptr)
	{
		for (const auto& Pair : Impl->ClientCore.GetAllClientVariables(static_cast<int>(TargetClientNo)))
		{
			Result.Add(NetSyncStr::FromStd(Pair.first), NetSyncStr::FromStd(Pair.second));
		}
	}
	return Result;
}

// ---------------------------------------------------------------------------------------------
// Clients
// ---------------------------------------------------------------------------------------------

bool ANetSyncManager::IsClientStealthMode(int32 TargetClientNo) const
{
	return Impl != nullptr && Impl->ClientCore.IsClientStealthMode(static_cast<int>(TargetClientNo));
}

int32 ANetSyncManager::GetClientNoByDeviceId(const FString& InDeviceId) const
{
	if (Impl == nullptr || InDeviceId.IsEmpty())
	{
		return 0;
	}
	return static_cast<int32>(Impl->ClientCore.GetClientNoByDeviceId(NetSyncStr::ToStd(InDeviceId)));
}

FString ANetSyncManager::GetDeviceIdByClientNo(int32 TargetClientNo) const
{
	if (Impl == nullptr || TargetClientNo <= 0)
	{
		return FString();
	}
	return NetSyncStr::FromStd(Impl->ClientCore.GetDeviceIdByClientNo(static_cast<int>(TargetClientNo)));
}

TArray<int32> ANetSyncManager::GetAliveClients(bool bIncludeStealthClients) const
{
	TArray<int32> Result;
	if (Impl != nullptr)
	{
		for (const int Alive : Impl->ClientCore.GetAliveClients(bIncludeStealthClients))
		{
			Result.Add(static_cast<int32>(Alive));
		}
	}
	return Result;
}

// ---------------------------------------------------------------------------------------------
// Moving floors (Unity NetSyncManager "Moving Floors" region; the math and the registry live in the core)
// ---------------------------------------------------------------------------------------------

int32 ANetSyncManager::GetLocalMovingFloorId() const
{
	return Impl != nullptr ? static_cast<int32>(Impl->ClientCore.GetLocalMovingFloorId()) : 0;
}

bool ANetSyncManager::IsLocalAvatarOnMovingFloor() const
{
	return Impl != nullptr && Impl->ClientCore.IsLocalAvatarOnMovingFloor();
}

bool ANetSyncManager::IsLocalAvatarOnMovingFloorId(int32 FloorId) const
{
	return Impl != nullptr && Impl->ClientCore.IsLocalAvatarOnMovingFloorId(static_cast<uint32>(FloorId));
}

bool ANetSyncManager::RegisterMovingFloor(int32 FloorId, USceneComponent* FloorComponent)
{
	if (Impl == nullptr || bShuttingDown || FloorComponent == nullptr)
	{
		return false;
	}
	// The core pulls the floor pose through this resolver at the moment it is needed (pose send, remote avatar tick,
	// late re-projection), so it always sees the post-motion pose. The weak pointer lets the floor disappear: the
	// resolver then returns false (Unity: the destroyed Transform).
	const TWeakObjectPtr<USceneComponent> WeakFloor(FloorComponent);
	return Impl->ClientCore.RegisterMovingFloor(static_cast<uint32>(FloorId), FloorComponent,
		[WeakFloor](StylyNetSync::Core::MovingFloorPose& OutPose)
		{
			return NetSyncMovingFloorInternal::ResolveFloorPose(WeakFloor.Get(), OutPose);
		});
}

void ANetSyncManager::UnregisterMovingFloor(int32 FloorId)
{
	if (Impl == nullptr || bShuttingDown)
	{
		return;
	}
	const uint32 Id = static_cast<uint32>(FloorId);
	if (PendingBoardFloorId == Id)
	{
		PendingBoardFloorId = 0u;
	}
	// Takes the local avatar off the floor when it is on it (the core clears @system:movingFloor; offline that fires the
	// variable event synchronously).
	FNetSyncCoreCallScope Scope(this);
	Impl->ClientCore.UnregisterMovingFloor(Id);
}

bool ANetSyncManager::BoardLocalAvatarOnMovingFloor(int32 FloorId)
{
	if (Impl == nullptr || bShuttingDown)
	{
		return false;
	}
	const uint32 Id = static_cast<uint32>(FloorId);
	// Fails (with the Unity warning) for id 0 and for a floor that is not registered / gone.
	bool bBoarded = false;
	{
		FNetSyncCoreCallScope Scope(this);
		bBoarded = Impl->ClientCore.BoardLocalAvatarOnMovingFloor(Id);
	}
	if (!bBoarded)
	{
		return false;
	}
	if (Impl == nullptr || bShuttingDown)
	{
		return true; // The manager was destroyed from inside a callback.
	}
	// Before the core runs the boarding is only a local flag that Start() would drop: remember it.
	PendingBoardFloorId = Impl->ClientCore.IsRunning() ? 0u : Id;
	return true;
}

bool ANetSyncManager::BoardLocalAvatarOnMovingFloorWithComponent(int32 FloorId, USceneComponent* FloorComponent)
{
	if (!RegisterMovingFloor(FloorId, FloorComponent))
	{
		UE_LOG(LogStylyNetSync, Warning, TEXT("BoardLocalAvatarOnMovingFloor failed. FloorId and FloorComponent must be valid."));
		return false;
	}
	return BoardLocalAvatarOnMovingFloor(FloorId);
}

void ANetSyncManager::LeaveLocalAvatarFromMovingFloor()
{
	if (Impl == nullptr || bShuttingDown)
	{
		return;
	}
	PendingBoardFloorId = 0u;
	FNetSyncCoreCallScope Scope(this);
	Impl->ClientCore.LeaveLocalAvatarFromMovingFloor();
}

int32 ANetSyncManager::GetMovingFloorIdForClient(int32 TargetClientNo) const
{
	return Impl != nullptr ? static_cast<int32>(Impl->ClientCore.GetMovingFloorIdForClient(static_cast<int>(TargetClientNo))) : 0;
}

bool ANetSyncManager::TryGetMovingFloorForClient(int32 TargetClientNo, bool bWarnIfMissingId, FTransform& OutFloorTransform)
{
	OutFloorTransform = FTransform::Identity;
	if (Impl == nullptr)
	{
		return false;
	}
	StylyNetSync::Core::MovingFloorPose Pose;
	if (!Impl->ClientCore.TryGetMovingFloorForClient(static_cast<int>(TargetClientNo), bWarnIfMissingId, Pose))
	{
		return false;
	}
	OutFloorTransform = NetSyncMovingFloorInternal::TransformFromPose(Pose);
	return true;
}

void ANetSyncManager::TickMovingFloors()
{
	// Only the boarding events: the rig carry runs in the tick of every floor component (TG_PostPhysics).
	if (MovingFloorComponents.Num() == 0)
	{
		return;
	}
	MovingFloorComponents.RemoveAll([](const TWeakObjectPtr<UNetSyncMovingFloorComponent>& Floor)
	{
		return !Floor.IsValid();
	});
	// Iterate a copy: boarding events may unregister floors.
	const TArray<TWeakObjectPtr<UNetSyncMovingFloorComponent>> Snapshot = MovingFloorComponents;
	for (const TWeakObjectPtr<UNetSyncMovingFloorComponent>& Floor : Snapshot)
	{
		if (UNetSyncMovingFloorComponent* FloorComponent = Floor.Get())
		{
			FloorComponent->PollBoardingStateInternal();
		}
	}
}

void ANetSyncManager::ResendMovingFloorIfNeeded()
{
	namespace Core = StylyNetSync::Core;

	if (!bMovingFloorResendDue || Impl == nullptr || !Impl->ClientCore.IsRunning() || !Impl->ClientCore.IsReady())
	{
		return;
	}
	bMovingFloorResendDue = false;
	// UE improvement over Unity: after a reconnect the server no longer knows which floor this client stands on, and Unity
	// does not send the variable again (the other clients would see floor-local poses without a floor id and hold the
	// avatar). Sent from Tick, not from inside the core's OnReady callback.
	if (Impl->ClientCore.IsLocalAvatarOnMovingFloor())
	{
		FNetSyncCoreCallScope Scope(this);
		Impl->ClientCore.SetClientVariable(Core::MovingFloorClientVariableName, Core::EncodeMovingFloorId(Impl->ClientCore.GetLocalMovingFloorId()));
	}
}

void ANetSyncManager::HandleWorldPostActorTick(UWorld* TickedWorld, ELevelTick TickType, float DeltaSeconds)
{
	if (TickedWorld != GetWorld() || bShuttingDown || Impl == nullptr || RemoteAvatarComponents.Num() == 0)
	{
		return;
	}
	TArray<TWeakObjectPtr<UNetSyncAvatarComponent>> Avatars;
	RemoteAvatarComponents.GenerateValueArray(Avatars);
	for (const TWeakObjectPtr<UNetSyncAvatarComponent>& Avatar : Avatars)
	{
		if (UNetSyncAvatarComponent* AvatarComponent = Avatar.Get())
		{
			AvatarComponent->ReapplyMovingFloorInternal();
		}
	}
}

UNetSyncAvatarComponent* ANetSyncManager::GetLocalAvatarInternal() const
{
	return LocalAvatar.Get();
}

void ANetSyncManager::RegisterMovingFloorComponentInternal(UNetSyncMovingFloorComponent* Floor)
{
	if (Floor != nullptr)
	{
		MovingFloorComponents.AddUnique(TWeakObjectPtr<UNetSyncMovingFloorComponent>(Floor));
	}
}

void ANetSyncManager::UnregisterMovingFloorComponentInternal(UNetSyncMovingFloorComponent* Floor)
{
	MovingFloorComponents.Remove(TWeakObjectPtr<UNetSyncMovingFloorComponent>(Floor));
}

// ---------------------------------------------------------------------------------------------
// Module internal API
// ---------------------------------------------------------------------------------------------

StylyNetSync::Core::NetSyncClientCore* ANetSyncManager::GetCoreInternal() const
{
	return Impl != nullptr ? &Impl->ClientCore : nullptr;
}

StylyNetSync::Core::NetSyncTimeEstimator* ANetSyncManager::GetTimeEstimatorInternal() const
{
	return Impl != nullptr ? &Impl->TimeEstimator : nullptr;
}

void ANetSyncManager::RegisterAvatarInternal(UNetSyncAvatarComponent* Avatar)
{
	if (Avatar != nullptr)
	{
		AvatarComponents.AddUnique(TWeakObjectPtr<UNetSyncAvatarComponent>(Avatar));
	}
}

void ANetSyncManager::UnregisterAvatarInternal(UNetSyncAvatarComponent* Avatar)
{
	AvatarComponents.Remove(TWeakObjectPtr<UNetSyncAvatarComponent>(Avatar));
	for (auto It = RemoteAvatarComponents.CreateIterator(); It; ++It)
	{
		if (It.Value().Get() == Avatar)
		{
			It.RemoveCurrent();
		}
	}
}

bool ANetSyncManager::RegisterLocalAvatarInternal(UNetSyncAvatarComponent* Avatar)
{
	if (Avatar == nullptr)
	{
		return false;
	}
	if (LocalAvatar.IsValid() && LocalAvatar.Get() != Avatar)
	{
		return false;
	}
	LocalAvatar = Avatar;
	RegisterAvatarInternal(Avatar);
	// The local avatar changes the automatic stealth decision (applied on the next tick).
	return true;
}

void ANetSyncManager::UnregisterLocalAvatarInternal(UNetSyncAvatarComponent* Avatar)
{
	if (LocalAvatar.Get() == Avatar)
	{
		LocalAvatar.Reset();
	}
}

bool ANetSyncManager::RegisterObjectInternal(UNetSyncObjectComponent* Object, uint32 ObjectId)
{
	if (Impl == nullptr || Object == nullptr || ObjectId == 0u)
	{
		return false;
	}
	const TWeakObjectPtr<UNetSyncObjectComponent>* Existing = ObjectComponents.Find(ObjectId);
	if (Existing != nullptr && Existing->IsValid() && Existing->Get() != Object)
	{
		// Logged once per id: the components retry the registration periodically.
		bool bAlreadyLogged = false;
		LoggedObjectIdCollisions.Add(ObjectId, &bAlreadyLogged);
		if (!bAlreadyLogged)
		{
			UE_LOG(LogStylyNetSync, Error, TEXT("NetSync object id 0x%08X is used by both '%s' and '%s'. Give one of them a Manual Object Id."),
				ObjectId, *GetNameSafe(Existing->Get()), *GetNameSafe(Object));
		}
		return false;
	}
	ObjectComponents.Add(ObjectId, Object);
	Impl->ClientCore.RegisterObject(ObjectId);
	return true;
}

void ANetSyncManager::UnregisterObjectInternal(UNetSyncObjectComponent* Object, uint32 ObjectId)
{
	const TWeakObjectPtr<UNetSyncObjectComponent>* Existing = ObjectComponents.Find(ObjectId);
	if (Existing == nullptr || Existing->Get() != Object)
	{
		return;
	}
	ObjectComponents.Remove(ObjectId);
	PendingOwnershipRequests.RemoveAll([ObjectId](const TPair<uint32, uint8>& Request)
	{
		return Request.Key == ObjectId;
	});
	if (Impl != nullptr)
	{
		Impl->ClientCore.UnregisterObject(ObjectId);
	}
}

bool ANetSyncManager::GetPendingRemoteInitInternal(int32& OutClientNo, FString& OutDeviceId) const
{
	if (!bHasPendingRemoteInit)
	{
		return false;
	}
	OutClientNo = PendingRemoteClientNo;
	OutDeviceId = PendingRemoteDeviceId;
	return true;
}

bool ANetSyncManager::QueueOwnershipRequestInternal(uint32 ObjectId, uint8 OperationType)
{
	if (Impl == nullptr || bShuttingDown)
	{
		return false;
	}
	if (Impl->ClientCore.IsRunning() && Impl->ClientCore.IsReady())
	{
		Impl->ClientCore.RequestObjectOwnership(OperationType, ObjectId);
		return true;
	}

	// Not connected / not Ready yet: keep the request and send it once Ready (like RPCs).
	const TPair<uint32, uint8> Request(ObjectId, OperationType);
	if (PendingOwnershipRequests.Contains(Request))
	{
		return true;
	}
	if (PendingOwnershipRequests.Num() >= NetSyncManagerMaxPendingOwnershipRequests)
	{
		UE_LOG(LogStylyNetSync, Warning, TEXT("Too many ownership requests waiting for the connection; request for object 0x%08X dropped"), ObjectId);
		return false;
	}
	PendingOwnershipRequests.Add(Request);
	UE_LOG(LogStylyNetSync, Log, TEXT("Ownership request for object 0x%08X waits until the connection is ready"), ObjectId);
	return true;
}

void ANetSyncManager::FlushPendingOwnershipRequests()
{
	if (Impl == nullptr || PendingOwnershipRequests.Num() == 0 || !Impl->ClientCore.IsRunning() || !Impl->ClientCore.IsReady())
	{
		return;
	}
	const TArray<TPair<uint32, uint8>> Requests = MoveTemp(PendingOwnershipRequests);
	PendingOwnershipRequests.Reset();
	for (const TPair<uint32, uint8>& Request : Requests)
	{
		Impl->ClientCore.RequestObjectOwnership(Request.Value, Request.Key);
	}
}

void ANetSyncManager::ResetObjectSyncStatesInternal()
{
	TArray<TWeakObjectPtr<UNetSyncObjectComponent>> Objects;
	ObjectComponents.GenerateValueArray(Objects);
	for (const TWeakObjectPtr<UNetSyncObjectComponent>& Object : Objects)
	{
		if (UNetSyncObjectComponent* ObjectComponent = Object.Get())
		{
			ObjectComponent->ResetSyncStateInternal();
		}
	}
}
