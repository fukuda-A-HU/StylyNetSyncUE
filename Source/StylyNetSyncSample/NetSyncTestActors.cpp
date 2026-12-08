#include "NetSyncTestActors.h"

#include "NetSyncMovingFloorComponent.h"
#include "NetSyncObjectComponent.h"
#include "NetSyncTestPattern.h"

#include "Components/SceneComponent.h"

ANetSyncTestFloor::ANetSyncTestFloor()
{
	PrimaryActorTick.bCanEverTick = true;

	FloorRoot = CreateDefaultSubobject<USceneComponent>(TEXT("FloorRoot"));
	SetRootComponent(FloorRoot);
	FloorRoot->SetMobility(EComponentMobility::Movable);

	NetSyncFloor = CreateDefaultSubobject<UNetSyncMovingFloorComponent>(TEXT("NetSyncFloor"));
	NetSyncFloor->bManualFloorId = true;
	NetSyncFloor->ManualFloorId = NetSyncTestPattern::ManualFloorId;
}

void ANetSyncTestFloor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	if (!bAutoMove)
	{
		bAutoMove = NetSyncTestPattern::IsAutoTest();
	}
	if (bAutoMove)
	{
		const double Now = NetSyncTestPattern::UnixNow();
		SetActorLocationAndRotation(
			NetSyncTestPattern::FloorLocation(Now),
			FRotator(0.0, NetSyncTestPattern::FloorYaw(Now), 0.0));
	}
}

ANetSyncTestObject::ANetSyncTestObject()
{
	PrimaryActorTick.bCanEverTick = true;

	ObjectRoot = CreateDefaultSubobject<USceneComponent>(TEXT("ObjectRoot"));
	SetRootComponent(ObjectRoot);
	ObjectRoot->SetMobility(EComponentMobility::Movable);

	NetSyncObject = CreateDefaultSubobject<UNetSyncObjectComponent>(TEXT("NetSyncObject"));
	NetSyncObject->bManualObjectId = true;
	NetSyncObject->ManualObjectId = NetSyncTestPattern::ManualObjectId;
}

void ANetSyncTestObject::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// Only the owner drives the object; everybody else receives its pose.
	if (NetSyncObject->IsOwnedByMe())
	{
		SetActorLocation(NetSyncTestPattern::ObjectLocation(NetSyncTestPattern::UnixNow(), NetSyncObject->GetOwnerClientNo()));
	}
}
