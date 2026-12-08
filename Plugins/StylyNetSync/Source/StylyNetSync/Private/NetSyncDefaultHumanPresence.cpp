// NetSyncDefaultHumanPresence.cpp
// Part of the STYLY-NetSync Unreal Engine port (see the header).
#include "NetSyncDefaultHumanPresence.h"

#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	// The engine basic shapes are 100 cm wide / tall.
	constexpr double DefaultHumanPresenceDiameterCm = 40.0;
	constexpr double DefaultHumanPresenceHeightCm = 170.0;
	// The root is at head height: the cylinder reaches this far below it (floor of a ~160 cm tall person) ...
	constexpr double DefaultHumanPresenceHeadHeightCm = 160.0;
}

ANetSyncDefaultHumanPresence::ANetSyncDefaultHumanPresence()
{
	PrimaryActorTick.bCanEverTick = false;

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	RootComponent = SceneRoot;

	static ConstructorHelpers::FObjectFinder<UStaticMesh> CylinderFinder(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));

	BodyMesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("BodyMesh"));
	BodyMesh->SetupAttachment(SceneRoot);
	BodyMesh->SetMobility(EComponentMobility::Movable);
	BodyMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	BodyMesh->SetCastShadow(false);
	BodyMesh->SetRelativeScale3D(FVector(DefaultHumanPresenceDiameterCm / 100.0, DefaultHumanPresenceDiameterCm / 100.0, DefaultHumanPresenceHeightCm / 100.0));
	// ... and ends 10 cm above it: the mesh is centered, so its center sits (height / 2 - head height) below the root.
	BodyMesh->SetRelativeLocation(FVector(0.0, 0.0, DefaultHumanPresenceHeightCm * 0.5 - DefaultHumanPresenceHeadHeightCm));
	if (CylinderFinder.Succeeded())
	{
		BodyMesh->SetStaticMesh(CylinderFinder.Object);
	}
}
