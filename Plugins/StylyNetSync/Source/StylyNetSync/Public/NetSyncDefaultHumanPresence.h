// NetSyncDefaultHumanPresence.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Replaces the Unity "Human Presence Prefab" (two crossed, scaled cubes) that
// HumanPresenceManager.cs instantiates per remote client: a primitive based default so that nothing has to be
// authored to see where the other people really stand.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"

#include "NetSyncDefaultHumanPresence.generated.h"

class UStaticMeshComponent;

/**
 * Asset free Human Presence: a plain cylinder (40 cm wide, 170 cm tall) standing on the floor below the physical
 * head position of a remote client. The actor root is placed at the PHYSICAL pose of the client (head height, yaw
 * only) by ANetSyncManager; the cylinder hangs below it so that its bottom reaches the floor of a person whose
 * head is about 160 cm high. Assign it to ANetSyncManager::HumanPresenceClass.
 */
UCLASS(BlueprintType, Blueprintable, ClassGroup = (NetSync), meta = (DisplayName = "NetSync Default Human Presence"))
class STYLYNETSYNC_API ANetSyncDefaultHumanPresence : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncDefaultHumanPresence();

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> SceneRoot;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UStaticMeshComponent> BodyMesh;
};
