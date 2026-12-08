#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"

#include "NetSyncTestActors.generated.h"

class UNetSyncMovingFloorComponent;
class UNetSyncObjectComponent;

/** Test moving floor (fixed ManualFloorId). With -NetSyncAutoTest it moves along a pattern of the UTC time. */
UCLASS()
class ANetSyncTestFloor : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncTestFloor();

	virtual void Tick(float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UNetSyncMovingFloorComponent> NetSyncFloor;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> FloorRoot;

private:
	bool bAutoMove = false;
};

/** Test object (fixed ManualObjectId). While this client owns it, the actor follows a pattern of the UTC time. */
UCLASS()
class ANetSyncTestObject : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncTestObject();

	virtual void Tick(float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UNetSyncObjectComponent> NetSyncObject;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> ObjectRoot;
};
