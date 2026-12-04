#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "C2UCombatEffects.generated.h"

class AActor;
class UAudioComponent;
class UMaterialInterface;
class UPointLightComponent;
class USoundAttenuation;
class UStaticMesh;
class UStaticMeshComponent;
class UTexture2D;
namespace C2U { struct FScene; }

/** Combat effects for replay. All positions and directions are in UE world space. */
UCLASS()
class C2URUNTIME_API AC2UCombatEffects : public AActor
{
	GENERATED_BODY()

public:
	AC2UCombatEffects();
	static constexpr double MuzzleVisualLifetime = 0.24; // Maximum age including damp-weather vapor.

	// Queue events once per scene, in any order. Times are seconds on the replay timeline.
	void AddMuzzleFlash(double TimeSeconds, const FVector& Muzzle, const FVector& Direction, int32 Seed = 0, bool bSilenced = false,
		const AActor* Shooter = nullptr);
	void AddTracer(double FireTimeSeconds, double ImpactTimeSeconds, const FVector& Muzzle, const FVector& Impact, int32 Seed = 0);
	void AddImpact(double TimeSeconds, const FVector& Impact, const FVector& Normal, int32 Seed = 0);
	void AddBloodHit(double TimeSeconds, const FVector& Hit, const FVector& Direction, int32 Seed = 0);
	void AddBloodHit(double TimeSeconds, const FVector& Hit, const FVector& Direction,
		const FVector& Ground, const FVector& GroundNormal, int32 Seed = 0);

	// Samples registered effects directly at this time. Repeated times and backwards seeks are supported.
	// ViewMuzzle is the live, unprojected weapon pose. Only the view owner uses it.
	void EvaluateAt(double TimeSeconds, const AActor* ViewOwner = nullptr,
		const TOptional<FTransform>& ViewMuzzle = {}, bool bWet = false, const TOptional<FTransform>& SilencedMuzzle = {});

	// Call once for a crossed shot during continuous forward playback. EvaluateAt never plays audio.
	void PlayShotAudio(FVector Muzzle, bool bSilenced, int32 Seed, const FString& WeaponName = FString(), bool bFirstPerson = false);
	void StopShotAudio();
	bool PlayReplayAudio(const FString& Event, FVector Position, int32 Seed, bool bFirstPerson, float Gain);
	void StopReplayPovAudio();

	// Index the recorded ground fires once for this scene. The index survives seeks.
	void LoadAreaFires(const C2U::FScene& Scene);

	// Drops the transient timeline, hides all visuals and stops audio. Pools can be reused.
	void ClearEffects();

protected:
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	struct FEffectEvent
	{
		double Time;
		FVector Position;
		FVector Direction;
		int32 Seed;
		bool bSilenced = false;
	};

	struct FMuzzleEvent : FEffectEvent
	{
		TWeakObjectPtr<const AActor> Shooter;
	};

	struct FTracerEvent
	{
		double Time; // Impact time; the active window is bounded around this timestamp.
		double FireTime;
		FVector Muzzle;
		FVector Impact;
		int32 Seed;
	};

	struct FFirePatch
	{
		FVector Position;
		FVector Normal;
	};

	struct FAreaFire
	{
		double Start;
		double End;
		FVector Position;
		int32 Seed;
		bool bIncendiary;
		TArray<FFirePatch> Ground;
	};

	struct FSourceFrame
	{
		FString Path;
		double End;
	};

	struct FSourceFlipbook
	{
		TArray<TArray<FSourceFrame>> Sequences;
		bool bAdditiveRgb = false;
		// Flames: the original renders them with AddSelf 1 and overbright 2.5, so their dark
		// smoky rims glow out instead of darkening. Alpha follows the brightness here, and the
		// frames keep more resolution.
		bool bFlame = false;
	};

	struct FBloodEvent : FEffectEvent
	{
		TOptional<FVector> Ground;
		FVector GroundNormal = FVector::UpVector;
	};

	enum class ESprite : uint8
	{
		Flame,
		GroundFire,
		Streak,
		Mist,
		BloodMist,
		WallMark,
		BloodStain,
		Count,
	};

	void BuildSpriteTextures();
	void DrawMuzzleFlash(const FMuzzleEvent& Event, double Age, const FTransform* ViewMuzzle, bool bWet);
	void DrawTracer(const FTracerEvent& Event, double TimeSeconds);
	void DrawAreaFires(double TimeSeconds, const TOptional<FVector>& Camera);
	void LoadAreaFireVisuals();
	void LoadBloodSprayVisual();
	FSourceFlipbook LoadFlipbook(const TCHAR* RelativePath, const TCHAR* Filters, bool bAdditiveRgb = false, bool bFlame = false);
	UTexture2D* SampleFlipbook(const FSourceFlipbook& Flipbook, int32 Variant, double Phase, bool bLoop = true);
	void DrawImpact(const FEffectEvent& Event, double Age);
	void DrawWallMark(const FEffectEvent& Event, double Age);
	void DrawBloodSpray(const FBloodEvent& Event, double Age, const TOptional<FVector>& Camera);
	void DrawBloodPool(const FBloodEvent& Event, double Age);
	void DrawDroplet(const FVector& Position, const FQuat& Rotation, const FVector& SizeCm, const FLinearColor& Color);
	void DrawSprite(ESprite Sprite, const FVector& Position, const FQuat& Rotation, const FVector2D& SizeCm,
		const FLinearColor& Color);
	void DrawTextureSprite(UTexture2D* Texture, bool bGlow, const FVector& Position, const FQuat& Rotation,
		const FVector2D& SizeCm, const FLinearColor& Color);
	void DrawCrossedSprite(ESprite Sprite, const FVector& Position, const FQuat& Rotation, const FVector2D& SizeCm,
		const FLinearColor& Color);
	UStaticMeshComponent* AcquireMesh(TArray<TObjectPtr<UStaticMeshComponent>>& Pool, int32& Used,
		UStaticMesh* Mesh, UMaterialInterface* Material, int32 Limit, bool bFirstPerson = false);
	void DrawFlashLight(const FVector& Position, float Intensity);
	void HideUnusedComponents(int32 PreviousLitShapes, int32 PreviousGlowSprites, int32 PreviousSurfaceSprites,
		int32 PreviousPovGlowSprites, int32 PreviousPovVaporSprites, int32 PreviousFlashLights);

	TArray<FMuzzleEvent> MuzzleEvents;
	TArray<FTracerEvent> TracerEvents;
	TArray<FEffectEvent> ImpactEvents;
	TArray<FBloodEvent> BloodEvents;
	TArray<FAreaFire> AreaFires;
	FSourceFlipbook MolotovFire;
	FSourceFlipbook IncendiaryFire;
	FSourceFlipbook GroundFlame;
	FSourceFlipbook MolotovEdge;
	FSourceFlipbook MolotovFill;
	FSourceFlipbook IncendiarySparks;
	FSourceFlipbook FireGas;
	FSourceFlipbook BloodMist;
	FSourceFlipbook BloodTrail;
	FSourceFlipbook BloodForward;
	FSourceFlipbook BloodScreen;
	bool bTriedBloodSprayVisual = false;
	UPROPERTY(Transient)
	TMap<FString, TObjectPtr<UTexture2D>> SourceSpriteTextures;
	TOptional<FVector> LastVisualCamera;
	bool bAreaFireInView = false;
	bool bBloodSprayInView = false;
	bool bTriedAreaFireVisuals = false;
	TOptional<double> LastEvaluation;
	TWeakObjectPtr<const AActor> LastViewOwner;
	TOptional<FTransform> LastViewMuzzle;
	TOptional<FTransform> LastSilencedMuzzle;
	bool bLastWet = false;
	bool bTimelineNeedsSort = false;
	bool bDrawFirstPerson = false; // Scoped to drawing the local POV flash/steam.

	UPROPERTY(Transient)
	TObjectPtr<UStaticMesh> SphereMesh;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> LitMaterial;

	UPROPERTY(Transient)
	TObjectPtr<UStaticMesh> PlaneMesh;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> GlowingSpriteMaterial;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> LitSpriteMaterial;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UTexture2D>> SpriteTextures;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> LitShapes;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> GlowSprites;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> SurfaceSprites;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> PovGlowSprites;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> PovVaporSprites;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UPointLightComponent>> FlashLights;

	UPROPERTY(Transient)
	TObjectPtr<USoundAttenuation> ShotAttenuation;

	UPROPERTY(Transient)
	TObjectPtr<USoundAttenuation> SilencedShotAttenuation;

	struct FShotSample
	{
		TArray<uint8> PCM;
		int32 Rate = 0;
		int32 Channels = 0;
	};

	bool PlayOriginalShot(FVector Muzzle, bool bSilenced, int32 Seed, const FString& WeaponName, bool bFirstPerson);
	bool PlayAudioLayers(const TArray<TSharedPtr<class FJsonValue>>& Layers, const FString& Directory, FVector Position,
		bool bSilenced, int32 Seed, bool bFirstPerson, float Gain, bool bReplayCue);
	FShotSample& LoadShotSample(const FString& Directory, const FString& RelativePath);
	FString ReplayAudioDirectory;
	TSharedPtr<class FJsonObject> ReplayAudioManifest;
	bool bReadReplayAudioManifest = false;
	TArray<TWeakObjectPtr<UAudioComponent>> ActiveReplayPovAudio;
	FString ShotAudioDirectory;
	TSharedPtr<class FJsonObject> ShotAudioManifest;
	TMap<FString, FShotSample> ShotSamples;
	TSet<FString> MissingShotAudio;
	bool bReadShotAudioManifest = false;

	UPROPERTY(Transient)
	TMap<FString, TObjectPtr<USoundAttenuation>> OriginalShotAttenuations;

	TArray<TWeakObjectPtr<UAudioComponent>> ActiveShotAudio;

	int32 UsedLitShapes = 0;
	int32 UsedGlowSprites = 0;
	int32 UsedSurfaceSprites = 0;
	int32 UsedPovGlowSprites = 0;
	int32 UsedPovVaporSprites = 0;
	int32 UsedFlashLights = 0;
};
