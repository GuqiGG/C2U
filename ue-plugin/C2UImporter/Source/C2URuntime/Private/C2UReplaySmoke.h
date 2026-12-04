#pragma once

#include "Components/ActorComponent.h"
#include "C2UReplaySmoke.generated.h"

class UHeterogeneousVolumeComponent;
class UMaterial;
class ULocalFogVolumeComponent;
namespace C2U { struct FScene; }

UCLASS(Transient)
class UC2UReplaySmoke : public UActorComponent
{
	GENERATED_BODY()
public:
	void Update(const C2U::FScene& Scene, double Tick);
	void Reset();

private:
	struct FWindow
	{
		int32 Start;
		double End;
		FVector Position;
	};
	void LoadSourceShape();
	void DrawVolume(int32& Used, const FVector& Center, const FQuat& Rotation, double Expansion, float Fade);
	FVector ShapeCenter = FVector::ZeroVector;
	FVector ShapeVoxelSize = FVector::OneVector;
	const C2U::FScene* IndexedScene = nullptr;
	TArray<FWindow> Windows;
	FLinearColor SmokeColor = FLinearColor::White;
	float SourceDensity = 0.85f;
	bool bTriedSourceShape = false;
	UPROPERTY(Transient)
	TObjectPtr<UMaterial> VolumeMaterial;
	UPROPERTY(Transient)
	TArray<TObjectPtr<UHeterogeneousVolumeComponent>> Volumes;
	UPROPERTY(Transient)
	TArray<TObjectPtr<ULocalFogVolumeComponent>> FallbackVolumes;
};

namespace C2U
{
	// Local decompilation only. Missing resources return an empty path. Filters are fixed VPK paths.
	FString LoadReplayVisualAsset(const TCHAR* RelativePath, const TCHAR* Filters);
	void UpdateReplaySmoke(AActor& Replay, const FScene& Scene, double Tick);
	void ResetReplaySmoke(AActor& Replay);
}
