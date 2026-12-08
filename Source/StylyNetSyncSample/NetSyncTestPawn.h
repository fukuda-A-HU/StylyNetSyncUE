#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Pawn.h"

#include "NetSyncTestPawn.generated.h"

class UCameraComponent;
class UNetSyncAvatarComponent;
class USceneComponent;

/**
 * Minimal pawn of the sample: camera (head), two hand scene components and a NetSync Avatar.
 * With -NetSyncAutoTest the head is moved in a known pattern (see NetSyncTestPattern.h) relative to the
 * pawn root, so a moving floor that carries the root moves the head with it.
 */
UCLASS()
class ANetSyncTestPawn : public APawn
{
	GENERATED_BODY()

public:
	ANetSyncTestPawn();

	virtual void PostInitializeComponents() override;
	virtual void Tick(float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> Rig;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UCameraComponent> Head;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> LeftHand;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> RightHand;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UNetSyncAvatarComponent> NetSyncAvatar;

private:
	bool bAutoPattern = false;
};
