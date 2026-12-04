#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"

class AC2UMapActor;
class UglTFRuntimeAsset;
class UStaticMeshComponent;

namespace C2U
{
struct FScene;

// Owns the binding and the absolute-tick schedule, not the original map meshes.
class FMapBreakables
{
public:
	void LoadBindings(const FString& GltfPath, UglTFRuntimeAsset& Asset);
	bool NeedsMeshCPUAccess(int32 MeshIndex) const { return MeshIndices.Contains(MeshIndex); }
	void BindNode(int32 NodeIndex, UStaticMeshComponent& Component);
	void Initialize(AC2UMapActor& Owner, UglTFRuntimeAsset& Asset, const FScene& Scene);
	void Sample(double Tick);
	void Clear();

private:
	struct FSource
	{
		int32 Node = INDEX_NONE;
		TWeakObjectPtr<UStaticMeshComponent> Component;
		ECollisionEnabled::Type Collision = ECollisionEnabled::NoCollision;
		bool bVisible = true;
		bool bReveal = false;
		bool bFragment = true;
	};

	struct FFragment
	{
		TWeakObjectPtr<UStaticMeshComponent> Component;
		FVector Origin;
		FVector SheetNormal;
		TArray<FVector> SupportPoints;
		TArray<FTransform> Poses;
	};

	struct FBreak
	{
		double Tick = 0.0;
		FVector Point = FVector::ZeroVector;
		FVector Direction = FVector::ZeroVector;
	};

	struct FProp
	{
		FString Id;
		int64 SourceId = INDEX_NONE;
		int64 EntityId = INDEX_NONE;
		FString Kind;
		FString Model;
		TArray<FSource> Sources;
		FBox Bounds = FBox(ForceInit);
		TOptional<FVector> MapOrigin;
		FVector WorldOrigin = FVector::ZeroVector;
		TArray<TOptional<FBreak>> Breaks;
		TArray<FFragment> Fragments;
		int32 BakedRound = INDEX_NONE;
		bool bBroken = false;
		bool bDisabled = false;
	};

	void RegisterBindings(UglTFRuntimeAsset& Asset);
	void BuildBounds(FProp& Prop, const FTransform& MapTransform);
	bool BuildFragments(AC2UMapActor& Owner, UglTFRuntimeAsset& Asset, FProp& Prop, int32 Limit);
	void BakeMotion(AC2UMapActor& Owner, FProp& Prop, int32 Round);
	static void SetBroken(FProp& Prop, bool bBroken);

	TWeakObjectPtr<AC2UMapActor> MapOwner;
	TArray<FProp> Props;
	TMap<int32, TPair<int32, int32>> NodeBindings;
	TSet<int32> MeshIndices;
	TSet<int32> HiddenNodes;
	TArray<int32> RoundStarts;
	double TickRate = 64.0;
	int32 LastRound = INDEX_NONE;
	double LastTick = -TNumericLimits<double>::Max();
};
}
