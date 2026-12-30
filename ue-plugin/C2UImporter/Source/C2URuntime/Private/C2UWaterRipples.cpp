#include "C2UWaterRipples.h"

#include "Engine/Texture2D.h"
#include "TextureResource.h"

namespace
{
constexpr int32 RippleGridResolution = FC2UWaterRipples::Resolution;
constexpr double RippleCellSize = FC2UWaterRipples::WindowSize / RippleGridResolution;
constexpr double StepSeconds = 1.0 / 60.0;
// Wave speed^2 in cells^2 per step (sqrt(0.16) * 9.4 cm * 60 ~ 2.3 m/s) and damping per step.
constexpr float C2 = 0.16f;
constexpr float Damping = 0.982f;
// Height gradient to normal slope.
constexpr float NormalScale = 1.7f;
}

FC2UWaterRipples::FC2UWaterRipples()
	: Random(0xC2u)
{
	Height.Init(0.f, RippleGridResolution * RippleGridResolution);
	Previous.Init(0.f, RippleGridResolution * RippleGridResolution);
	Next.Init(0.f, RippleGridResolution * RippleGridResolution);
}

UTexture2D* FC2UWaterRipples::CreateTexture()
{
	UTexture2D* Created = UTexture2D::CreateTransient(RippleGridResolution, RippleGridResolution, PF_B8G8R8A8);
	if (Created)
	{
		Created->SRGB = false;
		Created->CompressionSettings = TC_Normalmap;
		Created->Filter = TF_Bilinear;
		Created->AddressX = TA_Clamp;
		Created->AddressY = TA_Clamp;
		FTexture2DMipMap& Mip = Created->GetPlatformData()->Mips[0];
		FColor* Pixels = static_cast<FColor*>(Mip.BulkData.Lock(LOCK_READ_WRITE));
		for (int32 I = 0; I < RippleGridResolution * RippleGridResolution; ++I)
		{
			Pixels[I] = FColor(128, 128, 255, 255);
		}
		Mip.BulkData.Unlock();
		Created->UpdateResource();
		Texture = Created;
	}
	return Created;
}

FLinearColor FC2UWaterRipples::GetWindow() const
{
	return FLinearColor(OriginCell.X * RippleCellSize, OriginCell.Y * RippleCellSize, 1.0 / WindowSize, 0.f);
}

void FC2UWaterRipples::Recentre(const FVector2D& Center)
{
	const FIntPoint Wanted(FMath::FloorToInt32(Center.X / RippleCellSize) - RippleGridResolution / 2, FMath::FloorToInt32(Center.Y / RippleCellSize) - RippleGridResolution / 2);
	if (Wanted == OriginCell)
	{
		return;
	}
	const FIntPoint Shift = Wanted - OriginCell;
	const bool bFar = OriginCell.X == MAX_int32 || FMath::Abs(Shift.X) >= RippleGridResolution || FMath::Abs(Shift.Y) >= RippleGridResolution;
	// Scroll the field so the ripples stay where they are in the world.
	for (TArray<float>* Field : {&Height, &Previous})
	{
		TArray<float>& F = *Field;
		Next.Init(0.f, RippleGridResolution * RippleGridResolution);
		if (!bFar)
		{
			for (int32 Y = 0; Y < RippleGridResolution; ++Y)
			{
				const int32 SY = Y + Shift.Y;
				if (SY < 0 || SY >= RippleGridResolution)
				{
					continue;
				}
				for (int32 X = 0; X < RippleGridResolution; ++X)
				{
					const int32 SX = X + Shift.X;
					if (SX >= 0 && SX < RippleGridResolution)
					{
						Next[Y * RippleGridResolution + X] = F[SY * RippleGridResolution + SX];
					}
				}
			}
		}
		Swap(F, Next);
	}
	OriginCell = Wanted;
}

void FC2UWaterRipples::Push(const FVector2D& World, double RadiusCells, double Amount)
{
	const double CX = World.X / RippleCellSize - OriginCell.X;
	const double CY = World.Y / RippleCellSize - OriginCell.Y;
	const int32 R = FMath::CeilToInt32(RadiusCells * 2.0);
	for (int32 Y = FMath::FloorToInt32(CY) - R; Y <= FMath::FloorToInt32(CY) + R; ++Y)
	{
		for (int32 X = FMath::FloorToInt32(CX) - R; X <= FMath::FloorToInt32(CX) + R; ++X)
		{
			if (X < 1 || Y < 1 || X >= RippleGridResolution - 1 || Y >= RippleGridResolution - 1)
			{
				continue;
			}
			const double D2 = (FMath::Square(X + 0.5 - CX) + FMath::Square(Y + 0.5 - CY)) / FMath::Square(RadiusCells);
			Height[Y * RippleGridResolution + X] += static_cast<float>(Amount * FMath::Exp(-D2 * 2.0));
		}
	}
}

void FC2UWaterRipples::Step()
{
	for (int32 Y = 1; Y < RippleGridResolution - 1; ++Y)
	{
		const int32 Row = Y * RippleGridResolution;
		for (int32 X = 1; X < RippleGridResolution - 1; ++X)
		{
			const int32 I = Row + X;
			const float Laplacian = Height[I - 1] + Height[I + 1] + Height[I - RippleGridResolution] + Height[I + RippleGridResolution] - 4.f * Height[I];
			Next[I] = (2.f * Height[I] - Previous[I] + C2 * Laplacian) * Damping;
		}
	}
	Swap(Previous, Height);
	Swap(Height, Next);
}

void FC2UWaterRipples::Upload()
{
	UTexture2D* Target = Texture.Get();
	if (!Target || !Target->GetResource())
	{
		return;
	}
	uint8* Data = new uint8[RippleGridResolution * RippleGridResolution * 4];
	FColor* Pixels = reinterpret_cast<FColor*>(Data);
	for (int32 Y = 0; Y < RippleGridResolution; ++Y)
	{
		for (int32 X = 0; X < RippleGridResolution; ++X)
		{
			const int32 I = Y * RippleGridResolution + X;
			const float DX = X > 0 && X < RippleGridResolution - 1 ? Height[I + 1] - Height[I - 1] : 0.f;
			const float DY = Y > 0 && Y < RippleGridResolution - 1 ? Height[I + RippleGridResolution] - Height[I - RippleGridResolution] : 0.f;
			const FVector3f Normal = FVector3f(-DX * NormalScale, -DY * NormalScale, 1.f).GetSafeNormal();
			Pixels[I] = FColor(uint8(FMath::Clamp(Normal.X * 127.5f + 127.5f, 0.f, 255.f)),
				uint8(FMath::Clamp(Normal.Y * 127.5f + 127.5f, 0.f, 255.f)),
				uint8(FMath::Clamp(Normal.Z * 127.5f + 127.5f, 0.f, 255.f)), 255);
		}
	}
	FUpdateTextureRegion2D* Region = new FUpdateTextureRegion2D(0, 0, 0, 0, RippleGridResolution, RippleGridResolution);
	Target->UpdateTextureRegions(0, 1, Region, RippleGridResolution * 4, 4, Data, [](uint8* SrcData, const FUpdateTextureRegion2D* Regions)
	{
		delete[] SrcData;
		delete Regions;
	});
}

void FC2UWaterRipples::Tick(float DeltaSeconds, const FVector2D& Center, double RainPerSecond, TArrayView<const FDisturbance> Disturbances,
	TArray<FVector2D>* OutDrops)
{
	Recentre(Center);
	const double Dt = FMath::Clamp(static_cast<double>(DeltaSeconds), 0.0, 0.1);

	// Raindrops: each a small, sharp dip that rings outward.
	RainCarry += RainPerSecond * Dt;
	const int32 Drops = FMath::FloorToInt32(RainCarry);
	RainCarry -= Drops;
	for (int32 Drop = 0; Drop < Drops; ++Drop)
	{
		const FVector2D At((OriginCell.X + Random.FRandRange(2.0, RippleGridResolution - 2.0)) * RippleCellSize, (OriginCell.Y + Random.FRandRange(2.0, RippleGridResolution - 2.0)) * RippleCellSize);
		Push(At, Random.FRandRange(0.6, 1.1), -Random.FRandRange(0.14, 0.30));
		if (OutDrops)
		{
			OutDrops->Add(At);
		}
	}
	// Feet moving through the water: a continuous push at the foot, scaled by speed. The moving
	// source leaves a V-shaped wake; standing still only rocks the water a little.
	for (const FDisturbance& Wake : Disturbances)
	{
		const double Speed = Wake.Velocity.Size();
		const double Amount = (0.04 + FMath::Min(Speed, 400.0) / 400.0 * 0.5) * Dt * 60.0;
		Push(Wake.Position, 2.6, -Amount);
		if (Speed > 40.0)
		{
			// The bow pushes water up a little ahead of the leg.
			Push(Wake.Position + Wake.Velocity / Speed * 14.0, 2.0, Amount * 0.45);
		}
	}

	Accumulator += Dt;
	int32 Steps = 0;
	while (Accumulator >= StepSeconds && Steps < 4)
	{
		Step();
		Accumulator -= StepSeconds;
		++Steps;
	}
	Accumulator = FMath::Min(Accumulator, StepSeconds);
	if (Steps > 0)
	{
		Upload();
	}
}
