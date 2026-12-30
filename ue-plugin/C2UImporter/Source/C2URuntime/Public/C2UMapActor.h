// A CS2 map loaded at runtime from the glTF that `c2u map` exports.
//
// Geometry and materials only: the export's baked lighting is not used and its
// sun light is ignored, so the level's own lighting applies.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Subsystems/WorldSubsystem.h"
#include "C2UMapActor.generated.h"

class AC2USkyActor;
class ULocalLightComponent;
class UMaterialParameterCollection;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UStaticMesh;
class UStaticMeshComponent;
class UglTFRuntimeAsset;
struct FglTFRuntimeMaterialsConfig;

namespace C2U
{
	struct FScene;
	class FMapBreakables;
}

// Drives one set of weather uniforms per world, shared by map and glove materials.
UCLASS()
class UC2UWetnessSubsystem : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	static void UseInWorld(UWorld* World);
	void SetWaxyWetReflectionsEnabled(bool bEnabled);
	virtual bool IsTickable() const override { return Collection != nullptr; }
	virtual bool IsTickableWhenPaused() const override { return true; }
	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;

private:
	UPROPERTY(Transient)
	TObjectPtr<UMaterialParameterCollection> Collection;
	TWeakObjectPtr<AC2USkyActor> Sky;
	bool bTriedLoad = false;
	bool bWasStormEnabled = false;
	bool bWaxyWetReflectionsEnabled = false;
};

UCLASS()
class C2URUNTIME_API AC2UMapActor : public AActor
{
	GENERATED_BODY()

public:
	AC2UMapActor();
	virtual void Destroyed() override;
	// Only while it rains: moves the flood's ripple normals so the water visibly flows.
	virtual void Tick(float DeltaSeconds) override;

	// Build per-triangle collision (for traces, e.g. camera collision). Slower to load.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bBuildCollision = false;

	// Build Lumen mesh cards so the map receives bounce light (global illumination).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bBuildLumenCards = true;

	// Spawn the map's own light fixtures (`<map>_lights.json` from `c2u map`).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U")
	bool bLoadLights = true;

	// Multiplies the fixtures' real brightness (lumens).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U", meta = (ClampMin = "0"))
	float LightIntensityScale = 1.f;

	// Loads the POM materials for slots with a C2U height texture.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Materials")
	bool bUseParallaxMaterials = true;

	// Parallax depth in UV units, applied on the next map load.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "C2U|Materials", meta = (ClampMin = "0", ClampMax = "0.1"))
	float ParallaxHeightRatio = 0.02f;

	// Loads a local native map cache or falls back to glTF. Creates one static mesh component per mesh node,
	// replacing any previously loaded map.
	UFUNCTION(BlueprintCallable, Category = "C2U")
	bool LoadMap(const FString& GltfPath, FString& OutError);
	bool IsUsingNativeMap() const { return bUsingNativeMap; }

#if WITH_EDITOR
	// Generates local editor assets outside project Content.
	bool GenerateNativeMap(const FString& GltfPath, FString& OutError, bool bReuseExisting = false);
#endif
	// Enables the commit guard and the preview switch texture cap. Movie export uses the guard at full resolution.
	bool bUseSwitchMemoryBudget = false;

	// Call after loading the map. Replaces the break/reset schedule for this scene.
	void InitializeBreakableTimeline(const C2U::FScene& Scene);

	// Absolute playback tick. Seeking, reversing and re-sampling the same tick agree.
	void SampleBreakables(double Tick);

	UFUNCTION(BlueprintPure, Category = "C2U")
	int32 GetNumMeshComponents() const { return MeshComponents.Num(); }

	UFUNCTION(BlueprintPure, Category = "C2U")
	FBox GetMapBounds() const;

	UFUNCTION(BlueprintPure, Category = "C2U")
	int32 GetNumLights() const { return Lights.Num(); }

	const TArray<TObjectPtr<ULocalLightComponent>>& GetLights() const { return Lights; }

	// Changes LightIntensityScale on the loaded fixtures. They stay on at every time of day.
	UFUNCTION(BlueprintCallable, Category = "C2U")
	void SetLightIntensityScale(float Scale);
	void PrepareWetReflectionMaterials();

	// Called by the sky as solar position or storm weather changes.
	void SetFixtureSunElevation(float ElevationDeg, bool bStormEnabled = false);

	// Where `c2u map <name>` puts a map by default: %LOCALAPPDATA%/C2U/maps/<name>/<name>.gltf.
	static FString DefaultMapPath(const FString& MapName);

private:
	void ClearMap();
	void SetStormWaterEnabled(bool bEnabled);
	void BuildStormWater();
	void LoadLights(const FString& JsonPath);
	void TrackEmissiveMaterial(UMaterialInstanceDynamic& Material);
	void UpdateLocalLightIntensities();

	UPROPERTY(Transient)
	TMap<TObjectPtr<UMaterialInstanceDynamic>, float> EmissiveStrengths;
	float FixtureDaylight = 0.f;

	UPROPERTY(Transient)
	TArray<TObjectPtr<ULocalLightComponent>> Lights;
	TArray<float> LightLumens; // per fixture, before LightIntensityScale
	void AddNodeRecursive(UglTFRuntimeAsset& SourceAsset, int32 NodeIndex, const FTransform& ParentWorld,
		TMap<int32, UStaticMesh*>& MeshCache, const FglTFRuntimeMaterialsConfig& MaterialsConfig,
		const TMap<int32, int32>& SharedOrmTextures, int32 Depth);
	bool TryLoadNativeMeshes(const FString& GltfPath, UglTFRuntimeAsset& SourceAsset,
		const TArray<int32>& Roots, TMap<int32, UStaticMesh*>& OutMeshes);
	bool CheckMeshLoadBudget(int32 MeshCount);
	UglTFRuntimeAsset* GetProceduralMeshAsset();

	UPROPERTY(Transient)
	TObjectPtr<UglTFRuntimeAsset> ProceduralMeshAsset;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> MeshComponents;

	UPROPERTY(Transient)
	TObjectPtr<UStaticMeshComponent> StormWater;

	UPROPERTY(Transient)
	TObjectPtr<class UPostProcessComponent> StormWaterReflections;

	bool bStormWaterAttempted = false;
	UPROPERTY(Transient)
	TObjectPtr<class UMaterialInstanceDynamic> StormWaterMaterial;
	UPROPERTY(Transient)
	TObjectPtr<class UTexture2D> StormWaterRipples;
	FVector2D StormWaterFlow = FVector2D::ZeroVector;
	// Live ripples (rain rings, wakes) on M_C2U_FloodWater.
	TSharedPtr<class FC2UWaterRipples> Ripples;
	UPROPERTY(Transient)
	TObjectPtr<class UTexture2D> RippleTexture;
	bool bLiveWater = false;
	struct FFloodGrid
	{
		FVector2D Min = FVector2D::ZeroVector;
		double Cell = 0.0;
		int32 NX = 0, NY = 0;
		TArray<double> Level; // water surface per cell, Lowest() where dry
	};
	FFloodGrid FloodGrid;
	TMap<TWeakObjectPtr<const AActor>, FVector> LastWaderPositions;
	bool FloodLevelAt(const FVector2D& Position, double& OutLevel) const;

	TSharedPtr<C2U::FMapBreakables> Breakables;
	bool bMapLoadLowMemory = false;
	int32 MeshBuildsUntilMemoryCheck = 0;
	bool bUsingNativeMap = false;
	TMap<TWeakObjectPtr<UMaterialInterface>, TWeakObjectPtr<UMaterialInstanceDynamic>> NativeEmissiveMaterials;
};
