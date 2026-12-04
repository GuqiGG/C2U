// Storm rain on the engine's Niagara: NS_C2U_Rain (C2U.Generate.NiagaraRain, built from the
// engine template RecycleParticlesInView) simulates the drops on the GPU and keeps them in the
// camera frustum. This component follows the camera and feeds the streak material:
//
//  - RainColor from the daylight (the streaks are unlit; they carry the sky's brightness)
//  - RainOcclusion: a top-down map, around the camera, of the first surface met by rain from
//    the sky (line traces against the map). Streak pixels below it are hidden, so it never
//    rains indoors or under a balcony, but it does right outside a doorway.

#pragma once

#include "CoreMinimal.h"
#include "NiagaraComponent.h"
#include "C2UStormRain.generated.h"

class UMaterialInstanceDynamic;
class UTexture2D;

UCLASS(Transient, NotBlueprintable)
class UC2UStormRainComponent final : public UNiagaraComponent
{
	GENERATED_BODY()

public:
	UC2UStormRainComponent();

	// Moves the rain to the view and updates its occlusion and colour. Starts it if needed.
	void Advance(const FVector& ViewOrigin, const FVector& ViewForward, float DeltaSeconds, float Daylight);
	// Stops the rain and forgets the occlusion map (the next Advance rebuilds both).
	void ResetRain();
	// Live raindrops (CPU simulation).
	int32 GetActiveDropCount() const;

	static constexpr int32 OcclusionResolution = 128;
	static constexpr double OcclusionCell = 40.0; // cm: 51 m window

private:
	void UpdateOcclusion(const FVector& ViewOrigin);
	void UploadOcclusion();

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> StreakMaterial;

	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> Occlusion;

	// Shown map (uploaded) and the one being traced, a few rows per frame.
	TArray<float> Heights;
	TArray<float> Pending;
	FIntPoint ShownOrigin = FIntPoint(MAX_int32, MAX_int32);
	FIntPoint PendingOrigin = FIntPoint(MAX_int32, MAX_int32);
	int32 PendingRow = -1;
	float LastDaylight = -1.f;
};
