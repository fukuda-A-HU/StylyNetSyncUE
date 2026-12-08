#include "NetSyncTestPawn.h"

#include "NetSyncAvatarComponent.h"
#include "NetSyncTestPattern.h"

#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"

ANetSyncTestPawn::ANetSyncTestPawn()
{
	PrimaryActorTick.bCanEverTick = true;
	bUseControllerRotationPitch = false;
	bUseControllerRotationYaw = false;
	bUseControllerRotationRoll = false;

	Rig = CreateDefaultSubobject<USceneComponent>(TEXT("Rig"));
	SetRootComponent(Rig);

	Head = CreateDefaultSubobject<UCameraComponent>(TEXT("Head"));
	Head->SetupAttachment(Rig);
	Head->bUsePawnControlRotation = false;
	Head->SetRelativeLocation(FVector(0.0, 0.0, 160.0));

	LeftHand = CreateDefaultSubobject<USceneComponent>(TEXT("LeftHand"));
	LeftHand->SetupAttachment(Head);
	LeftHand->SetRelativeLocation(FVector(30.0, -20.0, -30.0));

	RightHand = CreateDefaultSubobject<USceneComponent>(TEXT("RightHand"));
	RightHand->SetupAttachment(Head);
	RightHand->SetRelativeLocation(FVector(30.0, 20.0, -30.0));

	NetSyncAvatar = CreateDefaultSubobject<UNetSyncAvatarComponent>(TEXT("NetSyncAvatar"));
}

void ANetSyncTestPawn::PostInitializeComponents()
{
	Super::PostInitializeComponents();

	bAutoPattern = NetSyncTestPattern::IsAutoTest();

	// Head / hands / tracking origin (the rig root, which a moving floor carries).
	NetSyncAvatar->SetBodyParts(Head, RightHand, LeftHand, TArray<USceneComponent*>(), Rig);
}

void ANetSyncTestPawn::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	if (bAutoPattern)
	{
		const double Now = NetSyncTestPattern::UnixNow();
		Head->SetRelativeLocationAndRotation(
			NetSyncTestPattern::HeadRelativeLocation(Now),
			FRotator(0.0, NetSyncTestPattern::HeadRelativeYaw(Now), 0.0));
	}
}
