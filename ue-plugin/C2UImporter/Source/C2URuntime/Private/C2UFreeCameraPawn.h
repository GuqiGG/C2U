#pragma once

#include "GameFramework/DefaultPawn.h"
#include "C2UFreeCameraPawn.generated.h"

/** A spectator camera for the offline replay. Keeps the engine's flight controls. */
UCLASS(NotBlueprintable)
class AC2UFreeCameraPawn final : public ADefaultPawn
{
	GENERATED_BODY()

public:
	AC2UFreeCameraPawn(const FObjectInitializer& ObjectInitializer);
};
