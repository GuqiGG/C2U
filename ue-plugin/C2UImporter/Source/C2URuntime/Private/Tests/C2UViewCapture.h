#pragma once

#include "Components/SceneCaptureComponent2D.h"
#include "C2UViewCapture.generated.h"

// Offscreen capture with the same owner-based primitive visibility as a local player's view.
UCLASS(Transient)
class UC2UViewCapture : public USceneCaptureComponent2D
{
	GENERATED_BODY()

public:
	TWeakObjectPtr<AActor> ViewOwner;
	virtual const AActor* GetViewOwner() const override { return ViewOwner.Get(); }
};
