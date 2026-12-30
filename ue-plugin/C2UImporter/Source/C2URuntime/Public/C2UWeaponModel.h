#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "C2UWeaponModel.generated.h"

class UMeshComponent;
struct FC2UWeaponInspectClip;
struct FC2UFirstPersonClip;

enum class EC2UFirstPersonAction : uint8
{
	Idle, Inspect, Fire, Reload, Draw, Move, Scope, ReloadEmpty, InspectDraw
};

struct FC2UFirstPersonPose
{
	// The animated wpn bone in the weapon model's bone basis. All camera positions are UE centimetres.
	FTransform WeaponInCamera = FTransform::Identity;
	// Original names (including armUpperShoulder_L/R, arm_lower_L/R and hand_L/R).
	// Rotations already match the agent's imported bone basis. Compose with the replay camera to get world space.
	TMap<FName, FTransform> BonesInCamera;
	// Absolute parent-local rotations, already in the agent's imported bone basis.
	TMap<FName, FQuat> FingerRotations;
	// Secondary weapon rig transforms in each bone's parent space, in the weapon import basis.
	TMap<FName, FTransform> WeaponBoneLocals;
};

/** Pose offsets in the animated weapon anchor's axes and centimetres. */
struct FC2UGripPose
{
	// Local rotation of each finger bone (finger_*_L/R), keyed by bone name, in the weapon import's
	// representation (see WeaponToAgentHalfTurn).
	TMap<FName, FQuat> Fingers;
	// hand_R / hand_L relative to the weapon bone (the arms' "wpn" bone, which carries the
	// weapon model's "weapon" bone), in the weapon model's representation.
	TOptional<FTransform> RightInWeapon;
	TOptional<FTransform> LeftInWeapon;
	// From the secondary weapon rig. The suppressor, when present, uses muzzle2.
	TOptional<FTransform> MuzzleInWeapon;
	TOptional<FTransform> SilencedMuzzleInWeapon;
};

// Weapons are imported with glTFRuntime's default basis, agents with LeftHanded: the same glTF
// frame ends up turned 180 degrees about Z between the two. Convert a bone rotation from the
// weapon representation to the agent one.
// The half turn relating a weapon-import bone frame to an agent-import one.
C2URUNTIME_API FQuat WeaponToAgentHalfTurn();
C2URUNTIME_API FString C2UWeaponCacheKey(const FString& WeaponName);
inline FQuat AgentBasisFromWeapon(const FQuat& WeaponRotation)
{
	return WeaponRotation * WeaponToAgentHalfTurn();
}

struct FC2UWeaponInspectPose
{
	FTransform WeaponDelta = FTransform::Identity;
	// Add the translation to the corresponding procedural point and apply the rotation in anchor space.
	TOptional<FTransform> WristLeftDelta;
	TOptional<FTransform> WristRightDelta;
	TOptional<FTransform> ElbowLeftDelta;
	TOptional<FTransform> ElbowRightDelta;
	TOptional<FTransform> MuzzleDelta;
};

/** Runtime display of a Source2Viewer weapon export. Attach to the animated weapon anchor. */
UCLASS(ClassGroup = (C2U), meta = (BlueprintSpawnableComponent))
class C2URUNTIME_API UC2UWeaponModel : public USceneComponent
{
	GENERATED_BODY()

public:
	// Viewer only: import models that are not cached yet in the background (the component
	// shows nothing until OnModelReady). Tests and clip export keep the synchronous import.
	static void SetAsyncImports(bool bEnabled);
	// Called on the game thread after a background import settles or its displayed grip is ready.
	TFunction<void()> OnModelReady;
	// Called on the game thread when a clip requested by the current weapon becomes available.
	TFunction<void()> OnAnimationReady;
	// Used by the background import task.
	void FinishAsyncImport(const FString& Path, const FDateTime& Timestamp);
	bool IsModelPending() const { return !PendingPath.IsEmpty(); }
	bool HasModel() const { return !MeshComponents.IsEmpty(); }

	UC2UWeaponModel();

	/** Finds a model in the local export manifest. An unavailable skin falls back to the default. */
	bool LoadWeapon(const FString& WeaponName, const FString& SkinKey = FString());

	/** Loads a local Source2Viewer glTF/GLB. Returns false and clears the display on failure. */
	bool LoadModelFile(const FString& GltfPath);
	void ClearModel();

	/** Samples the original clip in seconds, clamped to its duration, relative to the original idle pose. */
	bool ApplyInspectPose(double TimeSeconds, FC2UWeaponInspectPose* OutPose = nullptr);
	void ResetInspectPose();
	bool HasInspectAnimation() { return GetInspectDuration() > 0.0; }
	double GetInspectDuration();

	/** Samples the requested clip. Idle and move loop, events clamp, and scope uses its first frame. */
	bool SampleFirstPersonPose(EC2UFirstPersonAction Action, double TimeSeconds, FC2UFirstPersonPose& OutPose);
	/** Returns the clip length. A static pose can be sampled even when its duration is zero. */
	double GetFirstPersonDuration(EC2UFirstPersonAction Action);
	/** Aligns the loaded weapon bone to a sampled wpn transform, relative to the replay camera. */
	bool ApplyFirstPersonAnimation(const FC2UFirstPersonPose& Pose, const FTransform& CameraWorld);
	void ResetFirstPersonAnimation();

	/** Explicit local paths for previewing clips outside the inspect manifest. */
	bool LoadInspectAnimation(const FString& ClipPath, const FString& IdlePath);

	/** First-person visibility is the default. A separate copy can display the same asset in world space. */
	void SetFirstPerson(bool bInFirstPerson);

	// Where the original idle animation puts the right hand bone (hand_R, at the wrist) on this
	// weapon, in this component's space. Unset without a loaded model and idle clip.
	TOptional<FTransform> GetHandGrip(bool bLeft = false);

	// GetHandGrip in world space, as a bone transform for the agent models (which are imported
	// with a different glTF basis than weapons, see AgentBasisFromWeapon).
	TOptional<FTransform> GetHandGripWorld(bool bLeft = false);

	// World transform at the model's barrel exit. +X points along the bore.
	TOptional<FTransform> GetMuzzleSocketWorld(bool bSilenced = false);

	// How the original first-person idle animation holds this weapon: every finger bone's local
	// rotation, and the left hand relative to the right one, in agent bone conventions.
	// Null when the weapon has no exported idle clip.
	TSharedPtr<const struct FC2UGripPose> GetGripPose();

	// Drop the small warm clip cache at replay teardown; active components keep their clips.
	static void ReleaseWarmAnimationCache();
	static FString DefaultCacheDirectory();
	static FString MakeSkinKey(uint32 PaintKit, float Wear, uint32 Seed);

protected:
	virtual void OnRegister() override;
	virtual void OnUnregister() override;
	virtual void OnComponentDestroyed(bool bDestroyingHierarchy) override;
	virtual void OnVisibilityChanged() override;
	virtual void OnHiddenInGameChanged() override;

private:
	friend class UC2UWeaponImportTask;
	void StartAsyncImport(const FString& Path, const FDateTime& Timestamp);
	FString PendingPath;
	FDateTime PendingTimestamp;
	FString PendingDefaultPath;

	void ConfigureMesh(UMeshComponent& Mesh) const;
	void ApplyWeaponBonePose(const TMap<FName, FTransform>& BoneLocals);
	bool TryLoadModelFile(const FString& GltfPath);
	void SetInspectWeaponKey(const FString& Key);
	void ResetAnimationAssets();
	bool ResolveInspectAnimation();
	const FC2UFirstPersonClip* ResolveFirstPersonAnimation(EC2UFirstPersonAction Action);
	TSharedPtr<const FC2UFirstPersonClip> FindFirstPersonClip(const FString& Path);

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMeshComponent>> MeshComponents;

	FString LoadedPath;
	FDateTime LoadedTimestamp;
	FString InspectWeaponKey;
	TSharedPtr<const FC2UWeaponInspectClip> InspectClip;
	TOptional<FTransform> PreInspectTransform;
	TOptional<FTransform> PreFirstPersonTransform;
	TMap<EC2UFirstPersonAction, FString> FirstPersonClipPaths;
	TMap<EC2UFirstPersonAction, TSharedPtr<const FC2UFirstPersonClip>> FirstPersonClips;
	TSet<FString> PendingFirstPersonClips;
	TMap<FString, TSharedPtr<const FC2UFirstPersonClip>> LoadedFirstPersonClips;
	bool bGripPosePending = false;
	bool bTriedFirstPersonManifest = false;
	bool bUseInspectStartForIdle = false;
	bool bTriedInspectManifest = false;
	FString InspectClipPath;
	FString InspectIdlePath;
	bool bFirstPerson = true;
	TOptional<FTransform> WeaponBone;
	FString WeaponModelRigName;
	bool bHasWeaponBonePose = false;
	TSharedPtr<const struct FC2UGripPose> GripPose;
	bool bTriedGripPose = false;
	uint64 AnimationGeneration = 0;
};
