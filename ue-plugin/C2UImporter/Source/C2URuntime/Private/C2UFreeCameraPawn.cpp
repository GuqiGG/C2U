#include "C2UFreeCameraPawn.h"

#include "Components/SphereComponent.h"

AC2UFreeCameraPawn::AC2UFreeCameraPawn(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer.DoNotCreateDefaultSubobject(ADefaultPawn::MeshComponentName))
{
	// Keep the sphere as FloatingPawnMovement's root without participating in physics or traces.
	GetCollisionComponent()->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	GetCollisionComponent()->SetGenerateOverlapEvents(false);
	GetCollisionComponent()->SetShouldUpdatePhysicsVolume(false);
	SetActorEnableCollision(false);
}
