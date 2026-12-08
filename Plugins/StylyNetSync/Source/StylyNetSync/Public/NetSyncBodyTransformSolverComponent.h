// NetSyncBodyTransformSolverComponent.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync Util Scripts/BodyTransformSolver.cs (Apache-2.0), modified: the MonoBehaviour that
// drives helper Transforms from a NetSyncAvatar becomes an actor component that drives scene components, the
// Unity execution order (DefaultExecutionOrder 10010, after the moving floor late applier) becomes a tick
// prerequisite on the avatar component, and distances are in centimeters.
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/EngineTypes.h"

#include "NetSyncBodyTransformSolverComponent.generated.h"

class UNetSyncAvatarComponent;

/**
 * Drives helper scene components from a NetSync Avatar (Unity: BodyTransformSolver).
 *
 *  - Estimated Body: the head world position moved down by Body Offset Z, with the yaw of the head only
 *    (no pitch / roll), e.g. to place a torso mesh below the head.
 *  - Calculated Ground Center: the point on the floor of the sender's rig below the head. It is the head world
 *    position minus the head height in physical (tracking origin relative) space and carries the yaw of the
 *    physical pose, so the marker does not ride with virtual locomotion (it follows vertical rig motion such as
 *    elevators, but does not snap to world Z = 0).
 *
 * Works for local and remote avatars. The component ticks after the avatar component, so it reads the final head
 * pose of the frame.
 */
UCLASS(BlueprintType, ClassGroup = (NetSync), meta = (BlueprintSpawnableComponent, DisplayName = "NetSync Body Transform Solver"))
class STYLYNETSYNC_API UNetSyncBodyTransformSolverComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UNetSyncBodyTransformSolverComponent();

	/**
	 * Avatar to read: pick a NetSync Avatar component of this actor (or of another actor via "Other Actor"). Empty: the
	 * first NetSync Avatar component on the owner (Unity: auto-wired from the same object).
	 */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Solver", meta = (UseComponentPicker, AllowedClasses = "/Script/StylyNetSync.NetSyncAvatarComponent"))
	FComponentReference NetSyncAvatarReference;

	/** Scene component moved to the estimated body pose. Empty: not driven. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Solver", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference BodyReference;

	/** Vertical offset below the head (cm) of the estimated body. Unity: offsetY = 0.2 m. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "NetSync|Body Solver", meta = (ClampMin = "0.0", Units = "cm"))
	float BodyOffsetZ = 20.0f;

	/** Scene component moved to the calculated ground center. Empty: not driven. */
	UPROPERTY(EditAnywhere, Category = "NetSync|Body Solver", meta = (UseComponentPicker, AllowedClasses = "/Script/Engine.SceneComponent"))
	FComponentReference GroundCenterReference;

	/** Sets the avatar to read from code / Blueprint (overrides NetSyncAvatarReference). Null: auto-detect on the owner. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Body Solver")
	void SetNetSyncAvatar(UNetSyncAvatarComponent* InAvatar);

	/** Sets the driven components from code / Blueprint (overrides the references). Null entries are allowed. */
	UFUNCTION(BlueprintCallable, Category = "NetSync|Body Solver")
	void SetTargets(USceneComponent* InBody, USceneComponent* InGroundCenter);

	virtual void BeginPlay() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	// ----- Module internal API (used by UNetSyncAvatarComponent; not for Blueprint / game code) -----

	/**
	 * Runs the estimation again when this solver reads Avatar. Called by a remote avatar after its moving floor projection
	 * was re-applied late in the frame (Unity: BodyTransformSolver runs after MovingFloorLateApplier).
	 */
	void SolveForAvatarInternal(const UNetSyncAvatarComponent* Avatar);

private:
	/** Reads the avatar pose and moves the driven components. */
	void Solve(UNetSyncAvatarComponent* Avatar);

	UNetSyncAvatarComponent* ResolveAvatar();
	void ResolveTargets();

	/** Resolved avatar (SetNetSyncAvatar, NetSyncAvatarReference, else the first avatar component of the owner). */
	UPROPERTY(Transient)
	TObjectPtr<UNetSyncAvatarComponent> NetSyncAvatar;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> BodyComponent;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> GroundCenterComponent;

	/** The avatar a tick prerequisite was registered for. */
	TWeakObjectPtr<UNetSyncAvatarComponent> PrerequisiteAvatar;

	bool bTargetsSetExplicitly = false;
};
