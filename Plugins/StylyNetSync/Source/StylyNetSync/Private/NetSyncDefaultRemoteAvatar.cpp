// NetSyncDefaultRemoteAvatar.cpp
// Part of the STYLY-NetSync Unreal Engine port (see the header).
#include "NetSyncDefaultRemoteAvatar.h"

#include "NetSyncAvatarComponent.h"
#include "NetSyncBodyTransformSolverComponent.h"

#include "Camera/PlayerCameraManager.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/TextRenderComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	// The engine basic shapes are 100 cm wide.
	constexpr float DefaultAvatarHeadScale = 0.2f;   // 20 cm head
	constexpr float DefaultAvatarHandScale = 0.08f;  // 8 cm hands
	constexpr float DefaultAvatarBodyDiameterCm = 30.0f;
	constexpr float DefaultAvatarBodyHeightCm = 40.0f; // spans from the head center down to 40 cm below it (solver offset 20 cm)
	constexpr float DefaultAvatarTextHeightCm = 30.0f;
	constexpr float DefaultAvatarTextWorldSize = 20.0f;
}

ANetSyncDefaultRemoteAvatar::ANetSyncDefaultRemoteAvatar()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.TickGroup = TG_PostUpdateWork;

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	RootComponent = SceneRoot;

	static ConstructorHelpers::FObjectFinder<UStaticMesh> SphereFinder(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> CubeFinder(TEXT("/Engine/BasicShapes/Cube.Cube"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> CylinderFinder(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));

	HeadMesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("HeadMesh"));
	HeadMesh->SetupAttachment(SceneRoot);
	HeadMesh->SetMobility(EComponentMobility::Movable);
	HeadMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	HeadMesh->SetRelativeScale3D(FVector(DefaultAvatarHeadScale));
	if (SphereFinder.Succeeded())
	{
		HeadMesh->SetStaticMesh(SphereFinder.Object);
	}

	RightHandMesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("RightHandMesh"));
	RightHandMesh->SetupAttachment(SceneRoot);
	RightHandMesh->SetMobility(EComponentMobility::Movable);
	RightHandMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	RightHandMesh->SetRelativeScale3D(FVector(DefaultAvatarHandScale));
	if (CubeFinder.Succeeded())
	{
		RightHandMesh->SetStaticMesh(CubeFinder.Object);
	}

	LeftHandMesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("LeftHandMesh"));
	LeftHandMesh->SetupAttachment(SceneRoot);
	LeftHandMesh->SetMobility(EComponentMobility::Movable);
	LeftHandMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	LeftHandMesh->SetRelativeScale3D(FVector(DefaultAvatarHandScale));
	if (CubeFinder.Succeeded())
	{
		LeftHandMesh->SetStaticMesh(CubeFinder.Object);
	}

	// Estimated torso. Attached to the (never moving) root: the body solver sets its WORLD pose every frame.
	BodyMesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("BodyMesh"));
	BodyMesh->SetupAttachment(SceneRoot);
	BodyMesh->SetMobility(EComponentMobility::Movable);
	BodyMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	BodyMesh->SetRelativeScale3D(FVector(DefaultAvatarBodyDiameterCm / 100.0f, DefaultAvatarBodyDiameterCm / 100.0f, DefaultAvatarBodyHeightCm / 100.0f));
	if (CylinderFinder.Succeeded())
	{
		BodyMesh->SetStaticMesh(CylinderFinder.Object);
	}

	// The client number follows the head. The head is scaled, so the text uses an absolute scale and an
	// offset that is pre-divided by the head scale (the relative location is scaled by the parent).
	ClientNoText = CreateDefaultSubobject<UTextRenderComponent>(TEXT("ClientNoText"));
	ClientNoText->SetupAttachment(HeadMesh);
	ClientNoText->SetMobility(EComponentMobility::Movable);
	ClientNoText->SetUsingAbsoluteScale(true);
	ClientNoText->SetRelativeScale3D(FVector::OneVector);
	ClientNoText->SetRelativeLocation(FVector(0.0, 0.0, DefaultAvatarTextHeightCm / DefaultAvatarHeadScale));
	ClientNoText->SetHorizontalAlignment(EHTA_Center);
	ClientNoText->SetVerticalAlignment(EVRTA_TextCenter);
	ClientNoText->SetWorldSize(DefaultAvatarTextWorldSize);
	ClientNoText->SetTextRenderColor(FColor::White);
	ClientNoText->SetText(FText::FromString(TEXT("#?")));

	Avatar = CreateDefaultSubobject<UNetSyncAvatarComponent>(TEXT("NetSyncAvatar"));

	// Ticks after the avatar component (tick prerequisite set by the solver itself).
	BodySolver = CreateDefaultSubobject<UNetSyncBodyTransformSolverComponent>(TEXT("BodySolver"));
}

void ANetSyncDefaultRemoteAvatar::PostInitializeComponents()
{
	Super::PostInitializeComponents();

	// Head and hands are the meshes themselves; no virtual transforms, no tracking origin (remote avatars
	// ignore it).
	if (Avatar != nullptr)
	{
		Avatar->SetBodyParts(HeadMesh, RightHandMesh, LeftHandMesh, TArray<USceneComponent*>(), nullptr);
	}
	// The torso follows the head (yaw only, 20 cm below it).
	if (BodySolver != nullptr)
	{
		BodySolver->SetNetSyncAvatar(Avatar);
		BodySolver->SetTargets(BodyMesh, nullptr);
	}
	// Hidden until the first pose is applied (see Tick).
	SetActorHiddenInGame(true);
}

void ANetSyncDefaultRemoteAvatar::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// Stay invisible until the first pose was applied, so the avatar does not flash at the world origin.
	if (Avatar != nullptr)
	{
		// Shown only after a pose was actually applied (not merely received: a sender on a moving floor is never applied).
		const bool bShouldBeHidden = !Avatar->HasAppliedRemotePose();
		if (IsHidden() != bShouldBeHidden)
		{
			SetActorHiddenInGame(bShouldBeHidden);
		}
	}

	if (Avatar != nullptr && ClientNoText != nullptr && Avatar->GetClientNo() != ShownClientNo)
	{
		ShownClientNo = Avatar->GetClientNo();
		ClientNoText->SetText(FText::FromString(FString::Printf(TEXT("#%d"), ShownClientNo)));
	}

	// Turn the label toward the local player's camera (text faces the component's +X axis), yaw only.
	const UWorld* World = GetWorld();
	const APlayerController* Controller = World != nullptr ? World->GetFirstPlayerController() : nullptr;
	if (Controller != nullptr && Controller->PlayerCameraManager != nullptr && ClientNoText != nullptr)
	{
		FVector ToCamera = Controller->PlayerCameraManager->GetCameraLocation() - ClientNoText->GetComponentLocation();
		ToCamera.Z = 0.0;
		if (!ToCamera.IsNearlyZero())
		{
			ClientNoText->SetWorldRotation(ToCamera.Rotation());
		}
	}
}
