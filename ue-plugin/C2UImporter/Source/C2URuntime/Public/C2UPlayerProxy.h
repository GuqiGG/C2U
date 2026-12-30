#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "C2USceneData.h"
#include "C2UAgentModel.h"
#include "C2UPlayerProxy.generated.h"

class AC2USkyActor;
class UCameraComponent;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class USceneComponent;
class UStaticMesh;
class UStaticMeshComponent;
class UC2UWeaponModel;
struct FC2UFirstPersonPose;
class UC2UAgentModel;

enum class EC2UPlayerPart : uint8
{
	Pelvis, Spine, Head,
	UpperArmLeft, ForearmLeft, HandLeft,
	UpperArmRight, ForearmRight, HandRight,
	ThighLeft, ShinLeft, FootLeft,
	ThighRight, ShinRight, FootRight,
	Count
};

struct FC2UPlayerRagdollPart
{
	EC2UPlayerPart Part;
	UStaticMeshComponent* Mesh;
	bool bSimulated;
	FVector JointWorldLocation = FVector::ZeroVector;
};

UCLASS(NotBlueprintable)
class C2URUNTIME_API AC2UPlayerProxy : public AActor
{
	GENERATED_BODY()

public:
	AC2UPlayerProxy();
	virtual void Tick(float DeltaSeconds) override;
	virtual void BecomeViewTarget(APlayerController* PC) override;
	virtual void EndViewTarget(APlayerController* PC) override;

	// Compatibility entry point for callers without the replay timeline.
	void ApplySample(const C2U::FPlayerSample& Sample);

	// Ages are in seconds. A negative age indicates that the event is absent.
	// A negative blend uses the corresponding discrete state from Sample.
	// GaitCycles: the walk/run cycle position accumulated along the timeline (one cycle = two
	// steps), see GaitCyclesPerCm. Its fractional part is the step phase.
	void PoseReplay(const C2U::FPlayerSample& Sample, double GaitCycles, double ReplaySeconds,
		double ShotAgeSeconds, const FVector& AccelerationCmPerSecondSquared = FVector::ZeroVector,
		double LandingAgeSeconds = -1.0, const FString& WeaponName = FString(),
		double ReloadAgeSeconds = -1.0, double AirBlend = -1.0, double WalkBlend = -1.0, double ScopeBlend = -1.0, bool bPoseViewModel = true);

	// World-space transform, with the forward direction on +X.
	FTransform GetMuzzleTransform(bool bSilenced = false) const;
	TOptional<FTransform> GetVisualMuzzle(bool bFirstPerson, bool bSilenced = false) const;
	void AlignWorldWeaponToHand(const FTransform& HandWorld);
	FName GetLocomotionSet() const;

	// Where the held original weapon puts the hands (right: its ag1_hand_r attachment; left: the
	// original idle grip relative to it) and fingers, for the third- or first-person model.
	UC2UAgentModel::FHandTargets GetHandTargets(bool bFirstPerson);
	void ApplyWeaponAppearance(const FString& WeaponName, const FString& SkinKey);
	void ReseatWeapons();
	void ApplyAgentView(UC2UAgentModel* Agent, const FString& Path, bool bAsyncImport = false);
	void SetReplayScope(float FieldOfView, bool bHideViewModel);
	void SetReplayXRayEnabled(bool bEnabled);
	// Register third-person components created by a new agent model.
	void RefreshReplayXRay();
	void ApplyInspect(double Seconds);
	// LookRate is the time-windowed recorded yaw and pitch rates (degrees/s, UE axes).
	void ApplyViewAnimation(double InspectAge, double ShotAge, double ReloadAge, double DrawAge,
		double ViewTravel, double TimeSeconds, const FVector& LocalVelocity, const FVector& LocalAcceleration,
		double Duck, bool bAirborne, bool bScoped, bool bReloadEmpty = false,
		TArrayView<const double> PreviousInspects = {}, const FVector2D& LookRate = FVector2D::ZeroVector,
		double ViewBobPhase = -1.0, double ViewLean = 0.0);
	void PreviewInspect(double Seconds);
	double InspectDuration() const;
	static constexpr double InspectRestartDuration = 0.3;

	// Main meshes have bSimulated=true. Other meshes inherit the motion of their part.
	const TArray<FC2UPlayerRagdollPart>& GetRagdollParts() const { return RagdollParts; }

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "C2U")
	FString PlayerName;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "C2U")
	int64 SteamId = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "C2U")
	TObjectPtr<UStaticMeshComponent> Body;

	// First-person view; becomes the view when this proxy is the view target.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "C2U")
	TObjectPtr<UCameraComponent> PovCamera;

	// Steps per second for a ground speed (cm/s), from human gait measurements: about 110
	// steps/min for a slow walk up to about 180 for a run, a little slower when crouched.
	static double GaitCadence(double SpeedCmPerSecond, double DuckAmount);

	// Gait cycles (two steps each) covered per cm travelled at that speed and crouch.
	static double GaitCyclesPerCm(double SpeedCmPerSecond, double DuckAmount);

	// CS2 player hull and eye heights, converted to cm.
	static constexpr float StandHeightCm = 72.f * 2.54f;
	static constexpr float CrouchHeightCm = 54.f * 2.54f;
	static constexpr float HullWidthCm = 32.f * 2.54f;
	static constexpr float StandEyeCm = 64.f * 2.54f;
	static constexpr float CrouchEyeCm = 46.f * 2.54f;

private:
	friend class UC2UAgentImportTask;
	void RequestPovAssetRefresh();

	enum class ESurface : uint8 { Cloth, Panels, Armor, Rig, Marking, Skin, Lens, Metal, Rubber, Count };
	enum class EProp : uint8 { None, Sidearm, Compact, Long, Heavy, Blade, Utility };

	UStaticMeshComponent* CreatePiece(FName Name, USceneComponent* Parent, UStaticMesh* Mesh, ESurface Surface,
		const FVector& Size, const FVector& Location, const FRotator& Rotation = FRotator::ZeroRotator);
	UStaticMeshComponent* CreatePart(EC2UPlayerPart Part, FName Name, UStaticMesh* Mesh, ESurface Surface, const FVector& Size);
	void MovePart(EC2UPlayerPart Part, const FVector& Center, const FQuat& Rotation, const FVector& Joint);
	void SetTeam(uint8 Team);
	void UpdateReplayXRayStencil();
	void SetProp(EProp Prop);
	void PoseViewModel(EProp Prop, double Shot, double Reload, double ReloadAgeSeconds,
		double Scoped, double Breathing);
	static EProp ClassifyProp(int16 Weapon, const FString& Name);
	void SetFirstPersonBodyVisible(bool bShow);
	void FitViewModelToWorld();
	void UpdateViewModelVisibility();
	void UpdateFallbackViewArmVisibility();
	void UpdateFirstPersonRain();
	void HideFirstPersonRain();

	struct FPiece
	{
		UStaticMeshComponent* Mesh;
		ESurface Surface;
	};

	struct FPart
	{
		USceneComponent* Frame = nullptr;
		int32 RagdollIndex = INDEX_NONE;
	};

	FPart Parts[static_cast<int32>(EC2UPlayerPart::Count)];
	TArray<FPiece> Pieces;
	TArray<FC2UPlayerRagdollPart> RagdollParts;
	TArray<UStaticMeshComponent*> StandardFacePieces;
	TArray<UStaticMeshComponent*> RespiratorPieces;

	UPROPERTY()
	TObjectPtr<UMaterialInterface> SurfaceMaterial;

	UPROPERTY()
	TObjectPtr<UMaterialInterface> LensMaterial;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialInstanceDynamic>> Palette;

	USceneComponent* PropFrame = nullptr;
	USceneComponent* Muzzle = nullptr;
	UStaticMeshComponent* Receiver = nullptr;
	UStaticMeshComponent* Shroud = nullptr;
	UStaticMeshComponent* Tip = nullptr;
	UStaticMeshComponent* Back = nullptr;
	UStaticMeshComponent* Grip = nullptr;
	UStaticMeshComponent* Magazine = nullptr;
	UStaticMeshComponent* Optic = nullptr;
	UStaticMeshComponent* Utility = nullptr;

	UPROPERTY(Transient)
	TObjectPtr<UC2UWeaponModel> ViewWeapon;
	UPROPERTY(Transient)
	TObjectPtr<UC2UWeaponModel> WorldWeapon;
	FString RenderedWeaponName;
	FString RenderedWeaponSkin;
	USceneComponent* ViewRigFrame = nullptr;
	USceneComponent* ViewPropFrame = nullptr;
	TMap<UStaticMeshComponent*, UStaticMeshComponent*> ViewPropPieces;
	UStaticMeshComponent* ViewSleeves[2] = {};
	UStaticMeshComponent* ViewGloves[2] = {};
	FVector ViewElbows[2] = {};
	FVector ViewWrists[2] = {};
	FVector BaseViewElbows[2] = {};
	FVector BaseViewWrists[2] = {};
	FTransform BaseViewGloves[2];
	TWeakObjectPtr<UC2UAgentModel> ViewAgent;
	FString ViewAgentPath;
	bool bAsyncViewAgentImport = false;
	TSharedPtr<FC2UFirstPersonPose> NativeViewPose;
	FRotator RecordedPovRotation = FRotator::ZeroRotator;
	bool bHasOriginalViewWeapon = false;
	bool bHasOriginalWorldWeapon = false;
	bool bHasOriginalViewArms = false;
	bool bWantsFirstPersonBody = false;
	bool bShowingFallbackBody = false;
	bool bReplayXRayEnabled = false;
	bool bIsLocalViewTarget = false;
	bool bViewModelBlocked = false;
	double ViewWalkBlend = 0.0;
	double ViewAirBlend = -1.0;
	double ViewScopeBlend = -1.0;
	double ViewLanding = 0.0;
	double ViewGaitCycles = 0.0; // step phase from PoseReplay, drives the first-person bob

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> ViewRainDrops;
	UPROPERTY()
	TObjectPtr<UMaterialInterface> ViewRainMaterial;
	TWeakObjectPtr<AC2USkyActor> RainSky;
	FVector LastRainProbeEye = FVector::ZeroVector;
	double RainReplaySeconds = 0.0;
	double LastRainUpdateTime = -1.0;
	double NextRainSkyLookup = 0.0;
	double NextRainRoofProbe = 0.0;
	bool bRainViewPosed = false;
	bool bRainViewScoped = false;
	bool bRainHasRoofProbe = false;
	bool bRainUnderRoof = true;

	EProp CurrentProp = EProp::None;
	uint8 CurrentTeam = 255;
};
