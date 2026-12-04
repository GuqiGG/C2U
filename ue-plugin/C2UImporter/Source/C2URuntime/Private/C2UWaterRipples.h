// Live ripples on the storm flood: a height-field wave simulation in a window around the
// camera. Raindrops and the feet of players walking through the water disturb it; the wave
// equation spreads rings and leaves a V-shaped wake behind moving players. The result is
// uploaded every frame as a normal map for M_C2U_FloodWater (RippleNormal / RippleWindow).

#pragma once

#include "CoreMinimal.h"

class UTexture2D;

class FC2UWaterRipples
{
public:
	static constexpr int32 Resolution = 256;
	static constexpr double WindowSize = 2400.0; // cm

	struct FDisturbance
	{
		FVector2D Position;  // world cm
		FVector2D Velocity;  // cm/s
	};

	FC2UWaterRipples();

	// Creates the texture (once). The caller keeps it referenced (UPROPERTY).
	UTexture2D* CreateTexture();

	// Advances the simulation by DeltaSeconds around Center. RainPerSecond drops land at
	// random in the window; every disturbance pushes the water at its position.
	// OutDrops (optional) receives where this tick's raindrops landed (world cm), for splashes.
	void Tick(float DeltaSeconds, const FVector2D& Center, double RainPerSecond, TArrayView<const FDisturbance> Disturbances,
		TArray<FVector2D>* OutDrops = nullptr);

	// (origin x, origin y, 1 / size) for the material's RippleWindow.
	FLinearColor GetWindow() const;

private:
	void Recentre(const FVector2D& Center);
	void Push(const FVector2D& World, double RadiusCells, double Amount);
	void Step();
	void Upload();

	TArray<float> Height, Previous, Next;
	FIntPoint OriginCell = FIntPoint(MAX_int32, MAX_int32);
	double Accumulator = 0.0;
	double RainCarry = 0.0;
	FRandomStream Random;
	TWeakObjectPtr<UTexture2D> Texture;
};
