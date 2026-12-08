// NetSyncDefaultRemoteAvatar.h
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart: Unity requires the user
// to assign a remote avatar prefab, here a primitive based default is provided so that nothing has to
// be authored to see other players).
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"

#include "NetSyncDefaultRemoteAvatar.generated.h"

class UNetSyncAvatarComponent;
class UNetSyncBodyTransformSolverComponent;
class UStaticMeshComponent;
class UTextRenderComponent;

/**
 * Asset free default remote avatar: a sphere for the head, cubes for the hands, a cylinder for the torso (moved
 * by a NetSync Body Transform Solver below the head) and the client number floating above the head. Used when
 * ANetSyncManager::RemoteAvatarClass is left at its default.
 */
UCLASS(BlueprintType, Blueprintable, ClassGroup = (NetSync), meta = (DisplayName = "NetSync Default Remote Avatar"))
class STYLYNETSYNC_API ANetSyncDefaultRemoteAvatar : public AActor
{
	GENERATED_BODY()

public:
	ANetSyncDefaultRemoteAvatar();

	virtual void PostInitializeComponents() override;
	virtual void Tick(float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<USceneComponent> SceneRoot;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UStaticMeshComponent> HeadMesh;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UStaticMeshComponent> RightHandMesh;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UStaticMeshComponent> LeftHandMesh;

	/** Estimated torso: driven by BodySolver (yaw of the head only, below the head). */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UStaticMeshComponent> BodyMesh;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UTextRenderComponent> ClientNoText;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UNetSyncAvatarComponent> Avatar;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "NetSync")
	TObjectPtr<UNetSyncBodyTransformSolverComponent> BodySolver;

private:
	int32 ShownClientNo = -1;
};
