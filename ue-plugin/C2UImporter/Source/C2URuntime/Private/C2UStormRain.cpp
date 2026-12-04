#include "C2UStormRain.h"

#include "CollisionQueryParams.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "NiagaraEmitterInstance.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemInstance.h"
#include "NiagaraSystemInstanceController.h"
#include "TextureResource.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
constexpr int32 GridN = UC2UStormRainComponent::OcclusionResolution;
constexpr double Cell = UC2UStormRainComponent::OcclusionCell;
constexpr double WindowSize = GridN * Cell;
// Re-centre the map once the camera is this far from its centre; jump-cut beyond the far one.
constexpr double RecentreCm = 600.0;
constexpr double TeleportCm = 1500.0;
constexpr int32 RowsPerFrame = 16;
constexpr double RoofTraceCm = 6000.0;
constexpr double FloorTraceCm = 4000.0;
// No surface below the camera's column: rain is open all the way down.
constexpr float OpenSky = -1.0e7f;

const FName RainMaterialParam(TEXT("RainMaterial"));
const FName RainColorParam(TEXT("RainColor"));
const FName RainWindowParam(TEXT("RainWindow"));
const FName RainOcclusionParam(TEXT("RainOcclusion"));

FIntPoint OriginFor(const FVector& View)
{
	return FIntPoint(FMath::FloorToInt32(View.X / Cell) - GridN / 2, FMath::FloorToInt32(View.Y / Cell) - GridN / 2);
}
}

UC2UStormRainComponent::UC2UStormRainComponent()
{
	bAutoActivate = false;
	SetCastShadow(false);
	SetVisibleInRayTracing(false);
	bVisibleInReflectionCaptures = false;
	bVisibleInRealTimeSkyCaptures = false;
	static ConstructorHelpers::FObjectFinder<UNiagaraSystem> Rain(TEXT("/Game/C2U/FX/NS_C2U_Rain"));
	if (Rain.Succeeded())
	{
		SetAsset(Rain.Object);
	}
}

int32 UC2UStormRainComponent::GetActiveDropCount() const
{
	int32 Count = 0;
	if (FNiagaraSystemInstanceControllerPtr Controller = const_cast<UC2UStormRainComponent*>(this)->GetSystemInstanceController())
	{
		if (FNiagaraSystemInstance* Instance = Controller->GetSystemInstance_Unsafe())
		{
			for (const FNiagaraEmitterInstanceRef& Emitter : Instance->GetEmitters())
			{
				Count += Emitter->GetNumParticles();
			}
		}
	}
	return Count;
}

void UC2UStormRainComponent::ResetRain()
{
	DeactivateImmediate();
	ShownOrigin = PendingOrigin = FIntPoint(MAX_int32, MAX_int32);
	PendingRow = -1;
}

void UC2UStormRainComponent::Advance(const FVector& ViewOrigin, const FVector& ViewForward, float DeltaSeconds, float Daylight)
{
	if (!GetAsset() || !GetWorld())
	{
		return;
	}
	if (!StreakMaterial)
	{
		if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/C2U/Materials/M_C2U_RainStreak.M_C2U_RainStreak")))
		{
			StreakMaterial = UMaterialInstanceDynamic::Create(Base, this);
			SetVariableMaterial(RainMaterialParam, StreakMaterial);
		}
		Occlusion = UTexture2D::CreateTransient(GridN, GridN, PF_R32_FLOAT);
		if (Occlusion)
		{
			Occlusion->SRGB = false;
			Occlusion->Filter = TF_Bilinear;
			Occlusion->AddressX = TA_Clamp;
			Occlusion->AddressY = TA_Clamp;
			Occlusion->UpdateResource();
		}
		if (StreakMaterial && Occlusion)
		{
			StreakMaterial->SetTextureParameterValue(RainOcclusionParam, Occlusion);
		}
	}
	// The rain box (NS_C2U_Rain: 24 x 24 x 18 m) reaches 4 m below the eye and 14 m above it.
	SetWorldLocationAndRotation(ViewOrigin + FVector(0.0, 0.0, 500.0), FRotator::ZeroRotator);
	UpdateOcclusion(ViewOrigin);
	if (StreakMaterial && !FMath::IsNearlyEqual(Daylight, LastDaylight, 0.001f))
	{
		// Unlit streaks carry the brightness of the overcast sky behind them.
		LastDaylight = Daylight;
		const float Brightness = FMath::Lerp(1.6f, 2700.f, FMath::Square(Daylight));
		StreakMaterial->SetVectorParameterValue(RainColorParam, FLinearColor(0.88f * Brightness, 0.94f * Brightness, Brightness, 0.05f));
	}
	if (!IsActive())
	{
		Activate(true);
	}
}

void UC2UStormRainComponent::UpdateOcclusion(const FVector& ViewOrigin)
{
	const FIntPoint Wanted = OriginFor(ViewOrigin);
	const FVector2D ShownCentre = FVector2D(ShownOrigin.X + GridN / 2, ShownOrigin.Y + GridN / 2) * Cell;
	const double Away = ShownOrigin.X == MAX_int32 ? MAX_dbl : FVector2D::Distance(ShownCentre, FVector2D(ViewOrigin));
	const bool bJump = Away > TeleportCm;
	if (PendingRow < 0 && Away > RecentreCm)
	{
		PendingOrigin = Wanted;
		PendingRow = 0;
		Pending.SetNumUninitialized(GridN * GridN);
	}
	else if (PendingRow >= 0 && bJump && PendingOrigin != Wanted)
	{
		PendingOrigin = Wanted; // a cut: start over where the camera is now
		PendingRow = 0;
	}
	if (PendingRow < 0)
	{
		return;
	}
	// A cut (or the first frame) traces the whole map at once, so no frame shows rain indoors.
	const int32 Rows = bJump ? GridN : RowsPerFrame;
	const FCollisionObjectQueryParams MapObjects(ECC_WorldStatic);
	const FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UStormRainOcclusion), true, GetOwner());
	UWorld* World = GetWorld();
	const double Top = ViewOrigin.Z + RoofTraceCm;
	const double Bottom = ViewOrigin.Z - FloorTraceCm;
	for (int32 Done = 0; Done < Rows && PendingRow < GridN; ++Done, ++PendingRow)
	{
		const double Y = (PendingOrigin.Y + PendingRow + 0.5) * Cell;
		for (int32 X = 0; X < GridN; ++X)
		{
			const double WX = (PendingOrigin.X + X + 0.5) * Cell;
			FHitResult Hit;
			Pending[PendingRow * GridN + X] = World->LineTraceSingleByObjectType(Hit, FVector(WX, Y, Top), FVector(WX, Y, Bottom), MapObjects, Query)
				? static_cast<float>(Hit.ImpactPoint.Z) : OpenSky;
		}
	}
	if (PendingRow >= GridN)
	{
		Swap(Heights, Pending);
		ShownOrigin = PendingOrigin;
		PendingRow = -1;
		UploadOcclusion();
	}
}

void UC2UStormRainComponent::UploadOcclusion()
{
	if (!Occlusion || !StreakMaterial || Heights.Num() != GridN * GridN)
	{
		return;
	}
	float* Data = new float[GridN * GridN];
	FMemory::Memcpy(Data, Heights.GetData(), sizeof(float) * GridN * GridN);
	FUpdateTextureRegion2D* Region = new FUpdateTextureRegion2D(0, 0, 0, 0, GridN, GridN);
	Occlusion->UpdateTextureRegions(0, 1, Region, GridN * sizeof(float), sizeof(float), reinterpret_cast<uint8*>(Data),
		[](uint8* SrcData, const FUpdateTextureRegion2D* Regions)
		{
			delete[] reinterpret_cast<float*>(SrcData);
			delete Regions;
		});
	StreakMaterial->SetVectorParameterValue(RainWindowParam, FLinearColor(ShownOrigin.X * Cell, ShownOrigin.Y * Cell, 1.0 / WindowSize, 0.f));
}
